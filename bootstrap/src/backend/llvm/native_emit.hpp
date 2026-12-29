#pragma once

#include "backend/llvm/backend.hpp"
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

namespace backend {

inline core::Result<void> optimize_native_module(llvm::Module& module, llvm::TargetMachine& machine,
    CompilationTimings& timings, std::stop_token stop) {
    const auto fail = [](std::string message) -> core::Result<void> {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    auto start = std::chrono::steady_clock::now();
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager cgscc;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder passes(&machine);
    passes.registerModuleAnalyses(modules); passes.registerCGSCCAnalyses(cgscc);
    passes.registerFunctionAnalyses(functions); passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops, functions, cgscc, modules);
    auto pipeline = passes.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2);
    pipeline.run(module, modules);
    timings.optimization += std::chrono::steady_clock::now() - start;
    if (stop.stop_requested()) return fail("compilation cancelled");
    start = std::chrono::steady_clock::now();
    const bool invalid = llvm::verifyModule(module, &llvm::errs());
    timings.optimized_verification += std::chrono::steady_clock::now() - start;
    if (invalid) return fail("LLVM rejected optimized IR");
    return {};
}

inline core::Result<void> emit_single_object(llvm::Module& module, llvm::TargetMachine& target_machine,
    ArtifactKind artifact, const std::filesystem::path& object_path, CompilationTimings& timings, std::stop_token stop) {
    const auto fail = [](std::string message) -> core::Result<void> {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    std::error_code object_error{};
    llvm::raw_fd_ostream native_output{object_path.string(), object_error, llvm::sys::fs::OF_None};
    if (object_error) {
        return fail("could not open native artifact output: " + object_error.message());
    }

    const auto codegen_begin = std::chrono::steady_clock::now();
    llvm::legacy::PassManager pipeline{};
    const llvm::CodeGenFileType file_type = artifact == ArtifactKind::assembly
        ? llvm::CodeGenFileType::AssemblyFile : llvm::CodeGenFileType::ObjectFile;
    if (target_machine.addPassesToEmitFile(pipeline, native_output, nullptr, file_type)) {
        return fail("LLVM cannot emit the requested native artifact for this target");
    }

    if (stop.stop_requested()) return fail("compilation cancelled");
    pipeline.run(module);
    timings.native_codegen = std::chrono::steady_clock::now() - codegen_begin;
    const auto output_begin = std::chrono::steady_clock::now();
    native_output.flush();
    if (native_output.has_error()) {
        return fail("failed while writing native artifact");
    }

    native_output.close();
    timings.artifact_output = std::chrono::steady_clock::now() - output_begin;
    return {};
}

} // namespace backend
