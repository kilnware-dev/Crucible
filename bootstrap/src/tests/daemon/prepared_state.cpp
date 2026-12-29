#include "driver/daemon/detail.hpp"
#include "driver/daemon/coordinator.hpp"
#include "tests/project.hpp"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <thread>

namespace {
using namespace driver::daemon;

// This witness checks owner-side scheduling and exact invalidation; the
// native template and 62-file tests separately execute real machine code.
core::Result<void> emit_marker(const intermediate::Program&, const std::filesystem::path& output,
    backend::ArtifactKind, const IdentifierTable&, backend::CompilationTimings&, std::stop_token) {
    std::ofstream out(output, std::ios::binary);
    out << "observer marker";
    if (!out) throw std::runtime_error("cannot write observer marker");
    return {};
}

Message command(Coordinator& coordinator, std::initializer_list<std::string> fields) {
    return coordinator.handle({42, fields});
}

Message wait_ready(Coordinator& coordinator, std::string target) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        coordinator.tick(target);
        auto state = command(coordinator, {"status", target});
        if (state.fields[2] != "pending") return state;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    throw std::runtime_error("prepared-state test worker did not settle");
}

constexpr auto source42 = "fn main(i32 argc, char** argv) -> i32 { return 42; }";
constexpr auto source43 = "fn main(i32 argc, char** argv) -> i32 { return 43; }";
} // namespace

TEST_CASE("Coordinator retains only one accepted prepared program and consumes it on exact promotion") {
    TempProject fixture;
    fixture.write("first.cb", source42);
    fixture.write("second.cb", source42);
    Coordinator coordinator(&emit_marker, fixture.dir, {}, {}, {}, false);
    REQUIRE(command(coordinator, {"open-target", "first", "executable", path_text(fixture.dir / "first.cb")}).fields[0] == "0");
    auto first = wait_ready(coordinator, "first");
    REQUIRE(first.fields[7].find("prepared semantics: retained") != std::string::npos);
    REQUIRE(command(coordinator, {"open-target", "second", "executable", path_text(fixture.dir / "second.cb")}).fields[0] == "0");
    auto second = wait_ready(coordinator, "second");
    REQUIRE(second.fields[7].find("prepared semantics: retained") != std::string::npos);

    REQUIRE(command(coordinator, {"queue-build", "first"}).fields[2] == "pending");
    first = wait_ready(coordinator, "first");
    REQUIRE(first.fields[0] == "0");
    REQUIRE(first.fields[7].find("prepared semantics: no candidate") != std::string::npos);
    REQUIRE(first.fields[7].find("intermediate passes: 1") != std::string::npos);

    const auto checked_revision = second.fields[1];
    auto queued = command(coordinator, {"queue-build", "second"});
    REQUIRE(queued.fields[2] == "pending");
    REQUIRE(queued.fields[1] != checked_revision); // preserve existing scheduling revision API
    second = wait_ready(coordinator, "second");
    REQUIRE(second.fields[0] == "0");
    REQUIRE(second.fields[7].find("prepared semantics: hit") != std::string::npos);
    REQUIRE(second.fields[7].find("intermediate passes: 0") != std::string::npos);
}

TEST_CASE("Coordinator discards prepared semantic state on superseded and cancelled work") {
    TempProject fixture;
    auto path = fixture.dir / "main.cb";
    fixture.write("main.cb", source42);
    Coordinator coordinator(&emit_marker, fixture.dir, {}, {}, {}, false);
    auto opened = command(coordinator, {"open-target", "app", "executable", path_text(path)});
    REQUIRE(opened.fields[0] == "0");
    // Start the semantic worker but deliberately change the authoritative
    // revision before the owner can collect its result. Even if that worker
    // finished first, its accepted slot cannot be installed.
    coordinator.tick("app");
    coordinator.update_editor_document("app", path, 1, std::string(source43));
    REQUIRE(command(coordinator, {"queue-build", "app"}).fields[2] == "pending");
    auto latest = wait_ready(coordinator, "app");
    REQUIRE(latest.fields[0] == "0");
    REQUIRE(latest.fields[7].find("prepared semantics: no candidate") != std::string::npos);
    REQUIRE(latest.fields[7].find("intermediate passes: 1") != std::string::npos);

    coordinator.update_editor_document("app", path, 2, std::string(source42));
    auto checked = wait_ready(coordinator, "app");
    REQUIRE(checked.fields[7].find("prepared semantics: retained") != std::string::npos);
    REQUIRE(command(coordinator, {"cancel", "app", checked.fields[1]}).fields[2] == "cancelled");
    REQUIRE(command(coordinator, {"queue-build", "app"}).fields[2] == "pending");
    auto rebuilt = wait_ready(coordinator, "app");
    REQUIRE(rebuilt.fields[0] == "0");
    REQUIRE(rebuilt.fields[7].find("prepared semantics: no candidate") != std::string::npos);
    REQUIRE(rebuilt.fields[7].find("intermediate passes: 1") != std::string::npos);
}
