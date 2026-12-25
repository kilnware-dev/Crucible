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
    using Symbol = identifier<std::string, u32>;

    std::string_view find(Symbol id) const;
    Symbol intern(std::string_view str);

    usize size() const noexcept { return strings.size(); }
    bool empty() const noexcept { return strings.empty(); }
    usize storage_bytes() const noexcept { return bytes; }

  private:
    std::vector<std::string_view> strings;
    std::unordered_map<std::string_view, Symbol> string_to_id;
    ArenaAllocator allocator;
    usize bytes{};
};
