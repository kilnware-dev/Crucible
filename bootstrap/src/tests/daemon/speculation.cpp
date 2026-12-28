#include "driver/daemon/coordinator.hpp"
#include "driver/daemon/runtime.hpp"
#include "driver/daemon/shell_speculation.hpp"
#include "backend/llvm/backend.hpp"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

#ifdef __linux__
TEST_CASE("Editor private native preparation reuses a 62-file revision without publishing") {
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
    const auto snapshot = capture_manifest(manifest);
    const auto selected = manifest.default_target, profile = manifest.default_profile, platform = manifest.default_platform;
    const std::filesystem::path installed_provider;
    Coordinator coordinator(&backend::compile, root, {}, {core::DiagnosticFormat::json}, {}, false);
    std::map<std::string, std::string> active{{selected, ""}};
    ShellDependencyGraph graph(manifest, coordinator, active, profile, platform, installed_provider, true);
    std::atomic_uint pending_inputs{};
    SpeculativeBuild speculation;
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

    speculation.consider(manifest, snapshot, selected, profile, platform, coordinator, pending_inputs, graph, request);
    REQUIRE(request({"status", selected}).fields[2] == "ready");
    std::this_thread::sleep_for(320ms);
    const auto prepared_at = Clock::now();
    speculation.consider(manifest, snapshot, selected, profile, platform, coordinator, pending_inputs, graph, request);
    REQUIRE(request({"status", selected}).fields[2] == "pending");
    settle();
    const auto prepared = request({"artifact", selected});
    REQUIRE(prepared.fields[0] == "0");
    REQUIRE(prepared.fields[7].find("artifact_requests=2") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(public_output));
    std::cout << "62-file real native speculative emission: " << elapsed(prepared_at) << " us\n" << prepared.fields[7];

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
