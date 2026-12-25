#pragma once

#include "types.hpp"

#include <stdexcept>

template <typename T, typename vnum = u32>
class identifier {
  public:
    identifier() = default;
    identifier(vnum value) : value(value) {}

    bool operator==(const identifier&) const = default;

    struct Hash {
        usize operator()(identifier id) const noexcept { return static_cast<usize>(id.value); }
    };

    explicit operator bool() const noexcept { return value != 0; }

    // Identifier values are one-based so a default constructed value is invalid.
    // This converts a valid identifier to its zero-based container index.
    usize index() const {
        if (value == 0) {
            throw std::logic_error("invalid identifier has no index");
        }
        return static_cast<usize>(value) - 1;
    }

  private:
    vnum value{};
};
