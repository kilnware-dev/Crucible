#include "core/native_stack.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace core {

NativeStackRange current_native_stack() noexcept {
#ifdef _WIN32
    char marker{};
    MEMORY_BASIC_INFORMATION storage{},top{};
    // StackLimit may describe committed pages. VirtualQuery supplies the
    // actual allocation base, including pages that the stack may grow into.
    if (!VirtualQuery(&marker,&storage,sizeof(storage)) ||
        storage.State!=MEM_COMMIT || storage.Type!=MEM_PRIVATE || !storage.AllocationBase) return {};
    ULONG_PTR reported_low{},high{};
    GetCurrentThreadStackLimits(&reported_low,&high);
    const auto probe=reinterpret_cast<std::uintptr_t>(&marker);
    const auto low=reinterpret_cast<std::uintptr_t>(storage.AllocationBase);
    if (!low || low>reported_low || reported_low>probe || probe>=high ||
        !VirtualQuery(reinterpret_cast<const void*>(high-1),&top,sizeof(top)) ||
        top.AllocationBase!=storage.AllocationBase) return {};
    return {low,high};
#else
    return {};
#endif
}

} // namespace core
