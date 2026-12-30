#pragma once

#include "backend/llvm/backend.hpp"
#include "core/resident_budget.hpp"
#include <memory>
#include <span>

namespace llvm { class LLVMContext; class Module; class TargetMachine; class GlobalValue; }

namespace backend {

struct NativeIRState;
struct NativeFragmentRevision {
    u64 base{}, generation{};
    bool exact_dirty_inputs{}, retained_module{};
    std::span<const llvm::GlobalValue* const> dirty;
};

// Private, per-target resident state. Exact projected IR records (with
// full canonical bitcode as a conservative fallback) and native products
// never escape this owner. The workspace serializes access to a target cache.
class NativeBuildCache {
public:
    NativeBuildCache();
    ~NativeBuildCache();
    NativeBuildCache(const NativeBuildCache&) = delete;
    NativeBuildCache& operator=(const NativeBuildCache&) = delete;
    std::size_t last_materialized_units() const;
    std::unique_ptr<NativeIRState> take_lowered_ir();
    void store_lowered_ir(std::unique_ptr<NativeIRState>);
    void clear_resident();
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
    friend core::Result<bool> emit_native_units(NativeBuildCache&, llvm::Module&,
        std::shared_ptr<llvm::LLVMContext>, llvm::TargetMachine&, const std::filesystem::path&,
        CompilationTimings&, std::stop_token, bool, const NativeFragmentRevision*, bool, const core::ReclaimResident&);
};

// False means the canonical module is not safely partitionable; the caller
// must use its original monolithic pipeline. True writes a single archive
// of verified cached/new object members to be linked in whole-archive mode.
core::Result<bool> emit_native_units(NativeBuildCache&, llvm::Module&,
    std::shared_ptr<llvm::LLVMContext>, llvm::TargetMachine&, const std::filesystem::path&,
    CompilationTimings&, std::stop_token, bool optimize = true, const NativeFragmentRevision* = nullptr, bool expand_meta_inline = false,
    const core::ReclaimResident& = {});

core::Result<void> compile_incremental(const intermediate::Program&, const std::filesystem::path&,
    ArtifactKind, const IdentifierTable&, CompilationTimings&, NativeBuildCache&, std::stop_token = {}, const core::ReclaimResident& = {});

// Force the exact validated native payload archives into a proof-enabled link.
core::Result<void> compile_verified_archives(const intermediate::Program&, const std::filesystem::path&,
    ArtifactKind, const IdentifierTable&, CompilationTimings&, NativeBuildCache*, std::stop_token,
    const core::ReclaimResident&, const std::vector<std::filesystem::path>&);

} // namespace backend
