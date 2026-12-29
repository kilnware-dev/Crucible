#pragma once

#include <cstddef>
#include <functional>

namespace core {

// A process-wide admission budget for retained semantic and LLVM graphs.
// This limits persistent working sets, not temporary memory during a build.
using ReclaimResident = std::function<void(std::size_t)>;
struct ResidentBudget {
    static std::size_t limit();
    static std::size_t available();
    static bool acquire(std::size_t bytes, const ReclaimResident& reclaim = {});
    static void release(std::size_t bytes);
};

} // namespace core
