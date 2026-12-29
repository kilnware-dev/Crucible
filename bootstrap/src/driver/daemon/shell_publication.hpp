#pragma once

#include "driver/daemon/detail.hpp"
#include <array>
#include <fstream>

namespace driver::daemon {

inline bool same_artifact(const std::filesystem::path& source, const std::filesystem::path& destination) {
    if (!std::filesystem::is_regular_file(source) || !std::filesystem::is_regular_file(destination) ||
        std::filesystem::file_size(source) != std::filesystem::file_size(destination)) return false;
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

// Records exact successful public artifacts for the current editor session.
// No native work is queued merely because an editor became idle.
class PublishedBuilds {
public:
    struct Publication {
        std::string revision, profile, platform;
        std::vector<std::pair<std::filesystem::path, std::filesystem::path>> files;
    };

    void forget(const std::string& target) { publications.erase(target); }
    void record(const std::string& target, Publication receipt) {
        publications.insert_or_assign(target, std::move(receipt));
    }

    bool publication_present(const std::string& target, const std::string& revision,
        const std::string& profile, const std::string& platform,
        const std::filesystem::path& artifact) const {
        const auto found = publications.find(target);
        if (found == publications.end()) return false;
        const auto& receipt = found->second;
        if (receipt.revision != revision || receipt.profile != profile || receipt.platform != platform)
            return false;
        bool artifact_present = false;
        for (const auto& [source, destination] : receipt.files) {
            artifact_present |= source == artifact;
            if (!std::filesystem::is_regular_file(destination)) return false;
        }
        return artifact_present;
    }

    bool publication_current(const std::string& target, const std::string& revision,
        const std::string& profile, const std::string& platform,
        const std::filesystem::path& artifact) const {
        const auto found = publications.find(target);
        if (found == publications.end()) return false;
        const auto& receipt = found->second;
        if (receipt.revision != revision || receipt.profile != profile || receipt.platform != platform)
            return false;
        bool artifact_present = false;
        for (const auto& [source, destination] : receipt.files) {
            artifact_present |= source == artifact;
            if (!same_artifact(source, destination)) return false;
        }
        return artifact_present;
    }

private:
    std::map<std::string, Publication> publications;
};

} // namespace driver::daemon
