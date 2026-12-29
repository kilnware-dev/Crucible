#include "driver/daemon/coordinator.hpp"
#include "driver/daemon/runtime.hpp"
#include "driver/daemon/detail.hpp"
#include "driver/daemon/lsp/build_continuation.hpp"
#include "backend/llvm/backend.hpp"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

#ifdef __linux__
TEST_CASE("Editor save-triggered native preparation reuses a 62-file revision without implicit builds") {
    using namespace driver::daemon;
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    const auto root = std::filesystem::temp_directory_path() /
        ("crucible-native-speculation-" + std::to_string(std::random_device{}()));
    REQUIRE(std::filesystem::create_directory(root));
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code error; std::filesystem::remove_all(path, error); }
    } cleanup{root};
    const auto write = [&](const std::string& path, const std::string& content) {
        std::ofstream out(root / path, std::ios::binary);
        out << content;
        REQUIRE(out.good());
    };
    std::string source;
    for (unsigned index = 0; index < 61; ++index) {
        const auto name = "helper" + std::to_string(index);
        write(name + ".cb", "fn " + name + "() -> i32 { return 1; }");
        source += "include \"" + name + ".cb\";\n";
    }
    const auto program = [&](int value) {
        return source + "fn main(i32 argc, char** argv) -> i32 { return " + std::to_string(value) + "; }";
    };
    write("main.cb", program(0));
    write("cinnabar.yaml", "version: \"2026.12\"\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n");
    const auto manifest = read_manifest(root / "cinnabar.yaml");
    const auto selected = manifest.default_target, profile = manifest.default_profile;
    Coordinator coordinator(&backend::compile, root, {}, {core::DiagnosticFormat::json}, {}, false);
    const auto request = [&](std::vector<std::string> fields) {
        return coordinator.handle({42, std::move(fields)});
    };
    const auto settle = [&] {
        auto deadline = Clock::now() + 10s;
        while (Clock::now() < deadline) {
            coordinator.tick(selected);
            if (request({"status", selected}).fields[2] != "pending") return;
            std::this_thread::sleep_for(1ms);
        }
        FAIL("native editor job did not settle");
    };
    const auto elapsed = [](Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    };
    const auto start = Clock::now();
    REQUIRE(request({"open-target", selected, "executable", path_text(root / "main.cb")}).fields[0] == "0");
    const auto cold = request({"build", selected});
    REQUIRE(cold.fields[0] == "0");
    REQUIRE(cold.fields[7].find("files parsed: 62\n") != std::string::npos);
    REQUIRE(cold.fields[7].find("artifact_requests=1") != std::string::npos);
    REQUIRE(execute(from_utf8(cold.fields[5])) == 0);
    std::cout << "62-file real native cold build and execution: " << elapsed(start) << " us\n" << cold.fields[7];
    const auto public_output = root / ".build" / profile / selected;
    REQUIRE_FALSE(std::filesystem::exists(public_output));

    write("main.cb", program(2));
    REQUIRE(request({"artifact", selected}).fields[2] == "pending");
    const auto checked_at = Clock::now();
    settle();
    const auto checked = request({"check-result", selected});
    REQUIRE(checked.fields[0] == "0");
    REQUIRE(checked.fields[7].find("files parsed: 1\n") != std::string::npos);
    REQUIRE(checked.fields[7].find("syntax trees reused: 61\n") != std::string::npos);
    REQUIRE(checked.fields[7].find("artifact_requests=1") != std::string::npos);
    std::cout << "62-file real native edited semantic pass: " << elapsed(checked_at) << " us\n" << checked.fields[7];

    // A semantic edit does not produce native output merely by going idle.
    std::this_thread::sleep_for(320ms);
    coordinator.tick(selected);
    REQUIRE(request({"artifact", selected}).fields[5].empty());
    REQUIRE(request({"stats", selected}).fields[7].find("artifact_requests=1") != std::string::npos);
    const auto prepared_at = Clock::now();
    const auto queued = request({"queue-build", selected});
    REQUIRE(queued.fields[2] == "pending");
    settle();
    const auto prepared = request({"artifact", selected});
    REQUIRE(prepared.fields[0] == "0");
    REQUIRE(prepared.fields[7].find("artifact_requests=2") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(public_output));
    std::cout << "62-file real native save-triggered emission: " << elapsed(prepared_at) << " us\n" << prepared.fields[7];

    const auto cached_at = Clock::now();
    const auto cached = request({"queue-build", selected});
    REQUIRE(cached.fields[0] == "0");
    REQUIRE(cached.fields[1] == prepared.fields[1]);
    REQUIRE(cached.fields[5] == prepared.fields[5]);
    REQUIRE(cached.fields[7].find("artifact_requests=2 artifact_cache_hits=1") != std::string::npos);
    const auto cache_us = elapsed(cached_at);
    REQUIRE(execute(from_utf8(cached.fields[5])) == 2);
    std::cout << "62-file real native cache request: " << cache_us << " us; request and execution: "
              << elapsed(cached_at) << " us\n" << cached.fields[7];
    REQUIRE_FALSE(std::filesystem::exists(public_output));

    write("main.cb", source + "fn main() -> i32 { return +; }");
    REQUIRE(request({"artifact", selected}).fields[2] == "pending");
    settle();
    REQUIRE(request({"check-result", selected}).fields[0] != "0");
    const auto rejected = request({"queue-build", selected});
    REQUIRE(rejected.fields[0] != "0");
    REQUIRE(rejected.fields[5].empty());
    REQUIRE(rejected.fields[7].find("artifact_requests=2") != std::string::npos);
}
#endif


TEST_CASE("Explicit current build adopts only a matching clean save continuation") {
    using namespace driver::daemon;
    PendingBuild build{nullptr, "app", {"lib", "app"}, 2};
    build.save_triggered = true;
    build.save_attempt = 1;
    build.next = 1;
    build.waiting_revision = "app-7";
    build.finished.emplace("lib", "lib-2");
    build.diagnostics.push_back("prior diagnostic");
    const auto started = build.started;
    REQUIRE_FALSE(build.adopt_saved(10, "other", build.order, 2, true));
    REQUIRE_FALSE(build.adopt_saved(10, "app", {"app"}, 2, true));
    REQUIRE_FALSE(build.adopt_saved(10, "app", build.order, 3, true));
    REQUIRE_FALSE(build.adopt_saved(10, "app", build.order, 2, false));
    REQUIRE(build.save_triggered);
    REQUIRE(build.adopt_saved(10, "app", build.order, 2, true));
    REQUIRE(build.id == 10);
    REQUIRE_FALSE(build.save_triggered);
    REQUIRE(build.save_attempt == 0);
    REQUIRE(build.adopted_save);
    REQUIRE(build.started == started);
    REQUIRE(build.next == 1);
    REQUIRE(build.waiting_revision == "app-7");
    REQUIRE(build.finished.at("lib") == "lib-2");
    REQUIRE(build.diagnostics.at(0) == "prior diagnostic");
    REQUIRE_FALSE(build.adopt_saved(11, "app", build.order, 2, true));
    REQUIRE(build.id == 10);
}

TEST_CASE("Pending native continuation polls only matching revision and verifies final artifact identity") {
    using namespace driver::daemon;
    PendingBuild build{nullptr, "app", {"lib", "app"}, 2};
    build.next = 1;
    build.waiting_revision = "app-7";
    build.finished.emplace("lib", "lib-2");
    Message reply{0, {"0", "app-7", "pending", "", "", ""}};
    unsigned status_calls = 0;
    const auto request = [&](std::vector<std::string> fields) {
        REQUIRE((fields == std::vector<std::string>{"status", "app"}));
        ++status_calls;
        return reply;
    };
    std::optional<Message> state;
    for (unsigned index = 0; index < 32; ++index)
        REQUIRE(observe_waiting_build(build, request, state) == WaitingBuild::pending);
    REQUIRE(status_calls == 32);
    REQUIRE(build.pending_polls == 32);
    REQUIRE(build.manifest_checks == 0);
    REQUIRE(build.prerequisite_checks == 0);
    reply.fields[1] = "app-8";
    REQUIRE(observe_waiting_build(build, request, state) == WaitingBuild::changed);
    reply.fields = {"0", "app-7", "ready", "", "", "/private/app"};
    REQUIRE(observe_waiting_build(build, request, state) == WaitingBuild::complete);
    REQUIRE(state.has_value());
    REQUIRE(matching_ready_artifact(reply, *state));
    state->fields[5] = "/private/other";
    REQUIRE_FALSE(matching_ready_artifact(reply, *state));
    state->fields[5] = reply.fields[5];
    state->fields[1] = "other";
    REQUIRE_FALSE(matching_ready_artifact(reply, *state));
    state->fields[1] = reply.fields[1];
    state->fields[2] = "pending";
    REQUIRE_FALSE(matching_ready_artifact(reply, *state));
}
