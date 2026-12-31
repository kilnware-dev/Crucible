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
    AtomicFence,
    SourceLocationFile,
    SourceLocationLine,
    SourceLocationColumn,
    SourceLocationFunction,
    AbstractReadBytes,
    AbstractObserveOutput,
    AbstractObserveCString,
    AbstractReadCString,
    AbstractObserveCStringLength,
    AbstractObserveBorrowedValue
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
    if (name == "source_location_file") return Intrinsic::SourceLocationFile;
    if (name == "source_location_line") return Intrinsic::SourceLocationLine;
    if (name == "source_location_column") return Intrinsic::SourceLocationColumn;
    if (name == "source_location_function") return Intrinsic::SourceLocationFunction;
    if (name == "abstract_read_bytes") return Intrinsic::AbstractReadBytes;
    if (name == "abstract_observe_output") return Intrinsic::AbstractObserveOutput;
    if (name == "abstract_observe_cstring") return Intrinsic::AbstractObserveCString;
    if (name == "abstract_read_cstring") return Intrinsic::AbstractReadCString;
    if (name == "abstract_observe_cstring_length") return Intrinsic::AbstractObserveCStringLength;
    if (name == "abstract_observe_borrowed_value") return Intrinsic::AbstractObserveBorrowedValue;
    return Intrinsic::None;
}

inline constexpr bool source_location_intrinsic(Intrinsic operation) {
    return operation == Intrinsic::SourceLocationFile || operation == Intrinsic::SourceLocationLine ||
        operation == Intrinsic::SourceLocationColumn || operation == Intrinsic::SourceLocationFunction;
}

inline constexpr bool abstract_proof_intrinsic(Intrinsic operation) {
    return operation == Intrinsic::AbstractReadBytes || operation == Intrinsic::AbstractObserveOutput ||
        operation == Intrinsic::AbstractObserveCString || operation == Intrinsic::AbstractReadCString ||
        operation == Intrinsic::AbstractObserveCStringLength || operation == Intrinsic::AbstractObserveBorrowedValue;
}

inline constexpr bool source_location_text(Intrinsic operation) {
    return operation == Intrinsic::SourceLocationFile || operation == Intrinsic::SourceLocationFunction;
}

} // namespace core
