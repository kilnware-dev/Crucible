#include "driver/daemon/coordinator.hpp"
#include "driver/daemon/manifest.hpp"
#include "driver/daemon/mcp/workspace.hpp"
#include <nlohmann/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <atomic>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

namespace {
using namespace driver::daemon;
using namespace std::chrono_literals;
struct Fixture {
    std::filesystem::path root;
    Fixture() {
        std::random_device random;
        for (int i = 0; i<20; ++i) {
            root = std::filesystem::temp_directory_path() / ("crucible-coordinator-"+std::to_string(random()));
            if (std::filesystem::create_directory(root))return;
        }
        throw std::runtime_error("cannot create fixture");
    }
    ~Fixture() { std::error_code ec; std::filesystem::remove_all(root, ec); }
    std::string path(std::string_view name) const {
        auto value = (root / name).u8string(); return {reinterpret_cast<const char*>(value.data()), value.size()};
    }
    void write(std::string_view name, std::string_view data)const {
        std::ofstream out(root / name, std::ios::binary); out<<data; if (!out)throw std::runtime_error("cannot write fixture");
    }
};
Message request(Coordinator& coordinator, std::initializer_list<std::string> fields) {
    // Real encode/decode path is exercised on every coordinator request.
    auto response = coordinator.handle(decode(encode({42, fields})));
    auto decoded = decode(encode(response));
    REQUIRE(decoded.id == 42);
    REQUIRE(decoded.fields.size() == 8);
    return decoded;
}
void settle(Coordinator& coordinator, const std::string& target = "p") {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    do {
        coordinator.tick();
        if (request(coordinator, {"status", target}).fields[2] != "pending") return;
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);
    FAIL("background compilation did not settle");
}
bool rejected(Coordinator& coordinator, std::initializer_list<std::string> fields) {
    try { request(coordinator, fields); return false; } catch (const std::runtime_error&) { return true; }
}
constexpr auto good = "fn main(i32 argc, char** argv) -> i32 { return 0; }";
constexpr auto bad = "fn main(i32 argc, char** argv) -> i32 { return 0 }";
std::size_t test_emissions{};
std::filesystem::path modify_during_emission;
core::Result<void> observer(const intermediate::Program& program, const std::filesystem::path& output,
                            backend::ArtifactKind, const IdentifierTable&, backend::CompilationTimings&, std::stop_token) {
    // Test only: observes real intermediate lowering and writes a marker,
    // NEVER treated as a native executable or run by the tests.
    if (program.functions.empty()) throw std::runtime_error("missing functions");
    ++test_emissions;
    std::ofstream out(output); out<<"test marker"; out.close();
    if (!modify_during_emission.empty()) {
        std::ofstream source(modify_during_emission); source<<bad; source.close();
        modify_during_emission.clear();
    }
    return {};
}
std::atomic<bool> emission_entered{}, release_emission{}, emission_cancelled{};
core::Result<void> slow_observer(const intermediate::Program&, const std::filesystem::path& output,
                                 backend::ArtifactKind, const IdentifierTable&, backend::CompilationTimings&, std::stop_token stop) {
    emission_entered.store(true);
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!release_emission.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    emission_cancelled = stop.stop_requested();
    std::ofstream out(output); out << "obsolete candidate";
    return {};
}

}

TEST_CASE("Daemon protocol rejects malformed and oversized messages") {
    Message binary{999, {"update", std::string("abc\0\xff", 5)}};
    auto recovered = decode(encode(binary));
    REQUIRE(recovered.id == binary.id);
    REQUIRE(recovered.fields == binary.fields);
    auto malformed = encode(binary); malformed.pop_back();
    bool rejected_truncated = false;
    try { (void)decode(malformed); } catch (const std::runtime_error&) { rejected_truncated = true; }
    REQUIRE(rejected_truncated);
    auto wrong_version = encode(binary); wrong_version[0] = 2;
    bool rejected_version = false;
    try { (void)decode(wrong_version); } catch (const std::runtime_error&) { rejected_version = true; }
    REQUIRE(rejected_version);
    bool rejected_large = false;
    try { (void)encode({1, {std::string(max_frame, 'x')}}); } catch (const std::runtime_error&) { rejected_large = true; }
    REQUIRE(rejected_large);
}

TEST_CASE("Editor revisions defer configured tools until an explicit check or save build") {
    Fixture fixture;
    fixture.write("main.cb", std::string("include \"payload.blob\"; ") + good);
    fixture.write("payload.blob", "7");
    Coordinator coordinator(&observer, fixture.root, {}, {}, {}, false);
    REQUIRE(request(coordinator, {"open-target", "p", "executable", fixture.path("main.cb"),
        "--frontend", ".c", "cc", "--interface-generator", ".blob", fixture.path("absent-generator")}).fields[0] == "0");
    settle(coordinator);
    auto background = request(coordinator, {"check-result", "p"});
    REQUIRE(background.fields[0] == "1");
    REQUIRE(coordinator.external_work_pending("p", background.fields[1]));
    REQUIRE(background.fields[3].find("(1,1)") == std::string::npos);
    REQUIRE(background.fields[3].find("│") == std::string::npos);
    REQUIRE(background.fields[3].find("generated interface required; build the target first") != std::string::npos);
    REQUIRE(request(coordinator, {"queue-check", "p"}).fields[2] == "pending");
    settle(coordinator);
    auto explicit_check = request(coordinator, {"check-result", "p"});
    REQUIRE(explicit_check.fields[0] == "1");
    REQUIRE_FALSE(coordinator.external_work_pending("p", explicit_check.fields[1]));
    REQUIRE(explicit_check.fields[3].find("(1,1)") == std::string::npos);
    REQUIRE(explicit_check.fields[3].find("configured interface tool not found") != std::string::npos);
    auto edited = request(coordinator, {"update", "p", explicit_check.fields[1], fixture.path("main.cb"), "1",
        std::string("include \"payload.blob\"; ") + good + "\n"});
    settle(coordinator);
    auto analysis = request(coordinator, {"check-result", "p"});
    REQUIRE(analysis.fields[1] == edited.fields[1]);
    REQUIRE(coordinator.external_work_pending("p", analysis.fields[1]));
    REQUIRE(analysis.fields[3].find("generated interface required; build the target first") != std::string::npos);
    REQUIRE(request(coordinator, {"run", "p"}).fields[5].empty());
    REQUIRE(request(coordinator, {"queue-build", "p"}).fields[2] == "pending");
    settle(coordinator);
    auto build = request(coordinator, {"artifact", "p"});
    REQUIRE(build.fields[0] == "1");
    REQUIRE_FALSE(coordinator.external_work_pending("p", build.fields[1]));
    REQUIRE(build.fields[3].find("configured interface tool not found") != std::string::npos);
}

#ifndef _WIN32
TEST_CASE("Configured generator executable runs only when explicitly requested") {
    Fixture fixture;
    fixture.write("main.cb", std::string("include \"payload.blob\"; ") + good);
    fixture.write("payload.blob", "7");
    // Unique executable name, not a built-in or allowlisted frontend. It
    // deliberately fails after recording actual process execution.
    Coordinator coordinator(&observer, fixture.root, {}, {}, {}, false);
    REQUIRE(request(coordinator, {"open-target", "p", "executable", fixture.path("main.cb"),
        "--frontend", ".c", "cc", "--interface-generator", ".blob", fixture.path("arbitrary-generator")}).fields[0] == "0");
    settle(coordinator);
    REQUIRE_FALSE(std::filesystem::exists(fixture.root / "invocations"));
    auto checked = request(coordinator, {"check-result", "p"});
    REQUIRE(request(coordinator, {"queue-check", "p"}).fields[2] == "pending");
    settle(coordinator);
    REQUIRE(request(coordinator, {"check-result", "p"}).fields[3].find("configured interface tool not found") != std::string::npos);

    // Installing the generator changes no source or manifest. Another
    // explicit check must discover it rather than cache the missing-tool error.
    fixture.write("arbitrary-generator", "#!/bin/sh\nprintf x >> '" + fixture.path("invocations") + "'\nexit 42\n");
    std::filesystem::permissions(fixture.root / "arbitrary-generator",
        std::filesystem::perms::owner_exec | std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    REQUIRE(request(coordinator, {"queue-check", "p"}).fields[2] == "pending");
    settle(coordinator);
    REQUIRE(std::filesystem::file_size(fixture.root / "invocations") == 1);
    checked = request(coordinator, {"check-result", "p"});
    REQUIRE(checked.fields[3].find("interface generator failed (exit 42)") != std::string::npos);

    REQUIRE(request(coordinator, {"update", "p", checked.fields[1], fixture.path("main.cb"), "1",
        std::string("include \"payload.blob\"; ") + good + "\n"}).fields[0] == "0");
    settle(coordinator);
    REQUIRE(request(coordinator, {"run", "p"}).fields[5].empty());
    REQUIRE(std::filesystem::file_size(fixture.root / "invocations") == 1);
    REQUIRE(request(coordinator, {"queue-build", "p"}).fields[2] == "pending");
    settle(coordinator);
    REQUIRE(std::filesystem::file_size(fixture.root / "invocations") == 2);
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[3].find("interface generator failed (exit 42)") != std::string::npos);
}
#endif

TEST_CASE("Daemon coordinator publishes background revisions and rejects stale edits") {
    Fixture fixture; fixture.write("main.cb", good);
    Coordinator coordinator(nullptr, fixture.root);
    auto open = request(coordinator, {"open", "p", fixture.path("main.cb")});
    REQUIRE(open.fields[2] == "pending");
    settle(coordinator);
    auto initial = request(coordinator, {"status", "p"});
    REQUIRE(initial.fields[0] == "0");
    auto revision = initial.fields[1];
    REQUIRE(request(coordinator, {"stats", "p"}).fields[7] == initial.fields[7]);
    REQUIRE(request(coordinator, {"stats", "p"}).fields[7] == initial.fields[7]);
    REQUIRE(initial.fields[7].find("validation_count=1") != std::string::npos);
    auto warm = request(coordinator, {"check", "p", revision});
    REQUIRE(warm.fields[7].find("validation_count=1") != std::string::npos);
    fixture.write("main.cb", bad);
    auto pending = request(coordinator, {"status", "p"});
    REQUIRE(pending.fields[2] == "pending");
    REQUIRE(pending.fields[3].empty());
    auto stale_stats = request(coordinator, {"stats", "p"});
    REQUIRE(stale_stats.fields[7].find("Last completed pass (stale)") != std::string::npos);
    REQUIRE(stale_stats.fields[7].find("validation_count=1 artifact_requests=0") != std::string::npos);
    settle(coordinator);
    auto invalid = request(coordinator, {"status", "p"});
    REQUIRE(invalid.fields[0] == "1");
    REQUIRE(invalid.fields[1] != revision);
    REQUIRE(!invalid.fields[3].empty());
    auto edited = request(coordinator, {"update", "p", invalid.fields[1], fixture.path("main.cb"), "1", good});
    REQUIRE(rejected(coordinator, {"update", "p", invalid.fields[1], fixture.path("main.cb"), "2", bad}));
    REQUIRE(rejected(coordinator, {"update", "p", edited.fields[1], fixture.path("main.cb"), "3", bad}));
    auto second = request(coordinator, {"update", "p", edited.fields[1], fixture.path("main.cb"), "2", bad});
    auto third = request(coordinator, {"update", "p", second.fields[1], fixture.path("main.cb"), "3", good});
    settle(coordinator);
    auto final = request(coordinator, {"status", "p"});
    REQUIRE(final.fields[1] == third.fields[1]);
    REQUIRE(final.fields[0] == "0");
    REQUIRE(final.fields[3].empty());
    auto close = request(coordinator, {"close-document", "p", final.fields[1], fixture.path("main.cb"), "4"});
    settle(coordinator);
    auto disk_invalid = request(coordinator, {"status", "p"});
    REQUIRE(disk_invalid.fields[0] == "1");
    REQUIRE(disk_invalid.fields[1] == close.fields[1]);
    fixture.write("main.cb", std::string("include \"dependency.cb\"; ") + good);
    settle(coordinator);
    auto missing = request(coordinator, {"status", "p"});
    REQUIRE(missing.fields[0] == "1");
    fixture.write("dependency.cb", "fn helper() -> i32 { return 1; }");
    settle(coordinator);
    auto present = request(coordinator, {"status", "p"});
    REQUIRE(present.fields[0] == "0");
    REQUIRE(present.fields[7].find("files parsed: 2") != std::string::npos);
    std::filesystem::remove(fixture.root / "dependency.cb");
    settle(coordinator);
    REQUIRE(request(coordinator, {"status", "p"}).fields[0] == "1");
    request(coordinator, {"stop"}); REQUIRE(coordinator.shutdown());
}

TEST_CASE("Daemon accepts edits during native emission and discards superseded artifacts") {
    Fixture fixture; fixture.write("main.cb", good);
    emission_entered = false; release_emission = false; emission_cancelled = false;
    Coordinator coordinator(&slow_observer, fixture.root);
    struct Release { ~Release() { release_emission = true; } } release;
    auto opened = request(coordinator, {"open", "p", fixture.path("main.cb")});
    coordinator.tick();
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!emission_entered && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    REQUIRE(emission_entered.load());
    auto first = request(coordinator, {"update", "p", opened.fields[1], fixture.path("main.cb"), "1", good});
    auto latest = request(coordinator, {"update", "p", first.fields[1], fixture.path("main.cb"), "2", bad});
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[5].empty());
    release_emission = true;
    settle(coordinator);
    auto result = request(coordinator, {"status", "p"});
    REQUIRE(emission_cancelled.load());
    REQUIRE(result.fields[1] == latest.fields[1]);
    REQUIRE(result.fields[0] == "1");
    REQUIRE(result.fields[5].empty());
    REQUIRE(result.fields[7].find("validation_count=2 artifact_requests=1") != std::string::npos);
    for (const auto& entry : std::filesystem::directory_iterator(fixture.root))
        REQUIRE(!entry.path().filename().string().starts_with("artifact-"));
}

TEST_CASE("Daemon artifact boundary only returns current revision and reuses an unchanged build") {
    Fixture fixture; fixture.write("main.cb", good); test_emissions = 0;
    Coordinator coordinator(&observer, fixture.root);
    auto opened = request(coordinator, {"open", "p", fixture.path("main.cb")});
    auto built = request(coordinator, {"build", "p", opened.fields[1]});
    REQUIRE(built.fields[0] == "0");
    REQUIRE(built.fields[5].size()>0);
    REQUIRE(test_emissions == 1);
    auto same = request(coordinator, {"build", "p", built.fields[1]});
    REQUIRE(same.fields[5] == built.fields[5]);
    REQUIRE(test_emissions == 1);
    REQUIRE(same.fields[7].find("artifact_requests=1") != std::string::npos);
    REQUIRE(built.fields[7].find("artifact_cache_hits=0") != std::string::npos);
    REQUIRE(same.fields[7].find("artifact_cache_hits=1") != std::string::npos);
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[7].find("artifact_cache_hits=1") != std::string::npos);
    REQUIRE(request(coordinator, {"stats", "p"}).fields[7].find("artifact_cache_hits=1") != std::string::npos);
    auto edited = request(coordinator, {"update", "p", built.fields[1], fixture.path("main.cb"), "1", bad});
    auto pending_run = request(coordinator, {"run", "p", edited.fields[1]});
    REQUIRE(pending_run.fields[5].empty());
    REQUIRE(test_emissions == 1);
    request(coordinator, {"check", "p", edited.fields[1]});
    auto invalid = request(coordinator, {"run", "p", edited.fields[1]});
    REQUIRE(invalid.fields[0] == "1");
    REQUIRE(invalid.fields[5].empty());
    REQUIRE(invalid.fields[6] == built.fields[1]);
    REQUIRE(test_emissions == 1);
    auto restored = request(coordinator, {"close-document", "p", edited.fields[1], fixture.path("main.cb"), "2"});
    modify_during_emission = fixture.root / "main.cb";
    auto stale = request(coordinator, {"build", "p", restored.fields[1]});
    REQUIRE(stale.fields[2] == "pending");
    REQUIRE(stale.fields[5].empty());
    REQUIRE(stale.fields[6] == built.fields[1]);
    REQUIRE(test_emissions == 2);
    settle(coordinator);
    REQUIRE(request(coordinator, {"status", "p"}).fields[0] == "1");
}


TEST_CASE("Manifest resolves named targets and rejects invalid schema or duplicate fields") {
    Fixture fixture; fixture.write("main.cb", good);
    fixture.write("cinnabar.yaml",
        "schema: 1\nproject:\n  name: Example\n  version: \"0.1.0\"\n"
        "  description: 'name # tag'\ndefault_target: app\ntargets:\n"
        "  app:\n    kind: executable\n    entry: main.cb\n    source_paths:\n      - src\n"
        "  ir:\n    entry: main.cb\n    kind: llvm-ir\n");
    auto manifest = read_manifest(fixture.root / "cinnabar.yaml");
    REQUIRE(manifest.targets.size() == 2);
    REQUIRE(manifest.default_target == "app");
    REQUIRE(manifest.description == "name # tag");
    REQUIRE(manifest.targets.at("ir").kind == backend::ArtifactKind::llvm_ir);
    REQUIRE(manifest.targets.at("app").entry == std::filesystem::weakly_canonical(fixture.root / "main.cb"));
    REQUIRE(manifest.targets.at("app").source_paths.size() == 1);
    fixture.write("bad.yaml", "schema: 1\nschema: 1\n");
    bool ignored_duplicate = false;
    try { (void)read_manifest(fixture.root / "bad.yaml"); ignored_duplicate = true; } catch (const std::runtime_error&) {}
    REQUIRE(!ignored_duplicate);
    Coordinator coordinator(&observer, fixture.root);
    auto opened = request(coordinator, {"open-target", "ir", "llvm-ir", fixture.path("main.cb")});
    REQUIRE(rejected(coordinator, {"run", "ir", opened.fields[1]}));
    auto built = request(coordinator, {"build", "ir", opened.fields[1]});
    REQUIRE(built.fields[0] == "0");
    REQUIRE(built.fields[5].ends_with(".ll"));
}

TEST_CASE("Manifest explicit native artifacts invalidate published interfaces") {
    Fixture fixture;
    for (auto directory:{"native/lib", "native/bin"})std::filesystem::create_directories(fixture.root / directory);
    fixture.write("native/lib/zlib.lib", "link");
    fixture.write("native/bin/zlib1.dll", "runtime");
    std::filesystem::create_directories(fixture.root / "fallback");
    fixture.write("fallback/zlib.lib", "different library");
    fixture.write("zlib.cb", "module compression { include \"api.cb\"; import \"api.cb\"; }");
    fixture.write("api.cb", "export extern \"C\" fn compressBound(u32 length) -> u32;");
    fixture.write("cinnabar.yaml", "version: \"12-2026\"\nproviders:\n  - fallback\ntargets:\n  zlib:\n    type: library-interface\n    entry: zlib.cb\n    native-library: native/lib/zlib.lib\n    runtime-library: native/bin/zlib1.dll\n");
    auto manifest = read_manifest(fixture.root / "cinnabar.yaml");
    const auto& target = manifest.targets.at("zlib");
    REQUIRE(target.foreign_link == std::filesystem::weakly_canonical(fixture.root / "native/lib/zlib.lib"));
    REQUIRE(target.foreign_runtime.filename() == "zlib1.dll");
    Coordinator coordinator(nullptr, fixture.root);
    request(coordinator, {"open-target", "zlib", "library-interface", fixture.path("zlib.cb"), "--foreign-link", target.foreign_link.string(), "--foreign-runtime", target.foreign_runtime.string()});
    auto first = request(coordinator, {"build", "zlib"});
    REQUIRE(first.fields[0] == "0");
    REQUIRE(std::filesystem::is_regular_file(first.fields[5]));
    fixture.write("native/bin/zlib1.dll", "new runtime");
    REQUIRE(request(coordinator, {"status", "zlib"}).fields[2] == "pending");
    settle(coordinator, "zlib");
    auto second = request(coordinator, {"status", "zlib"});
    REQUIRE(second.fields[0] == "0");
    REQUIRE(second.fields[1] != first.fields[1]);
    REQUIRE(second.fields[5] != first.fields[5]);
    REQUIRE(target.foreign_runtime == std::filesystem::weakly_canonical(fixture.root / "native/bin/zlib1.dll"));
    std::filesystem::remove(target.foreign_link);
    REQUIRE(request(coordinator, {"status", "zlib"}).fields[2] == "pending");
    settle(coordinator, "zlib");
    REQUIRE(request(coordinator, {"status", "zlib"}).fields[0] != "0");
}

TEST_CASE("Manifest native paths require an interface target and runtime requires a link") {
    Fixture fixture;
    fixture.write("cinnabar.yaml", "version: \"12-2026\"\ntargets:\n  app:\n    entry: app.cb\n    native-library: native.lib\n");
    REQUIRE_THROWS_AS(read_manifest(fixture.root / "cinnabar.yaml"), std::runtime_error);
    fixture.write("cinnabar.yaml", "version: \"12-2026\"\ntargets:\n  api:\n    type: library-interface\n    entry: api.cb\n    runtime-library: native.dll\n");
    REQUIRE_THROWS_AS(read_manifest(fixture.root / "cinnabar.yaml"), std::runtime_error);
    // Removed package discovery fields must not silently select a library.
    fixture.write("cinnabar.yaml", "version: \"12-2026\"\ntargets:\n  api:\n    type: library-interface\n    entry: api.cb\n    package: example\n");
    REQUIRE_THROWS_AS(read_manifest(fixture.root / "cinnabar.yaml"), std::runtime_error);
    fixture.write("cinnabar.yaml", "version: \"12-2026\"\nproviders:\n  - type: vcpkg\n    path: packages\ntargets:\n  app:\n    entry: app.cb\n");
    REQUIRE_THROWS_AS(read_manifest(fixture.root / "cinnabar.yaml"), std::runtime_error);
}

TEST_CASE("Build diagnostics preserve console output and structured snapshot positions") {
    Fixture fixture;
    fixture.write("main.cb", good);
    Coordinator coordinator(&observer, fixture.root, {}, {core::DiagnosticFormat::plain});
    auto opened = request(coordinator, {"open", "p", fixture.path("main.cb")});
    // An unsaved UTF-8 comment contains four bytes but two UTF-16 code units.
    const std::string text = "// first line\nfn main(i32 argc, char** argv) -> i32 { /*\xf0\x9f\x98\x80*/ return +; }";
    auto edited = request(coordinator, {"update", "p", opened.fields[1], fixture.path("main.cb"), "1", text});
    auto failed = request(coordinator, {"build", "p", edited.fields[1]});
    REQUIRE(failed.fields[0] == "1");
    REQUIRE(failed.fields[3].find("CAT1001") != std::string::npos);
    REQUIRE(failed.fields[3].find("{\"diagnostics\":") == std::string::npos);
    auto json = coordinator.build_diagnostics("p", failed.fields[1]);
    REQUIRE(json.find("\"diagnostics\":[") != std::string::npos);
    REQUIRE(json.find("\"line\":1") != std::string::npos);
    REQUIRE(json.find("\"column\":55") != std::string::npos);
    auto restored = request(coordinator, {"close-document", "p", failed.fields[1], fixture.path("main.cb"), "2"});
    REQUIRE(coordinator.build_diagnostics("p", failed.fields[1]).empty());
    auto success = request(coordinator, {"build", "p", restored.fields[1]});
    REQUIRE(success.fields[0] == "0");
    REQUIRE(coordinator.build_diagnostics("p", success.fields[1]).empty());
}

TEST_CASE("Daemon queues explicit builds without blocking and reuses a completed revision") {
    Fixture fixture; fixture.write("main.cb", good);
    emission_entered = false; release_emission = false; emission_cancelled = false;
    Coordinator coordinator(&slow_observer, fixture.root);
    struct Release { ~Release() { release_emission = true; } } release;
    auto opened = request(coordinator, {"open", "p", fixture.path("main.cb")});
    auto pending = request(coordinator, {"queue-build", "p", opened.fields[1]});
    REQUIRE(pending.fields[2] == "pending");
    coordinator.tick();
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!emission_entered && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    REQUIRE(emission_entered.load());
    REQUIRE(request(coordinator, {"status", "p"}).fields[2] == "pending");
    // An explicit request arriving during the private build joins its revision.
    auto joined = request(coordinator, {"queue-build", "p"});
    REQUIRE(joined.fields[2] == "pending");
    REQUIRE(joined.fields[1] == pending.fields[1]);
    release_emission = true;
    settle(coordinator);
    auto built = request(coordinator, {"queue-build", "p"});
    REQUIRE(built.fields[0] == "0");
    REQUIRE(!built.fields[5].empty());
    REQUIRE(built.fields[7].find("validation_count=1 artifact_requests=1") != std::string::npos);
    REQUIRE(built.fields[7].find("intermediate passes: 1") != std::string::npos);
    REQUIRE(built.fields[7].find("artifact_cache_hits=1") != std::string::npos);
}

TEST_CASE("Daemon ignores unrelated editor buffers and generated directory entries") {
    Fixture fixture;
    std::filesystem::create_directory(fixture.root / "src");
    fixture.write("src/main.cb", good);
    fixture.write("other.cb", good);
    Coordinator coordinator(nullptr, fixture.root);
    request(coordinator, {"open-target", "p", "executable", fixture.path("src/main.cb"), "--source", fixture.path("src")});
    request(coordinator, {"open", "other", fixture.path("other.cb")});
    settle(coordinator, "p");
    settle(coordinator, "other");
    auto original = request(coordinator, {"status", "p"});
    auto other = request(coordinator, {"status", "other"});
    coordinator.update_editor_document("p", fixture.root / "other.cb", 1, std::string(bad));
    coordinator.update_editor_document("other", fixture.root / "other.cb", 1, std::string(bad));
    REQUIRE(request(coordinator, {"status", "p"}).fields[1] == original.fields[1]);
    REQUIRE(request(coordinator, {"status", "other"}).fields[1] != other.fields[1]);
    fixture.write("src/generated.obj", "object");
    REQUIRE(request(coordinator, {"status", "p"}).fields[1] == original.fields[1]);
    coordinator.update_editor_document("p", fixture.root / "src/main.cb", 1, std::string(good));
    REQUIRE(request(coordinator, {"status", "p"}).fields[1] == original.fields[1]);
    coordinator.update_editor_document("p", fixture.root / "src/main.cb", 2, std::nullopt);
    REQUIRE(request(coordinator, {"status", "p"}).fields[1] == original.fields[1]);
    fixture.write("src/added.cb", "fn helper() -> i32 { return 1; }");
    REQUIRE(request(coordinator, {"status", "p"}).fields[2] == "pending");
}

TEST_CASE("Daemon retains syntax trees for unchanged source files across revisions") {
    Fixture fixture;
    fixture.write("main.cb", "include \"helper.cb\"; fn main(i32 argc, char** argv) -> i32 { return 0; }");
    fixture.write("helper.cb", "fn helper() -> i32 { return 1; }");
    Coordinator coordinator(nullptr, fixture.root);
    request(coordinator, {"open", "p", fixture.path("main.cb")});
    settle(coordinator);
    auto initial = request(coordinator, {"status", "p"});
    REQUIRE(initial.fields[0] == "0");
    coordinator.update_editor_document("p", fixture.root / "main.cb", 1,
        std::string("include \"helper.cb\"; fn main(i32 argc, char** argv) -> i32 { return 2; }"));
    settle(coordinator);
    auto latest = request(coordinator, {"status", "p"});
    REQUIRE(latest.fields[0] == "0");
    REQUIRE(latest.fields[7].find("files parsed: 1") != std::string::npos);
    REQUIRE(latest.fields[7].find("syntax trees reused: 1") != std::string::npos);
    REQUIRE(latest.fields[7].find("AST files built: 2") != std::string::npos);
}

TEST_CASE("Daemon statistics distinguish a 62-file build, one-line edit, and cached request") {
    Fixture fixture;
    std::string source;
    for (unsigned index = 0; index < 61; ++index) {
        const auto name = "helper" + std::to_string(index);
        fixture.write(name + ".cb", "fn " + name + "() -> i32 { return 1; }");
        source += "include \"" + name + ".cb\";\n";
    }
    fixture.write("main.cb", source + good);
    test_emissions = 0;
    Coordinator coordinator(&observer, fixture.root);
    request(coordinator, {"open", "p", fixture.path("main.cb")});
    const auto cold = request(coordinator, {"build", "p"});
    REQUIRE(cold.fields[0] == "0");
    REQUIRE(cold.fields[7].find("files lexed: 62\n") != std::string::npos);
    REQUIRE(cold.fields[7].find("files parsed: 62\n") != std::string::npos);
    REQUIRE(cold.fields[7].find("raw cached relex passes: 62\n") != std::string::npos);
    REQUIRE(cold.fields[7].find("lexical cache entries before/after: 0/62\n") != std::string::npos);
    REQUIRE(cold.fields[7].find("artifact_cache_hits=0") != std::string::npos);
    fixture.write("main.cb", source + "fn main(i32 argc, char** argv) -> i32 { return 2; }");
    const auto queued = request(coordinator, {"queue-build", "p"});
    REQUIRE(queued.fields[2] == "pending");
    REQUIRE(queued.fields[7].find("Last completed pass (stale)") != std::string::npos);
    settle(coordinator);
    const auto edited = request(coordinator, {"status", "p"});
    REQUIRE(edited.fields[0] == "0");
    REQUIRE(edited.fields[1] != cold.fields[1]);
    REQUIRE(edited.fields[7].find("validation_count=2 artifact_requests=2 artifact_cache_hits=0 lexical_cache_clears=0") != std::string::npos);
    REQUIRE(edited.fields[7].find("files lexed: 1\n") != std::string::npos);
    REQUIRE(edited.fields[7].find("files parsed: 1\n") != std::string::npos);
    REQUIRE(edited.fields[7].find("raw cached relex passes: 1\n") != std::string::npos);
    REQUIRE(edited.fields[7].find("final token cache hits: 61\n") != std::string::npos);
    REQUIRE(edited.fields[7].find("syntax trees reused: 61\n") != std::string::npos);
    REQUIRE(edited.fields[7].find("AST files built: 62\n") != std::string::npos);
    REQUIRE(edited.fields[7].find("lexical cache entries before/after: 62/62\n") != std::string::npos);
    const auto cached = request(coordinator, {"queue-build", "p"});
    REQUIRE(cached.fields[0] == "0");
    REQUIRE(cached.fields[1] == edited.fields[1]);
    REQUIRE(cached.fields[7].find("validation_count=2 artifact_requests=2 artifact_cache_hits=1 lexical_cache_clears=0") != std::string::npos);
    const auto pass = edited.fields[7].find("Last completed pass");
    REQUIRE(pass != std::string::npos);
    REQUIRE(cached.fields[7].substr(cached.fields[7].find("Last completed pass")) == edited.fields[7].substr(pass));
    REQUIRE(test_emissions == 2);
    std::cout << "62-file observer (no native LLVM/link) cold:\n" << cold.fields[7]
              << "62-file observer edited:\n" << edited.fields[7]
              << "62-file observer cached:\n" << cached.fields[7];
}

TEST_CASE("Closed editor buffers do not exhaust the active document limit") {
    Fixture fixture; fixture.write("main.cb", good);
    Coordinator coordinator(nullptr, fixture.root);
    request(coordinator, {"open", "p", fixture.path("main.cb")});
    settle(coordinator);
    for (unsigned index = 0; index < 140; ++index) {
        const auto path = fixture.root / ("buffer-" + std::to_string(index) + ".cb");
        coordinator.update_editor_document("p", path, 1, std::string(good));
        coordinator.update_editor_document("p", path, 2, std::nullopt);
    }
    coordinator.update_editor_document("p", fixture.root / "main.cb", 1, std::string(bad));
    settle(coordinator);
    REQUIRE(request(coordinator, {"status", "p"}).fields[0] == "1");
}

TEST_CASE("MCP workspace inspector queries the actual coordinator revision") {
    using Json = nlohmann::json;
    Fixture fixture;
    fixture.write("main.cb", good);
    fixture.write("cinnabar.yaml", "version: \"12-2026\"\ntargets:\n  app:\n    entry: main.cb\n");
    auto manifest = read_manifest(fixture.root / "cinnabar.yaml");
    Coordinator coordinator(nullptr, fixture.root, {}, core::DiagnosticOptions{core::DiagnosticFormat::json});
    request(coordinator, {"open", "app", fixture.path("main.cb")});
    const std::map<std::string, std::string> active{{"app", ""}};
    std::atomic_uint pending{};
    const auto inspect = [&](std::initializer_list<std::string> fields, bool success = true) {
        const auto reply = inspect_mcp_workspace({42, fields}, pending, "123", manifest, "app", "debug", "host", active, coordinator);
        REQUIRE(reply.id == 42);
        REQUIRE(reply.fields.size() == 2);
        REQUIRE(reply.fields[0] == (success ? "0" : "1"));
        return Json::parse(reply.fields[1]);
    };
    REQUIRE(inspect({"123", "workspace"}).at("target") == "app");
    REQUIRE(inspect({"123", "status", "app", ""}).at("state") == "pending");
    settle(coordinator, "app");
    const auto current = inspect({"123", "status", "app", ""});
    REQUIRE(current.at("state") == "ready");
    REQUIRE(current.at("exitCode") == 0);
    const auto revision = current.at("revision").get<std::string>();
    coordinator.update_editor_document("app", fixture.root / "main.cb", 1, std::string(bad));
    const auto stale = inspect({"123", "diagnostics", "app", revision});
    REQUIRE(stale.at("state") == "stale");
    REQUIRE_FALSE(stale.contains("diagnostics"));
    settle(coordinator, "app");
    const auto invalid = inspect({"123", "diagnostics", "app", ""});
    REQUIRE(invalid.at("state") == "ready");
    REQUIRE(invalid.at("revision") != revision);
    REQUIRE(invalid.at("exitCode") == 1);
    REQUIRE(invalid.at("editorAnalysis") == "not included; use editor_analysis");
    REQUIRE_FALSE(invalid.at("diagnostics").empty());
    REQUIRE(invalid.at("diagnostics").at(0).at("location").at("path") == "main.cb");
    REQUIRE_FALSE(invalid.at("diagnostics").at(0).contains("source"));
    pending.store(1);
    REQUIRE(inspect({"123", "status", "app", ""}).at("state") == "pending");
    inspect({"123", "run", "app", ""}, false);
    inspect({"123", "status", "other", ""}, false);
    inspect({"999", "workspace"}, false);
}

TEST_CASE("Editor inspection publishes only accepted exact overlay snapshots") {
    using Json = nlohmann::json;
    Fixture fixture;
    fixture.write("main.cb", good);
    fixture.write("dependency.cb", "fn helper() -> i32 { return 7; }");
    const auto source = std::filesystem::weakly_canonical(fixture.root / "main.cb");
    Coordinator coordinator(nullptr, fixture.root, {}, core::DiagnosticOptions{core::DiagnosticFormat::json});
    request(coordinator, {"open", "app", fixture.path("main.cb")});
    const std::string text = "include \"dependency.cb\";\nfn main(i32 argc, char** argv) -> i32 { return unknown_overlay; }";
    coordinator.update_editor_document("app", source, 1, text);
    auto session = coordinator.editor_session("app");
    auto result = session->compile({.diagnostics = {.format = core::DiagnosticFormat::json},
        .validate_intermediate = true, .semantic_highlighting = true});
    REQUIRE(result.status == driver::CompilationStatus::diagnostics_error);
    REQUIRE(result.structured_diagnostics.find("unknown_overlay") != std::string::npos);
    EditorInspectionDocuments documents{{source, {17, text}}};
    auto reports = collect_editor_diagnostics(result, {}, documents, false);
    auto snapshot = make_editor_inspection(fixture.root, "app", "debug", "host", documents, result, {}, reports);
    REQUIRE(snapshot->available);
    std::atomic_uint pending{};
    EditorInspectionStore store;
    const auto epoch = store.begin();
    const auto inspect = [&](std::string_view expected_epoch = {}, std::string_view expected_generation = {}) {
        return store.inspect(pending, "app", "debug", "host", expected_epoch, expected_generation);
    };
    REQUIRE(inspect().at("state") == "unavailable");
    store.pending(epoch, 1);
    REQUIRE(inspect().at("state") == "pending");
    store.publish(epoch, 1, snapshot);
    auto inspected = inspect();
    REQUIRE(inspected.at("state") == "ready");
    REQUIRE(inspected.at("editorEpoch") == std::to_string(epoch));
    REQUIRE(inspected.at("editorGeneration") == "1");
    REQUIRE(inspected.at("documents").size() == 1);
    auto doc = inspected.at("documents").at(0);
    REQUIRE(doc.at("path") == "main.cb");
    REQUIRE(doc.at("version") == 17);
    REQUIRE(doc.at("diagnostics").dump().find("unknown_overlay") != std::string::npos);
    REQUIRE(inspected.dump().find(text) == std::string::npos);
    REQUIRE(inspected.dump().find(fixture.path("dependency.cb")) == std::string::npos);
    REQUIRE(inspected.dump().find(fixture.path("main.cb")) == std::string::npos);
    if (doc.at("semanticAvailable") == true) {
        REQUIRE(result.semantic.contains(source));
        REQUIRE(doc.at("semanticMarks").size() == result.semantic.at(source).size());
    }

    // A real successful analysis must expose its exact compiler marks,
    // including the unsaved declaration, not lexical approximations.
    const std::string valid = "include \"dependency.cb\";\nfn main(i32 argc, char** argv) -> i32 { i32 local_value = 9; return local_value; }";
    store.pending(epoch, 2);
    coordinator.update_editor_document("app", source, 2, valid);
    auto valid_session = coordinator.editor_session("app");
    auto valid_result = valid_session->compile({.diagnostics = {.format = core::DiagnosticFormat::json},
        .validate_intermediate = true, .semantic_highlighting = true});
    REQUIRE(valid_result.status == driver::CompilationStatus::success);
    REQUIRE(valid_result.semantic.contains(source));
    REQUIRE_FALSE(valid_result.semantic.at(source).empty());
    EditorInspectionDocuments valid_documents{{source, {18, valid}}};
    auto valid_reports = collect_editor_diagnostics(valid_result, {}, valid_documents, false);
    auto valid_snapshot = make_editor_inspection(fixture.root, "app", "debug", "host", valid_documents,
        valid_result, {}, valid_reports);
    REQUIRE(valid_snapshot->available);
    const auto valid_data = Json::parse(valid_snapshot->payload);
    const auto& valid_doc = valid_data.at("documents").at(0);
    REQUIRE(valid_doc.at("version") == 18);
    REQUIRE(valid_doc.at("semanticAvailable") == true);
    REQUIRE(valid_doc.at("semanticMarks").size() == valid_result.semantic.at(source).size());
    bool exact_declaration = false;
    for (const auto& mark : valid_doc.at("semanticMarks")) {
        const auto offset = mark.at("offset").get<std::size_t>();
        const auto length = mark.at("length").get<std::size_t>();
        if (valid.substr(offset, length) == "local_value" && mark.at("declaration") == true &&
            mark.at("kind") == "variable") { exact_declaration = true; }
    }
    REQUIRE(exact_declaration);
    store.publish(epoch, 1, snapshot); // the superseded job cannot revive
    REQUIRE(inspect().at("state") == "pending");
    store.publish(epoch, 2, valid_snapshot);
    REQUIRE(inspect().at("documents").at(0).at("version") == 18);

    auto outside = documents;
    outside.emplace(fixture.root.parent_path() / "not-registered.cb", std::pair{9, std::string_view("not exposed")});
    outside.emplace(fixture.root / "not-registered.cb", std::pair{10, std::string_view("not exposed")});
    auto redacted = make_editor_inspection(fixture.root, "app", "debug", "host", outside, result, {}, reports);
    REQUIRE(redacted->available);
    REQUIRE(Json::parse(redacted->payload).at("omittedDocuments") == 2);
    REQUIRE(redacted->payload.find("not-registered") == std::string::npos);

    pending.store(1);
    REQUIRE(inspect().at("state") == "pending");
    pending.store(0);
    store.pending(epoch, 3);
    store.publish(epoch, 2, valid_snapshot); // cancelled older generation
    REQUIRE(inspect().at("state") == "pending");
    store.publish(epoch, 3, valid_snapshot);
    REQUIRE(inspect(std::to_string(epoch), "2").at("state") == "stale");
    REQUIRE(store.inspect(pending, "other", "debug", "host").at("state") == "stale");
    REQUIRE(store.inspect(pending, "app", "release", "host").at("state") == "stale");

    auto too_large = result;
    too_large.inputs.push_back({fixture.root / "large.cb", driver::DocumentOrigin::editor,
        std::make_shared<const std::string>(17 * 1024 * 1024, 'x')});
    REQUIRE_FALSE(make_editor_inspection(fixture.root, "app", "debug", "host", documents, too_large, {}, reports)->available);

    const auto dependency = fixture.root / "dependency.cb";
    const auto timestamp = std::filesystem::last_write_time(dependency);
    fixture.write("dependency.cb", "fn helper() -> i32 { return 8; }");
    std::filesystem::last_write_time(dependency, timestamp);
    REQUIRE(inspect().at("state") == "stale");
    store.disconnect(epoch);
    store.publish(epoch, 3, valid_snapshot);
    REQUIRE(inspect().at("state") == "unavailable");
    const auto new_epoch = store.begin();
    REQUIRE(new_epoch > epoch);
    store.pending(new_epoch, 1);
    store.publish(epoch, 3, valid_snapshot);
    REQUIRE(inspect().at("state") == "pending");

    std::atomic_bool wrong{};
    std::jthread publisher([&] {
        for (std::uint64_t revision = 2; revision < 100; ++revision) {
            store.pending(new_epoch, revision);
            store.publish(new_epoch, revision, valid_snapshot);
        }
    });
    for (int i = 0; i < 100; ++i) {
        auto state = inspect();
        if (state.at("editorEpoch") != std::to_string(new_epoch) || state.at("state") == "ready") { wrong = true; }
    }
    publisher.join();
    REQUIRE_FALSE(wrong.load());
}

TEST_CASE("Editor coordinator background checks never emit artifacts until explicitly built") {
    Fixture fixture; fixture.write("main.cb", good);
    test_emissions = 0;
    Coordinator coordinator(observer, fixture.root, {}, {core::DiagnosticFormat::json}, {}, false);
    auto opened = request(coordinator, {"open", "p", fixture.path("main.cb")});
    REQUIRE(opened.fields[2] == "pending");
    settle(coordinator);
    auto checked = request(coordinator, {"check-result", "p"});
    REQUIRE(checked.fields[0] == "0");
    REQUIRE(checked.fields[2] == "ready");
    REQUIRE(checked.fields[5].empty());
    REQUIRE(checked.fields[7].find("artifact_requests=0") != std::string::npos);
    REQUIRE(test_emissions == 0);

    auto queued = request(coordinator, {"queue-build", "p"});
    REQUIRE(queued.fields[2] == "pending");
    settle(coordinator);
    auto built = request(coordinator, {"artifact", "p"});
    REQUIRE(built.fields[0] == "0");
    REQUIRE_FALSE(built.fields[5].empty());
    REQUIRE(built.fields[7].find("artifact_requests=1") != std::string::npos);
    auto original = std::filesystem::u8path(built.fields[5]);
    REQUIRE(std::filesystem::is_regular_file(original));
    REQUIRE(test_emissions == 1);

    fixture.write("main.cb", "fn main(i32 argc, char** argv) -> i32 { return 7; }");
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[2] == "pending");
    settle(coordinator);
    checked = request(coordinator, {"check-result", "p"});
    REQUIRE(checked.fields[0] == "0");
    REQUIRE(checked.fields[1] != built.fields[1]);
    REQUIRE(checked.fields[7].find("artifact_requests=1") != std::string::npos);
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[5].empty());
    REQUIRE(std::filesystem::is_regular_file(original));
    REQUIRE(test_emissions == 1);

    fixture.write("main.cb", bad);
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[2] == "pending");
    settle(coordinator);
    checked = request(coordinator, {"check-result", "p"});
    REQUIRE(checked.fields[0] != "0");
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[5].empty());
    REQUIRE(std::filesystem::is_regular_file(original));
    REQUIRE(test_emissions == 1);

    fixture.write("main.cb", good);
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[2] == "pending");
    settle(coordinator);
    REQUIRE(request(coordinator, {"check-result", "p"}).fields[0] == "0");
    REQUIRE(test_emissions == 1);
    REQUIRE(request(coordinator, {"queue-build", "p"}).fields[2] == "pending");
    settle(coordinator);
    auto rebuilt = request(coordinator, {"artifact", "p"});
    REQUIRE(rebuilt.fields[0] == "0");
    REQUIRE_FALSE(rebuilt.fields[5].empty());
    REQUIRE(rebuilt.fields[7].find("artifact_requests=2") != std::string::npos);
    REQUIRE(test_emissions == 2);
}

TEST_CASE("Explicit source checks do not join or cancel a native emitter") {
    Fixture fixture; fixture.write("main.cb", good);
    emission_entered = false; release_emission = false; emission_cancelled = false;
    Coordinator coordinator(&slow_observer, fixture.root);
    struct Release { ~Release() { release_emission = true; } } release;
    request(coordinator, {"open-target", "p", "executable", fixture.path("main.cb")});
    coordinator.tick();
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!emission_entered && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    REQUIRE(emission_entered.load());
    const auto active = coordinator.active_work();
    REQUIRE(active);
    REQUIRE(active->stage == driver::CompilationStage::emitting_native);
    const auto checked = request(coordinator, {"source-check", "p"});
    REQUIRE(checked.fields[0] == "0");
    REQUIRE(checked.fields[2] == "ready");
    REQUIRE(checked.fields[5].empty());
    REQUIRE(checked.fields[7].find("backend passes: 0") != std::string::npos);
    // The emitter is still blocked on its latch. A source receipt cannot
    // make an unfinished native image runnable or cancel the save/build.
    REQUIRE(std::chrono::steady_clock::now() < deadline);
    REQUIRE(coordinator.active_work() == active);
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[5].empty());
    REQUIRE_FALSE(emission_cancelled.load());
    release_emission = true;
    settle(coordinator);
    REQUIRE_FALSE(emission_cancelled.load());
    const auto published = request(coordinator, {"artifact", "p"});
    REQUIRE(published.fields[0] == "0");
    REQUIRE_FALSE(published.fields[5].empty());
    REQUIRE(request(coordinator, {"source-check-result", "p"}).fields[0] == "0");
}

TEST_CASE("Explicit source checks replay ordinary body edits and reject fresh diagnostics") {
    Fixture fixture;
    const auto text = [](std::string value) {
        return "fn changed(i32 x) -> i32 { return " + value + "; }\n"
            "fn unrelated(i32 x) -> i32 { return x * 2; }\n"
            "fn main(i32 argc, char** argv) -> i32 { return changed(unrelated(argc)); }\n";
    };
    fixture.write("main.cb", text("x + 1"));
    Coordinator coordinator(nullptr, fixture.root);
    request(coordinator, {"open-target", "p", "executable", fixture.path("main.cb")});
    const auto first = request(coordinator, {"source-check", "p"});
    REQUIRE(first.fields[0] == "0");
    REQUIRE(first.fields[7].find("semantic_cache_retained=yes") != std::string::npos);
    REQUIRE(first.fields[7].find("backend passes: 0") != std::string::npos);
    const auto same = request(coordinator, {"source-check", "p"});
    REQUIRE(same.fields[7].find("source_check_passes=1 source_check_cache_hits=1") != std::string::npos);
    fixture.write("main.cb", text("x + 2"));
    const auto edited = request(coordinator, {"source-check", "p"});
    REQUIRE(edited.fields[0] == "0");
    REQUIRE(edited.fields[7].find("semantic_bodies_reused=2 semantic_bodies_rebuilt=1") != std::string::npos);
    REQUIRE(edited.fields[7].find("intermediate passes: 0") != std::string::npos);
    REQUIRE(edited.fields[7].find("backend passes: 0") != std::string::npos);
    REQUIRE(edited.fields[5].empty());
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[5].empty());
    fixture.write("main.cb", text("x + missing"));
    REQUIRE(request(coordinator, {"source-check-result", "p"}).fields[0] == "3");
    const auto invalid = request(coordinator, {"source-check", "p"});
    REQUIRE(invalid.fields[0] == "1");
    REQUIRE(invalid.fields[3].find("missing") != std::string::npos);
    REQUIRE(invalid.fields[5].empty());
    fixture.write("main.cb", text("x + 3"));
    REQUIRE(request(coordinator, {"source-check", "p"}).fields[0] == "0");
    REQUIRE(request(coordinator, {"artifact", "p"}).fields[5].empty());
}

TEST_CASE("A changed editor overlay invalidates a source receipt without a native revision") {
    Fixture fixture; fixture.write("main.cb", good);
    Coordinator coordinator(nullptr, fixture.root, {}, {}, {}, true, {}, true);
    request(coordinator, {"open-target", "p", "executable", fixture.path("main.cb")});
    REQUIRE(request(coordinator, {"source-check", "p"}).fields[0] == "0");
    coordinator.update_editor_document("p", fixture.root / "main.cb", 1, std::string(bad));
    REQUIRE(request(coordinator, {"source-check-result", "p"}).fields[0] == "3");
    REQUIRE(request(coordinator, {"source-check", "p"}).fields[0] == "1");
    coordinator.update_editor_document("p", fixture.root / "main.cb", 2, std::string(good));
    REQUIRE(request(coordinator, {"source-check-result", "p"}).fields[0] == "3");
    REQUIRE(request(coordinator, {"source-check", "p"}).fields[0] == "0");
}

TEST_CASE("Source check can replay a concrete const nested harness body and guards source locations") {
    Fixture fixture;
    const auto text = [](std::string value) {
        return std::string(R"(extern "intrinsic" fn source_location_line() -> usize;
class assert_failure {}
fn assert(bool condition, usize line = source_location_line()) ! assert_failure {
    if (!condition) { raise assert_failure(); }
}
#["test"] class Outer {
    i32 value;
    fn Outer() : this.value = 40 {}
    fn ~Outer() {}
    #["test"] class Inner {
        i32 value;
        fn Inner(Outer& parent) : this.value = parent.value {}
        fn ~Inner() {}
        #["test"] fn amount(this) ! assert_failure { assert(this.value == )") + value + R"(); }
        #["test"] fn sibling(this) ! assert_failure { assert(this.value > 0); }
    }
}
fn main(i32 argc, char** argv) -> i32 { return 0; }
)";
    };
    fixture.write("main.cb", text("40"));
    Coordinator coordinator(nullptr, fixture.root);
    request(coordinator, {"open-target", "p", "executable", fixture.path("main.cb"), "--tests", "true"});
    const auto initial = request(coordinator, {"source-check", "p"});
    INFO(initial.fields[3]); INFO(initial.fields[7]);
    REQUIRE(initial.fields[0] == "0");
    REQUIRE(initial.fields[7].find("semantic_cache_retained=yes") != std::string::npos);
    // Unequal byte length in a concrete receiver body, but the other test's
    // source_location call stays on exactly the same line and column.
    fixture.write("main.cb", text("20 + 20"));
    const auto edited = request(coordinator, {"source-check", "p"});
    INFO(edited.fields[3]); INFO(edited.fields[7]);
    REQUIRE(edited.fields[0] == "0");
    REQUIRE(edited.fields[7].find("semantic_bodies_rebuilt=1 semantic_replay_fallbacks=0") != std::string::npos);
    REQUIRE(edited.fields[7].find("intermediate passes: 0") != std::string::npos);
    REQUIRE(edited.fields[7].find("backend passes: 0") != std::string::npos);
    // A shifted sibling source location must force fresh lowering; do not
    // use source-position values merely because declarations are unchanged.
    fixture.write("main.cb", text("20 +\n 20"));
    const auto shifted = request(coordinator, {"source-check", "p"});
    INFO(shifted.fields[3]); INFO(shifted.fields[7]);
    REQUIRE(shifted.fields[0] == "0");
    REQUIRE(shifted.fields[7].find("intermediate passes: 1") != std::string::npos);
    REQUIRE(shifted.fields[7].find("source-location constant requires fresh lowering after source edit") != std::string::npos);
    fixture.write("main.cb", text("missing"));
    const auto invalid = request(coordinator, {"source-check", "p"});
    REQUIRE(invalid.fields[0] == "1");
    REQUIRE(invalid.fields[3].find("missing") != std::string::npos);
    REQUIRE(invalid.fields[5].empty());
}
