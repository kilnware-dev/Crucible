#include "driver/daemon/coordinator.hpp"
#include "driver/daemon/manifest.hpp"
#include "driver/daemon/mcp/workspace.hpp"
#include <nlohmann/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <atomic>
#include <fstream>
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
    release_emission = true;
    settle(coordinator);
    auto built = request(coordinator, {"queue-build", "p"});
    REQUIRE(built.fields[0] == "0");
    REQUIRE(!built.fields[5].empty());
    REQUIRE(built.fields[7].find("validation_count=1 artifact_requests=1") != std::string::npos);
    REQUIRE(built.fields[7].find("intermediate passes: 1") != std::string::npos);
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
    REQUIRE(invalid.at("editorAnalysis") == "unavailable");
    REQUIRE_FALSE(invalid.at("diagnostics").empty());
    REQUIRE(invalid.at("diagnostics").at(0).at("location").at("path") == "main.cb");
    REQUIRE_FALSE(invalid.at("diagnostics").at(0).contains("source"));
    pending.store(1);
    REQUIRE(inspect({"123", "status", "app", ""}).at("state") == "pending");
    inspect({"123", "run", "app", ""}, false);
    inspect({"123", "status", "other", ""}, false);
    inspect({"999", "workspace"}, false);
}
