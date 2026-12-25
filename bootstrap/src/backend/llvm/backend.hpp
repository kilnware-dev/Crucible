#pragma once

#include "core/diagnostic.hpp"
#include "intermediate/program.hpp"

#include <chrono>
#include <filesystem>
#include <stop_token>

namespace backend {

enum class ArtifactKind : u08 { executable, object, assembly, llvm_ir, bitcode, static_library, shared_library, library_interface };

struct CompilationTimings {
    std::chrono::nanoseconds llvm_setup{};
    std::chrono::nanoseconds ir_lowering{};
    std::chrono::nanoseconds verification{};
    std::chrono::nanoseconds artifact_emission{};
    std::chrono::nanoseconds linking{};
};

core::Result<void> compile(const intermediate::Program& program, const std::filesystem::path& output,
                           ArtifactKind artifact, const IdentifierTable& identifiers, CompilationTimings& timings,
                           std::stop_token stop = {});

} // namespace backend
