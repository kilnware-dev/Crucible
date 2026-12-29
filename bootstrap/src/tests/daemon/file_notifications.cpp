#include "driver/daemon/file_notifications.hpp"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <thread>

namespace {
namespace fs = std::filesystem;
using namespace driver::daemon;
using namespace std::chrono_literals;

struct Fixture {
    fs::path root = fs::temp_directory_path() / ("crucible-notify-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Fixture() { fs::create_directories(root / "src"); }
    ~Fixture() { std::error_code error; fs::remove_all(root, error); }
    void write(const fs::path& path, const char* text) {
        std::ofstream out(path, std::ios::binary);
        out << text;
        REQUIRE(out.good());
    }
};

struct NotificationWait {
    std::mutex mutex;
    std::condition_variable ready;
    FileNotifications watcher{[&] { std::lock_guard lock(mutex); ready.notify_one(); }};
    void receive(const std::shared_ptr<FileNotifications::Subscription>& sub) {
        std::unique_lock lock(mutex);
        REQUIRE(ready.wait_for(lock, 2s, [&] { return sub->changed(); }));
    }
};
}

TEST_CASE("Native notifications identify input changes and directory replacement", "[file-notifications]") {
#if defined(_WIN32) || defined(__linux__)
    Fixture fixture;
    NotificationWait wait;
    const auto source = fixture.root / "src/main.cb";
    fixture.write(source, "abc");
    auto sub = wait.watcher.subscribe({{source, false}});
    REQUIRE(sub->reliable.load());
    fixture.write(fixture.root / "src/unrelated.cb", "ignore");
    std::this_thread::sleep_for(100ms);
    REQUIRE_FALSE(sub->changed());

    // Metadata equality does not imply content equality.
    const auto stamp = fs::last_write_time(source);
    fixture.write(source, "xyz");
    fs::last_write_time(source, stamp);
    wait.receive(sub);

    // Rename of a containing directory must not leave the old inode/handle
    // registered under the path of a replacement directory.
    sub = wait.watcher.subscribe({{source, false}});
    fs::rename(fixture.root / "src", fixture.root / "old");
    fs::create_directory(fixture.root / "src");
    fixture.write(source, "def");
    wait.receive(sub);
    sub = wait.watcher.subscribe({{source, false}});
    fixture.write(source, "ghi");
    wait.receive(sub);
#else
    SUCCEED("Unsupported platform uses exact reconciliation fallback");
#endif
}

TEST_CASE("Native notifications observe missing paths and source discovery", "[file-notifications]") {
#if defined(_WIN32) || defined(__linux__)
    Fixture fixture;
    NotificationWait wait;
    const auto missing = fixture.root / "missing/nested/file.cb";
    auto sub = wait.watcher.subscribe({{missing, false}});
    REQUIRE(sub->reliable.load());
    fs::create_directory(fixture.root / "missing");
    wait.receive(sub);
    sub = wait.watcher.subscribe({{missing, false}});
    fs::create_directory(fixture.root / "missing/nested");
    wait.receive(sub);
    sub = wait.watcher.subscribe({{missing, false}});
    fixture.write(missing, "abc");
    wait.receive(sub);

    const auto listing = wait.watcher.subscribe({{fixture.root / "src", true}});
    fixture.write(fixture.root / "src/new.cb", "abc");
    wait.receive(listing);
#else
    SUCCEED("Unsupported platform uses exact reconciliation fallback");
#endif
}
