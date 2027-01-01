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
    AbstractRequireOutput,
    AbstractObserveCString,
    AbstractReadCString,
    AbstractRequireNonretainingCStringRead,
    AbstractRequireSystemArrowQuery,
    AbstractRequireThreadDpiContext,
    AbstractRequireNonretainingFill,
    AbstractRequireNonretainingUtf8Conversion,
    AbstractRequireDefaultAlignedCrtAllocation,
    AbstractRequireDefaultAlignedCrtRelease,
    AbstractObserveCStringLength,
    AbstractObserveBorrowedValue,
    AbstractAcquireScalarResource,
    AbstractRequireScalarResource,
    AbstractReleaseScalarResource,
    AbstractAccessScalarResource,
    AbstractRequireWritableBytes,
    AbstractObserveByteOutput,
    AbstractRequireOutputCount,
    AbstractObserveTransferCount,
    AbstractObserveSynchronousHandle,
    AbstractObserveSynchronousInputHandle,
    AbstractRequireSynchronousHandle,
    AbstractRequireScopedSynchronousIo,
    AbstractObserveScalarRange,
    AbstractReadElements,
    AbstractRequireWritableElements,
    AbstractObserveElementOutput,
    AbstractThreadSpawn,
    AbstractThreadJoin,
    AbstractThreadClose,
    AbstractObserveCopy,
    AbstractObserveFill,
    AbstractObserveCompare,
    AbstractObserveTermination,
    AbstractAcquireHandle,
    AbstractReleaseHandle,
    AbstractObserveBorrowedHandle,
    AbstractObservePointerRepresentation,
    AbstractRequireHandleUse,
    AbstractRequireOwnedHandleOutput,
    AbstractObserveOwnedHandleOutput,
    AbstractRequireOpaqueStorage,
    AbstractObserveOpaqueStorage,
    AbstractRequireOpaqueLifetime,
    AbstractRequireOpaqueRetainedHandle,
    AbstractRequireNativeRecord,
    AbstractObserveOpaqueEnd,
    AbstractRequireHandleArray,
    AbstractObserveOpaqueHandleArray,
    AbstractReadTerminatedElements,
    AbstractRequireWritableTerminatedElements,
    AbstractObserveTerminatedMutation,
    AbstractWaitAddress,
    AbstractNotifyAddress,
    AssociateMutex,
    AcquirePermission,
    AbstractWaitHandle,
    AbstractCurrentThreadId,
    AbstractObserveNonalertableSleep,
    AbstractRequireModuleIsolation,
    AbstractAcquireModuleLease,
    AbstractRequireModuleLease,
    AbstractObserveModuleRelease,
    AbstractRequireWindowClassRegistration,
    AbstractObserveWindowClassRegistration,
    AbstractRequireWindowClassUse,
    AbstractObserveWindowClassRelease,
    AbstractRequireIsolatedWindowQueueSeed,
    AbstractObserveIsolatedWindowQueueSeed,
    AbstractRequireWindowCreation,
    AbstractObserveWindowCreation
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
    if (name == "abstract_require_output") return Intrinsic::AbstractRequireOutput;
    if (name == "abstract_observe_cstring") return Intrinsic::AbstractObserveCString;
    if (name == "abstract_read_cstring") return Intrinsic::AbstractReadCString;
    if (name == "__abstract_require_nonretaining_cstring_read") return Intrinsic::AbstractRequireNonretainingCStringRead;
    if (name == "__abstract_require_system_arrow_query") return Intrinsic::AbstractRequireSystemArrowQuery;
    if (name == "__abstract_require_thread_dpi_context") return Intrinsic::AbstractRequireThreadDpiContext;
    if (name == "__abstract_require_nonretaining_fill") return Intrinsic::AbstractRequireNonretainingFill;
    if (name == "__abstract_require_nonretaining_utf8_conversion") return Intrinsic::AbstractRequireNonretainingUtf8Conversion;
    if (name == "__abstract_require_default_aligned_crt_allocation") return Intrinsic::AbstractRequireDefaultAlignedCrtAllocation;
    if (name == "__abstract_require_default_aligned_crt_release") return Intrinsic::AbstractRequireDefaultAlignedCrtRelease;
    if (name == "abstract_observe_cstring_length") return Intrinsic::AbstractObserveCStringLength;
    if (name == "abstract_observe_borrowed_value") return Intrinsic::AbstractObserveBorrowedValue;
    if (name == "abstract_acquire_scalar_resource") return Intrinsic::AbstractAcquireScalarResource;
    if (name == "abstract_require_scalar_resource") return Intrinsic::AbstractRequireScalarResource;
    if (name == "abstract_release_scalar_resource") return Intrinsic::AbstractReleaseScalarResource;
    if (name == "abstract_access_scalar_resource") return Intrinsic::AbstractAccessScalarResource;
    if (name == "abstract_require_writable_bytes") return Intrinsic::AbstractRequireWritableBytes;
    if (name == "abstract_observe_byte_output") return Intrinsic::AbstractObserveByteOutput;
    if (name == "abstract_require_output_count") return Intrinsic::AbstractRequireOutputCount;
    if (name == "abstract_observe_transfer_count") return Intrinsic::AbstractObserveTransferCount;
    if (name == "abstract_observe_synchronous_handle") return Intrinsic::AbstractObserveSynchronousHandle;
    if (name == "abstract_observe_synchronous_input_handle") return Intrinsic::AbstractObserveSynchronousInputHandle;
    if (name == "abstract_require_synchronous_handle") return Intrinsic::AbstractRequireSynchronousHandle;
    if (name == "abstract_require_scoped_synchronous_io") return Intrinsic::AbstractRequireScopedSynchronousIo;
    if (name == "abstract_observe_scalar_range") return Intrinsic::AbstractObserveScalarRange;
    if (name == "abstract_read_elements") return Intrinsic::AbstractReadElements;
    if (name == "abstract_require_writable_elements") return Intrinsic::AbstractRequireWritableElements;
    if (name == "abstract_observe_element_output") return Intrinsic::AbstractObserveElementOutput;
    if (name == "abstract_thread_spawn") return Intrinsic::AbstractThreadSpawn;
    if (name == "abstract_thread_join") return Intrinsic::AbstractThreadJoin;
    if (name == "abstract_thread_close") return Intrinsic::AbstractThreadClose;
    if (name == "abstract_observe_copy") return Intrinsic::AbstractObserveCopy;
    if (name == "abstract_observe_fill") return Intrinsic::AbstractObserveFill;
    if (name == "abstract_observe_compare") return Intrinsic::AbstractObserveCompare;
    if (name == "abstract_observe_termination") return Intrinsic::AbstractObserveTermination;
    if (name == "abstract_acquire_handle") return Intrinsic::AbstractAcquireHandle;
    if (name == "abstract_release_handle") return Intrinsic::AbstractReleaseHandle;
    if (name == "abstract_observe_borrowed_handle") return Intrinsic::AbstractObserveBorrowedHandle;
    if (name == "abstract_observe_pointer_representation") return Intrinsic::AbstractObservePointerRepresentation;
    if (name == "abstract_require_handle_use") return Intrinsic::AbstractRequireHandleUse;
    if (name == "abstract_require_owned_handle_output") return Intrinsic::AbstractRequireOwnedHandleOutput;
    if (name == "abstract_observe_owned_handle_output") return Intrinsic::AbstractObserveOwnedHandleOutput;
    if (name == "abstract_require_opaque_storage") return Intrinsic::AbstractRequireOpaqueStorage;
    if (name == "abstract_observe_opaque_storage") return Intrinsic::AbstractObserveOpaqueStorage;
    if (name == "abstract_require_opaque_retained_handle") return Intrinsic::AbstractRequireOpaqueRetainedHandle;
    if (name == "abstract_require_native_record") return Intrinsic::AbstractRequireNativeRecord;
    if (name == "abstract_require_opaque_lifetime") return Intrinsic::AbstractRequireOpaqueLifetime;
    if (name == "abstract_observe_opaque_end") return Intrinsic::AbstractObserveOpaqueEnd;
    if (name == "abstract_require_handle_array") return Intrinsic::AbstractRequireHandleArray;
    if (name == "abstract_observe_opaque_handle_array") return Intrinsic::AbstractObserveOpaqueHandleArray;
    if (name == "abstract_read_terminated_elements") return Intrinsic::AbstractReadTerminatedElements;
    if (name == "abstract_require_writable_terminated_elements") return Intrinsic::AbstractRequireWritableTerminatedElements;
    if (name == "abstract_observe_terminated_mutation") return Intrinsic::AbstractObserveTerminatedMutation;
    if (name == "abstract_wait_address") return Intrinsic::AbstractWaitAddress;
    if (name == "abstract_notify_address") return Intrinsic::AbstractNotifyAddress;
    if (name == "associate_mutex") return Intrinsic::AssociateMutex;
    if (name == "acquire_permission") return Intrinsic::AcquirePermission;
    if (name == "abstract_wait_handle") return Intrinsic::AbstractWaitHandle;
    if (name == "abstract_current_thread_id") return Intrinsic::AbstractCurrentThreadId;
    if (name == "abstract_observe_nonalertable_sleep") return Intrinsic::AbstractObserveNonalertableSleep;
    if (name == "abstract_require_module_isolation") return Intrinsic::AbstractRequireModuleIsolation;
    if (name == "abstract_acquire_module_lease") return Intrinsic::AbstractAcquireModuleLease;
    if (name == "abstract_require_module_lease") return Intrinsic::AbstractRequireModuleLease;
    if (name == "abstract_observe_module_release") return Intrinsic::AbstractObserveModuleRelease;
    if (name == "__abstract_require_window_class_registration") return Intrinsic::AbstractRequireWindowClassRegistration;
    if (name == "__abstract_observe_window_class_registration") return Intrinsic::AbstractObserveWindowClassRegistration;
    if (name == "__abstract_require_window_class_use") return Intrinsic::AbstractRequireWindowClassUse;
    if (name == "__abstract_observe_window_class_release") return Intrinsic::AbstractObserveWindowClassRelease;
    if (name == "__abstract_require_isolated_window_queue_seed") return Intrinsic::AbstractRequireIsolatedWindowQueueSeed;
    if (name == "__abstract_observe_isolated_window_queue_seed") return Intrinsic::AbstractObserveIsolatedWindowQueueSeed;
    if (name == "__abstract_require_window_creation") return Intrinsic::AbstractRequireWindowCreation;
    if (name == "__abstract_observe_window_creation") return Intrinsic::AbstractObserveWindowCreation;
    return Intrinsic::None;
}

inline constexpr bool source_location_intrinsic(Intrinsic operation) {
    return operation == Intrinsic::SourceLocationFile || operation == Intrinsic::SourceLocationLine ||
        operation == Intrinsic::SourceLocationColumn || operation == Intrinsic::SourceLocationFunction;
}

inline constexpr bool abstract_thread_intrinsic(Intrinsic operation) {
    return operation == Intrinsic::AbstractThreadSpawn || operation == Intrinsic::AbstractThreadJoin ||
        operation == Intrinsic::AbstractThreadClose || operation == Intrinsic::AbstractAcquireHandle || operation == Intrinsic::AbstractReleaseHandle ||
        operation == Intrinsic::AbstractWaitHandle;
}
inline constexpr bool abstract_address_intrinsic(Intrinsic operation) {
    return operation == Intrinsic::AbstractWaitAddress || operation == Intrinsic::AbstractNotifyAddress;
}
inline constexpr bool checked_proof_intrinsic(Intrinsic operation) {
    return operation == Intrinsic::AssociateMutex || operation == Intrinsic::AcquirePermission;
}
inline constexpr bool abstract_module_intrinsic(Intrinsic operation) {
    return operation == Intrinsic::AbstractRequireModuleIsolation || operation == Intrinsic::AbstractAcquireModuleLease ||
        operation == Intrinsic::AbstractRequireModuleLease || operation == Intrinsic::AbstractObserveModuleRelease;
}
inline constexpr bool abstract_window_class_intrinsic(Intrinsic operation) {
    return operation == Intrinsic::AbstractRequireWindowClassRegistration || operation == Intrinsic::AbstractObserveWindowClassRegistration ||
        operation == Intrinsic::AbstractRequireWindowClassUse || operation == Intrinsic::AbstractObserveWindowClassRelease ||
        operation == Intrinsic::AbstractRequireIsolatedWindowQueueSeed || operation == Intrinsic::AbstractObserveIsolatedWindowQueueSeed ||
        operation == Intrinsic::AbstractRequireWindowCreation || operation == Intrinsic::AbstractObserveWindowCreation;
}
inline constexpr bool abstract_proof_intrinsic(Intrinsic operation) {
    return operation == Intrinsic::AbstractReadBytes || operation == Intrinsic::AbstractObserveOutput ||
        operation == Intrinsic::AbstractRequireOutput ||
        operation == Intrinsic::AbstractObserveCString || operation == Intrinsic::AbstractReadCString ||
        operation == Intrinsic::AbstractRequireNonretainingCStringRead || operation == Intrinsic::AbstractRequireNonretainingUtf8Conversion ||
        operation == Intrinsic::AbstractRequireNonretainingFill || operation == Intrinsic::AbstractRequireSystemArrowQuery || operation == Intrinsic::AbstractRequireThreadDpiContext ||
        operation == Intrinsic::AbstractRequireDefaultAlignedCrtAllocation || operation == Intrinsic::AbstractRequireDefaultAlignedCrtRelease ||
        operation == Intrinsic::AbstractObserveCStringLength || operation == Intrinsic::AbstractObserveBorrowedValue ||
        operation == Intrinsic::AbstractAcquireScalarResource || operation == Intrinsic::AbstractRequireScalarResource ||
        operation == Intrinsic::AbstractReleaseScalarResource || operation == Intrinsic::AbstractAccessScalarResource ||
        operation == Intrinsic::AbstractRequireWritableBytes || operation == Intrinsic::AbstractObserveByteOutput ||
        operation == Intrinsic::AbstractRequireOutputCount || operation == Intrinsic::AbstractObserveTransferCount ||
        operation == Intrinsic::AbstractObserveSynchronousHandle || operation == Intrinsic::AbstractObserveSynchronousInputHandle ||
        operation == Intrinsic::AbstractRequireSynchronousHandle || operation == Intrinsic::AbstractRequireScopedSynchronousIo ||
        operation == Intrinsic::AbstractObserveScalarRange ||
        operation == Intrinsic::AbstractReadElements || operation == Intrinsic::AbstractRequireWritableElements ||
        operation == Intrinsic::AbstractObserveElementOutput ||
        operation == Intrinsic::AbstractObserveBorrowedHandle || operation == Intrinsic::AbstractObservePointerRepresentation ||
        operation == Intrinsic::AbstractRequireHandleUse || operation == Intrinsic::AbstractRequireOwnedHandleOutput ||
        operation == Intrinsic::AbstractObserveOwnedHandleOutput || operation == Intrinsic::AbstractRequireOpaqueStorage ||
        operation == Intrinsic::AbstractObserveOpaqueStorage || operation == Intrinsic::AbstractRequireOpaqueLifetime ||
        operation == Intrinsic::AbstractRequireOpaqueRetainedHandle || operation == Intrinsic::AbstractRequireNativeRecord ||
        operation == Intrinsic::AbstractObserveOpaqueEnd || operation == Intrinsic::AbstractRequireHandleArray ||
        operation == Intrinsic::AbstractObserveOpaqueHandleArray ||
        abstract_thread_intrinsic(operation) ||
        operation == Intrinsic::AbstractObserveCopy ||
        operation == Intrinsic::AbstractObserveFill || operation == Intrinsic::AbstractObserveCompare ||
        operation == Intrinsic::AbstractObserveTermination ||
        operation == Intrinsic::AbstractReadTerminatedElements ||
        operation == Intrinsic::AbstractRequireWritableTerminatedElements || operation == Intrinsic::AbstractObserveTerminatedMutation ||
        abstract_address_intrinsic(operation) || abstract_module_intrinsic(operation) || abstract_window_class_intrinsic(operation) ||
        operation == Intrinsic::AbstractCurrentThreadId || operation == Intrinsic::AbstractObserveNonalertableSleep;
}

inline constexpr bool source_location_text(Intrinsic operation) {
    return operation == Intrinsic::SourceLocationFile || operation == Intrinsic::SourceLocationFunction;
}

} // namespace core
