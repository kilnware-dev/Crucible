#include "driver/daemon/detail.hpp"
#include "driver/daemon/runtime.hpp"
#include "driver/daemon/shell_help.hpp"
#include "driver/daemon/mcp/server.hpp"
#include "driver/daemon/workspace_console.hpp"
#include "driver/test_runner.hpp"
#include "driver/test_progress_protocol.hpp"
#include <cwchar>
#include <array>
#include <cstddef>
#include <nlohmann/json.hpp>
#ifndef _WIN32
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#endif

namespace driver::daemon {

int serve(ArtifactEmitter emitter, const std::filesystem::path& installed_provider) {
    Listener listener;
    Coordinator coordinator(emitter, listener.artifact_directory(), installed_provider,
        {core::DiagnosticFormat::json}, [] {});
    std::cout<<"Crucible daemon ready (foreground). Stop with 'Crucible daemon stop'.\n"<<std::flush;
    struct PendingRequest {
        Connection connection;
        std::uint64_t id;
        std::string target, revision;
        bool build;
        Clock::time_point deadline;
    };
    std::vector<PendingRequest> pending;
    const auto send = [](Connection& connection, const Message& reply) {
        connection.send(reply, 5s);
        connection.await_confirmation(2s);
    };
    while (!coordinator.shutdown()) {
        // Keep the connection open for explicit checks/builds, but never wait
        // here for the compiler. Other clients can update or cancel the revision.
        try {
            if (auto connection = listener.accept(25ms)) {
                auto request = connection->receive(2s);
                Message reply;
                try {
                    const bool build = !request.fields.empty() && request.fields[0] == "build";
                    const bool check = !request.fields.empty() && request.fields[0] == "check";
                    if (build || check) {
                        if (pending.size() >= max_projects) throw std::runtime_error("too many pending build requests");
                        request.fields[0] = build ? "queue-build" : "queue-check";
                    }
                    reply = coordinator.handle(request);
                    if ((build || check) && reply.fields[2] == "pending") {
                        pending.push_back({std::move(*connection), request.id, request.fields[1], reply.fields[1],
                            build, Clock::now() + 175s});
                        connection.reset();
                    }
                } catch (const std::exception& e) {
                    reply = {request.id, {"2", "0", "error", "", e.what(), "", "0", ""}};
                }
                if (connection) send(*connection, reply);
            }
        } catch (const std::exception& e) { std::cerr << "daemon transport: " << e.what() << '\n'; }
        if (!coordinator.shutdown()) coordinator.tick();
        for (auto it = pending.begin(); it != pending.end();) {
            Message reply;
            try {
                reply = coordinator.handle({it->id, {it->build ? "artifact" : "check-result", it->target}});
                if (reply.fields[1] != it->revision) {
                    reply.fields[0] = "3"; reply.fields[2] = "cancelled";
                    reply.fields[3].clear(); reply.fields[4] = "build revision superseded"; reply.fields[5].clear();
                } else if (reply.fields[2] == "pending" && !coordinator.shutdown() && Clock::now() < it->deadline) {
                    ++it; continue;
                } else if (reply.fields[2] == "pending") {
                    reply.fields[0] = "3"; reply.fields[2] = "cancelled"; reply.fields[4] = "build request ended before completion";
                }
            } catch (const std::exception& e) {
                reply = {it->id, {"2", "0", "error", "", e.what(), "", "0", ""}};
            }
            try { send(it->connection, reply); }
            catch (const std::exception& e) { std::cerr << "daemon transport: " << e.what() << '\n'; }
            it = pending.erase(it);
        }
    }
    return 0;
}
Message exchange(std::vector<std::string> fields) {
    auto connection = Connection::connect();
    Message request{random_id(), std::move(fields)};
    connection.send(request, 5s); auto reply = connection.receive(180s);
    if (reply.id != request.id || reply.fields.size() != 8)throw std::runtime_error("invalid daemon response");
    connection.confirm(2s); return reply;
}
int print(const Message& reply, bool detailed) {
    const auto& f = reply.fields;
    std::cout<<(f[2] == "ready" ? (f[0] == "0" ? "Build succeeded":"Build failed"):f[2]) << '\n';
    if (!f[4].empty())std::cout<<f[4] << '\n';
    if (!f[3].empty())std::cout<<f[3] << '\n';
    if (detailed && !f[7].empty())std::cout<<f[7];
    std::cout<<std::flush;
    return static_cast<int>(number(f[0]));
}
// A test command leaves the workspace renderer active. Its child receives a
// noninteractive input and one merged output stream; the owner forwards bytes
// as they arrive. Normal Run and the explicit direct-console Run --tests retain
// their original inherited terminal handles.
struct TestChildOutput {
    const ProcessOutput& output;
    explicit TestChildOutput(const ProcessOutput& sink) : output(sink) {}
#ifdef _WIN32
    STARTUPINFOEXW startup{};
    HANDLE reader{}, writer{}, input{};
    std::vector<std::byte> attributes;
    std::array<HANDLE,2> inherited_handles{};
    bool attributes_initialized{};
    DWORD flags{};
    ~TestChildOutput() {
        if (attributes_initialized) DeleteProcThreadAttributeList(startup.lpAttributeList);
        if (reader) CloseHandle(reader);
        if (writer) CloseHandle(writer);
        if (input) CloseHandle(input);
    }
    void initialize() {
        startup.StartupInfo.cb = sizeof(STARTUPINFOW);
        if (!output) return;
        SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        // Request a bounded buffer large enough for a typical suite's
        // batched registrations/results. The OS may choose a different
        // capacity; this is not a dependency of the verdict protocol.
        constexpr DWORD test_output_buffer = 64 * 1024;
        if (!CreatePipe(&reader, &writer, &inheritable, test_output_buffer) ||
            !SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0))
            throw std::runtime_error("could not capture test process output");
        input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (input == INVALID_HANDLE_VALUE) {
            input = nullptr;
            throw std::runtime_error("could not create noninteractive test input");
        }
        SIZE_T bytes{};
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (!bytes) throw std::runtime_error("could not size test handle inheritance");
        attributes.resize(bytes);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes))
            throw std::runtime_error("could not initialize test handle inheritance");
        attributes_initialized = true;
        inherited_handles = {writer, input};
        if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                inherited_handles.data(), sizeof(inherited_handles), nullptr, nullptr))
            throw std::runtime_error("could not restrict inherited test handles");
        startup.StartupInfo.cb = sizeof(STARTUPINFOEXW);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdOutput = writer;
        startup.StartupInfo.hStdError = writer;
        startup.StartupInfo.hStdInput = input;
        flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW;
    }
    void spawned() {
        if (writer) { CloseHandle(writer); writer = nullptr; }
        if (input) { CloseHandle(input); input = nullptr; }
    }
    int wait(HANDLE process) {
        struct Cleanup { HANDLE handle; ~Cleanup() { CloseHandle(handle); } } cleanup{process};
        if (output) {
            std::array<char, 8192> bytes;
            for (;;) {
                const auto state = WaitForSingleObject(process, 0);
                if (state != WAIT_OBJECT_0 && state != WAIT_TIMEOUT)
                    throw std::runtime_error("could not wait for test process");
                DWORD available{};
                if (!PeekNamedPipe(reader, nullptr, 0, nullptr, &available, nullptr)) {
                    if (GetLastError() == ERROR_BROKEN_PIPE) break;
                    throw std::runtime_error("could not inspect test output");
                }
                // Once the direct child has exited, drain the snapshot of
                // already written bytes, not a descendant that may keep the
                // inherited pipe open indefinitely.
                const bool exited = state == WAIT_OBJECT_0;
                do {
                    if (!available) break;
                    DWORD received{};
                    const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size(), available));
                    if (!ReadFile(reader, bytes.data(), count, &received, nullptr) || !received)
                        throw std::runtime_error("could not read test output");
                    output(std::string_view(bytes.data(), received));
                    available -= received;
                } while (available && exited);
                if (exited) break;
                if (!available && WaitForSingleObject(process, 10) == WAIT_FAILED)
                    throw std::runtime_error("could not wait for test process");
            }
        }
        const auto waited = WaitForSingleObject(process, INFINITE);
        DWORD code{};
        if (waited != WAIT_OBJECT_0 || !GetExitCodeProcess(process, &code))
            throw std::runtime_error("could not wait for requested executable");
        return static_cast<int>(code);
    }
#else
    int reader{-1}, writer{-1};
    posix_spawn_file_actions_t actions{};
    bool initialized{};
    ~TestChildOutput() {
        if (initialized) posix_spawn_file_actions_destroy(&actions);
        if (reader >= 0) close(reader);
        if (writer >= 0) close(writer);
    }
    void initialize() {
        if (!output) return;
        int endpoints[2];
#ifdef __linux__
        if (pipe2(endpoints, O_CLOEXEC) != 0)
#else
        if (pipe(endpoints) != 0)
#endif
            throw std::runtime_error("could not capture test process output");
        reader = endpoints[0]; writer = endpoints[1];
        // stdout/stderr may have been closed by the outer launcher. Never
        // close a descriptor that was just made a child standard handle.
        const auto move_descriptor = [](int& descriptor) {
            if (descriptor > STDERR_FILENO) return;
            const auto replacement = fcntl(descriptor, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            if (replacement < 0) throw std::runtime_error("could not reserve test output descriptor");
            close(descriptor); descriptor = replacement;
        };
        move_descriptor(reader); move_descriptor(writer);
        if (fcntl(reader, F_SETFD, FD_CLOEXEC) < 0 || fcntl(writer, F_SETFD, FD_CLOEXEC) < 0 ||
            fcntl(reader, F_SETFL, O_NONBLOCK) < 0)
            throw std::runtime_error("could not configure test output descriptors");
        if (posix_spawn_file_actions_init(&actions) != 0)
            throw std::runtime_error("could not initialize test child file actions");
        initialized = true;
        if (posix_spawn_file_actions_adddup2(&actions, writer, STDOUT_FILENO) != 0 ||
            posix_spawn_file_actions_adddup2(&actions, writer, STDERR_FILENO) != 0 ||
            posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) != 0 ||
            posix_spawn_file_actions_addclose(&actions, reader) != 0 ||
            posix_spawn_file_actions_addclose(&actions, writer) != 0)
            throw std::runtime_error("could not configure test child file actions");
    }
    void spawned() { if (writer >= 0) { close(writer); writer = -1; } }
    int wait(pid_t pid) {
        int status{};
        bool exited = false;
        if (output) {
            std::array<char,8192> bytes;
            for (;;) {
                auto state = waitpid(pid, &status, WNOHANG);
                if (state < 0 && errno == EINTR) continue;
                if (state < 0) throw std::runtime_error("waitpid failed");
                exited = state == pid;
                // FIONREAD snapshots the bytes after the direct child exits;
                // spawned descendants cannot hold the test command open.
                int available{};
                if (exited && ioctl(reader, FIONREAD, &available) != 0)
                    throw std::runtime_error("could not inspect final test output");
                do {
                    if (exited && available == 0) break;
                    const auto count = exited ? std::min<std::size_t>(bytes.size(), available) : bytes.size();
                    const auto received = read(reader, bytes.data(), count);
                    if (received == 0) {
                        if (!exited) {
                            while (waitpid(pid, &status, 0) < 0)
                                if (errno != EINTR) throw std::runtime_error("waitpid failed");
                            exited = true;
                        }
                        break;
                    }
                    if (received < 0) {
                        if (errno == EINTR) continue;
                        if (errno != EAGAIN && errno != EWOULDBLOCK)
                            throw std::runtime_error("could not read test output");
                        break;
                    }
                    output(std::string_view(bytes.data(), static_cast<std::size_t>(received)));
                    if (exited) available -= static_cast<int>(received);
                    else break;
                } while (true);
                if (exited) break;
                pollfd descriptor{reader, POLLIN, 0};
                if (poll(&descriptor, 1, 10) < 0 && errno != EINTR)
                    throw std::runtime_error("could not wait for test output");
            }
        }
        if (!exited) while (waitpid(pid, &status, 0) < 0)
            if (errno != EINTR) throw std::runtime_error("waitpid failed");
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
#endif
};

static int execute_with_mode(const std::filesystem::path& path, std::string_view test_selector, const std::function<void()>& started,
    const std::filesystem::path& receipt, const ProcessOutput& output
#ifdef _WIN32
            , std::wstring_view arguments
#endif
) {
    TestChildOutput capture(output);
    capture.initialize();
#ifdef _WIN32
    PROCESS_INFORMATION process{};
    auto cmd = L"\""+path.wstring() + L"\"";
    if (!arguments.empty()) { cmd += L" "; cmd += arguments; }
    // Set the reserved selector in the child environment only. Do not mutate
    // process-wide environment while the coordinator and editor threads run.
    const std::string_view selector = test_launch_environment;
    const std::wstring prefix(selector.begin(), selector.end());
    const auto assignment = prefix + L"=";
    const std::string_view receipt_selector = test_selection_receipt_environment;
    const auto receipt_assignment = std::wstring(receipt_selector.begin(), receipt_selector.end()) + L"=";
    struct Environment {
        wchar_t* data = GetEnvironmentStringsW();
        ~Environment() { if (data) FreeEnvironmentStringsW(data); }
    } environment;
    if (!environment.data) throw std::runtime_error("could not read child environment");
    std::vector<std::wstring> entries;
    for (const wchar_t* item = environment.data; *item; item += std::wcslen(item) + 1)
        if (_wcsnicmp(item, assignment.c_str(), assignment.size()) != 0 &&
            _wcsnicmp(item, receipt_assignment.c_str(), receipt_assignment.size()) != 0) entries.emplace_back(item);
    if (!test_selector.empty()) entries.push_back(assignment + std::wstring(test_selector.begin(), test_selector.end()));
    if (!receipt.empty()) entries.push_back(receipt_assignment + receipt.wstring());
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    std::wstring child_environment;
    for (const auto& item : entries) { child_environment += item; child_environment += L'\0'; }
    if (child_environment.empty()) child_environment += L'\0';
    child_environment += L'\0';
    if (!CreateProcessW(path.c_str(), cmd.data(), nullptr, nullptr, static_cast<BOOL>(static_cast<bool>(output)),
                        CREATE_UNICODE_ENVIRONMENT | capture.flags, child_environment.data(), nullptr,
                        &capture.startup.StartupInfo, &process))
        throw std::runtime_error("could not launch requested executable");
    CloseHandle(process.hThread);
    capture.spawned();
    if (started) started();
    return capture.wait(process.hProcess);
#else
    pid_t pid{};
    auto str = path.string(); char* args[] = {str.data(), nullptr};
    const std::string assignment = std::string(test_launch_environment) + "=";
    const std::string receipt_assignment = std::string(test_selection_receipt_environment) + "=";
    std::vector<std::string> entries;
    for (char** item = environ; *item; ++item)
        if (!std::string_view(*item).starts_with(assignment) &&
            !std::string_view(*item).starts_with(receipt_assignment)) entries.emplace_back(*item);
    if (!test_selector.empty()) entries.push_back(assignment + std::string(test_selector));
    if (!receipt.empty()) entries.push_back(receipt_assignment + receipt.string());
    std::vector<char*> child_environment;
    for (auto& item : entries) child_environment.push_back(item.data());
    child_environment.push_back(nullptr);
    if (const int error = posix_spawn(&pid, str.c_str(), capture.initialized ? &capture.actions : nullptr,
            nullptr, args, child_environment.data()); error != 0)
        throw std::system_error(error, std::generic_category(), "could not launch requested executable");
    capture.spawned();
    if (started) started();
    return capture.wait(pid);
#endif
}

int execute(const std::filesystem::path& path
#ifdef _WIN32
            , std::wstring_view arguments
#endif
) {
    return execute_with_mode(path, {}, {}, {}, {}
#ifdef _WIN32
        , arguments
#endif
    );
}

int execute_tests(const std::filesystem::path& path, const std::function<void()>& started, const ProcessOutput& output) {
    return execute_with_mode(path, output ? test_progress_mode : "1", started, {}, output
#ifdef _WIN32
        , {}
#endif
    );
}

std::optional<std::string> test_selection_context() {
    // Bind checks to the exact inherited execution context. Known native
    // loader interposition mechanisms are not independently certified.
    // The test runner strips CRUCIBLE_CHECK from the child, then inserts its
    // own protocol value; exclude the incoming value from this fingerprint.
    const auto cwd = path_text(std::filesystem::current_path());
    auto context = std::to_string(cwd.size()) + ":" + cwd;
#ifdef _WIN32
    auto* environment = GetEnvironmentStringsW();
    if (!environment) return {};
    struct Cleanup { wchar_t* entries; ~Cleanup() { FreeEnvironmentStringsW(entries); } } cleanup{environment};
    std::vector<std::wstring> entries;
    const std::string_view selector = test_launch_environment;
    const auto assignment = std::wstring(selector.begin(), selector.end()) + L"=";
    const std::string_view receipt_selector = test_selection_receipt_environment;
    const auto receipt_assignment = std::wstring(receipt_selector.begin(), receipt_selector.end()) + L"=";
    for (const wchar_t* item = environment; *item; item += std::wcslen(item) + 1) {
        if (_wcsnicmp(item, assignment.c_str(), assignment.size()) == 0 ||
            _wcsnicmp(item, receipt_assignment.c_str(), receipt_assignment.size()) == 0) continue;
        if (_wcsnicmp(item, L"__COMPAT_LAYER=", 15) == 0) {
            // Windows can propagate its app-health detector to ordinary
            // child processes. This is diagnostic instrumentation, not an
            // independently callable effect in the scalar proof fragment.
            // Keep the entire inherited value in the context fingerprint;
            // do not strip the layer from the user's child environment.
            // Unrecognized/mixed layers may supply compatibility shims that
            // transform APIs, so they still disable selective reuse.
            const wchar_t* layer = item + 15;
            if (*layer && _wcsicmp(layer, L"DetectorsAppHealth") != 0 &&
                _wcsicmp(layer, L"RunAsInvoker") != 0) return {};
        }
        entries.emplace_back(item);
    }
    std::sort(entries.begin(), entries.end());
    for (const auto& entry : entries) {
        const auto size = entry.size() * sizeof(wchar_t);
        context += std::to_string(size) + ":";
        context.append(reinterpret_cast<const char*>(entry.data()), size);
    }
#else
    std::vector<std::string> entries;
    const auto assignment = std::string(test_launch_environment) + "=";
    const auto receipt_assignment = std::string(test_selection_receipt_environment) + "=";
    for (char** item = environ; *item; ++item) {
        const std::string_view entry(*item);
        if (entry.starts_with(assignment) || entry.starts_with(receipt_assignment)) continue;
        if (entry.starts_with("LD_") || entry.starts_with("DYLD_") || entry.starts_with("GLIBC_TUNABLES=")) return {};
        entries.emplace_back(entry);
    }
    std::sort(entries.begin(), entries.end());
    for (const auto& entry : entries) {
        context += std::to_string(entry.size()) + ":";
        context += entry;
    }
#endif
    return context;
}

int execute_test_selection(const std::filesystem::path& path, std::string_view mask,
    const std::filesystem::path& receipt, const std::function<void()>& started, const ProcessOutput& output) {
    if (mask.empty() || mask.size() > max_selective_tests ||
        !std::all_of(mask.begin(), mask.end(), [](char bit) { return bit == '0' || bit == '1'; }) ||
        !test_selection_context() || !receipt.is_absolute() || std::filesystem::exists(receipt))
        throw std::runtime_error("invalid proof-closed test selection");
    return execute_with_mode(path, std::string(1, test_selection_prefix) + std::string(mask), started, receipt, output
#ifdef _WIN32
        , {}
#endif
    );
}

namespace {
int library_test_child(const std::filesystem::path& path) {
    if (!path.is_absolute() || !std::filesystem::is_regular_file(path)) {
        std::cerr << "invalid shared test library path\n";
        return 2;
    }
#ifdef _WIN32
    if (_putenv_s(test_launch_environment, "") != 0 || _putenv_s(test_selection_receipt_environment, "") != 0) { std::cerr << "could not clear test launch selector\n"; return 2; }
    auto module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) { std::cerr << "could not load test library: " << GetLastError() << '\n'; return 2; }
    auto entry = reinterpret_cast<int(*)()>(GetProcAddress(module, library_test_entry));
#else
    if (unsetenv(test_launch_environment) != 0 || unsetenv(test_selection_receipt_environment) != 0) { std::cerr << "could not clear test launch selector\n"; return 2; }
    auto module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!module) { std::cerr << "could not load test library: " << dlerror() << '\n'; return 2; }
    auto entry = reinterpret_cast<int(*)()>(dlsym(module, library_test_entry));
#endif
    int code = 2;
    if (entry) code = entry();
    else std::cerr << "shared library has no embedded test entry\n";
#ifdef _WIN32
    FreeLibrary(module);
#else
    dlclose(module);
#endif
    return code;
}
}

int execute_library_tests(const std::filesystem::path& path, const std::filesystem::path& working_directory,
    const std::function<void()>& started, const ProcessOutput& output) {
    const auto library = std::filesystem::absolute(path);
    TestChildOutput capture(output);
    capture.initialize();
#ifdef _WIN32
    std::wstring self(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (!length || length >= self.size()) throw std::runtime_error("cannot locate Crucible executable");
    self.resize(length);
    // An absolute existing file path contains no quotes and no final slash.
    auto command = L"\"" + self + L"\" --library-test-child \"" + library.wstring() + L"\"";
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(self.c_str(), command.data(), nullptr, nullptr, static_cast<BOOL>(static_cast<bool>(output)),
            capture.flags, nullptr, working_directory.c_str(), &capture.startup.StartupInfo, &process))
        throw std::runtime_error("could not launch library test child");
    CloseHandle(process.hThread);
    capture.spawned();
    if (started) started();
    return capture.wait(process.hProcess);
#else
    auto self = std::filesystem::read_symlink("/proc/self/exe").string();
    auto argument = library.string();
    auto directory = working_directory.string();
    char mode[] = "--library-test-child";
    char* args[] = {self.data(), mode, argument.data(), directory.data(), nullptr};
    pid_t pid{};
    if (const int error = posix_spawn(&pid, self.c_str(), capture.initialized ? &capture.actions : nullptr,
            nullptr, args, environ); error != 0)
        throw std::system_error(error, std::generic_category(), "could not launch library test child");
    capture.spawned();
    if (started) started();
    return capture.wait(pid);
#endif
}

#ifdef _WIN32
void* launch_console(const std::filesystem::path& path) {
    std::wstring self(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (!length || length >= self.size())throw std::runtime_error("cannot locate Crucible executable");
    self.resize(length);
    auto command = L"\""+self + L"\" --console-child \""+path.wstring() + L"\"";
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(self.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, nullptr, &startup, &process))
        throw std::runtime_error("could not open application console");
    CloseHandle(process.hThread);
    return process.hProcess;
}
#endif

namespace {
#ifdef _WIN32
int workspace_console(ArtifactEmitter emitter) {
    int count{};
    auto args = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!args || count != 4) {
        if (args) { LocalFree(args); }
        std::cerr << "invalid workspace console arguments\n";
        return 2;
    }
    const std::wstring token(args[2]);
    const std::filesystem::path manifest(args[3]);
    LocalFree(args);
    WorkspaceFailureEvent failure(token);
    if (const auto* error = failure.error()) {
        std::cerr << error << '\n';
        return 2;
    }
    bool interactive_started = false;
    int code = 2;
    try {
        if (manifest.extension() != ".yaml" && manifest.extension() != ".yml") {
            throw std::runtime_error("expected a workspace manifest");
        }
        std::wstring executable(32768, L'\0');
        const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
        if (!length || length >= executable.size()) {
            throw std::runtime_error("cannot locate Crucible executable");
        }
        executable.resize(length);
        const auto installed = std::filesystem::path(executable).parent_path() / "libraries";
        // The IDE workspace keeps the semantic and native fragment graph resident.
        code = shell(manifest, emitter, installed, {}, {}, false, false, &interactive_started, false, true, true);
    } catch (const std::exception& e) {
        std::cerr << "Crucible manifest: " << e.what() << '\n';
    }
    return failure.finish(code, interactive_started);
}
#endif

using WorkerMessage = nlohmann::json;

// The protocol transports raw diagnostic bytes rather than assuming terminal
// encoding. Each request owns a fresh shell/coordinator and private artifacts.
std::string encode_worker_bytes(std::string_view bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (unsigned char byte : bytes) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 15]);
    }
    return result;
}

int batch_worker(ArtifactEmitter emitter, const std::filesystem::path& installed) {
    constexpr int version = 1;
    std::cout << WorkerMessage{{"version", version}, {"ready", true}}.dump() << '\n' << std::flush;
    const auto initial_directory = std::filesystem::current_path();
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.size() > 65536) return 2;
        auto message = WorkerMessage::parse(line, nullptr, false);
        if (!message.is_object() || !message.contains("version") || !message.at("version").is_number_integer() ||
            message.at("version") != version ||
            !message.contains("token") || !message.at("token").is_string() ||
            !message.contains("operation") || !message.at("operation").is_string() ||
            !message.contains("manifest") || !message.at("manifest").is_string() ||
            !message.contains("target") || !message.at("target").is_string()) return 2;
        const auto token = message.at("token").get<std::string>();
        const auto operation = message.at("operation").get<std::string>();
        const auto manifest = from_utf8(message.at("manifest").get<std::string>());
        const auto target = message.at("target").get<std::string>();
        if (token.empty() || token.size() > 64 || (operation != "build" && operation != "check" && operation != "test") || target.empty() ||
            !manifest.is_absolute() || (manifest.extension() != ".yaml" && manifest.extension() != ".yml")) return 2;
        std::ostringstream standard, errors;
        auto* stdout_buffer = std::cout.rdbuf(standard.rdbuf());
        auto* stderr_buffer = std::cerr.rdbuf(errors.rdbuf());
        int code = 2;
        try {
            std::filesystem::current_path(manifest.parent_path());
            code = shell(manifest, emitter, installed, operation, target);
        } catch (const std::exception& e) { std::cerr << "Crucible manifest: " << e.what() << '\n'; }
        std::cout.rdbuf(stdout_buffer);
        std::cerr.rdbuf(stderr_buffer);
        std::filesystem::current_path(initial_directory);
        std::cout << WorkerMessage{{"version", version}, {"token", token}, {"code", code},
            {"stdout", encode_worker_bytes(standard.str())}, {"stderr", encode_worker_bytes(errors.str())}}.dump()
                  << '\n' << std::flush;
    }
    return std::cin.eof() ? 0 : 2;
}
} // namespace

int dispatch(int argc, char** argv, ArtifactEmitter emitter) {
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h")) {
        print_usage(std::cout);
        return 0;
    }
#ifdef _WIN32
    if (argc >= 2 && std::string_view(argv[1]) == "--workspace-console") {
        return workspace_console(emitter);
    }
#endif
    if (argc >= 2 && std::string_view(argv[1]) == "--library-test-child") {
        try {
#ifdef _WIN32
            int count{};
            auto args = CommandLineToArgvW(GetCommandLineW(), &count);
            if (!args || count != 3) { if (args) LocalFree(args); return 2; }
            const std::filesystem::path path(args[2]);
            LocalFree(args);
#else
            if (argc != 4) return 2;
            const auto path = from_utf8(argv[2]);
            std::filesystem::current_path(from_utf8(argv[3]));
#endif
            return library_test_child(path);
        } catch (const std::exception& e) { std::cerr << "library tests: " << e.what() << '\n'; return 2; }
    }
#ifdef _WIN32
    if (argc >= 3 && std::string_view(argv[1]) == "--console-child") {
        // Recover the Unicode argument without relying on the narrow CRT argv.
        int count{};
        auto args = CommandLineToArgvW(GetCommandLineW(), &count);
        if (!args || count < 3) { if (args) LocalFree(args); return 2; }
        std::filesystem::path path(args[2]);
        // Round-trip each parsed argument, escaping quotes and trailing backslashes.
        std::wstring arguments;
        for (int i = 3; i < count; ++i) {
            if (!arguments.empty()) arguments += L' ';
            arguments += L'"';
            usize slashes = 0;
            for (const wchar_t* c = args[i]; *c; ++c) {
                if (*c == L'\\') { ++slashes; continue; }
                arguments.append(*c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
                slashes = 0; arguments += *c;
            }
            arguments.append(2 * slashes, L'\\'); arguments += L'"';
        }
        LocalFree(args);
        int code = 2;
        try { code = execute(path, arguments); } catch (const std::exception& e) { std::cerr<<e.what() << '\n'; }
        std::cout<<"\n\n----------------------------------------\n[crucible] Process exited with code "<<code
                 <<"\nPress any key to close this window . . ."<<std::flush;
        _getch(); return code;
    }
#endif
    if (argc == 4 && std::string_view(argv[1]) == "--mcp" && std::string_view(argv[2]) == "--workspace")
        return run_mcp_proxy(argv[3]);
    const bool batch = argc == 5 && std::string_view(argv[1]) == "--batch";
    const bool worker = argc == 2 && std::string_view(argv[1]) == "--batch-worker";
    const auto usage = [] { print_usage(std::cerr); };
    bool enable_mcp = false, editor = false, plain = false, no_lsp = false, incremental_native = false;
    int manifest_index = batch ? 3 : 0;
    if (!batch && !worker) {
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--plain" && !plain) plain = true;
            else if (arg == "--no-lsp" && !no_lsp) no_lsp = true;
            else if (arg == "--incremental-native" && !incremental_native) incremental_native = true;
            else if (arg == "--enable-mcp" && !enable_mcp) enable_mcp = true;
            else if (arg == "--editor" && !editor) editor = true;
            else if (!arg.starts_with('-') && !manifest_index) manifest_index = i;
            else { usage(); return 2; }
        }
        if ((enable_mcp && !manifest_index) || (editor && (!manifest_index || no_lsp || enable_mcp || plain))) {
            usage(); return 2;
        }
    }
    const std::string_view operation = batch ? std::string_view(argv[2]) : std::string_view{};
    if (batch && operation != "build" && operation != "check" && operation != "test") { usage(); return 2; }
    auto installed = std::filesystem::absolute(from_utf8(argv[0])).parent_path() / "libraries";
#ifdef _WIN32
    std::wstring executable(32768, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (length && length<executable.size()) { executable.resize(length); installed = std::filesystem::path(executable).parent_path() / "libraries"; }
#elif defined(__linux__)
    std::error_code ec;
    auto executable = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec)installed = executable.parent_path() / "libraries";
#endif
    try {
        if (worker) return batch_worker(emitter, installed);
        auto manifest_path = std::filesystem::current_path() / "cinnabar.yaml";
        std::string target;
        if (manifest_index) {
#ifdef _WIN32
            int count{};
            auto args = CommandLineToArgvW(GetCommandLineW(), &count);
            if (!args || count != argc) { if (args) LocalFree(args); return 2; }
            manifest_path = args[manifest_index];
            if (batch) target = path_text(std::filesystem::path(args[4]));
            LocalFree(args);
#else
            manifest_path = from_utf8(argv[manifest_index]);
            if (batch) target = argv[4];
#endif
            if (manifest_path.extension() != ".yaml" && manifest_path.extension() != ".yml") {
                usage(); return 2;
            }
        }
        if (batch && target.empty()) { usage(); return 2; }
        return shell(manifest_path, emitter, installed, operation, target, enable_mcp, !editor, nullptr, plain, !no_lsp, incremental_native);
    } catch (const std::exception& e) { std::cerr << "Crucible manifest: " << e.what() << '\n'; return 2; }

}
}
