#include "driver/daemon/local_transport.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <system_error>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace driver::daemon {
namespace {
using Milliseconds = std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;
bool valid_mcp_workspace(std::string_view id) {
    return !id.empty() && id.size() <= 20 && id.find_first_not_of("0123456789") == std::string_view::npos;
}
int remaining(Clock::time_point deadline) {
    auto t = std::chrono::duration_cast<Milliseconds>(deadline - Clock::now()).count();
    return static_cast<int>(std::clamp<std::int64_t>(t, 0, std::numeric_limits<int>::max()));
}
#ifdef _WIN32
void win_error(const char* operation) {
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
}
struct Handle {
    HANDLE value{INVALID_HANDLE_VALUE};
    explicit Handle(HANDLE value = INVALID_HANDLE_VALUE):value(value) {}
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE release() { return std::exchange(value, INVALID_HANDLE_VALUE); }
};
std::wstring token_sid(HANDLE process) {
    HANDLE raw{};
    if (!OpenProcessToken(process, TOKEN_QUERY, &raw)) win_error("OpenProcessToken");
    Handle token(raw);
    DWORD length{};
    GetTokenInformation(token.value, TokenUser, nullptr, 0, &length);
    if (!length) win_error("GetTokenInformation size");
    std::vector<unsigned char> data(length);
    if (!GetTokenInformation(token.value, TokenUser, data.data(), length, &length)) win_error("GetTokenInformation");
    LPWSTR sid{};
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(data.data())->User.Sid, &sid)) win_error("ConvertSidToStringSid");
    std::wstring result(sid);
    LocalFree(sid);
    return result;
}
std::wstring pipe_name() { return L"\\\\.\\pipe\\Crucible." + token_sid(GetCurrentProcess()); }
struct Security {
    PSECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{};
    Security() {
        auto sddl = L"D:P(A;;GA;;;" + token_sid(GetCurrentProcess()) + L")";
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
            win_error("pipe security descriptor");
        attributes = {sizeof(attributes), descriptor, FALSE};
    }
    ~Security() { LocalFree(descriptor); }
};
std::filesystem::path runtime_directory() {
    // Use a freshly created owner-only directory, not a publicly writable path.
    auto root = std::filesystem::temp_directory_path() /
        (L"Crucible-" + token_sid(GetCurrentProcess()) + L"-" + std::to_wstring(GetCurrentProcessId()) +
         L"-" + std::to_wstring(GetTickCount64()));
    Security security;
    if (!CreateDirectoryW(root.c_str(), &security.attributes)) {
        if (GetLastError() != ERROR_ALREADY_EXISTS) win_error("create Crucible runtime directory");
        // Do not trust an existing directory/reparse point. Requiring a fresh
        // directory also avoids attacker-controlled preexisting artifacts.
        throw std::runtime_error("Crucible runtime directory already exists; stop the old daemon or remove its empty runtime directory");
    }
    return root;
}
void transfer(HANDLE handle, char* data, std::size_t size, bool write, Clock::time_point deadline) {
    while (size) {
        Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!event.value) win_error("create pipe event");
        OVERLAPPED operation{}; operation.hEvent = event.value;
        DWORD done{};
        DWORD step = static_cast<DWORD>(std::min<std::size_t>(size, 65536));
        BOOL ok = write ? WriteFile(handle, data, step, &done, &operation) : ReadFile(handle, data, step, &done, &operation);
        if (!ok) {
            if (GetLastError() != ERROR_IO_PENDING) win_error("pipe I/O");
            if (WaitForSingleObject(event.value, remaining(deadline)) != WAIT_OBJECT_0) {
                CancelIoEx(handle, &operation);
                GetOverlappedResult(handle, &operation, &done, TRUE);
                throw std::runtime_error("daemon pipe I/O timed out");
            }
            if (!GetOverlappedResult(handle, &operation, &done, FALSE)) win_error("pipe I/O completion");
        }
        if (!done) throw std::runtime_error("daemon connection closed");
        data += done; size -= done;
    }
}
#else
void unix_error(const char* operation) { throw std::system_error(errno, std::generic_category(), operation); }
struct Handle {
    int value{-1};
    explicit Handle(int value = -1):value(value) {}
    ~Handle() { if (value >= 0) ::close(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    int release() { return std::exchange(value, -1); }
};
std::filesystem::path runtime_directory() {
    auto base = std::filesystem::temp_directory_path();
    auto root = base / ("crucible-"+std::to_string(geteuid()));
    if (::mkdir(root.c_str(), 0700) != 0 && errno != EEXIST) unix_error("create daemon directory");
    struct stat status{};
    if (lstat(root.c_str(), &status) != 0) unix_error("stat daemon directory");
    if (!S_ISDIR(status.st_mode) || status.st_uid != geteuid() || (status.st_mode & 077) != 0)
        throw std::runtime_error("daemon directory must be owned by this user and mode 0700");
    return root;
}
sockaddr_un address(const std::filesystem::path& root, const std::string& filename = "daemon.sock") {
    sockaddr_un result{}; result.sun_family = AF_UNIX;
    auto path = (root / filename).string();
    if (path.size() >= sizeof(result.sun_path)) throw std::runtime_error("daemon socket path too long");
    std::memcpy(result.sun_path, path.c_str(), path.size() + 1);
    return result;
}
void same_user(int fd) {
#ifdef __linux__
    ucred peer{}; socklen_t n = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) != 0) unix_error("daemon peer credentials");
    if (peer.uid != geteuid()) throw std::runtime_error("daemon peer has different user");
#else
    uid_t uid{}; gid_t gid{};
    if (getpeereid(fd, &uid, &gid) != 0) unix_error("daemon peer credentials");
    if (uid != geteuid()) throw std::runtime_error("daemon peer has different user");
#endif
}
void transfer(int fd, char* data, std::size_t size, bool write, Clock::time_point deadline) {
    while (size) {
        pollfd p{fd, static_cast<short>(write ? POLLOUT:POLLIN), 0};
        int ready = poll(&p, 1, remaining(deadline));
        if (ready<0 && errno == EINTR) continue;
        if (ready<0) unix_error("poll daemon");
        if (!ready) throw std::runtime_error("daemon socket I/O timed out");
#ifdef MSG_NOSIGNAL
        ssize_t done = write ? ::send(fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL) : ::recv(fd, data, size, MSG_DONTWAIT);
#else
        ssize_t done = write ? ::send(fd, data, size, MSG_DONTWAIT) : ::recv(fd, data, size, MSG_DONTWAIT);
#endif
        if (done<0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))continue;
        if (done<0)unix_error("daemon socket I/O");
        if (!done)throw std::runtime_error("daemon connection closed");
        data += done; size -= static_cast<std::size_t>(done);
    }
}
#endif
}
class Connection::Impl {
public:
    Handle handle;
#ifdef _WIN32
    explicit Impl(HANDLE fd):handle(fd) {}
#else
    explicit Impl(int fd):handle(fd) {}
#endif
};
Connection::Connection(std::unique_ptr<Impl> impl):impl(std::move(impl)) {}
Connection::~Connection() = default;
Connection::Connection(Connection&&) noexcept = default;
Connection& Connection::operator=(Connection&&) noexcept = default;
Message Connection::receive(Milliseconds timeout) {
    auto deadline = Clock::now() + timeout;
    std::string header(8, '\0'); transfer(impl->handle.value, header.data(), header.size(), false, deadline);
    std::string_view view(header); auto size = get_u64(view);
    if (size>max_frame || size<24)throw std::runtime_error("invalid daemon frame size");
    std::string body(static_cast<std::size_t>(size), '\0');
    transfer(impl->handle.value, body.data(), body.size(), false, deadline);
    return decode(body);
}
void Connection::send(const Message& message, Milliseconds timeout) {
    auto body = encode(message); std::string header; put_u64(header, body.size());
    auto deadline = Clock::now() + timeout;
    transfer(impl->handle.value, header.data(), header.size(), true, deadline);
    transfer(impl->handle.value, body.data(), body.size(), true, deadline);
}
void Connection::confirm(Milliseconds timeout) {
    char value = 1; transfer(impl->handle.value, &value, 1, true, Clock::now() + timeout);
}
void Connection::await_confirmation(Milliseconds timeout) {
    char value{}; transfer(impl->handle.value, &value, 1, false, Clock::now() + timeout);
    if (value != 1)throw std::runtime_error("invalid daemon acknowledgement");
}

void Connection::write(std::string_view data, Milliseconds timeout) {
    transfer(impl->handle.value, const_cast<char*>(data.data()), data.size(), true, Clock::now() + timeout);
}

std::optional<std::size_t> Connection::read_some(char* data, std::size_t size, Milliseconds timeout) {
#ifdef _WIN32
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.value) win_error("create pipe event");
    OVERLAPPED operation{}; operation.hEvent = event.value;
    DWORD done{};
    if (!ReadFile(impl->handle.value, data, static_cast<DWORD>(std::min<std::size_t>(size, 65536)), &done, &operation)) {
        auto error = GetLastError();
        if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA) return 0;
        if (error != ERROR_IO_PENDING) win_error("read workspace pipe");
        if (WaitForSingleObject(event.value, static_cast<DWORD>(timeout.count())) != WAIT_OBJECT_0) {
            CancelIoEx(impl->handle.value, &operation);
            if (GetOverlappedResult(impl->handle.value, &operation, &done, TRUE)) return done;
            error = GetLastError();
            if (error == ERROR_OPERATION_ABORTED) return std::nullopt;
            if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA) return 0;
            win_error("cancel workspace pipe read");
        }
        if (!GetOverlappedResult(impl->handle.value, &operation, &done, FALSE)) {
            error = GetLastError();
            if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA) return 0;
            win_error("complete workspace pipe read");
        }
    }
    return done;
#else
    pollfd p{impl->handle.value, POLLIN, 0};
    const int ready = poll(&p, 1, static_cast<int>(timeout.count()));
    if (ready == 0 || (ready < 0 && errno == EINTR)) return std::nullopt;
    if (ready < 0) unix_error("poll workspace socket");
    const auto done = ::recv(impl->handle.value, data, size, MSG_DONTWAIT);
    if (done < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return std::nullopt;
    if (done < 0) unix_error("read workspace socket");
    return static_cast<std::size_t>(done);
#endif
}

#ifdef _WIN32
class Listener::Impl {
public:
    Security security;
    Handle mutex;
    std::filesystem::path root;
    std::wstring name;
    explicit Impl(bool workspace, std::string_view mcp_workspace) {
        if (!mcp_workspace.empty() && (!workspace || !valid_mcp_workspace(mcp_workspace)))
            throw std::runtime_error("invalid MCP workspace identity");
        name = !mcp_workspace.empty() ? L"\\\\.\\pipe\\Crucible.Mcp." + std::wstring(mcp_workspace.begin(), mcp_workspace.end()) : workspace ? L"\\\\.\\pipe\\Crucible.Lsp." + std::to_wstring(GetCurrentProcessId()) : pipe_name();
        if (workspace) return;
        mutex.value = CreateMutexW(&security.attributes, FALSE, (L"Local\\Crucible."+token_sid(GetCurrentProcess())).c_str());
        if (!mutex.value)win_error("create daemon mutex");
        if (GetLastError() == ERROR_ALREADY_EXISTS)throw std::runtime_error("daemon already running");
        root = runtime_directory();
    }
    ~Impl() { if (!root.empty()) { std::error_code e; std::filesystem::remove(root, e); } }
};
Listener::Listener(bool workspace, std::string_view mcp_workspace):impl(std::make_unique<Impl>(workspace, mcp_workspace)) {}
Listener::~Listener() = default;
std::optional<Connection> Listener::accept(Milliseconds timeout) {
    Handle pipe(CreateNamedPipeW(impl->name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, &impl->security.attributes));
    if (pipe.value == INVALID_HANDLE_VALUE)win_error("create named pipe");
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.value)win_error("create connection event");
    OVERLAPPED operation{}; operation.hEvent = event.value;
    if (!ConnectNamedPipe(pipe.value, &operation)) {
        DWORD code = GetLastError();
        if (code == ERROR_IO_PENDING) {
            DWORD done{};
            if (WaitForSingleObject(event.value, static_cast<DWORD>(timeout.count())) != WAIT_OBJECT_0) {
                CancelIoEx(pipe.value, &operation);
                if (GetOverlappedResult(pipe.value, &operation, &done, TRUE))
                    return Connection(std::make_unique<Connection::Impl>(pipe.release()));
                const auto error = GetLastError();
                if (error == ERROR_OPERATION_ABORTED) return std::nullopt;
                if (error == ERROR_PIPE_CONNECTED)
                    return Connection(std::make_unique<Connection::Impl>(pipe.release()));
                if (error == ERROR_NO_DATA || error == ERROR_BROKEN_PIPE) return std::nullopt;
                SetLastError(error);
                win_error("cancel named pipe connection");
            }
            if (!GetOverlappedResult(pipe.value, &operation, &done, FALSE))win_error("connect named pipe");
        } else if (code != ERROR_PIPE_CONNECTED) win_error("connect named pipe");
    }
    return Connection(std::make_unique<Connection::Impl>(pipe.release()));
}
Connection Connection::connect(std::string_view mcp_workspace) {
    if (!mcp_workspace.empty() && !valid_mcp_workspace(mcp_workspace)) throw std::runtime_error("invalid MCP workspace identity");
    auto name = mcp_workspace.empty() ? pipe_name() : L"\\\\.\\pipe\\Crucible.Mcp." + std::wstring(mcp_workspace.begin(), mcp_workspace.end());
    const auto deadline = Clock::now() + Milliseconds(5000);
    for (;;) {
        Handle pipe(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
        if (pipe.value != INVALID_HANDLE_VALUE) {
            ULONG pid{};
            if (!GetNamedPipeServerProcessId(pipe.value, &pid))win_error("named pipe server PID");
            Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
            if (!process.value || token_sid(process.value) != token_sid(GetCurrentProcess()))
                throw std::runtime_error("daemon server is not owned by current user");
            return Connection(std::make_unique<Connection::Impl>(pipe.release()));
        }
        if (remaining(deadline) == 0)win_error("connect to daemon");
        Sleep(25);
    }
}
#else
class Listener::Impl {
public:
    std::filesystem::path root;
    std::filesystem::path artifacts;
    Handle lock;
    Handle socket;
    std::string filename;
    bool workspace;
    explicit Impl(bool workspace, std::string_view mcp_workspace):root(runtime_directory()), workspace(workspace) {
        if (!mcp_workspace.empty() && (!workspace || !valid_mcp_workspace(mcp_workspace)))
            throw std::runtime_error("invalid MCP workspace identity");
        filename = !mcp_workspace.empty() ? "mcp-" + std::string(mcp_workspace) + ".sock" : workspace ? "lsp-" + std::to_string(getpid()) + ".sock" : "daemon.sock";
        const auto lock_path = root / (workspace ? "lsp-" + std::to_string(getpid()) + ".lock" : "lock");
        if (!workspace) {
            lock.value = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (lock.value<0)unix_error("open daemon lock");
            if (flock(lock.value, LOCK_EX | LOCK_NB) != 0)throw std::runtime_error("daemon already running");
        }
        const auto path = root / filename;
        struct stat st{};
        if (lstat(path.c_str(), &st) == 0) {
            if (!mcp_workspace.empty()) throw std::runtime_error("MCP workspace identity already in use");
            if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid())throw std::runtime_error("unsafe existing daemon socket");
            if (unlink(path.c_str()) != 0)unix_error("remove stale daemon socket");
        }
        socket.value = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (socket.value<0)unix_error("create daemon socket");
        fcntl(socket.value, F_SETFD, FD_CLOEXEC);
        const auto endpoint = address(root, filename);
        if (bind(socket.value, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) != 0)unix_error("bind daemon socket");
        if (listen(socket.value, 16) != 0)unix_error("listen daemon socket");
        if (workspace) return;
        artifacts = root / "artifacts";
        // Only this reserved child of the owner-only runtime directory is
        // cleaned on startup, while the exclusive daemon lock is held.
        std::error_code error;
        std::filesystem::remove_all(artifacts, error);
        if (error)throw std::system_error(error, "remove retired daemon artifacts");
        if (::mkdir(artifacts.c_str(), 0700) != 0)unix_error("create artifact directory");
    }
    ~Impl() { std::error_code e; std::filesystem::remove(root / filename, e); if (!workspace) std::filesystem::remove_all(artifacts, e); }
};
Listener::Listener(bool workspace, std::string_view mcp_workspace):impl(std::make_unique<Impl>(workspace, mcp_workspace)) {}
Listener::~Listener() = default;
std::optional<Connection> Listener::accept(Milliseconds timeout) {
    pollfd p{impl->socket.value, POLLIN, 0};
    int ready = poll(&p, 1, static_cast<int>(timeout.count()));
    if (ready<0 && errno == EINTR)return std::nullopt;
    if (ready<0)unix_error("poll listener");
    if (!ready)return std::nullopt;
    Handle fd(::accept(impl->socket.value, nullptr, nullptr));
    if (fd.value<0)unix_error("accept daemon client");
    fcntl(fd.value, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int enabled = 1; setsockopt(fd.value, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
    same_user(fd.value);
    return Connection(std::make_unique<Connection::Impl>(fd.release()));
}
Connection Connection::connect(std::string_view mcp_workspace) {
    if (!mcp_workspace.empty() && !valid_mcp_workspace(mcp_workspace)) throw std::runtime_error("invalid MCP workspace identity");
    auto root = runtime_directory();
    Handle fd(::socket(AF_UNIX, SOCK_STREAM, 0));
    if (fd.value<0)unix_error("create client socket");
    fcntl(fd.value, F_SETFD, FD_CLOEXEC);
    const auto filename = mcp_workspace.empty() ? std::string("daemon.sock") : "mcp-" + std::string(mcp_workspace) + ".sock";
    if (!mcp_workspace.empty()) {
        struct stat st{};
        if (lstat((root / filename).c_str(), &st) != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid())
            throw std::runtime_error("MCP workspace endpoint unavailable or unsafe");
    }
    auto endpoint = address(root, filename);
    const int flags = fcntl(fd.value, F_GETFL);
    if (flags<0 || fcntl(fd.value, F_SETFL, flags | O_NONBLOCK)<0)unix_error("configure daemon socket");
    if (::connect(fd.value, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) != 0) {
        if (errno != EINPROGRESS)unix_error("connect to daemon");
        pollfd waiting{fd.value, POLLOUT, 0};
        const int ready = poll(&waiting, 1, 5000);
        if (ready <= 0)throw std::runtime_error("daemon connection timed out");
        int error{}; socklen_t n = sizeof(error);
        if (getsockopt(fd.value, SOL_SOCKET, SO_ERROR, &error, &n) != 0)unix_error("get socket connection status");
        if (error)throw std::system_error(error, std::generic_category(), "connect to daemon");
    }
#ifdef SO_NOSIGPIPE
    int enabled = 1; setsockopt(fd.value, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
    same_user(fd.value);
    return Connection(std::make_unique<Connection::Impl>(fd.release()));
}
#endif
std::string Listener::endpoint() const {
#ifdef _WIN32
    return std::string(impl->name.begin(), impl->name.end());
#else
    return (impl->root / impl->filename).string();
#endif
}
const std::filesystem::path& Listener::artifact_directory() const {
#ifdef _WIN32
    return impl->root;
#else
    return impl->artifacts;
#endif
}
}
