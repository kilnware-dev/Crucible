#pragma once

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <utility>

// One worker owns a cache. Payloads report retained dynamic storage; the
// budget includes entries and keys. No cache payload may borrow a snapshot.
template<class Value>
class RetainedCache {
public:
    static constexpr std::size_t limit = 32 * 1024 * 1024;

    std::size_t size() const noexcept { return files.size(); }
    std::size_t retained_bytes() const noexcept { return bytes; }
    std::size_t evictions() const noexcept { return evicted; }

    Value* find(const std::filesystem::path& path) {
        auto it = files.find(path);
        if (it == files.end()) return nullptr;
        it->second.last_used = ++clock;
        return &it->second.value;
    }

    // Extract before mutable work: failed or cancelled updates cannot leave
    // an unaccounted larger value or a partially updated cache entry.
    std::optional<Value> take(const std::filesystem::path& path) {
        auto it = files.find(path);
        if (it == files.end()) return std::nullopt;
        std::optional<Value> result(std::move(it->second.value));
        erase(it);
        return result;
    }

    void remove(const std::filesystem::path& path) {
        auto it = files.find(path);
        if (it != files.end()) erase(it);
    }

    void insert(const std::filesystem::path& path, Value value) {
        remove(path);
        // Includes payload capacities and a conservative map node charge.
        const auto key_bytes = path.native().capacity() * sizeof(std::filesystem::path::value_type);
        const auto entry_bytes = sizeof(Entry) + sizeof(std::filesystem::path) + 4 * sizeof(void*);
        const auto payload = value.retained_bytes();
        if (payload > limit || key_bytes > limit - payload ||
            entry_bytes > limit - payload - key_bytes) return;
        const auto retained = payload + key_bytes + entry_bytes;
        while (bytes > limit - retained) {
            auto oldest = std::min_element(files.begin(), files.end(), [](const auto& a, const auto& b) {
                return a.second.last_used < b.second.last_used;
            });
            erase(oldest);
            ++evicted;
        }
        files.emplace(path, Entry{std::move(value), retained, ++clock});
        bytes += retained;
    }

private:
    struct Entry {
        Value value;
        std::size_t bytes;
        std::size_t last_used;
    };
    using Map = std::map<std::filesystem::path, Entry>;
    Map files;
    std::size_t bytes{};
    std::size_t clock{};
    std::size_t evicted{};
    void erase(typename Map::iterator it) {
        bytes -= it->second.bytes;
        files.erase(it);
    }
};
