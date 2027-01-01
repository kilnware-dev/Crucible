#pragma once

#include "core/identifier.hpp"
#include "core/types.hpp"

namespace frontend {
struct SourceFile;
}

struct SourceSpan {
    usize offset{};
    usize length{};
    identifier<frontend::SourceFile> file{};
    bool operator==(const SourceSpan&) const = default;
};
