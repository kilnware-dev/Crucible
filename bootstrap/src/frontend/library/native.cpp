#include "frontend/library/interface.hpp"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#endif

namespace frontend::library {

bool valid_native_package_name(std::string_view value) {
    return !value.empty() && value.size() <= 128 && std::all_of(value.begin(), value.end(), [](char c) { return (c >= 'a'&&c <= 'z') || (c >= 'A'&&c <= 'Z') || (c >= '0'&&c <= '9') || c == '-' || c == '_'; });
}
static void append_unique(std::vector<std::filesystem::path>& paths, const std::filesystem::path& path) {
    auto canonical = SourceFileTable::canonicalize(path);
    if (std::find(paths.begin(), paths.end(), canonical) == paths.end())paths.push_back(std::move(canonical));
}
#ifdef _WIN32
namespace {
using Path = std::filesystem::path;

// Read both registry views: a 32-bit compiler can run on a 64-bit host.
Path registry_path(const wchar_t* key, const wchar_t* name) {
    for (DWORD view : {DWORD(KEY_WOW64_64KEY), DWORD(KEY_WOW64_32KEY)}) {
        struct RegistryKey {
            HKEY value{};
            ~RegistryKey() { if (value) RegCloseKey(value); }
        } opened;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key, 0, KEY_QUERY_VALUE | view, &opened.value) != ERROR_SUCCESS)
            continue;
        DWORD size = 0;
        const DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ;
        if (RegGetValueW(opened.value, nullptr, name, flags, nullptr, nullptr, &size) != ERROR_SUCCESS ||
            size < sizeof(wchar_t))
            continue;
        std::wstring value(size / sizeof(wchar_t), L'\0');
        if (RegGetValueW(opened.value, nullptr, name, flags, nullptr, value.data(), &size) == ERROR_SUCCESS) {
            value.resize(std::char_traits<wchar_t>::length(value.c_str()));
            if (!value.empty()) return Path(value);
        }
    }
    return {};
}

Path environment_path(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (!size) return {};
    std::wstring value(size, L'\0');
    const DWORD length = GetEnvironmentVariableW(name, value.data(), size);
    if (!length || length >= size) return {};
    value.resize(length);
    return Path(value);
}

// Numeric ordering matters for SDK versions such as 10.0.9999 and 10.0.10000.
std::vector<unsigned long> version_parts(const Path& path) {
    std::vector<unsigned long> result;
    std::istringstream input(path.filename().string());
    std::string part;
    while (std::getline(input, part, '.')) {
        if (part.empty() || !std::all_of(part.begin(), part.end(), [](char c) { return c >= '0' && c <= '9'; })) return {};
        try { result.push_back(std::stoul(part)); } catch (const std::out_of_range&) { return {}; }
    }
    return result;
}

std::vector<Path> versions(const Path& root) {
    std::vector<Path> result;
    if (root.empty()) return result;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code status;
        if (it->is_directory(status) && !version_parts(it->path()).empty()) result.push_back(it->path());
    }
    std::sort(result.begin(), result.end(), [](const Path& a, const Path& b) { return version_parts(a) > version_parts(b); });
    return result;
}

bool has_file(const Path& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

// Match the backend's LLVM target, not the architecture of the compiler process.
const wchar_t* msvc_architecture() {
    switch (llvm::Triple(llvm::sys::getDefaultTargetTriple()).getArch()) {
    case llvm::Triple::x86: return L"x86";
    case llvm::Triple::x86_64: return L"x64";
    case llvm::Triple::aarch64: return L"arm64";
    default: throw std::runtime_error("unsupported Windows MSVC target architecture");
    }
}

bool target_library_directory(const Path& path) {
    auto normalized = path.lexically_normal();
    while (normalized.has_relative_path() && normalized.filename().empty())
        normalized = normalized.parent_path();
    return CompareStringOrdinal(normalized.filename().c_str(), -1,
                                msvc_architecture(), -1, TRUE) == CSTR_EQUAL;
}

void discover_sdk(std::vector<Path>& result, const Path& root) {
    if (root.empty()) return;
    for (const auto& version : versions(root / L"Lib")) {
        auto um = version / L"um" / msvc_architecture();
        auto ucrt = version / L"ucrt" / msvc_architecture();
        if (!has_file(um / L"kernel32.lib") || !has_file(um / L"user32.lib") || !has_file(ucrt / L"libucrt.lib")) continue;
        append_unique(result, um);
        append_unique(result, ucrt);
        break;
    }
}

void discover_msvc(std::vector<Path>& result, const Path& vc) {
    if (vc.empty()) return;
    for (const auto& version : versions(vc / L"Tools" / L"MSVC")) {
        auto lib = version / L"lib" / msvc_architecture();
        if (!has_file(lib / L"libcmt.lib")) continue;
        append_unique(result, lib);
        break;
    }
}

// Query the installer rather than assuming an edition or installation drive.
// No shell, developer prompt, or external linker is involved.
Path visual_studio_installation(const Path& installer) {
    auto executable = installer / L"vswhere.exe";
    if (!has_file(executable)) return {};
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE reader = nullptr, writer = nullptr;
    if (!CreatePipe(&reader, &writer, &security, 0)) return {};
    if (!SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(reader); CloseHandle(writer); return {};
    }
    HANDLE null_input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (null_input == INVALID_HANDLE_VALUE) { CloseHandle(reader); CloseHandle(writer); return {}; }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = null_input;
    startup.hStdOutput = writer;
    startup.hStdError = writer;
    PROCESS_INFORMATION process{};
    std::wstring command = L"\"" + executable.wstring() + L"\" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath -utf8";
    BOOL started = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                                  CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
    CloseHandle(writer);
    CloseHandle(null_input);
    if (!started) { CloseHandle(reader); return {}; }
    std::string output;
    char buffer[4096]; DWORD count = 0;
    while (ReadFile(reader, buffer, sizeof(buffer), &count, nullptr) && count) {
        if (output.size() < 65536) output.append(buffer, count);
    }
    CloseHandle(reader);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread); CloseHandle(process.hProcess);
    if (code != 0) return {};
    if (output.starts_with("\xef\xbb\xbf")) output.erase(0, 3);
    auto end = output.find_first_of("\r\n");
    output = output.substr(0, end);
    if (output.empty()) return {};
    return Path(std::u8string(output.begin(), output.end()));
}

std::vector<Path> installed_msvc_paths() {
    std::vector<Path> result;
    auto program_files = environment_path(L"ProgramFiles(x86)");
    if (program_files.empty()) program_files = environment_path(L"ProgramFiles");
    discover_sdk(result, environment_path(L"WindowsSdkDir"));
    discover_sdk(result, registry_path(L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", L"KitsRoot10"));
    if (!program_files.empty()) discover_sdk(result, program_files / L"Windows Kits" / L"10");
    discover_msvc(result, environment_path(L"VCINSTALLDIR"));
    if (!program_files.empty()) {
        auto installation = visual_studio_installation(program_files / L"Microsoft Visual Studio" / L"Installer");
        if (!installation.empty()) discover_msvc(result, installation / L"VC");
    }
    return result;
}
} // namespace
#endif


std::vector<std::filesystem::path> msvc_library_paths() {
    std::vector<std::filesystem::path> result;
#ifdef _WIN32
    auto add = [&](const char* value, char separator) {
        if (!value) return;
        std::istringstream input(value); std::string path;
        while (std::getline(input, path, separator)) {
            if (path.size() >= 2 && path.front() == '"' && path.back() == '"') path = path.substr(1, path.size() - 2);
            std::error_code ec;
            if (!path.empty() && target_library_directory(Path(path)) &&
                std::filesystem::is_directory(path, ec)) append_unique(result, path);
        }
    };
    static const auto installed = installed_msvc_paths();
    for (const auto& path : installed) append_unique(result, path);
    add(std::getenv("LIB"), ';');
#ifdef CRUCIBLE_MSVC_LIBRARY_PATHS
    add(CRUCIBLE_MSVC_LIBRARY_PATHS, '|');
#endif
#endif
    return result;
}
std::optional<NativePackage> find_native_package(const std::string& name) {
    if (!valid_native_package_name(name))throw std::runtime_error("invalid native package identifier: "+name);
#ifdef _WIN32
    if (name == "kernel32" || name == "user32" || name == "gdi32" ||
        name == "shell32" || name == "Synchronization" || name == "windows-sdk") {
        const auto paths = msvc_library_paths();
        NativePackage result;
        const auto libraries = name == "windows-sdk"
            ? std::vector<std::string>{"kernel32.lib", "user32.lib"}
            : std::vector<std::string>{name + ".lib"};
        for (const auto& library : libraries) {
            bool found = false;
            for (const auto& directory : paths) {
                auto candidate = directory / library;
                if (!has_file(candidate)) continue;
                append_unique(result.links, candidate);
                found = true;
                break;
            }
            if (!found) throw std::runtime_error(std::string("Windows SDK import library not found: ") + library + "; install the Windows SDK for the host architecture");
        }
        // The system DLLs are supplied by Windows and must not be copied.
        return result;
    }
#endif
#if defined(__linux__)
    if (name == "X11") {
        for (const auto* directory : {"/usr/lib/x86_64-linux-gnu", "/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib", "/lib64"}) {
            for (const auto* filename : {"libX11.so", "libX11.so.6"}) {
                auto candidate = std::filesystem::path(directory) / filename;
                if (!std::filesystem::is_regular_file(candidate)) continue;
                NativePackage result;
                append_unique(result.links, candidate);
                return result;
            }
        }
    }
#endif
    return {};
}
} // namespace frontend::library
