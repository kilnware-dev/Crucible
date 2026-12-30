#pragma once

#include "core/diagnostic.hpp"
#include "intermediate/program.hpp"
#include "intermediate/object_layout.hpp"

#include <chrono>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>

namespace backend {

enum class ArtifactKind : u08 { executable, object, assembly, llvm_ir, bitcode, static_library, shared_library, library_interface };

struct CompilationTimings {
    std::chrono::nanoseconds llvm_setup{};
    std::chrono::nanoseconds ir_lowering{};
    std::chrono::nanoseconds verification{};
    std::chrono::nanoseconds artifact_emission{};
    std::chrono::nanoseconds foreign_frontend{};
    std::chrono::nanoseconds optimization{};
    std::chrono::nanoseconds optimized_verification{};
    std::chrono::nanoseconds native_codegen{};
    std::chrono::nanoseconds native_partition{};
    std::chrono::nanoseconds native_archive{}, native_worker_wall{};
    usize native_units_total{}, native_units_reused{}, native_units_compiled{}, native_workers{};
    usize native_units_materialized{}, native_replayed_bodies{};
    usize native_retained_ir_bytes{}, native_retained_fragment_bytes{};
    bool native_projection_used{};
    std::string native_fallback;
    std::chrono::nanoseconds artifact_output{};
    std::chrono::nanoseconds integer_runtime_emission{};
    std::chrono::nanoseconds linking{};
};

core::Result<intermediate::TargetLayout> describe_target_layout(std::string_view spelling);
core::Result<intermediate::ObjectLayouts> describe_object_layouts(const intermediate::Program&,const IdentifierTable&);
// First path is the explicit host linker, followed by ordered target CRT,
// libc inputs and loader. Resolution never searches host library paths.
core::Result<std::vector<std::filesystem::path>> linux_link_inputs(const intermediate::LinuxLinkSettings& settings);

core::Result<void> compile(const intermediate::Program& program, const std::filesystem::path& output,
                           ArtifactKind artifact, const IdentifierTable& identifiers, CompilationTimings& timings,
                           std::stop_token stop = {});

} // namespace backend
