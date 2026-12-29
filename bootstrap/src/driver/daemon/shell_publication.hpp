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

// The workspace mutex owns this state. Published images are immutable, and
// leases survive a client disconnect. A lost lease must not cause deletion
// under a delayed debugger or running process. Bound abandoned output growth
// and fail explicitly instead of guessing that an unreachable client exited.
class PublishedBuilds {
    using Path = std::filesystem::path;
    struct Image {
        Path symbol;
        std::size_t leases{};
        bool retired{};
    };
    static constexpr std::size_t max_generations_per_directory = 256;
    static constexpr std::size_t max_leases = 1024;
    std::map<Path, Image> images;
    std::map<std::string, Path> leases;
    std::set<Path> owned_symbols;
    std::map<Path, Path> canonical_symbols;

    static bool regular(const Path& path) {
        std::error_code ec;
        return std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec)) && !ec;
    }

    static void create_immutable(const Path& source, const Path& destination) {
#ifdef _WIN32
        // NT image sections may prevent removal of another hard link to the
        // same file. Keep the private emitter's scratch files independently
        // reclaimable while this public executable is running.
        std::filesystem::copy_file(source, destination);
#else
        std::error_code ec;
        std::filesystem::create_hard_link(source, destination, ec);
        if (ec) std::filesystem::copy_file(source, destination);
#endif
    }

    void collect() noexcept {
        for (auto it = images.begin(); it != images.end();) {
            if (!it->second.retired || it->second.leases != 0) { ++it; continue; }
            std::error_code ec;
            std::filesystem::remove(it->first, ec);
            if (ec) { ++it; continue; }
            it = images.erase(it);
        }
        for (auto it = owned_symbols.begin(); it != owned_symbols.end();) {
            const bool referenced = std::any_of(images.begin(), images.end(),
                [&](const auto& entry) { return entry.second.symbol == *it; }) ||
                std::any_of(canonical_symbols.begin(), canonical_symbols.end(),
                [&](const auto& entry) { return entry.second == *it; });
            if (referenced) { ++it; continue; }
            std::error_code ec;
            std::filesystem::remove(*it, ec);
            if (ec) { ++it; continue; }
            it = owned_symbols.erase(it);
        }
    }

    void retire(const Path& path) noexcept {
        if (auto image = images.find(path); image != images.end()) image->second.retired = true;
        collect();
    }

public:
    struct Publication {
        std::string revision, profile, platform;
        std::vector<std::pair<Path, Path>> files;
        Path generation;
        Path output;
    };
    struct CreatedImage {
        Path executable;
        Path symbol;
    };

    ~PublishedBuilds() {
        for (auto& [path, image] : images) image.retired = true;
        collect();
    }

    std::optional<CreatedImage> reuse_image(const std::string& target, const std::string& profile,
        const std::string& platform, const Path& source, const Path& private_symbol = {}) const {
        const auto publication = publications.find(target);
        if (publication == publications.end() || publication->second.profile != profile ||
            publication->second.platform != platform || publication->second.generation.empty()) return {};
        const auto image = images.find(publication->second.generation);
        if (image == images.end() || image->second.retired ||
            !same_artifact(source, image->first) ||
            private_symbol.empty() != image->second.symbol.empty()) return {};
        if (!private_symbol.empty() &&
            (private_symbol.filename() != image->second.symbol.filename() ||
                !same_artifact(private_symbol, image->second.symbol))) return {};
        return CreatedImage{image->first, image->second.symbol};
    }

    CreatedImage create_image(const Path& source, const Path& canonical, const Path& private_symbol = {}) {
        collect();
        std::filesystem::create_directories(canonical.parent_path());
        std::size_t count = 0;
        bool orphan_executable = false;
        for (const auto& item : std::filesystem::directory_iterator(canonical.parent_path())) {
            if (!executable_generation_file(item.path())) continue;
            if (++count >= max_generations_per_directory)
                throw std::runtime_error("Too many retained executable generations; close old runs and clean abandoned generated files before building again");
            if (item.path().extension() != ".pdb" && !images.contains(item.path())) orphan_executable = true;
        }
        // A restored image may have the canonical private filename. Use a new
        // generation name instead of overwriting an image of another session.
        Path executable;
        for (int attempt = 0; attempt < 20; ++attempt) {
            executable = canonical.parent_path() / executable_generation_name(random_id(), canonical.extension().string());
            if (!std::filesystem::exists(executable)) break;
            executable.clear();
        }
        if (executable.empty()) throw std::runtime_error("could not allocate executable generation");
        Path symbol;
        bool created_symbol = false, created_executable = false;
        try {
            if (!private_symbol.empty()) {
                if (!regular(private_symbol) || !executable_generation_file(private_symbol))
                    throw std::runtime_error("missing or non-generation debug PDB");
                symbol = canonical.parent_path() / private_symbol.filename();
                if (std::filesystem::exists(symbol)) {
                    if (!regular(symbol) || !same_artifact(private_symbol, symbol))
                        throw std::runtime_error("conflicting immutable debug PDB");
                    // Only adopt a verified restored symbol when no abandoned
                    // executable could still reference it.
                    if (!orphan_executable) owned_symbols.insert(symbol);
                } else {
                    create_immutable(private_symbol, symbol);
                    created_symbol = true;
                    owned_symbols.insert(symbol);
                }
            }
            create_immutable(source, executable);
            created_executable = true;
            images.emplace(executable, Image{symbol});
            return {executable, symbol};
        } catch (...) {
            std::error_code ec;
            if (created_executable) std::filesystem::remove(executable, ec);
            if (created_symbol) { std::filesystem::remove(symbol, ec); owned_symbols.erase(symbol); }
            throw;
        }
    }

    void discard_image(const Path& image) noexcept { retire(image); }

    // Only a successful canonical replacement changes the PDB referenced by
    // that convenience image. While an external launcher has it mapped, the
    // old canonical PDB remains retained as well.
    void mirrored(const Path& canonical, const Path& symbol) {
        canonical_symbols.insert_or_assign(canonical, symbol);
    }

    void forget(const std::string& target) {
        if (auto found = publications.find(target); found != publications.end()) {
            const auto generation = found->second.generation;
            publications.erase(found);
            if (!generation.empty()) retire(generation);
        }
    }
    void record(const std::string& target, Publication receipt) {
        if (auto found = publications.find(target); found != publications.end() &&
            found->second.generation != receipt.generation) forget(target);
        publications.insert_or_assign(target, std::move(receipt));
        collect();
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
            if (!same_artifact(source, destination)) return false;
        }
        return artifact_present;
    }

    LaunchImage acquire(const std::string& target, const std::string& revision,
        const std::string& profile, const std::string& platform, const Path& artifact) {
        const auto* receipt = find(target, revision, profile, platform);
        if (!receipt || receipt->generation.empty() ||
            !publication_present(target, revision, profile, platform, artifact)) return {};
        auto found = images.find(receipt->generation);
        if (found == images.end() || found->second.retired) return {};
        if (leases.size() >= max_leases)
            throw std::runtime_error("Too many outstanding Run leases; close old runs before launching again");
        std::string id;
        do { id = std::to_string(random_id()); } while (leases.contains(id));
        leases.emplace(id, found->first);
        ++found->second.leases;
        return {found->first, std::move(id)};
    }

    bool release(const std::string& id) noexcept {
        const auto lease = leases.find(id);
        if (lease == leases.end()) return false;
        if (auto image = images.find(lease->second); image != images.end() && image->second.leases)
            --image->second.leases;
        leases.erase(lease);
        collect();
        return true;
    }

private:
    std::map<std::string, Publication> publications;
};

} // namespace driver::daemon
