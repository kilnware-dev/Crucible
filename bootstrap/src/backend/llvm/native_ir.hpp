#pragma once

#include "backend/llvm/lowering.hpp"

#include <atomic>
#include <memory>

namespace backend {

// A retained unoptimized LLVM revision, certified by the semantic graph.
// Keep the context, raw module and lowered declaration indexes together;
// optimized/materialized work never mutates this state. Taking the state
// for an edit is exclusive, and a failed/cancelled update discards it.
struct NativeIRState {
    std::shared_ptr<llvm::LLVMContext> context;
    std::unique_ptr<llvm::Module> module;
    RetainedLoweringState lowering;
    u64 generation{};
    std::size_t replays{}, charge{};

    NativeIRState() = default;
    NativeIRState(const NativeIRState&) = delete;
    NativeIRState& operator=(const NativeIRState&) = delete;
    ~NativeIRState() { retained.fetch_sub(charge, std::memory_order_relaxed); }

    bool reserve(const intermediate::Program& program) {
        // Conservative working-set estimate plus a periodic full refresh
        // bounds retained LLVM contexts across independent workspace targets.
        std::size_t needed = 0;
        const auto add = [&](std::size_t bytes) {
            if (bytes > project_limit - needed) return false;
            needed += bytes;
            return true;
        };
        for (const auto& type : program.classes) {
            if (!add(512) || type.fields.size() > (project_limit - needed) / 64 ||
                !add(type.fields.size() * 64)) return false;
        }
        for (const auto& function : program.functions) {
            if (!add(1024)) return false;
            for (const auto& block : function.blocks) {
                if (!add(192)) return false;
                for (const auto& op : block.instructions) {
                    if (!add(192) || op.arguments.size() > (project_limit - needed) / 32 ||
                        !add(op.arguments.size() * 32) || !add(op.string_literal.size()) ||
                        (op.pointer_constant && !add(op.pointer_constant->code_units.size())))
                        return false;
                }
            }
        }
        if (needed <= charge) return true;
        const auto increase = needed - charge;
        const auto prior = retained.fetch_add(increase, std::memory_order_relaxed);
        if (prior + increase > aggregate_limit) {
            retained.fetch_sub(increase, std::memory_order_relaxed);
            return false;
        }
        charge = needed;
        return true;
    }

    static constexpr std::size_t replay_limit = 64;
private:
    static constexpr std::size_t project_limit = 128 * 1024 * 1024;
    static constexpr std::size_t aggregate_limit = 256 * 1024 * 1024;
    inline static std::atomic_size_t retained{};
};

} // namespace backend
