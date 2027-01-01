#pragma once

#include "driver/daemon/detail.hpp"
#include "driver/daemon/executable_generations.hpp"
#include <array>
#include <fstream>

namespace driver::daemon {

inline bool same_artifact(const std::filesystem::path& source, const std::filesystem::path& destination) {
    if (!std::filesystem::is_regular_file(source) || !std::filesystem::is_regular_file(destination) ||
        std::filesystem::file_size(source) != std::filesystem::file_size(destination)) return false;
    std::error_code ec;
    if (std::filesystem::equivalent(source, destination, ec) && !ec) return true;
    std::ifstream a(source, std::ios::binary), b(destination, std::ios::binary);
    if (!a || !b) return false;
    std::array<char, 65536> left, right;
    while (a && b) {
        a.read(left.data(), left.size());
        b.read(right.data(), right.size());
        const auto count = a.gcount();
        if (count != b.gcount() || !std::equal(left.data(), left.data() + count, right.data())) return false;
    }
    return a.eof() && b.eof() && !a.bad() && !b.bad();
}

// A busy canonical output is not a failed compilation. The workspace
// coordinator still owns the validated private artifact for this revision.
class PublicationBusy : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// A canonical executable is immutable for the duration of a launch lease.
// A durable directory reserves the canonical path across independent shells
// and daemon loss. Never guess that an orphaned lease is safe to remove.
class PublishedBuilds {
    using Path = std::filesystem::path;
    static constexpr std::size_t max_leases = 1024;
    std::map<std::string, Path> leases;
    std::map<Path, std::size_t> lease_counts;
    static bool regular(const Path& path) {
        std::error_code ec;
        return std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec)) && !ec;
    }
    static Path marker(const Path& canonical) {
        auto path = canonical.parent_path() / ".crucible-leases" / canonical.filename();
        path += ".lock";
        return path;
    }
public:
    class Reservation {
        Path lock;
    public:
        explicit Reservation(const Path& canonical) : lock(marker(canonical)) {
            std::filesystem::create_directories(lock.parent_path());
            if (!std::filesystem::create_directory(lock))
                throw PublicationBusy("Executable is busy; publication waits for its running process or debugger. If the previous daemon exited, verify no launch is pending before clearing " + path_text(lock));
        }
        Reservation(const Reservation&) = delete;
        ~Reservation() { if (!lock.empty()) { std::error_code ec; std::filesystem::remove(lock, ec); } }
        void retain() noexcept { lock.clear(); }
    };
    struct Publication {
        std::string revision, profile, platform;
        std::vector<std::pair<Path, Path>> files;
        Path generation; // canonical executable for runnable receipts
        Path output;
    };
    void forget(const std::string& target) { publications.erase(target); }
    void record(const std::string& target, Publication receipt) {
        publications.insert_or_assign(target, std::move(receipt));
    }
    const Publication* find(const std::string& target, const std::string& revision,
        const std::string& profile, const std::string& platform) const {
        const auto found = publications.find(target);
        if (found == publications.end()) return nullptr;
        const auto& receipt = found->second;
        if (receipt.revision != revision || receipt.profile != profile || receipt.platform != platform)
            return nullptr;
        return &receipt;
    }
    bool publication_present(const std::string& target, const std::string& revision,
        const std::string& profile, const std::string& platform, const Path& artifact) const {
        const auto* receipt = find(target, revision, profile, platform);
        if (!receipt) return false;
        bool artifact_present = false;
        for (const auto& [source, destination] : receipt->files) {
            artifact_present |= source == artifact;
            if (!regular(destination)) return false;
        }
        return artifact_present;
    }
    bool publication_current(const std::string& target, const std::string& revision,
        const std::string& profile, const std::string& platform, const Path& artifact) const {
        const auto* receipt = find(target, revision, profile, platform);
        if (!receipt) return false;
        bool artifact_present = false;
        for (const auto& [source, destination] : receipt->files) {
            artifact_present |= source == artifact;
            if (!regular(destination) || !same_artifact(source, destination)) return false;
        }
        return artifact_present;
    }
    LaunchImage acquire(const std::string& target, const std::string& revision,
        const std::string& profile, const std::string& platform, const Path& artifact) {
        const auto* receipt = find(target, revision, profile, platform);
        if (!receipt || receipt->generation.empty()) return {};
        const auto path = receipt->generation;
        const auto existing = lease_counts.find(path);
        std::optional<Reservation> reservation;
        if (existing == lease_counts.end()) reservation.emplace(path);
        // Validate the actual bytes after excluding competing publication.
        if (!publication_current(target, revision, profile, platform, artifact))
            throw std::runtime_error("The canonical executable or its symbols changed since the verified build; rebuild before launching.");
        if (leases.size() >= max_leases)
            throw std::runtime_error("Too many outstanding Run leases; close old runs before launching again");
        std::string id;
        do { id = std::to_string(random_id()); } while (leases.contains(id));
        auto& count = lease_counts[path];
        try { leases.emplace(id, path); }
        catch (...) { if (!count) lease_counts.erase(path); throw; }
        ++count;
        if (reservation) reservation->retain();
        return {path, std::move(id)};
    }
    bool release(const std::string& id) noexcept {
        const auto lease = leases.find(id);
        if (lease == leases.end()) return false;
        if (auto count = lease_counts.find(lease->second); count != lease_counts.end() && --count->second == 0) {
            std::error_code ec;
            std::filesystem::remove(marker(lease->second), ec);
            lease_counts.erase(count);
        }
        leases.erase(lease);
        return true;
    }
private:
    std::map<std::string, Publication> publications;
};

} // namespace driver::daemon
