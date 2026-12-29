#pragma once

#include "arena_allocator.hpp"
#include "identifier.hpp"
#include "types.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class IdentifierTable {
  public:
    IdentifierTable() = default;
    explicit IdentifierTable(usize arena_block_size) : allocator(arena_block_size) {}
    using Symbol = identifier<std::string, u32>;

    std::string_view find(Symbol id) const;
    Symbol intern(std::string_view str);

    usize size() const noexcept { return strings.size(); }
    bool empty() const noexcept { return strings.empty(); }
    usize storage_bytes() const noexcept { return bytes; }
    usize retained_bytes() const noexcept {
        return allocator.retained_bytes() + strings.capacity() * sizeof(std::string_view) +
            string_to_id.bucket_count() * sizeof(void*) +
            string_to_id.size() * (sizeof(decltype(string_to_id)::value_type) + 2 * sizeof(void*));
    }

  private:
    std::vector<std::string_view> strings;
    std::unordered_map<std::string_view, Symbol> string_to_id;
    ArenaAllocator allocator;
    usize bytes{};
};
