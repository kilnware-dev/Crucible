#pragma once

#include "core/source_span.hpp"
#include <string>
#include <functional>

namespace intermediate {
// A symbolic pointer to a static readonly narrow string object, or null.
// A source identity records ordinary literal provenance; template arguments
// deliberately clear it, making specialization identity content-based.
struct PointerConstant {
    bool null{};
    std::string code_units;
    identifier<frontend::SourceFile> source_file;
    usize source_offset{};
    bool operator==(const PointerConstant&) const = default;
    struct Hash {
        usize operator()(const PointerConstant& p) const noexcept {
            usize h = std::hash<std::string>{}(p.code_units);
            h ^= p.null + (h << 6) + (h >> 2);
            h ^= (p.source_file ? p.source_file.index() + 1 : 0) + (h << 6) + (h >> 2);
            h ^= p.source_offset + (h << 6) + (h >> 2);
            return h;
        }
    };
};
} // namespace intermediate
