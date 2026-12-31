#pragma once

#include <cstdint>

namespace core {

struct NativeStackRange {
    std::uintptr_t low{}, high{};
};

// Returns the current native thread stack allocation range, or zero when
// unavailable. A reserve boundary is not a guarantee of safe future usage.
NativeStackRange current_native_stack() noexcept;

} // namespace core
