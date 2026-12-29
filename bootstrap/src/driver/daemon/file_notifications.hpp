#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace driver::daemon {

// Native notifications are invalidation hints, never proof of input identity.
// A subscription starts before its caller validates captured bytes. Failed
// watches and lost events require reconciliation, not silent cache reuse.
class FileNotifications {
public:
    struct Input {
        std::filesystem::path path;
        bool directory{};
    };
    struct Subscription {
        std::atomic_bool dirty{false};
        std::atomic_bool topology_dirty{false};
        std::atomic_bool reliable{true};
        bool changed() const { return dirty.load(std::memory_order_acquire); }
        bool consume() { return dirty.exchange(false, std::memory_order_acq_rel); }
        bool refresh_required() { return topology_dirty.exchange(false, std::memory_order_acq_rel); }
    };

    explicit FileNotifications(std::function<void()> wake);
    ~FileNotifications();
    FileNotifications(const FileNotifications&) = delete;
    FileNotifications& operator=(const FileNotifications&) = delete;
    std::shared_ptr<Subscription> subscribe(const std::vector<Input>& inputs);
    void prune();

private:
    class Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace driver::daemon
