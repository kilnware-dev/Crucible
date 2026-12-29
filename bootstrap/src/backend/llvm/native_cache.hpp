#pragma once

#include "backend/llvm/backend.hpp"
#include <memory>

namespace llvm { class LLVMContext; class Module; class TargetMachine; }

namespace backend {

// Private, per-target resident state. Exact canonical unit bytes are the
// authority; native products (and bounded canonical LLVM contexts) never
// escape this owner. The workspace serializes access to a target cache.
class NativeBuildCache {
public:
    NativeBuildCache();
    ~NativeBuildCache();
    NativeBuildCache(const NativeBuildCache&) = delete;
    NativeBuildCache& operator=(const NativeBuildCache&) = delete;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
    friend core::Result<bool> emit_native_units(NativeBuildCache&, llvm::Module&,
        std::shared_ptr<llvm::LLVMContext>, llvm::TargetMachine&, const std::filesystem::path&,
        CompilationTimings&, std::stop_token);
};

// False means the canonical module is not safely partitionable; the caller
// must use its original monolithic pipeline. True writes a single archive
// of verified cached/new object members to be linked in whole-archive mode.
core::Result<bool> emit_native_units(NativeBuildCache&, llvm::Module&,
    std::shared_ptr<llvm::LLVMContext>, llvm::TargetMachine&, const std::filesystem::path&,
    CompilationTimings&, std::stop_token);

core::Result<void> compile_incremental(const intermediate::Program&, const std::filesystem::path&,
    ArtifactKind, const IdentifierTable&, CompilationTimings&, NativeBuildCache&, std::stop_token = {});

} // namespace backend
