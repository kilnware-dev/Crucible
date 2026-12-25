#pragma once

#include <string_view>

namespace core {

enum class Intrinsic {
    None,
    PopulationCount,
    AtomicLoad,
    AtomicStore,
    AtomicExchange,
    AtomicCompareExchange,
    AtomicFetchAdd,
    AtomicFetchSub,
    AtomicFetchAnd,
    AtomicFetchOr,
    AtomicFetchXor,
    AtomicFence
};

inline constexpr std::string_view intrinsic_binding = "\"intrinsic\"";

inline constexpr Intrinsic find_intrinsic(std::string_view name) {
    const auto separator = name.rfind("::");
    if (separator != std::string_view::npos) name.remove_prefix(separator + 2);
    if (name == "population_count" || name == "popcount") return Intrinsic::PopulationCount;
    if (name == "atomic_load") return Intrinsic::AtomicLoad;
    if (name == "atomic_store") return Intrinsic::AtomicStore;
    if (name == "atomic_exchange") return Intrinsic::AtomicExchange;
    if (name == "atomic_compare_exchange") return Intrinsic::AtomicCompareExchange;
    if (name == "atomic_fetch_add") return Intrinsic::AtomicFetchAdd;
    if (name == "atomic_fetch_sub") return Intrinsic::AtomicFetchSub;
    if (name == "atomic_fetch_and") return Intrinsic::AtomicFetchAnd;
    if (name == "atomic_fetch_or") return Intrinsic::AtomicFetchOr;
    if (name == "atomic_fetch_xor") return Intrinsic::AtomicFetchXor;
    if (name == "atomic_fence") return Intrinsic::AtomicFence;
    return Intrinsic::None;
}

} // namespace core
