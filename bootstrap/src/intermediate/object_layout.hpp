#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace intermediate {
// Allocated representation from the selected native target, not a semantic
// identity. Indexed by the program's semantic class identity.
struct ObjectLayout {
    std::uint64_t bytes{};
    std::uint64_t alignment{};
    std::vector<std::uint64_t> field_offsets;
};
using ObjectLayouts = std::vector<std::optional<ObjectLayout>>;
} // namespace intermediate
