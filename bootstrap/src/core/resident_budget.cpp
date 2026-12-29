#include "core/resident_budget.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace core {
static std::atomic_size_t retained{};
static constexpr std::uint64_t mib = 1024 * 1024;

static std::size_t host_budget() {
    std::uint64_t total = 0, available = 0;
#ifdef _WIN32
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory)) {
        total = memory.ullTotalPhys;
        available = memory.ullAvailPhys;
    }
#else
    const auto size = sysconf(_SC_PAGESIZE);
    const auto pages = sysconf(_SC_PHYS_PAGES);
    if (size > 0 && pages > 0) total = std::uint64_t(size) * std::uint64_t(pages);
#ifdef _SC_AVPHYS_PAGES
    const auto free_pages = sysconf(_SC_AVPHYS_PAGES);
    if (size > 0 && free_pages > 0) available = std::uint64_t(size) * std::uint64_t(free_pages);
#endif
#endif
    // Preserve the previous combined cap if host memory cannot be queried.
    // Otherwise reserve no more than one sixth of physical RAM, one third of
    // currently available RAM, and 1.5 GiB for these optional retained graphs.
    auto budget = total ? std::min(total / 6, 1536 * mib) : 640 * mib;
    if (available) budget = std::min(budget, available / 3);
    return static_cast<std::size_t>(budget);
}

std::size_t ResidentBudget::limit() {
    static const auto budget = host_budget();
    return budget;
}
std::size_t ResidentBudget::available() {
    const auto used = retained.load(std::memory_order_relaxed);
    return used < limit() ? limit() - used : 0;
}
bool ResidentBudget::acquire(std::size_t bytes, const ReclaimResident& reclaim) {
    if (bytes > limit()) return false;
    const auto attempt = [&] {
        auto used = retained.load(std::memory_order_relaxed);
        while (used <= limit() - bytes) {
            if (retained.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed)) return true;
        }
        return false;
    };
    if (attempt()) return true;
    if (!reclaim) return false;
    reclaim(bytes);
    return attempt();
}
void ResidentBudget::release(std::size_t bytes) {
    retained.fetch_sub(bytes, std::memory_order_relaxed);
}
} // namespace core
