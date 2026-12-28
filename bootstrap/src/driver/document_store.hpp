#pragma once

#include <cstdint>
#include <chrono>
#include <limits>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <set>
#include <string>
#include <vector>

namespace driver {
using RevisionID = std::uint64_t;
enum class DocumentOrigin { disk, editor, deleted, missing, directory };

struct DocumentSnapshot {
    std::filesystem::path path;
    DocumentOrigin origin{};
    std::shared_ptr<const std::string> contents;
    RevisionID version{};
    std::set<std::string> directory_extensions;
};

// Called only by the session's serialized writer. Captures each path exactly
// once per request (including negative probes); returned bytes are immutable.
class DocumentStore {
    using Inputs = std::map<std::filesystem::path, DocumentSnapshot>;
    Inputs overlays;
    Inputs previous;
    RevisionID current{};
    RevisionID observed_revision{};
    RevisionID next_document_version{};

    static bool equal(const DocumentSnapshot& a, const DocumentSnapshot& b) {
        return a.origin == b.origin && a.directory_extensions == b.directory_extensions && ((!a.contents && !b.contents) ||
            (a.contents && b.contents && *a.contents == *b.contents));
    }

    static std::filesystem::path canonical(const std::filesystem::path& path) {
        return std::filesystem::weakly_canonical(std::filesystem::absolute(path));
    }

public:
    RevisionID revision() const noexcept { return current; }

    RevisionID reset() {
        overlays.clear();
        previous.clear();
        observed_revision = 0;
        return ++current;
    }

    RevisionID update(const std::filesystem::path& path, std::string contents) {
        auto key = canonical(path);
        DocumentSnapshot input{key, DocumentOrigin::editor,
            std::make_shared<const std::string>(std::move(contents))};
        auto old = overlays.find(key);
        if (old != overlays.end() && equal(input, old->second)) return current;
        input.version = ++next_document_version;
        overlays.insert_or_assign(key, std::move(input));
        return ++current;
    }

    // A deletion tombstone masks a saved file until close_document restores
    // disk authority. This never deletes or overwrites the user's disk file.
    RevisionID remove(const std::filesystem::path& path) {
        auto key = canonical(path);
        auto old = overlays.find(key);
        if (old != overlays.end() && old->second.origin == DocumentOrigin::deleted) return current;
        overlays.insert_or_assign(key, DocumentSnapshot{key, DocumentOrigin::deleted, {}, ++next_document_version});
        return ++current;
    }

    RevisionID close(const std::filesystem::path& path) {
        if (overlays.erase(canonical(path))) ++current;
        return current;
    }

    struct Capture {
        Inputs inputs;
    };

    // A sorted immediate directory listing is a first-class watched input.
    // Observe additions/deletions without compiling unrelated provider files.
    static std::string directory_listing(const std::filesystem::path& path, const std::set<std::string>& extensions = {},
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
        std::size_t max_visited = std::numeric_limits<std::size_t>::max()) {
        std::vector<std::string> entries;
        std::size_t visited{};
        for (const auto& item:std::filesystem::directory_iterator(path)) {
            if (visited++ >= max_visited || std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("source directory verification limit");
            auto name = item.path().filename().generic_string();
            if (name.empty() || name.front() == '.' || item.is_symlink())continue;
            if (item.is_regular_file() && (extensions.empty() || extensions.contains(item.path().extension().string())))entries.push_back("f"+name);
            else if (item.is_directory())entries.push_back("d"+name);
            if (entries.size()>16384)throw std::runtime_error("source directory has too many entries");
        }
        std::sort(entries.begin(), entries.end()); std::string value;
        for (const auto& entry:entries) { value += entry; value += '\0'; }
        return value;
    }
    std::string read_directory(Capture& capture, const std::filesystem::path& key, std::set<std::string> extensions = {}) {
        std::error_code ec;
        const bool exists = std::filesystem::is_directory(key, ec) && !ec;
        if (auto prior = capture.inputs.find(key); prior != capture.inputs.end() && prior->second.origin == DocumentOrigin::directory) {
            if (prior->second.directory_extensions.empty() || extensions.empty()) extensions.clear();
            else extensions.insert(prior->second.directory_extensions.begin(), prior->second.directory_extensions.end());
        }
        auto value = exists ? directory_listing(key, extensions):std::string{};
        DocumentSnapshot snapshot{key, DocumentOrigin::directory, exists ? std::make_shared<const std::string>(value):nullptr};
        snapshot.directory_extensions = std::move(extensions);
        auto old = previous.find(key); if (old != previous.end() && equal(snapshot, old->second))snapshot = old->second; else snapshot.version = ++next_document_version;
        capture.inputs.insert_or_assign(key, std::move(snapshot)); return value;
    }
    std::shared_ptr<const std::string> read(Capture& capture, const std::filesystem::path& key) {
        if (auto found = capture.inputs.find(key); found != capture.inputs.end()) return found->second.contents;
        if (auto overlay = overlays.find(key); overlay != overlays.end()) {
            return capture.inputs.emplace(key, overlay->second).first->second.contents;
        }
        DocumentSnapshot snapshot{key, DocumentOrigin::missing, {}};
        std::error_code ec;
        if (std::filesystem::is_regular_file(key, ec) && !ec) {
            std::ifstream input(key, std::ios::binary);
            if (input) {
                std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
                if (!input.bad()) {
                    snapshot.origin = DocumentOrigin::disk;
                    snapshot.contents = std::make_shared<const std::string>(std::move(contents));
                }
            }
        }
        auto old = previous.find(key);
        if (old != previous.end() && equal(snapshot, old->second)) snapshot = old->second;
        else snapshot.version = ++next_document_version;
        return capture.inputs.emplace(key, std::move(snapshot)).first->second.contents;
    }

    // If no explicit edit already advanced the revision, a changed disk
    // input vector does so. No stale source table/registration survives.
    std::vector<DocumentSnapshot> commit(Capture && capture) {
        bool changed = capture.inputs.size() != previous.size();
        for (const auto& [key, document] : capture.inputs) {
            auto old = previous.find(key);
            if (old == previous.end() || !equal(document, old->second)) changed = true;
        }
        if (changed && observed_revision == current) ++current;
        previous = std::move(capture.inputs);
        observed_revision = current;
        std::vector<DocumentSnapshot> result;
        result.reserve(previous.size());
        for (const auto& [key, document] : previous) result.push_back(document);
        return result;
    }
};
} // namespace driver
