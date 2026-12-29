#pragma once

#include "frontend/parser/parser.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace driver {

// Syntax nodes are indexed within the owning tree, and their source positions
// are token offsets. They carry no SourceFile or semantic/interner identity.
class ParseCache {
public:
    using Result = std::shared_ptr<const frontend::parse_result>;

    explicit ParseCache(std::size_t byte_limit = 32 * 1024 * 1024,
                        std::size_t entry_limit = 128)
        : byte_limit_(byte_limit), entry_limit_(entry_limit) {}

    std::size_t size() const noexcept { return files_.size(); }
    std::size_t retained_bytes() const noexcept { return bytes_; }
    std::size_t evictions() const noexcept { return evictions_; }

    void retain_paths(const std::set<std::filesystem::path>& paths) {
        for (auto it = files_.begin(); it != files_.end();) {
            if (!paths.contains(it->first)) it = erase(it);
            else ++it;
        }
    }

    Result find(const std::filesystem::path& path, std::string_view contents) {
        auto it = files_.find(path);
        if (it == files_.end()) return {};
        if (it->second.contents != contents) {
            erase(it);
            return {};
        }
        return it->second.parsed;
    }

    // Preserve current unchanged entries when a scan is larger than the
    // budget. Evicting a hit to admit every sequential miss thrashes the cache.
    bool remember(const std::filesystem::path& path, std::string_view contents, Result parsed) {
        if (auto old = files_.find(path); old != files_.end()) erase(old);
        if (!parsed || parsed->roots.empty() || parsed->failure || files_.size() >= entry_limit_) return false;
        Entry entry{std::string(contents), std::move(parsed), 0};
        const auto& tree = entry.parsed->tree;
        // Account for cache-owned payload capacities, rather than total RSS.
        // Borrowers may temporarily retain an evicted immutable result.
        entry.bytes = sizeof(Entry) + sizeof(frontend::parse_result)
            + path.native().size() * sizeof(std::filesystem::path::value_type)
            + entry.contents.capacity() + 1
            + tree.nodes.capacity() * sizeof(frontend::syntax_node)
            + tree.edges.capacity() * sizeof(frontend::syntax_node::ID)
            + tree.split_positions.capacity() * sizeof(frontend::split_position)
            + tree.warning_suppressions.capacity() * sizeof(frontend::syntax_tree::WarningSuppression)
            + tree.attributes.capacity() * sizeof(frontend::syntax_tree::Attribute)
            + entry.parsed->roots.capacity() * sizeof(frontend::syntax_node::ID);
        if (entry.bytes > byte_limit_ - bytes_) return false;
        const auto charged = entry.bytes;
        files_.emplace(path, std::move(entry));
        bytes_ += charged;
        return true;
    }

private:
    struct Entry {
        std::string contents;
        Result parsed;
        std::size_t bytes{};
    };
    using Files = std::map<std::filesystem::path, Entry>;
    Files::iterator erase(Files::iterator it) {
        bytes_ -= it->second.bytes;
        ++evictions_;
        return files_.erase(it);
    }

    Files files_;
    std::size_t bytes_{};
    std::size_t evictions_{};
    std::size_t byte_limit_, entry_limit_;
};

} // namespace driver
