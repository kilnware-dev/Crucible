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

TEST_CASE("Canonical executable and PDB stay unchanged under all launch leases", "[daemon][publication]") {
    GenerationFiles files;
    const auto source = files.write("private/app.exe", "first executable");
    const auto symbols = files.write("private/app.pdb", "first symbols");
    const auto canonical = files.write("public/app.exe", "first executable");
    const auto pdb = files.write("public/app.pdb", "first symbols");
    PublishedBuilds builds;
    builds.record("app", {"1", "debug", "host", {{source, canonical}, {symbols, pdb}}, canonical, canonical});
    const auto first = builds.acquire("app", "1", "debug", "host", source);
    const auto second = builds.acquire("app", "1", "debug", "host", source);
    REQUIRE(first.executable == canonical);
    REQUIRE(second.executable == canonical);
    REQUIRE(first.lease != second.lease);
    REQUIRE_THROWS(PublishedBuilds::Reservation(canonical));
    REQUIRE(builds.release(first.lease));
    REQUIRE_THROWS(PublishedBuilds::Reservation(canonical));
    REQUIRE(same_artifact(source, canonical));
    REQUIRE(same_artifact(symbols, pdb));
    REQUIRE(builds.release(second.lease));
    { PublishedBuilds::Reservation update(canonical); }
    REQUIRE_FALSE(builds.release(second.lease));
    REQUIRE(builds.acquire("app", "1", "release", "host", source).executable.empty());
    REQUIRE(builds.acquire("app", "0", "debug", "host", source).executable.empty());
    files.write("public/app.pdb", "different symbols");
    REQUIRE_THROWS(builds.acquire("app", "1", "debug", "host", source));
    { PublishedBuilds::Reservation update(canonical); }
    const auto next_source = files.write("private/app.exe", "second executable");
    const auto next_symbols = files.write("private/app.pdb", "second symbols");
    { PublishedBuilds::Reservation update(canonical);
      files.write("public/app.exe", "second executable");
      files.write("public/app.pdb", "second symbols"); }
    builds.record("app", {"2", "debug", "host", {{next_source, canonical}, {next_symbols, pdb}}, canonical, canonical});
    const auto next = builds.acquire("app", "2", "debug", "host", next_source);
    REQUIRE(next.executable == canonical);
    REQUIRE(builds.release(next.lease));
    REQUIRE(same_artifact(next_source, canonical));
    REQUIRE(same_artifact(next_symbols, pdb));
}

TEST_CASE("Abandoned launch leases preserve canonical bytes and create no numbered images", "[daemon][publication]") {
    GenerationFiles files;
    const auto source = files.write("private/app.exe", "executable");
    const auto canonical = files.write("public/app.exe", "executable");
    {
        PublishedBuilds builds;
        builds.record("app", {"1", "debug", "host", {{source, canonical}}, canonical, canonical});
        const auto lease = builds.acquire("app", "1", "debug", "host", source);
        REQUIRE(lease.executable == canonical);
        REQUIRE_THROWS(PublishedBuilds::Reservation(canonical));
        // The editor disappeared before sending releaseLaunch. Never replace
        // its promised path, even when the owning daemon exits.
    }
    REQUIRE(same_artifact(source, canonical));
    REQUIRE_THROWS(PublishedBuilds::Reservation(canonical));
    for (const auto& entry : fs::directory_iterator(canonical.parent_path()))
        REQUIRE_FALSE(entry.path().filename().string().starts_with(".crucible-exe-"));
}
