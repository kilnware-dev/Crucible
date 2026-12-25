#include "identifier_table.hpp"

#include <cstring>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

std::string_view IdentifierTable::find(Symbol id) const {
    if (!id) {
        return {};
    }

    const usize string_index = id.index();
    if (string_index >= strings.size()) {
        throw std::out_of_range("invalid string interner symbol");
    }
    return strings[string_index];
}

IdentifierTable::Symbol IdentifierTable::intern(std::string_view str) {
    const std::unordered_map<std::string_view, Symbol>::iterator existing = string_to_id.find(str);
    if (existing != string_to_id.end()) {
        return existing->second;
    }

    if (strings.size() >= std::numeric_limits<u32>::max()) {
        throw std::length_error("string interner exhausted its symbol space");
    }
    if (str.size() == std::numeric_limits<usize>::max()) {
        throw std::length_error("string is too large to intern");
    }

    char* storage = static_cast<char*>(allocator.malloc(str.size() + 1, alignof(char)));
    if (!str.empty()) {
        std::memcpy(storage, str.data(), str.size());
    }
    storage[str.size()] = '\0';

    const std::string_view owned(storage, str.size());
    const Symbol symbol(static_cast<u32>(strings.size() + 1));
    const std::pair<std::unordered_map<std::string_view, Symbol>::iterator, bool> insertion = string_to_id.emplace(owned, symbol);
    if (!insertion.second) {
        return insertion.first->second;
    }

    try {
        strings.push_back(owned);
    } catch (...) {
        string_to_id.erase(insertion.first);
        throw;
    }
    bytes += str.size() + 1;
    return symbol;
}
