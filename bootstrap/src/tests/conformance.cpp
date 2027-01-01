#include "driver/compilation_session.hpp"
#include "driver/daemon/manifest.hpp"
#include "driver/daemon/runtime.hpp"
#include "tests/project.hpp"
#include "conformance_catalog.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#include <system_error>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Kind = backend::ArtifactKind;
using namespace std::chrono;

namespace {
#ifdef _WIN32
constexpr std::string_view platform = "win32";
constexpr auto libraries_key = "windows_libraries";
constexpr auto platform_type = "std::platform::Windows";
#else
constexpr std::string_view platform = "linux";
constexpr auto libraries_key = "linux_libraries";
constexpr auto platform_type = "std::platform::Linux";
#endif

std::string utf8(const fs::path& path) {
    const auto value = path.generic_u8string();
    return {value.begin(), value.end()};
}
std::string quoted(const fs::path& path) { return Json(utf8(path)).dump(); }
fs::path from_utf8(std::string_view text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

void write_file(const fs::path& path, std::string_view contents) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    file.close();
    if (!file) throw std::runtime_error("cannot write test fixture: " + utf8(path));
}
std::string read_file(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("cannot read fixture output: " + utf8(path));
    if (fs::file_size(path) > 1024 * 1024) throw std::runtime_error("fixture output exceeds 1 MiB");
    return {std::istreambuf_iterator<char>(file), {}};
}
std::string normalize(std::string text) {
    for (std::size_t offset = 0; (offset = text.find("\r\n", offset)) != std::string::npos; ++offset)
        text.erase(offset, 1);
    return text;
}

struct CurrentDirectory {
    fs::path previous = fs::current_path();
    explicit CurrentDirectory(const fs::path& current) { fs::current_path(current); }
    ~CurrentDirectory() { std::error_code error; fs::current_path(previous, error); }
};

// A fresh compiler session owns every case, rather than sharing a program or
// mutable runtime globals across unrelated source fixtures. The stop token is
// cooperative; CTest additionally imposes an overall hard process timeout.
struct Deadline {
    std::stop_source cancellation;
    std::mutex mutex;
    std::condition_variable_any wake;
    std::jthread worker;
    explicit Deadline(unsigned seconds) : worker([this, seconds](std::stop_token stop) {
        std::unique_lock lock(mutex);
        wake.wait_for(lock, stop, std::chrono::seconds(seconds), [] { return false; });
        if (!stop.stop_requested()) cancellation.request_stop();
    }) {}
};

fs::path artifact_path(const fs::path& directory, const std::string& name, Kind kind) {
    return directory / (name + driver::daemon::artifact_extension(kind));
}

struct NativeResult {
    int code{};
    std::string out, err;
};
NativeResult execute_fixture(const fs::path& binary, const fs::path& work, unsigned timeout) {
#ifdef _WIN32
    struct Handle {
        HANDLE value{};
        ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
        explicit operator bool() const { return value && value != INVALID_HANDLE_VALUE; }
    };
    const auto fail = [](std::string operation) { return std::runtime_error(std::move(operation) + ": Windows error " + std::to_string(GetLastError())); };
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    Handle input{CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    Handle output{CreateFileW((work / "stdout.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
    Handle errors{CreateFileW((work / "stderr.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (!input || !output || !errors) throw fail("opening fixture process streams");
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    if (!size) throw fail("sizing fixture process handle list");
    std::vector<std::byte> storage(size);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size)) throw fail("initializing fixture process handle list");
    struct Attributes { LPPROC_THREAD_ATTRIBUTE_LIST list; ~Attributes() { DeleteProcThreadAttributeList(list); } } cleanup{attributes};
    std::array<HANDLE, 3> handles{input.value, output.value, errors.value};
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(), sizeof(handles), nullptr, nullptr))
        throw fail("restricting fixture process inherited handles");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input.value;
    startup.StartupInfo.hStdOutput = output.value;
    startup.StartupInfo.hStdError = errors.value;
    startup.lpAttributeList = attributes;
    Handle job{CreateJobObjectW(nullptr, nullptr)};
    if (!job) throw fail("creating fixture process job");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        throw fail("setting fixture process job lifetime");
    std::wstring command = L"\"" + binary.wstring() + L"\"";
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(binary.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, work.c_str(), &startup.StartupInfo, &process))
        throw fail("launching fixture process");
    Handle child{process.hProcess}, thread{process.hThread};
    if (!AssignProcessToJobObject(job.value, child.value)) {
        TerminateProcess(child.value, 1);
        WaitForSingleObject(child.value, INFINITE);
        throw fail("isolating fixture process job");
    }
    if (ResumeThread(thread.value) == static_cast<DWORD>(-1)) throw fail("starting fixture process");
    const auto wait = WaitForSingleObject(child.value, timeout * 1000);
    if (wait != WAIT_OBJECT_0) throw std::runtime_error(wait == WAIT_TIMEOUT ? "fixture process timed out" : "waiting for fixture process failed");
    DWORD code{};
    if (!GetExitCodeProcess(child.value, &code)) throw fail("reading fixture exit code");
    // Terminate unrelated descendants before reading captured output.
    TerminateJobObject(job.value, 1);
    return {static_cast<int>(code), read_file(work / "stdout.log"), read_file(work / "stderr.log")};
#else
    const auto program = binary.string(), directory = work.string();
    const auto out = (work / "stdout.log").string(), err = (work / "stderr.log").string();
    posix_spawn_file_actions_t actions{};
    if (const auto code = posix_spawn_file_actions_init(&actions))
        throw std::system_error(code, std::generic_category(), "initializing fixture process actions");
    struct Actions { posix_spawn_file_actions_t& value; ~Actions() { posix_spawn_file_actions_destroy(&value); } } action_cleanup{actions};
    const auto checked = [](int code) { if (code) throw std::system_error(code, std::generic_category(), "configuring fixture process"); };
    checked(posix_spawn_file_actions_addchdir_np(&actions, directory.c_str()));
    checked(posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0));
    checked(posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600));
    checked(posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, err.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600));
    posix_spawnattr_t attributes{};
    checked(posix_spawnattr_init(&attributes));
    struct Attributes { posix_spawnattr_t& value; ~Attributes() { posix_spawnattr_destroy(&value); } } attribute_cleanup{attributes};
    checked(posix_spawnattr_setpgroup(&attributes, 0));
    checked(posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP));
    pid_t pid{};
    char* arguments[] = {const_cast<char*>(program.c_str()), nullptr};
    checked(posix_spawn(&pid, program.c_str(), &actions, &attributes, arguments, environ));
    const auto until = steady_clock::now() + seconds(timeout);
    int status{};
    for (;;) {
        siginfo_t info{};
        const auto ready = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT);
        if (ready == 0 && info.si_pid == pid) break;
        if (ready < 0 && errno != EINTR) {
            const auto code = errno;
            kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            throw std::system_error(code, std::generic_category(), "waiting for fixture process");
        }
        if (steady_clock::now() >= until) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            throw std::runtime_error("fixture process timed out");
        }
        std::this_thread::sleep_for(milliseconds(1));
    }
    // Do not reap the leader until the group's other processes are gone;
    // its unreaped PID cannot have been reused for a different process group.
    kill(-pid, SIGKILL);
    pid_t reaped;
    do { reaped = waitpid(pid, &status, 0); } while (reaped < 0 && errno == EINTR);
    if (reaped != pid || !WIFEXITED(status)) throw std::runtime_error("fixture process did not exit normally");
    return {WEXITSTATUS(status), read_file(work / "stdout.log"), read_file(work / "stderr.log")};
#endif
}

struct Case {
    std::string id, kind, basis;
    bool state_proof{};
    fs::path source;
    Json expected, custom;
    std::vector<std::string> platforms;
    std::vector<fs::path> source_paths;
    std::set<std::string> libraries;
};
Case parse_case(std::string_view metadata, const fs::path& snapshot) {
    const auto item = Json::parse(metadata);
    Case result;
    result.id = item.at("id");
    result.kind = item.at("kind");
    result.basis = item.at("basis");
    result.state_proof = item.value("state_proof",false);
    result.source = snapshot / from_utf8(item.at("source").get<std::string>());
    result.expected = item.at("expected");
    result.custom = item.at("custom");
    result.platforms = item.at("platforms").get<std::vector<std::string>>();
    for (const auto& path : item.at("source_paths")) result.source_paths.push_back(snapshot / from_utf8(path.get<std::string>()));
    result.libraries = item.at(libraries_key).get<std::set<std::string>>();
    return result;
}

// Library artifacts are confined to this invocation's immutable embedded
// source snapshot. Native artifacts are immutable invocation-local inputs;
// each fixture still has its own compiler session and executable output.
// A prerequisite error is never eligible for an expected fixture rejection.
struct Fixtures {
    struct Metrics {
        std::atomic<long long> semantic{}, native{}, linking{}, child{}, manifests{};
        std::atomic<usize> semantic_count{}, native_count{}, child_count{};
    };
    mutable Metrics metrics;
    TempProject temporary;
    fs::path snapshot = temporary.dir / "source";
    fs::path cache = temporary.dir / "libraries";
    unsigned timeout;
    bool state_proofs;
    std::map<std::set<std::string>, fs::path> prepared;
    std::map<fs::path, std::string> library_fingerprints;
    std::map<std::pair<std::set<std::string>,bool>, std::string> validated_libraries;
    std::mutex libraries_mutex;

    explicit Fixtures(unsigned seconds, bool proofs_enabled) : timeout(seconds), state_proofs(proofs_enabled) {
        for (const auto& source : conformance_sources)
            write_file(snapshot / from_utf8(source.path), source.contents);
    }

    driver::ProjectSettings settings(const fs::path& entry, const fs::path& work,
                                     const std::set<std::string>& libraries) const {
        driver::ProjectSettings settings;
        settings.entry = entry;
        settings.target.optimization = "O0";
        settings.build_variant = "debug/host";
        settings.defines.emplace(platform_type);
        // This baseline suite explicitly tests ordinary language semantics.
        // Proof auditing is a separate profile with its own expectations.
        settings.state_proofs = state_proofs;
        settings.generated_interface_cache = work / "generated";
        if (libraries.contains("clib")) settings.project_contracts.emplace("clib", snapshot / "libs/clib/main.cb");
        return settings;
    }

    driver::CompilationResult compile(driver::ProjectSettings settings, std::optional<Kind> artifact,
                                       const fs::path& output = {}, Kind validation = Kind::executable) const {
        driver::CompilationSession session(&backend::compile);
        session.open_project(std::move(settings));
        Deadline deadline(timeout);
        driver::CompileRequest request;
        request.diagnostics.format = core::DiagnosticFormat::json;
        request.artifact = artifact;
        request.output = output;
        request.cancellation = deadline.cancellation.get_token();
        request.validate_intermediate = true;
        request.validation_target = validation;
        request.run_external_tools = artifact.has_value();
        // Syntactic cache entries retain owned token spellings or token-index
        // trees, and validate exact source bytes. Each worker owns its bounded
        // caches; every fixture still creates a fresh session and interner.
        struct SyntaxCaches { frontend::SourceFileTable::LexicalCaches lexical; driver::ParseCache syntax; };
        static thread_local SyntaxCaches caches;
        request.lexical_caches = &caches.lexical;
        request.parse_cache = &caches.syntax;
        const auto before = steady_clock::now();
        auto result = session.compile(std::move(request));
        const auto elapsed = duration_cast<nanoseconds>(steady_clock::now() - before).count();
        if (artifact) { metrics.native += elapsed; ++metrics.native_count; metrics.linking += result.timings.backend.linking.count(); }
        else { metrics.semantic += elapsed; ++metrics.semantic_count; }
        if (deadline.cancellation.stop_requested()) throw std::runtime_error("compiler fixture timed out");
        return result;
    }

    void project_sources(driver::ProjectSettings& target, const std::set<std::string>& libraries,
                         const fs::path& work, std::string_view self = {}) const {
        // Static checking resolves ordinary source-backed project targets, as
        // the workspace check command does, without publishing any native file.
        for (const auto& name : libraries) {
            if (name == "clib" || name == self) continue;
            auto owner = settings(snapshot / "libs" / name / "main.cb", work, libraries);
            target.project_libraries.emplace(name, work / "source-projections");
            target.editor_projects.emplace(name, frontend::library::ProjectSource{
                owner.entry, owner.source_paths, owner.sources, owner.library_paths, owner.provider_paths,
                owner.providers, owner.frontends, owner.defines, owner.interface_generators});
        }
    }

    void validate_libraries(const std::set<std::string>& libraries, const fs::path& work, bool proof_fixture=false) {
        if (libraries.empty()) return;
        std::lock_guard lock(libraries_mutex);
        const auto key=std::pair{libraries,state_proofs || proof_fixture};
        auto existing = validated_libraries.find(key);
        if (existing != validated_libraries.end()) {
            if (!existing->second.empty()) throw std::runtime_error(existing->second);
            return;
        }
        try {
            for (const std::string name : {"clib", "windows", "linux", "std", "amalgam"}) {
                if (!libraries.contains(name)) continue;
                auto configuration = settings(snapshot / "libs" / name / "main.cb", work, libraries);
                configuration.library_name = name;
                configuration.state_proofs=key.second;
                configuration.project_contracts.erase(name);
                project_sources(configuration, libraries, work, name);
                auto checked = compile(std::move(configuration), {}, {}, name == "clib" ? Kind::library_interface : Kind::static_library);
                if (checked.status != driver::CompilationStatus::success)
                    throw std::runtime_error("dependency check failed: " + name + "\n" + checked.message + "\n" + checked.diagnostics);
            }
            validated_libraries.emplace(key, std::string{});
        } catch (const std::exception& error) {
            validated_libraries.emplace(key, error.what());
            throw;
        }
    }

    fs::path materialize_libraries(const Case& test, const fs::path& work) {
        const auto& libraries = test.libraries;
        if (libraries.empty() || libraries == std::set<std::string>{"clib"}) return {};
        std::unique_lock lock(libraries_mutex);
        auto existing = prepared.find(libraries);
        if (state_proofs || existing == prepared.end()) {
            const auto directory = state_proofs ? work / "proof-libraries" : cache / std::to_string(prepared.size());
            fs::create_directories(directory);
            for (const std::string name : {"clib", "windows", "linux", "std", "amalgam"}) {
                if (!libraries.contains(name)) continue;
                const auto kind = name == "clib" ? Kind::library_interface : Kind::static_library;
                auto configuration = settings(snapshot / "libs" / name / "main.cb", directory, libraries);
                configuration.library_name = name;
                configuration.library_paths = {directory};
                configuration.project_contracts.erase(name);
                auto result = compile(std::move(configuration), kind, artifact_path(directory, name, kind));
                if (result.status != driver::CompilationStatus::success)
                    throw std::runtime_error("library preparation failed: " + name + "\n" + result.message + "\n" + result.diagnostics);
                if (!fs::is_regular_file(artifact_path(directory, name, kind)) ||
                    !fs::is_regular_file(directory / (name + ".cbi")))
                    throw std::runtime_error("library preparation produced no complete artifact: " + name);
            }
            if (state_proofs) return directory; // no reused proof-audit artifacts
            for (const auto& artifact : fs::directory_iterator(directory)) {
                if (artifact.is_regular_file()) library_fingerprints.emplace(artifact.path(), frontend::library::file_fingerprint(artifact.path()));
            }
            existing = prepared.emplace(libraries, directory).first;
        }
        // Native products are read-only inputs from the embedded source
        // snapshot. Stable identities permit the worker's syntax cache to
        // reuse their CBI-backed source token trees, not a semantic program.
        // Actual executable outputs and child working directories remain
        // private to each fixture. Detect any damaged shared artifact.
        return existing->second;
    }

    void verify_libraries() const {
        for (const auto& [artifact, identity] : library_fingerprints)
            if (!fs::is_regular_file(artifact) || frontend::library::file_fingerprint(artifact) != identity)
                throw std::runtime_error("shared fixture library changed during test execution: " + utf8(artifact));
    }

    // Four custom library graph fixtures need genuine manifest preparation;
    // calling the same entry in this process preserves the native dependency
    // graph and cycle semantics without launching the compiler executable.
    void build_custom(const Case& test, const fs::path& work, bool check_only) const {
        std::ostringstream manifest;
        manifest << "version: \"2026.12\"\ndefault_target: program\nplatforms:\n"
                    "  host:\n    triple: host\n    inherit-target-types: true\n"
                    "  windows:\n    triple: x86_64-pc-windows-msvc\n    types:\n      - std::platform::Windows\n"
                    "  linux:\n    triple: x86_64-unknown-linux-gnu\n    types:\n      - std::platform::Linux\n"
                    "profiles:\n  debug:\n    optimization: O0\n    proofs: " << (state_proofs || test.state_proof ? "true" : "false") << '\n'
                 << "targets:\n  program:\n    type: executable\n    entry: " << quoted(test.source) << '\n';
        if (!test.source_paths.empty()) {
            manifest << "    source-paths:\n";
            for (const auto& path : test.source_paths) manifest << "      - " << quoted(path) << '\n';
        }
        for (const auto& name : test.libraries)
            manifest << "  " << name << ":\n    type: " << (name == "clib" ? "interface" : "static")
                     << "\n    entry: " << quoted(snapshot / "libs" / name / "main.cb") << '\n';
        for (const auto& [name, definition] : test.custom.items())
            manifest << "  " << name << ":\n    type: " << definition.at("type").get<std::string>()
                     << "\n    entry: " << quoted(test.source.parent_path() / from_utf8(definition.at("entry").get<std::string>())) << '\n';
        write_file(work / "cinnabar.yaml", manifest.str());
        CurrentDirectory directory(work);
        std::ostringstream standard, errors;
        struct Capture {
            std::streambuf *out, *err;
            Capture(std::ostringstream& standard, std::ostringstream& errors) : out(std::cout.rdbuf(standard.rdbuf())), err(std::cerr.rdbuf(errors.rdbuf())) {}
            ~Capture() { std::cout.rdbuf(out); std::cerr.rdbuf(err); }
        };
        int status = 2;
        { Capture capture(standard, errors); status = driver::daemon::shell(work / "cinnabar.yaml", &backend::compile, {}, check_only ? "check" : "build", "program"); }
        const auto report = standard.str(), diagnostics = errors.str();
        if (test.kind == "reject") {
            if (test.expected.is_array() || (test.expected.is_object() &&
                (test.expected.contains("line") || test.expected.contains("contains") || test.expected.contains("excludes"))))
                throw std::runtime_error("structured diagnostic expectations require an independent source fixture");
            // Manifest-backed rejection must identify the selected target, not
            // a prerequisite's diagnostic. The workspace returns 2 when blocked.
            const auto code = test.expected.is_string() ? test.expected.get<std::string>() : test.expected.at("code").get<std::string>();
            const auto message = test.expected.is_string() ? std::string{} : test.expected.value("message",std::string{});
            std::istringstream lines(report);
            bool matched = false;
            for (std::string line; std::getline(lines, line);)
                if (line.find("error " + code + ":") != std::string::npos && line.find(message) != std::string::npos) matched = true;
            if (status != 1 || diagnostics.find("dependency check failed:") != std::string::npos || !matched)
                throw std::runtime_error("manifest fixture did not produce the selected diagnostic\n" + report + diagnostics);
        } else if (status != 0) throw std::runtime_error("manifest fixture preparation failed\n" + report + diagnostics);
    }
};

bool expected_diagnostic(const Case& test, const driver::CompilationResult& result) {
    if (result.status != driver::CompilationStatus::diagnostics_error || result.structured_diagnostics.empty()) return false;
    const auto diagnostics = Json::parse(result.structured_diagnostics);
    const auto& items=diagnostics.at("diagnostics");
    // Legacy exact-diagnostic cases require forbidden phrases to be absent
    // from the entire diagnostic result, not only the selected error group.
    std::string all_messages;
    for (const auto& item:items) all_messages+=item.value("message",std::string{})+'\n';
    const auto possibilities=test.expected.is_array()?test.expected:Json::array({test.expected});
    for (const auto& spec:possibilities) {
        const auto code=spec.is_string()?spec.get<std::string>():spec.at("code").get<std::string>();
        const auto message=spec.is_string()?std::string{}:spec.value("message",std::string{});
        for (usize index=0;index<items.size();++index) {
            const auto& diagnostic=items[index];
            const auto primary=diagnostic.value("message",std::string{});
            if (diagnostic.value("severity", "")!="error" || diagnostic.value("code", "")!=code ||
                primary.find(message)==std::string::npos) continue;
            if (!spec.is_object()) return true;
            if (spec.contains("line")) {
                if (!diagnostic.contains("location")) continue;
                const auto& location=diagnostic.at("location");
                if (location.value("line",std::numeric_limits<usize>::max())+1!=spec.at("line").get<usize>() ||
                    fs::weakly_canonical(from_utf8(location.at("path").get<std::string>()))!=fs::weakly_canonical(test.source)) continue;
            }
            std::string details;
            for (usize n=index+1;n<items.size() && items[n].value("severity", "")!="error";++n)
                if (items[n].value("code", "")=="CAT3001" &&
                    (items[n].value("severity", "")=="note" || items[n].value("severity", "")=="help"))
                    details+=items[n].value("message",std::string{})+'\n';
            bool matched=true;
            for (const auto& fragment:spec.value("contains",Json::array()))
                if (details.find(fragment.get<std::string>())==std::string::npos) matched=false;
            for (const auto& fragment:spec.value("excludes",Json::array()))
                if (all_messages.find(fragment.get<std::string>())!=std::string::npos) matched=false;
            if (matched) return true;
        }
    }
    return false;
}

void verify_case(Fixtures& fixtures, const Case& test, usize index, bool check_only) {
    const auto work = fixtures.temporary.dir / "case" / std::to_string(index);
    const auto products = work / ".build/debug";
    fs::create_directories(products);
    const auto binary = artifact_path(products, "program", Kind::executable);
    const bool reject = test.kind == "reject";
    const bool semantic = reject || test.kind=="check" || check_only;
    if (!test.custom.empty()) {
        const auto before = steady_clock::now();
        fixtures.build_custom(test, work, semantic);
        fixtures.metrics.manifests += duration_cast<nanoseconds>(steady_clock::now() - before).count();
        if (semantic) {
            if (fs::exists(binary)) throw std::runtime_error("manifest check produced a native executable");
            return;
        }
    } else {
        auto settings = fixtures.settings(test.source, work, test.libraries);
        settings.source_paths = test.source_paths;
        settings.state_proofs |= test.state_proof;
        if (semantic) {
            fixtures.validate_libraries(test.libraries, work, test.state_proof);
            fixtures.project_sources(settings, test.libraries, work);
        } else {
            if (test.libraries.contains("clib")) fixtures.validate_libraries({"clib"}, work);
            auto libraries = fixtures.materialize_libraries(test, work);
            if (!libraries.empty()) settings.library_paths.push_back(std::move(libraries));
        }
        auto result = fixtures.compile(std::move(settings), semantic ? std::optional<Kind>{} : Kind::executable, semantic ? fs::path{} : binary);
        if (reject) {
            if (!expected_diagnostic(test, result) || fs::exists(binary))
                throw std::runtime_error("expected selected diagnostic without native artifact\n" + result.message + "\n" + result.diagnostics);
            return;
        }
        if (semantic) {
            if (result.status != driver::CompilationStatus::success || fs::exists(binary))
                throw std::runtime_error("semantic fixture check failed\n" + result.message + "\n" + result.diagnostics);
            return;
        }
        if (result.status != driver::CompilationStatus::success || !result.artifact || !fs::is_regular_file(binary))
            throw std::runtime_error("native compilation failed\n" + result.message + "\n" + result.diagnostics);
    }
    if (!fs::is_regular_file(binary)) throw std::runtime_error("native compilation produced no executable");
    if (test.kind == "compile") return;
    const auto before = steady_clock::now();
    const auto execution = execute_fixture(binary, work, fixtures.timeout);
    fixtures.metrics.child += duration_cast<nanoseconds>(steady_clock::now() - before).count();
    ++fixtures.metrics.child_count;
    if (execution.code != test.expected.at("exit").get<int>())
        throw std::runtime_error("expected exit " + test.expected.at("exit").dump() + ", got " + std::to_string(execution.code) + "\n" + execution.out + execution.err);
    for (const auto* stream : {"stdout", "stderr"}) {
        const auto& actual = std::string_view(stream) == "stdout" ? execution.out : execution.err;
        if (test.expected.contains(stream) && normalize(actual) != normalize(test.expected.at(stream).get<std::string>()))
            throw std::runtime_error(std::string("unexpected ") + stream + ":\n" + actual);
    }
}
} // namespace

int run_conformance(int argc, char** argv) {
    const auto started = steady_clock::now();
    try {
        std::string test_filter, suite_filter;
        unsigned timeout = 30;
        unsigned jobs = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
        bool list = false, check_only = false, reject_only = false, state_proofs = false, proof_regressions=false;
        for (int i = 1; i < argc; ++i) {
            std::string_view option(argv[i]);
            if (option == "--list") list = true;
            else if (option == "--check-only" || option == "--semantic-only") check_only = true;
            else if (option == "--reject-only") reject_only = true;
            else if (option == "--state-proofs") state_proofs = true;
            else if (option == "--proof-regressions") proof_regressions = true;
            else if ((option == "--test" || option == "--suite" || option == "--timeout" || option == "--jobs") && i + 1 < argc) {
                const std::string value(argv[++i]);
                if (option == "--test") test_filter = value;
                else if (option == "--suite") suite_filter = value;
                else {
                    std::size_t consumed = 0;
                    const auto seconds = std::stoul(value, &consumed);
                    if (!seconds || seconds > (option == "--jobs" ? 64 : 3600) || consumed != value.size()) throw std::runtime_error("invalid numeric option");
                    if (option == "--jobs") jobs = static_cast<unsigned>(seconds);
                    else timeout = static_cast<unsigned>(seconds);
                }
            } else if (option == "--help") {
                std::cout << "crucible test-suite (or crucible_test --conformance, crucible_conformance) [--test ID] [--suite PATH] [--list] [--check-only] [--reject-only] [--state-proofs] [--proof-regressions] [--timeout SECONDS] [--jobs N]\n";
                return 0;
            } else throw std::runtime_error("unknown conformance option: " + std::string(option));
        }
        Fixtures fixtures(timeout, state_proofs);
        usize passed = 0, failed = 0, skipped = 0, selected = 0;
        std::vector<Case> independent, custom;
        for (const auto& metadata : conformance_catalog) {
            auto test = parse_case(metadata, fixtures.snapshot);
            if (!test_filter.empty() && test.id != test_filter) continue;
            if (!suite_filter.empty() && suite_filter != "." && !test.id.starts_with(suite_filter + "/")) continue;
            if (reject_only && test.kind != "reject") continue;
            if (proof_regressions && !test.state_proof) continue;
            ++selected;
            if (test.basis == "draft" || (!test.platforms.empty() && std::find(test.platforms.begin(), test.platforms.end(), platform) == test.platforms.end())) {
                ++skipped;
                if (!list) std::cout << "SKIP " << test.id << '\n';
                continue;
            }
            if (list) { std::cout << test.id << '\n'; continue; }
            (test.custom.empty() ? independent : custom).push_back(std::move(test));
        }
        if (!list) {
            std::mutex reporting;
            const auto execute = [&](const Case& test, usize index) {
                const auto before = steady_clock::now();
                std::string error;
                try { verify_case(fixtures, test, index, check_only); }
                catch (const std::exception& failure) { error = failure.what(); }
                std::lock_guard lock(reporting);
                if (error.empty()) ++passed; else ++failed;
                const auto took = duration<double, std::milli>(steady_clock::now() - before).count();
                std::cout << (error.empty() ? "PASS " : "FAIL ") << test.id << " (" << took << "ms) ["
                          << passed + failed << '/' << independent.size() + custom.size() << "]";
                if (!error.empty()) std::cout << ": " << error;
                std::cout << '\n';
            };
            std::atomic_size_t next{};
            {
                std::vector<std::jthread> workers;
                for (usize worker = 0; worker < std::min<usize>(jobs, independent.size()); ++worker)
                    workers.emplace_back([&] {
                        for (;;) {
                            const auto index = next.fetch_add(1);
                            if (index >= independent.size()) return;
                            execute(independent[index], index);
                        }
                    });
            }
            // Manifest-shell operations own process-wide streams and cwd.
            // They run only after independent compilation workers have joined.
            for (usize index = 0; index < custom.size(); ++index)
                execute(custom[index], independent.size() + index);
            fixtures.verify_libraries();
        }
        if (!selected) throw std::runtime_error("no conformance tests selected");
        if (!list) {
            const auto seconds = [](const auto& count) { return duration<double>(nanoseconds(count.load())).count(); };
            std::cout << "Worker-time sums (overlap across jobs): " << fixtures.metrics.semantic_count << " semantic checks "
                      << seconds(fixtures.metrics.semantic) << "s; " << fixtures.metrics.native_count << " native builds "
                      << seconds(fixtures.metrics.native) << "s (linking " << seconds(fixtures.metrics.linking) << "s); "
                      << fixtures.metrics.child_count << " child runs " << seconds(fixtures.metrics.child) << "s; custom manifest preparation "
                      << seconds(fixtures.metrics.manifests) << "s\n";
            std::cout << passed << " passed, " << failed << " failed, " << skipped << " skipped in "
                      << duration<double>(steady_clock::now() - started).count() << "s\n";
        }
        return failed ? 1 : 0;
    } catch (const std::exception& error) {
        std::cerr << "Conformance runner: " << error.what() << '\n';
        return 2;
    }
}
