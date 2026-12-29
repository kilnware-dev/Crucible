#include "driver/daemon/file_notifications.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <system_error>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <cerrno>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace driver::daemon {
namespace {
using Path = std::filesystem::path;
using Subscription = FileNotifications::Subscription;

struct Filter {
    std::weak_ptr<Subscription> subscription;
    std::set<Path> names;
    std::set<Path> ancestors;
    bool listing{};
};

bool same_name(const Path& a, const Path& b) {
#ifdef _WIN32
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.native().size()),
        b.c_str(), static_cast<int>(b.native().size()), TRUE) == CSTR_EQUAL;
#else
    return a == b;
#endif
}

struct Directory {
    std::vector<Filter> filters;
    bool valid{};
#ifdef _WIN32
    HANDLE handle{INVALID_HANDLE_VALUE};
    OVERLAPPED operation{};
    alignas(DWORD) std::array<std::byte, 32768> buffer{};
    bool pending{};
    BY_HANDLE_FILE_INFORMATION identity{};
#elif defined(__linux__)
    int handle{-1};
    struct stat identity{};
#endif

    bool signal(const Path& name, bool membership, bool lost) {
        bool notified = false;
        for (auto& filter : filters) {
            auto sub = filter.subscription.lock();
            if (!sub) continue;
            const auto matches = [&](const auto& names) {
                return std::any_of(names.begin(), names.end(),
                    [&](const auto& wanted) { return same_name(name, wanted); });
            };
            const bool match = lost || matches(filter.names) ||
                (membership && (filter.listing || matches(filter.ancestors)));
            if (!match) continue;
            if (lost) sub->reliable.store(false, std::memory_order_release);
            if (membership || lost) sub->topology_dirty.store(true, std::memory_order_release);
            notified |= !sub->dirty.exchange(true, std::memory_order_acq_rel);
        }
        return notified;
    }
    void prune() {
        std::erase_if(filters, [](const auto& f) { return f.subscription.expired(); });
    }
};
} // namespace

class FileNotifications::Impl {
    std::function<void()> wake;
    std::mutex mutex;
    std::map<Path, std::unique_ptr<Directory>> directories;
    bool stopping{};
    std::atomic_bool healthy{true};
#ifdef _WIN32
    HANDLE port{};
    std::map<Directory*, std::unique_ptr<Directory>> retired;
#elif defined(__linux__)
    int fd{-1}, stop_fd{-1};
    std::map<int, Directory*> descriptors;
#endif
    std::jthread worker;

    bool available() const {
#ifdef _WIN32
        return port != nullptr && healthy.load(std::memory_order_acquire);
#elif defined(__linux__)
        return fd >= 0 && stop_fd >= 0 && healthy.load(std::memory_order_acquire);
#else
        return false;
#endif
    }

#ifdef _WIN32
    bool arm(Directory& dir) {
        dir.operation = {};
        dir.pending = ReadDirectoryChangesW(dir.handle, dir.buffer.data(),
            static_cast<DWORD>(dir.buffer.size()), FALSE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
            FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE |
            FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION,
            nullptr, &dir.operation, nullptr) != FALSE;
        return dir.pending;
    }
#endif

    bool open(const Path& path, Directory& dir) {
#ifdef _WIN32
        if (!port) return false;
        dir.handle = CreateFileW(path.c_str(), FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (dir.handle == INVALID_HANDLE_VALUE) return false;
        if (!GetFileInformationByHandle(dir.handle, &dir.identity) ||
            !CreateIoCompletionPort(dir.handle, port, reinterpret_cast<ULONG_PTR>(&dir), 0) || !arm(dir)) {
            CloseHandle(dir.handle);
            dir.handle = INVALID_HANDLE_VALUE;
            return false;
        }
        return true;
#elif defined(__linux__)
        if (!available()) return false;
        if (::stat(path.c_str(), &dir.identity) != 0) return false;
        dir.handle = inotify_add_watch(fd, path.c_str(), IN_ONLYDIR | IN_DONT_FOLLOW |
            IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB | IN_CREATE | IN_DELETE |
            IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT);
        if (dir.handle < 0) return false;
        // The same inode can be reachable through aliases. Never replace
        // another watch's ownership; the alias uses conservative recovery.
        if (descriptors.contains(dir.handle)) {
            dir.handle = -1;
            return false;
        }
        descriptors.emplace(dir.handle, &dir);
        return true;
#else
        (void)path; (void)dir;
        return false;
#endif
    }

    bool same_directory(const Path& path, const Directory& dir) {
#ifdef _WIN32
        auto handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return false;
        BY_HANDLE_FILE_INFORMATION identity{};
        const bool ok = GetFileInformationByHandle(handle, &identity) != FALSE;
        CloseHandle(handle);
        return ok && identity.dwVolumeSerialNumber == dir.identity.dwVolumeSerialNumber &&
            identity.nFileIndexHigh == dir.identity.nFileIndexHigh &&
            identity.nFileIndexLow == dir.identity.nFileIndexLow;
#elif defined(__linux__)
        struct stat identity{};
        return ::stat(path.c_str(), &identity) == 0 &&
            identity.st_dev == dir.identity.st_dev && identity.st_ino == dir.identity.st_ino;
#else
        (void)path; (void)dir;
        return false;
#endif
    }

    void close(std::unique_ptr<Directory> dir) {
#ifdef _WIN32
        if (dir->handle != INVALID_HANDLE_VALUE) {
            if (dir->pending) CancelIoEx(dir->handle, &dir->operation);
            CloseHandle(dir->handle);
            dir->handle = INVALID_HANDLE_VALUE;
        }
        // The overlapped operation owns its buffer until completion, even
        // after cancellation and handle closure.
        if (dir->pending) {
            auto* identity = dir.get();
            retired.emplace(identity, std::move(dir));
        }
#elif defined(__linux__)
        if (dir->handle >= 0) {
            descriptors.erase(dir->handle);
            inotify_rm_watch(fd, dir->handle);
        }
#else
        (void)dir;
#endif
    }

    void prune_locked() {
        for (auto at = directories.begin(); at != directories.end();) {
            at->second->prune();
            if (at->second->filters.empty() || !at->second->valid) {
                close(std::move(at->second));
                at = directories.erase(at);
            } else ++at;
        }
    }

    void lose_all() {
        for (auto& [path, dir] : directories) dir->signal({}, true, true);
    }

    void run() {
#ifdef _WIN32
        for (;;) {
            DWORD bytes{};
            ULONG_PTR key{};
            OVERLAPPED* operation{};
            const bool ok = GetQueuedCompletionStatus(port, &bytes, &key, &operation, INFINITE) != FALSE;
            bool notify = false;
            {
                std::lock_guard lock(mutex);
                if (operation) {
                    auto* dir = reinterpret_cast<Directory*>(key);
                    if (auto at = retired.find(dir); at != retired.end()) {
                        retired.erase(at);
                    } else {
                        dir->pending = false;
                        if (!ok) {
                            dir->valid = false;
                            notify |= dir->signal({}, true, true);
                        } else if (bytes == 0) {
                            notify |= dir->signal({}, true, true);
                        } else {
                            std::size_t offset = 0;
                            while (offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) <= bytes) {
                                auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(dir->buffer.data() + offset);
                                auto remaining = bytes - offset - offsetof(FILE_NOTIFY_INFORMATION, FileName);
                                if (info->FileNameLength > remaining || info->FileNameLength % sizeof(wchar_t)) {
                                    notify |= dir->signal({}, true, true);
                                    break;
                                }
                                const Path name(std::wstring(info->FileName, info->FileNameLength / sizeof(wchar_t)));
                                notify |= dir->signal(name, info->Action != FILE_ACTION_MODIFIED, false);
                                if (!info->NextEntryOffset) break;
                                if (info->NextEntryOffset > bytes - offset ||
                                    info->NextEntryOffset < offsetof(FILE_NOTIFY_INFORMATION, FileName)) {
                                    notify |= dir->signal({}, true, true);
                                    break;
                                }
                                offset += info->NextEntryOffset;
                            }
                        }
                        if (dir->valid && !arm(*dir)) {
                            dir->valid = false;
                            notify |= dir->signal({}, true, true);
                        }
                    }
                } else if (!ok && !stopping) {
                    lose_all();
                    notify = true;
                }
                if (stopping && retired.empty()) return;
            }
            if (notify && wake) wake();
        }
#elif defined(__linux__)
        pollfd fds[]{{fd, POLLIN, 0}, {stop_fd, POLLIN, 0}};
        alignas(inotify_event) std::array<char, 65536> buffer{};
        for (;;) {
            const int ready = ::poll(fds, 2, -1);
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0 || fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                { std::lock_guard lock(mutex); healthy = false; lose_all(); }
                if (wake) wake();
                return;
            }
            if (fds[1].revents) return;
            bool notify = false;
            {
                std::lock_guard lock(mutex);
                // Serialize reads with add/remove so events cannot refer to
                // already freed directory state.
                for (;;) {
                    const auto n = ::read(fd, buffer.data(), buffer.size());
                    if (n < 0 && errno == EINTR) continue;
                    if (n < 0 && errno == EAGAIN) break;
                    if (n <= 0) { healthy = false; lose_all(); notify = true; break; }
                    for (std::size_t offset = 0; offset < static_cast<std::size_t>(n);) {
                        auto* event = reinterpret_cast<const inotify_event*>(buffer.data() + offset);
                        offset += sizeof(inotify_event) + event->len;
                        if (event->mask & IN_Q_OVERFLOW) { lose_all(); notify = true; continue; }
                        const auto found = descriptors.find(event->wd);
                        if (found == descriptors.end()) continue;
                        auto& dir = *found->second;
                        const bool lost = event->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT);
                        if (lost) {
                            dir.valid = false;
                            if (event->mask & IN_IGNORED) {
                                descriptors.erase(found);
                                dir.handle = -1;
                            }
                        }
                        notify |= dir.signal(event->len ? Path(event->name) : Path{},
                            event->mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO), lost);
                    }
                }
            }
            if (notify && wake) wake();
            if (!healthy.load(std::memory_order_acquire)) return;
        }
#endif
    }

public:
    explicit Impl(std::function<void()> callback) : wake(std::move(callback)) {
        if (!wake) return;
#ifdef _WIN32
        port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
#elif defined(__linux__)
        fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        stop_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
#endif
        if (available()) worker = std::jthread([this] { run(); });
    }

    ~Impl() {
        if (worker.joinable()) {
            {
                std::lock_guard lock(mutex);
                stopping = true;
                for (auto& [path, dir] : directories) close(std::move(dir));
                directories.clear();
#ifdef _WIN32
                PostQueuedCompletionStatus(port, 0, 0, nullptr);
#elif defined(__linux__)
                const std::uint64_t one = 1;
                (void)::write(stop_fd, &one, sizeof(one));
#endif
            }
            worker.join();
        }
#ifdef _WIN32
        if (port) CloseHandle(port);
#elif defined(__linux__)
        if (fd >= 0) ::close(fd);
        if (stop_fd >= 0) ::close(stop_fd);
#endif
    }

    std::shared_ptr<Subscription> subscribe(const std::vector<FileNotifications::Input>& inputs) {
        auto result = std::make_shared<Subscription>();
        if (!available()) {
            result->reliable = false;
            return result;
        }
        // Watch names in every existing ancestor: replacement of an ancestor
        // or a missing include becoming available invalidates the subscription.
        std::map<Path, Filter> wanted;
        const auto add = [&](const Path& directory, const Path& name, bool listing, bool ancestor) {
            auto& filter = wanted[directory];
            filter.subscription = result;
            filter.listing |= listing;
            if (!name.empty()) (ancestor ? filter.ancestors : filter.names).insert(name);
        };
        for (const auto& input : inputs) {
            // Some filesystems report changes only under the name used to
            // write a hard-linked inode. Such files need exact recovery.
            if (!input.directory) {
                std::error_code ec;
                const auto links = std::filesystem::hard_link_count(input.path, ec);
                if (!ec && links > 1) result->reliable = false;
            }
            if (input.directory) add(input.path, {}, true, false);
            for (auto path = input.path; path.has_parent_path() && path.parent_path() != path;
                path = path.parent_path())
                add(path.parent_path(), path.filename(), false, input.directory || path != input.path);
        }
        std::lock_guard lock(mutex);
        if (!available()) { result->reliable = false; return result; }
        prune_locked();
        // The ordered map installs ancestor watches before checking for
        // children. Creation during registration is therefore observed.
        for (auto& [path, filter] : wanted) {
            std::error_code ec;
            if (!std::filesystem::is_directory(path, ec)) {
                if (ec && ec != std::errc::no_such_file_or_directory &&
                    ec != std::errc::not_a_directory) result->reliable = false;
                continue;
            }
            auto at = directories.find(path);
            if (at != directories.end() && !same_directory(path, *at->second)) {
                at->second->signal({}, true, true);
                close(std::move(at->second));
                directories.erase(at);
                at = directories.end();
            }
            if (at == directories.end()) {
                auto dir = std::make_unique<Directory>();
                dir->valid = open(path, *dir);
                if (!dir->valid) { result->reliable = false; continue; }
                at = directories.emplace(path, std::move(dir)).first;
            }
            at->second->filters.push_back(std::move(filter));
        }
        return result;
    }

    void prune() {
        std::lock_guard lock(mutex);
        prune_locked();
    }
};

FileNotifications::FileNotifications(std::function<void()> wake)
    : impl(std::make_unique<Impl>(std::move(wake))) {}
FileNotifications::~FileNotifications() = default;
std::shared_ptr<FileNotifications::Subscription> FileNotifications::subscribe(const std::vector<Input>& inputs) {
    return impl->subscribe(inputs);
}
void FileNotifications::prune() { impl->prune(); }

} // namespace driver::daemon
