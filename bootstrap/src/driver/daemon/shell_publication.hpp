#pragma once

#include "driver/daemon/detail.hpp"
#include <fstream>

namespace driver::daemon {

inline bool same_artifact(const std::filesystem::path& source, const std::filesystem::path& destination) {
    if (!std::filesystem::is_regular_file(source) || !std::filesystem::is_regular_file(destination) ||
        std::filesystem::file_size(source) != std::filesystem::file_size(destination)) return false;
    std::ifstream a(source, std::ios::binary), b(destination, std::ios::binary);
    return a && b && std::equal(std::istreambuf_iterator<char>(a), std::istreambuf_iterator<char>(),
                                std::istreambuf_iterator<char>(b), std::istreambuf_iterator<char>());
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
