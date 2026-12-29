#include "driver/generated_interface.hpp"

#include "core/native_target.hpp"

#include <llvm/ADT/SmallVector.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <vector>

namespace driver {
namespace {

using Path = std::filesystem::path;

constexpr std::uintmax_t maximum_output = 64 * 1024 * 1024;
constexpr std::size_t maximum_diagnostic = 8192;

std::string utf8(const Path& path) {
    auto bytes = path.u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

Path from_utf8(std::string_view value) {
    return Path(std::u8string(reinterpret_cast<const char8_t*>(value.data()), value.size()));
}

bool valid_identity(std::string_view identity) {
    const auto letter = [](char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
    };
    return !identity.empty() && identity.size() <= 128 && letter(identity.front()) &&
        std::all_of(identity.begin() + 1, identity.end(), [&](char ch) {
            return letter(ch) || (ch >= '0' && ch <= '9');
        });
}

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

void cancelled(std::stop_token stop) {
    require(!stop.stop_requested(), "compilation cancelled");
}

std::string resolve_tool(const std::string& configured, const frontend::library::Read& capture_input) {
    require(!configured.empty() && configured.find_first_of("\r\n\0", 0, 3) == std::string::npos,
            "invalid configured interface tool");
    auto found = llvm::sys::findProgramByName(configured);
    if (!found || !llvm::sys::fs::can_execute(*found))
        throw std::runtime_error("configured interface tool not found: " + configured);
    auto path = std::filesystem::canonical(from_utf8(*found));
    require(std::filesystem::is_regular_file(path), "configured interface tool is not a regular file");
    // Preserve the actual resolved tool, including binary contents, as a
    // publication input. Execution uses exactly this configured executable.
    require(static_cast<bool>(capture_input(path)), "cannot capture configured interface tool");
    return utf8(path);
}

void write_snapshot(const Path& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    output.close();
    require(static_cast<bool>(output), "cannot stage generated-interface source snapshot");
}

std::string read_output(const Path& path) {
    const auto status = std::filesystem::symlink_status(path);
    require(std::filesystem::is_regular_file(status),
            "interface generator did not write a regular output file: " + utf8(path.filename()));
    const auto size = std::filesystem::file_size(path);
    require(size != 0 && size <= maximum_output, "invalid interface generator output size: " + utf8(path.filename()));
    std::ifstream input(path, std::ios::binary);
    std::string bytes(static_cast<std::size_t>(size), '\0');
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    require(static_cast<bool>(input) && input.peek() == std::ifstream::traits_type::eof(),
            "cannot read complete interface generator output");
    return bytes;
}

void validate_object(std::string_view bytes, const llvm::Triple& target) {
    auto object = llvm::object::ObjectFile::createObjectFile(
        llvm::MemoryBufferRef(llvm::StringRef(bytes.data(), bytes.size()), "generated native object"));
    if (!object) throw std::runtime_error("invalid generated native object: " + llvm::toString(object.takeError()));
    require((*object)->isRelocatableObject(), "generated native object must be relocatable");
    const bool format_matches = (target.getObjectFormat() == llvm::Triple::COFF && (*object)->isCOFF()) ||
        (target.getObjectFormat() == llvm::Triple::ELF && (*object)->isELF()) ||
        (target.getObjectFormat() == llvm::Triple::MachO && (*object)->isMachO());
    require(format_matches && (*object)->getArch() == target.getArch(),
        "generated native object does not match target: " + target.str());
}

std::string diagnostic_text(const Path& path) {
    std::ifstream input(path, std::ios::binary);
    std::array<char, maximum_diagnostic + 1> bytes{};
    input.read(bytes.data(), bytes.size());
    const auto size = static_cast<std::size_t>(input.gcount());
    std::string result(bytes.data(), std::min(size, maximum_diagnostic));
    if (size > maximum_diagnostic) result += "\n[truncated]";
    return result;
}

void invoke(const std::string& executable, const std::vector<std::string>& storage,
            const Path& directory, std::stop_token stop) {
    cancelled(stop);
    std::vector<llvm::StringRef> arguments;
    for (const auto& item : storage) arguments.emplace_back(item);
    const auto stdout_path = directory / "generator.stdout";
    const auto stderr_path = directory / "generator.stderr";
    const auto stdout_text = utf8(stdout_path);
    const auto stderr_text = utf8(stderr_path);
    // Never let a generator write to the daemon/LSP transport. The empty
    // stdin redirect also prevents it from consuming interactive commands.
    const std::array<std::optional<llvm::StringRef>, 3> redirects{
        llvm::StringRef{}, llvm::StringRef{stdout_text}, llvm::StringRef{stderr_text}};
    std::string error;
    bool execution_failed = false;
    const auto process = llvm::sys::ExecuteNoWait(executable, arguments, std::nullopt,
        redirects, 0, &error, &execution_failed);
    if (execution_failed || process.Pid == 0)
        throw std::runtime_error("cannot start interface generator" +
            (error.empty() ? std::string{} : ": " + error));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    auto result = llvm::sys::Wait(process, 1, &error, nullptr, true);
    while (result.Pid == 0) {
        if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
            // A non-polling bounded wait terminates the child if it has not
            // exited. Never remove its scratch files while it is still running.
            (void)llvm::sys::Wait(process, 1, &error);
            cancelled(stop);
            throw std::runtime_error("interface generator timed out");
        }
        result = llvm::sys::Wait(process, 1, &error, nullptr, true);
    }
    cancelled(stop);
    const auto code = result.ReturnCode;
    if (code != 0) {
        auto output = diagnostic_text(stderr_path);
        if (output.empty()) output = diagnostic_text(stdout_path);
        throw std::runtime_error("interface generator failed (exit " + std::to_string(code) +
            ")" + (error.empty() ? "" : ": " + error) + (output.empty() ? "" : "\n" + output));
    }
}

} // namespace

core::Result<std::string> resolve_interface_tool(const std::string& generator,
    const frontend::library::Read& capture_input) {
    try { return resolve_tool(generator, capture_input); }
    catch (const std::exception& error) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, error.what()});
    }
}

GeneratedInterfaceFiles::~GeneratedInterfaceFiles() {
    if (!directory.empty()) {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }
}

core::Result<std::unique_ptr<GeneratedInterfaceFiles>> generate_interface_files(
    const std::string& generator,
    const Path& source, std::string_view contents, std::string_view target_triple,
    std::string_view identity, const frontend::library::Read& capture_input, std::stop_token stop) {
    try {
        cancelled(stop);
        require(static_cast<bool>(capture_input), "missing interface generator input capture");
        require(valid_identity(identity), "invalid generated interface identity");
        require(source.is_absolute() && frontend::valid_foreign_extension(source.extension().string()),
            "invalid generated interface source path");
        require(contents.size() <= maximum_output, "generated interface source exceeds 64 MiB");

        const auto triple = core::resolve_target_triple(target_triple);
        require(core::native_target_matches(triple),
            "cross-target generated interfaces are not yet supported");
        const auto executable = resolve_tool(generator, capture_input);
        cancelled(stop);

        llvm::SmallVector<char, 128> temporary;
        if (auto error = llvm::sys::fs::createUniqueDirectory("crucible-interface", temporary))
            throw std::runtime_error("cannot create interface generator scratch directory: " + error.message());
        auto files = std::make_unique<GeneratedInterfaceFiles>();
        files->directory = from_utf8(std::string(temporary.begin(), temporary.end()));
        files->identity = identity;
        const auto snapshot = files->directory / ("source" + source.extension().string());
        files->declarations = files->directory / "interface.cb";
        files->object = files->directory / (triple.isOSWindows() ? "payload.obj" : "payload.o");
        files->archive = files->directory / (files->identity + (triple.isOSWindows() ? ".lib" : ".a"));
        files->interface_file = files->directory / (files->identity + ".cbi");
        write_snapshot(snapshot, contents);

        // These explicit paths form the initial, self-contained generator wire
        // contract. The generator is a host executable, not the target compiler.
        const std::vector<std::string> arguments{
            executable, "--generate-interface", "--input", utf8(snapshot),
            "--source", utf8(source), "--target", triple.str(), "--identity", files->identity,
            "--declarations", utf8(files->declarations), "--object", utf8(files->object)};
        invoke(executable, arguments, files->directory, stop);
        auto declarations = read_output(files->declarations);
        require(declarations.find('\0') == std::string::npos, "generated declarations must be source text");
        auto object = read_output(files->object);
        validate_object(object, triple);
        // Keep the validated object snapshot rather than reopening the generator's
        // output in the archiver. It will be staged as an ordinary archive member.
        files->declaration_bytes = std::make_shared<const std::string>(std::move(declarations));
        files->object_bytes = std::make_shared<const std::string>(std::move(object));
        cancelled(stop);
        return files;
    } catch (const std::exception& error) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, error.what()});
    }
}

}
