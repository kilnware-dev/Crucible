#include "driver/daemon/persistent_builds.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <random>

namespace {
using namespace driver;
using namespace driver::daemon;
namespace fs = std::filesystem;
using Json = nlohmann::json;

struct Fixture {
    fs::path root;
    fs::path source, missing, directory, absent_directory, primary, companion, receipt;
    fs::path private_primary, private_companion;
    std::string key;
    BuildReceipt build;

    Fixture() {
        std::random_device random;
        for (int attempt = 0; attempt < 20; ++attempt) {
            root = fs::canonical(fs::temp_directory_path()) /
                ("crucible-receipt-test-" + std::to_string(random()));
            if (fs::create_directory(root)) break;
            root.clear();
        }
        REQUIRE(!root.empty());
        fs::create_directories(root / "sources");
        fs::create_directories(root / "public");
        fs::create_directories(root / "private");
        source = root / "sources/main.cb";
        missing = root / "uncertain.cbi";
        directory = root / "sources";
        absent_directory = root / "absent-provider";
        primary = root / "public/app.exe";
        companion = root / "public/app.cbi";
        private_primary = root / "private/app.exe";
        private_companion = root / "private/app.cbi";
        receipt = root / "public/receipts/app.json";

        write(source, "source-original");
        write(primary, "native-output");
        write(companion, "interface-output");
        write(private_primary, "native-output");
        write(private_companion, "interface-output");

        DocumentStore documents;
        DocumentStore::Capture capture;
        (void)documents.read(capture, source);
        (void)documents.read(capture, missing);
        (void)documents.read_directory(capture, directory, {".cb"});
        (void)documents.read_directory(capture, absent_directory);
        build.inputs = documents.commit(std::move(capture));
        build.static_test_plan = StaticTestPlan{"fixture", "x86_64-pc-windows-msvc", {source}, {companion}};
        build.diagnostics = "build warning";
        build.structured_diagnostics = "{\"diagnostics\":[]}";
        build.validation_diagnostics = "validation warning";
        build.validation_structured_diagnostics = "{\"validation\":[]}";
        key = PersistentBuilds::configuration_key(std::string(64, 'a'), "manifest bytes", "debug", "host", "app");
    }

    ~Fixture() {
        if (root.empty()) return;
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    static void write(const fs::path& path, std::string_view contents) {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        output.close();
        REQUIRE(output.good());
    }

    bool store() {
        return PersistentBuilds::store(receipt, key, build, primary, {companion},
            {private_primary, private_companion});
    }

    std::optional<RestoredBuild> load() const {
        return PersistentBuilds::load(receipt, key, primary);
    }

    Json json() const {
        std::ifstream input(receipt, std::ios::binary);
        return Json::parse(input);
    }

    void tamper(const fs::path& path, std::string_view bytes) {
        const auto timestamp = fs::last_write_time(path);
        REQUIRE(fs::file_size(path) == bytes.size());
        write(path, bytes);
        fs::last_write_time(path, timestamp);
    }
};
}

TEST_CASE("Persistent build receipt restores exact validated inputs and private-copy fingerprints") {
    Fixture f;
    REQUIRE(f.store());
    const auto restored = f.load();
    REQUIRE(restored);
    CHECK(restored->artifact == f.primary);
    CHECK(restored->companions == std::vector<fs::path>{f.companion});
    REQUIRE(restored->output_hashes.size() == 2);
    CHECK(PersistentBuilds::matches_product(f.private_primary, restored->output_hashes[0]));
    CHECK(PersistentBuilds::matches_product(f.private_companion, restored->output_hashes[1]));
    CHECK_FALSE(PersistentBuilds::matches_product(f.private_primary, restored->output_hashes[1]));
    CHECK(restored->receipt.diagnostics == f.build.diagnostics);
    CHECK(restored->receipt.structured_diagnostics == f.build.structured_diagnostics);
    CHECK(restored->receipt.validation_diagnostics == f.build.validation_diagnostics);
    CHECK(restored->receipt.validation_structured_diagnostics == f.build.validation_structured_diagnostics);
    REQUIRE(restored->receipt.static_test_plan);
    CHECK(restored->receipt.static_test_plan->library_name == "fixture");
    CHECK(restored->receipt.static_test_plan->target_triple == "x86_64-pc-windows-msvc");
    CHECK(restored->receipt.static_test_plan->native_links == std::vector<fs::path>{f.source});
    CHECK(restored->receipt.static_test_plan->runtime_libraries == std::vector<fs::path>{f.companion});
    REQUIRE(restored->receipt.inputs.size() == f.build.inputs.size());
    for (std::size_t i = 0; i < f.build.inputs.size(); ++i) {
        const auto& original = f.build.inputs[i];
        const auto& current = restored->receipt.inputs[i];
        CHECK(current.path == original.path);
        CHECK(current.origin == original.origin);
        CHECK(current.directory_extensions == original.directory_extensions);
        REQUIRE(static_cast<bool>(current.contents) == static_cast<bool>(original.contents));
        if (current.contents) CHECK(*current.contents == *original.contents);
    }
    const auto original_receipt = fs::last_write_time(f.receipt);
    CHECK(f.load());
    CHECK(fs::last_write_time(f.receipt) == original_receipt);
    CHECK_FALSE(PersistentBuilds::load(f.receipt, f.key + "changed", f.primary));
    CHECK_FALSE(PersistentBuilds::load(f.receipt, f.key, f.private_primary));
    CHECK(PersistentBuilds::compiler_fingerprint());
    CHECK(PersistentBuilds::configuration_key("a", "bc", "d", "e", "f") !=
          PersistentBuilds::configuration_key("ab", "c", "d", "e", "f"));
    CHECK(PersistentBuilds::configuration_key("a", "bc", "d", "e", "f", "context-a") !=
          PersistentBuilds::configuration_key("a", "bc", "d", "e", "f", "context-b"));
}

TEST_CASE("Persistent build receipts discard same-size timestamp tampering and missing or added inputs") {
    Fixture f;
    REQUIRE(f.store());

    SECTION("same-size same-timestamp source edit") {
        f.tamper(f.source, "source-modified");
        CHECK_FALSE(f.load());
        CHECK_FALSE(f.store());
    }
    SECTION("source deleted") {
        fs::remove(f.source);
        CHECK_FALSE(f.load());
    }
    SECTION("previously missing input created") {
        Fixture::write(f.missing, "new interface");
        CHECK_FALSE(f.load());
    }
    SECTION("relevant directory entry added") {
        Fixture::write(f.directory / "added.cb", "new source");
        CHECK_FALSE(f.load());
    }
    SECTION("irrelevant file does not change filtered directory input") {
        Fixture::write(f.directory / "notes.txt", "notes");
        CHECK(f.load());
    }
    SECTION("previously absent directory created") {
        fs::create_directory(f.absent_directory);
        CHECK_FALSE(f.load());
    }
    SECTION("primary output same-size tampering") {
        f.tamper(f.primary, "native-tamper");
        CHECK_FALSE(f.load());
        CHECK_FALSE(f.store()); // Public artifact no longer matches its private build product.
    }
    SECTION("companion same-size tampering") {
        f.tamper(f.companion, "interface-tamper");
        CHECK_FALSE(f.load());
        CHECK_FALSE(f.store());
    }
    SECTION("companion deleted") {
        fs::remove(f.companion);
        CHECK_FALSE(f.load());
    }
}

TEST_CASE("Persistent build receipts reject unpersistable snapshots and unsafe or malformed metadata") {
    Fixture f;
    REQUIRE(f.store());

    SECTION("editor overlays and deletion tombstones") {
        f.build.inputs.front().origin = DocumentOrigin::editor;
        CHECK_FALSE(f.store());
        f.build.inputs.front().origin = DocumentOrigin::deleted;
        CHECK_FALSE(f.store());
        CHECK(f.load()); // failed stores leave the prior complete receipt untouched
    }
    SECTION("different output directory") {
        CHECK_FALSE(PersistentBuilds::store(f.receipt, f.key, f.build, f.primary, {f.private_companion}));
        CHECK(f.load());
    }
    SECTION("unknown version or keys") {
        auto document = f.json();
        document["version"] = 2;
        Fixture::write(f.receipt, document.dump());
        CHECK_FALSE(f.load());
        document["version"] = 1;
        document["unknown"] = true;
        Fixture::write(f.receipt, document.dump());
        CHECK_FALSE(f.load());
    }
    SECTION("duplicate or truncated JSON") {
        const auto valid = f.json().dump();
        Fixture::write(f.receipt, "{\"version\":1," + valid.substr(1));
        CHECK_FALSE(f.load());
        Fixture::write(f.receipt, "{");
        CHECK_FALSE(f.load());
    }
    SECTION("oversized JSON") {
        std::ofstream output(f.receipt, std::ios::binary | std::ios::trunc);
        output.seekp(16 * 1024 * 1024);
        output.put('x');
        output.close();
        CHECK_FALSE(f.load());
    }
    SECTION("companion path traversal and absolute path") {
        auto document = f.json();
        document["companions"][0]["name"] = "../private/app.cbi";
        Fixture::write(f.receipt, document.dump());
        CHECK_FALSE(f.load());
        document["companions"][0]["name"] = f.private_companion.generic_string();
        Fixture::write(f.receipt, document.dump());
        CHECK_FALSE(f.load());
    }
    SECTION("companion symlink escape") {
        fs::remove(f.companion);
        std::error_code ec;
        fs::create_symlink(f.private_companion, f.companion, ec);
        if (!ec) {
            CHECK_FALSE(f.load());
            CHECK_FALSE(f.store());
            CHECK(fs::is_regular_file(f.private_companion));
        }
#ifndef _WIN32
        else FAIL(ec.message());
#endif
    }
    SECTION("static test plan may not introduce an unverified native dependency") {
        auto document = f.json();
        document["static_test_plan"]["native_links"] = {f.private_primary.generic_string()};
        Fixture::write(f.receipt, document.dump());
        CHECK_FALSE(f.load());
        f.build.static_test_plan->native_links.push_back(f.private_primary);
        CHECK_FALSE(f.store());
    }
    SECTION("source products not aligned") {
        CHECK_FALSE(PersistentBuilds::store(f.receipt, f.key, f.build,
            f.primary, {f.companion}, {f.private_primary}));
        CHECK(f.load());
    }
}
