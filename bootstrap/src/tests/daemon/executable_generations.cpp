#include "driver/daemon/shell_publication.hpp"

#include <catch2/catch_test_macros.hpp>

namespace {
namespace fs = std::filesystem;
using driver::daemon::PublishedBuilds;
using driver::daemon::same_artifact;
using driver::daemon::random_id;

struct GenerationFiles {
    fs::path root;
    GenerationFiles() {
        for (int attempt = 0; attempt < 20; ++attempt) {
            root = fs::temp_directory_path() / ("crucible-generations-test-" + std::to_string(random_id()));
            if (fs::create_directory(root)) break;
            root.clear();
        }
        REQUIRE(!root.empty());
        fs::create_directory(root / "private");
        fs::create_directory(root / "public");
    }
    ~GenerationFiles() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    fs::path write(std::string_view name, std::string_view bytes) {
        auto path = root / name;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << bytes;
        out.close();
        REQUIRE(out.good());
        return path;
    }
};
}

TEST_CASE("Executable generations survive delayed launch and release exact PDBs", "[daemon][publication]") {
    GenerationFiles files;
    const auto old = files.write("private/old.exe", "first executable");
    const auto newer = files.write("private/new.exe", "second executable");
    const auto old_pdb = files.write("private/.crucible-exe-10.exe.pdb", "first symbols");
    const auto new_pdb = files.write("private/.crucible-exe-11.exe.pdb", "second symbols");
    const auto canonical = files.write("public/app.exe", "first executable");
    fs::path latest, latest_pdb;
    {
        PublishedBuilds builds;
        auto first = builds.create_image(old, canonical, old_pdb);
        builds.mirrored(canonical, first.symbol);
        builds.record("app", {"1", "debug", "host", {{old, first.executable}, {old_pdb, first.symbol}}, first.executable, canonical});
        const auto lease1 = builds.acquire("app", "1", "debug", "host", old);
        const auto lease2 = builds.acquire("app", "1", "debug", "host", old);
        REQUIRE(lease1.executable == first.executable);
        REQUIRE(lease2.executable == first.executable);
        REQUIRE(lease1.lease != lease2.lease);
        REQUIRE(first.executable.parent_path() == canonical.parent_path());
        REQUIRE(first.symbol.filename() == old_pdb.filename());
        const auto unchanged = files.write("private/unchanged.exe", "first executable");
        const auto reused = builds.reuse_image("app", "debug", "host", unchanged, old_pdb);
        REQUIRE(reused);
        REQUIRE(reused->executable == first.executable);
        REQUIRE(reused->symbol == first.symbol);
        REQUIRE_FALSE(builds.reuse_image("app", "release", "host", unchanged, old_pdb));
        REQUIRE_FALSE(builds.reuse_image("app", "debug", "host", newer, new_pdb));

        auto second = builds.create_image(newer, canonical, new_pdb);
        latest = second.executable;
        latest_pdb = second.symbol;
        // A locked old canonical convenience image need not be replaced to
        // publish the exact new generation. Its matching PDB stays retained.
        builds.record("app", {"2", "debug", "host", {{newer, latest}, {new_pdb, latest_pdb}}, latest, latest});
        REQUIRE(same_artifact(old, canonical));
        REQUIRE(same_artifact(old, lease1.executable));
        REQUIRE(same_artifact(newer, latest));
        REQUIRE(builds.acquire("app", "1", "debug", "host", old).executable.empty());
        const auto lease3 = builds.acquire("app", "2", "debug", "host", newer);
        REQUIRE(lease3.executable == latest);
        REQUIRE(builds.release(lease1.lease));
        REQUIRE(fs::exists(first.executable));
        REQUIRE(builds.release(lease2.lease));
        REQUIRE_FALSE(fs::exists(first.executable));
        REQUIRE(fs::exists(first.symbol)); // canonical still references first symbols
        REQUIRE_FALSE(builds.release(lease2.lease));
        REQUIRE(builds.release(lease3.lease));
        REQUIRE(fs::exists(latest)); // current generation is reusable
        files.write("public/app.exe", "second executable");
        builds.mirrored(canonical, latest_pdb);
        const auto lease4 = builds.acquire("app", "2", "debug", "host", newer);
        REQUIRE(lease4.executable == latest);
        REQUIRE(builds.release(lease4.lease));
        REQUIRE_FALSE(fs::exists(first.symbol));
        REQUIRE(same_artifact(new_pdb, latest_pdb));
    }
    REQUIRE_FALSE(fs::exists(latest));
    REQUIRE(fs::exists(latest_pdb)); // canonical executable's debug record
}

TEST_CASE("Abandoned launch leases stay safe and generated files are bounded", "[daemon][publication]") {
    GenerationFiles files;
    const auto source = files.write("private/app.exe", "executable");
    const auto canonical = files.write("public/app.exe", "executable");
    fs::path abandoned;
    {
        PublishedBuilds builds;
        auto image = builds.create_image(source, canonical);
        builds.record("app", {"1", "debug", "host", {{source, image.executable}}, image.executable, canonical});
        const auto lease = builds.acquire("app", "1", "debug", "host", source);
        abandoned = lease.executable;
        REQUIRE(!abandoned.empty());
        // The editor disappeared before sending releaseLaunch. Never remove
        // its promised path, even when the owning daemon exits.
    }
    REQUIRE(same_artifact(source, abandoned));
    for (unsigned index = 0; index < 256; ++index)
        files.write("public/.crucible-exe-abandoned-" + std::to_string(index) + ".exe", "unknown");
    PublishedBuilds next;
    REQUIRE_THROWS(next.create_image(source, canonical));
    REQUIRE(same_artifact(source, abandoned));
}
