#include "backend/llvm/backend.hpp"
#include "backend/llvm/process.hpp"
#include "backend/llvm/archive.hpp"
#include "backend/llvm/foreign.hpp"
#include "backend/llvm/static_entry.hpp"
#include "backend/llvm/lowering.hpp"
#include "backend/llvm/native_cache.hpp"
#include "backend/llvm/native_ir.hpp"
#include "backend/llvm/native_emit.hpp"
#include "backend/llvm/integer_runtime.hpp"
#include "backend/llvm/debug_view.hpp"
#include "frontend/library/interface.hpp"
#include "intermediate/native_symbol.hpp"
#include "core/native_target.hpp"

#if defined(CRUCIBLE_HAS_COFF_LINKER)
#include <lld/Common/Driver.h>
#include <llvm/AsmParser/Parser.h>
#include <llvm/Support/SourceMgr.h>
LLD_HAS_DRIVER(coff);
#endif

#include <llvm/ADT/SmallVector.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Transforms/IPO/AlwaysInliner.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <vector>
#include <unordered_set>

namespace backend {

// LLVM 21 moved target registry and module interfaces from text to Triple.
static decltype(auto) llvm_target_triple(const llvm::Triple& triple) {
#if LLVM_VERSION_MAJOR < 21
    return triple.str();
#else
    return (triple);
#endif
}

static core::Result<std::unique_ptr<llvm::TargetMachine>> target_machine_for(const llvm::Triple& triple,
    std::string_view optimization) {
    const auto fail = [](std::string message) -> core::Result<std::unique_ptr<llvm::TargetMachine>> {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    if (!core::supported_target_triple(triple)) return fail("unsupported target triple: " + triple.str());
    // Independent semantic sessions may query a target layout while the
    // native worker is emitting. LLVM target registration mutates global
    // registries; guard first initialization before either reader uses them.
    static const bool target_initialized = [] {
        bool failed = llvm::InitializeNativeTarget();
        failed |= llvm::InitializeNativeTargetAsmPrinter();
        failed |= llvm::InitializeNativeTargetAsmParser();
        return !failed;
    }();
    if (!target_initialized) return fail("could not initialize LLVM native target");
    std::string target_error;
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(llvm_target_triple(triple), target_error);
    if (!target) return fail("could not find LLVM target: " + target_error);
    llvm::TargetOptions options{};
    const auto cpu = core::native_target_matches(triple) ? llvm::sys::getHostCPUName() : llvm::StringRef{"generic"};
    std::unique_ptr<llvm::TargetMachine> machine{
        target->createTargetMachine(llvm_target_triple(triple), cpu, "", options, llvm::Reloc::PIC_, std::nullopt,
            optimization == "O0" ? llvm::CodeGenOptLevel::None : llvm::CodeGenOptLevel::Default)};
    if (!machine) return fail("could not create an LLVM target machine");
    return std::move(machine);
}

core::Result<intermediate::TargetLayout> describe_target_layout(std::string_view spelling) {
    auto machine = target_machine_for(core::resolve_target_triple(spelling), "O0");
    if (!machine) return std::unexpected(machine.error());
    const auto layout = (*machine)->createDataLayout();
    llvm::LLVMContext context;
    return intermediate::TargetLayout{
        layout.getPointerSize(), layout.getPointerABIAlignment(0).value(),
        layout.getABITypeAlign(llvm::Type::getInt128Ty(context)).value()};
}

core::Result<intermediate::ObjectLayouts> describe_object_layouts(const intermediate::Program& program,const IdentifierTable& ids) {
    const auto triple=core::resolve_target_triple(program.target_triple);
    auto machine=target_machine_for(triple,"O0");
    if (!machine) return std::unexpected(machine.error());
    llvm::LLVMContext context;
    llvm::Module module("cinnabar.proof.layout",context);
    module.setTargetTriple(llvm_target_triple(triple));
    module.setDataLayout((*machine)->createDataLayout());
    return llvm_lowerer(program,module,context,ids).object_layouts();
}

// This deliberately supports only an explicitly provisioned glibc startup
// and libc, and never invokes the host compiler driver or searches its libs.
core::Result<std::vector<std::filesystem::path>> linux_link_inputs(const intermediate::LinuxLinkSettings& settings) {
    const auto fail = [](std::string message) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    std::error_code ec;
    if (!std::filesystem::is_regular_file(settings.linker, ec))
        return fail("configured Linux linker does not exist: " + settings.linker.string());
    const auto root = std::filesystem::canonical(settings.sysroot, ec);
    if (ec || !std::filesystem::is_directory(root, ec))
        return fail("configured Linux sysroot is not a directory: " + settings.sysroot.string());

    // Interpret target paths using Linux spelling even on a Windows bootstrap.
    const auto target_file = [&](std::string_view spelling) -> core::Result<std::filesystem::path> {
        if (spelling.empty() || spelling.front() != '/' || spelling.find_first_of("\\:") != std::string_view::npos ||
            spelling.find('\0') != std::string_view::npos)
            return fail("Linux CRT and loader paths must be absolute target paths");
        const auto relative = std::filesystem::u8path(spelling.substr(1));
        if (relative.empty() || relative.has_root_path())
            return fail("invalid Linux target path");
        for (const auto& part : relative) if (part == "..")
            return fail("Linux target path cannot escape its sysroot");
        std::error_code error;
        const auto path = std::filesystem::canonical(root / relative, error);
        const auto confined = path.lexically_relative(root);
        if (error || confined.empty() || confined.has_root_path() || *confined.begin() == ".." ||
            !std::filesystem::is_regular_file(path, error))
            return fail("missing or non-confined Linux sysroot file: " + std::string(spelling));
        return path;
    };
    std::vector<std::filesystem::path> files{settings.linker};
    for (const auto* name : {"crt1.o", "crti.o", "libc.so.6", "libc_nonshared.a", "crtn.o"}) {
        auto file = target_file(settings.crt_directory + "/" + name);
        if (!file) return std::unexpected(file.error());
        files.push_back(std::move(*file));
    }
    auto loader = target_file(settings.dynamic_linker);
    if (!loader) return std::unexpected(loader.error());
    files.push_back(std::move(*loader));
    return files;
}

static core::Result<void> link_linux_executable(const intermediate::LinuxLinkSettings& settings,
    const std::filesystem::path& object, const std::filesystem::path& output,
    CompilationTimings& timings, std::stop_token stop) {
    const auto fail = [](std::string message) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    auto resolved = linux_link_inputs(settings);
    if (!resolved) return std::unexpected(resolved.error());
    const auto& files = *resolved;
    if (stop.stop_requested()) return fail("compilation cancelled");

    std::error_code ec;
    auto temporary = output; temporary += ".new";
    std::filesystem::remove(temporary, ec);
    std::vector<std::string> storage{
        files[0].string(), "--sysroot=" + settings.sysroot.string(), "--nostdlib", "-m", "elf_x86_64",
        "--dynamic-linker=" + settings.dynamic_linker, "-o", temporary.string(),
        files[1].string(), files[2].string(), object.string(), files[3].string(), files[4].string(),
        "--as-needed", files[6].string(), "--no-as-needed", files[5].string()};
    std::vector<llvm::StringRef> arguments;
    for (const auto& item : storage) arguments.emplace_back(item);
    const auto begin = std::chrono::steady_clock::now();
    std::string error; bool execution_failed = false;
    const int result = execute_captured(storage.front(), arguments, 0, error, execution_failed);
    timings.linking = std::chrono::steady_clock::now() - begin;
    if (execution_failed || result != 0 || stop.stop_requested()) {
        std::filesystem::remove(temporary, ec);
        return fail(stop.stop_requested() ? "compilation cancelled" :
            "configured Linux linker failed" + (error.empty() ? std::string{} : ": " + error));
    }
    std::filesystem::rename(temporary, output, ec);
    if (ec) {
        std::filesystem::remove(temporary, ec);
        return fail("cannot publish linked Linux executable");
    }
    return {};
}

static core::Result<void> compile_impl(const intermediate::Program& program, const std::filesystem::path& output,
                           ArtifactKind artifact, const IdentifierTable& identifiers, CompilationTimings& timings,
                           NativeBuildCache* cache, std::unique_ptr<NativeIRState>* unpublished, std::stop_token stop,
                           const core::ReclaimResident& reclaim = {},
                           const std::vector<std::filesystem::path>& verified_archives = {}) {
    const auto fail = [](std::string message) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    if (stop.stop_requested()) return fail("compilation cancelled");
    const auto begin = std::chrono::steady_clock::now();
    const auto triple = core::resolve_target_triple(program.target_triple);
    const bool foreign_target = !core::native_target_matches(triple);
    const bool explicit_linux_link = program.linux_link && artifact == ArtifactKind::executable;
    if (explicit_linux_link && (!triple.isOSLinux() || !core::x64_windows_linux_target(triple)))
        return fail("explicit Linux linker configuration requires an x86-64 Linux/GNU target");
    if (foreign_target || program.linux_link) {
        if (artifact != ArtifactKind::object && artifact != ArtifactKind::assembly &&
            artifact != ArtifactKind::llvm_ir && artifact != ArtifactKind::bitcode && !explicit_linux_link)
            return fail("cross-target linking and library interfaces are not supported");
        if (!program.foreign_sources.empty() || !program.native_objects.empty() || !program.native_links.empty() ||
            !program.runtime_libraries.empty() || !program.library_name.empty())
            return fail("cross-target native dependencies are not supported");
    }
    auto created = target_machine_for(triple, program.optimization);
    if (!created) return std::unexpected(created.error());
    auto target_machine = std::move(*created);
    const bool native_eligible = cache && artifact == ArtifactKind::executable &&
        (program.optimization == "O0" || (program.optimization == "O2" && !program.debug)) &&
        !foreign_target && !program.linux_link && program.foreign_sources.empty() &&
        (triple.isOSLinux() || triple.isWindowsMSVCEnvironment());
    const auto* certificate = native_eligible && program.semantic_revision ?
        &*program.semantic_revision : nullptr;
    auto previous = cache ? cache->take_lowered_ir() : nullptr;
    const auto layout = target_machine->createDataLayout();
    std::shared_ptr<llvm::LLVMContext> context;
    std::unique_ptr<llvm::Module> owned;
    llvm::Module* module = nullptr;

    const auto start_fresh = [&] {
        context = std::make_shared<llvm::LLVMContext>();
        owned = std::make_unique<llvm::Module>("Cinnabar", *context);
        owned->setTargetTriple(llvm_target_triple(triple));
        owned->setDataLayout(layout);
        module = owned.get();
        if (unpublished && certificate && certificate->generation) {
            auto state = std::make_unique<NativeIRState>();
            if (state->reserve(program, reclaim)) {
                state->context = context;
                state->module = std::move(owned);
                state->generation = certificate->generation;
                *unpublished = std::move(state);
            }
        }
    };
    bool retained = false;
    if (unpublished && certificate && previous && certificate->base &&
        certificate->base == previous->generation && previous->replays < NativeIRState::replay_limit &&
        llvm::Triple(previous->module->getTargetTriple()) == triple &&
        previous->module->getDataLayout() == layout && previous->reserve(program, reclaim)) {
        context = previous->context;
        module = previous->module.get();
        *unpublished = std::move(previous);
        retained = true;
    } else {
        previous.reset();
        start_fresh();
    }
    if (foreign_target && (module->getDataLayout().getPointerSize() != program.target_layout.pointer_size ||
        module->getDataLayout().getPointerABIAlignment(0).value() != program.target_layout.pointer_alignment ||
        module->getDataLayout().getABITypeAlign(llvm::Type::getInt128Ty(*context)).value() != program.target_layout.integer128_alignment))
        return fail("target layout disagrees with semantic compilation");
    timings.llvm_setup = std::chrono::steady_clock::now() - begin;

    const auto lowering_begin = std::chrono::steady_clock::now();
    std::optional<LoweredBodyReplay> replay;
    if (retained) {
        auto updated = llvm_lowerer{program, *module, *context, identifiers, &(*unpublished)->lowering}
            .replay(certificate->rebuilt, stop);
        if (stop.stop_requested()) return fail("compilation cancelled");
        if (updated) {
            replay = std::move(*updated);
            (*unpublished)->generation = certificate->generation;
            ++(*unpublished)->replays;
            timings.native_replayed_bodies = replay->bodies;
        } else {
            // A partial LLVM replay is unpublished and cannot be retained.
            // Recreate the exact full lowering rather than letting an
            // optimization opportunity change compilation correctness.
            unpublished->reset();
            start_fresh();
        }
    }
    if (!replay) {
        auto lowered = lower_to_llvm(program, *module, *context, identifiers, stop,
            unpublished && *unpublished ? &(*unpublished)->lowering : nullptr);
        if (!lowered) return std::unexpected(lowered.error());
    }
    timings.ir_lowering = std::chrono::steady_clock::now() - lowering_begin;

    // A cached raw LLVM revision must never be destructively optimized.
    // The usual fragment path needs no full clone; explicit whole-module
    // meta-inline expansion and unsupported monolithic paths use a copy.
    const auto isolate = [&] {
        if (unpublished && *unpublished && module == (*unpublished)->module.get()) {
            owned = llvm::CloneModule(*module);
            module = owned.get();
        }
    };

    if (stop.stop_requested()) return fail("compilation cancelled");
    if (!replay || replay->verify_whole_module) {
        const auto verification_begin = std::chrono::steady_clock::now();
        const bool invalid = llvm::verifyModule(*module, &llvm::errs());
        timings.verification = std::chrono::steady_clock::now() - verification_begin;
        if (invalid) return fail("LLVM rejected the generated module");
    }

    std::string debugger_views;
    if (program.debug && triple.isWindowsMSVCEnvironment() &&
        (artifact==ArtifactKind::executable || artifact==ArtifactKind::shared_library)) {
        auto views=native_debug_views(program,identifiers,*module);
        if (!views) return std::unexpected(views.error());
        debugger_views=std::move(*views);
    }

    std::error_code filesystem_error{};
    if (!output.parent_path().empty()) {
        std::filesystem::create_directories(output.parent_path(), filesystem_error);
    }

    if (filesystem_error) {
        return fail("could not create output directory: " + filesystem_error.message());
    }

    if (!program.native_objects.empty() && artifact != ArtifactKind::static_library)
        return fail("generated native objects require a static library output");
    if (!program.foreign_sources.empty() && artifact != ArtifactKind::executable && !frontend::library::is_library(artifact))
        return fail("mixed-language targets require an executable, static or shared library output");
    if (stop.stop_requested()) return fail("compilation cancelled");
    const auto emission_begin = std::chrono::steady_clock::now();
    ForeignCleanup foreign_cleanup;
    std::vector<std::filesystem::path> foreign_objects;
    const auto foreign_begin = std::chrono::steady_clock::now();
    if (auto result = compile_foreign_sources(program, triple, foreign_cleanup.paths, foreign_objects, stop); !result)
        return std::unexpected(result.error());
    if (stop.stop_requested()) return fail("compilation cancelled");
    if (!program.foreign_sources.empty()) timings.foreign_frontend = std::chrono::steady_clock::now() - foreign_begin;
    const bool explicit_inlining = std::any_of(program.functions.begin(), program.functions.end(),
        [](const auto& function) { return function.meta_inline && !function.external; });
    const auto force_whole_inline = [&]() -> core::Result<void> {
        isolate();
        const auto optimization_begin = std::chrono::steady_clock::now();
        llvm::LoopAnalysisManager loops;
        llvm::FunctionAnalysisManager functions;
        llvm::CGSCCAnalysisManager cgscc;
        llvm::ModuleAnalysisManager modules;
        llvm::PassBuilder passes(target_machine.get());
        passes.registerModuleAnalyses(modules); passes.registerCGSCCAnalyses(cgscc);
        passes.registerFunctionAnalyses(functions); passes.registerLoopAnalyses(loops);
        passes.crossRegisterProxies(loops, functions, cgscc, modules);
        if (explicit_inlining) {
            llvm::ModulePassManager forced;
            forced.addPass(llvm::AlwaysInlinerPass());
            (void)forced.run(*module, modules);
            // Calls on recursive cycles must retain an ordinary callable
            // boundary. A non-recursive direct call to a definition marked
            // AlwaysInline must not silently survive explicit expansion.
            const auto recursive = [](const llvm::Function* target) {
                std::vector<const llvm::Function*> work{target};
                std::unordered_set<const llvm::Function*> seen{target};
                while (!work.empty()) {
                    auto* current = work.back(); work.pop_back();
                    for (const auto& block : *current)
                        for (const auto& instruction : block)
                            if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                                if (const auto* next = call->getCalledFunction()) {
                                    if (next == target) return true;
                                    if (!next->isDeclaration() && seen.insert(next).second) work.push_back(next);
                                }
                }
                return false;
            };
            for (const auto& caller : *module)
                for (const auto& block : caller)
                    for (const auto& instruction : block)
                        if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                            if (const auto* callee = call->getCalledFunction();
                                callee && !callee->isDeclaration() &&
                                callee->hasFnAttribute(llvm::Attribute::AlwaysInline) && !recursive(callee))
                                return fail("could not expand non-recursive meta inline function: " + callee->getName().str());
        }
        timings.optimization += std::chrono::steady_clock::now() - optimization_begin;
        const auto optimized_verification_begin = std::chrono::steady_clock::now();
        const bool optimized_invalid = llvm::verifyModule(*module, &llvm::errs());
        timings.optimized_verification += std::chrono::steady_clock::now() - optimized_verification_begin;
        if (optimized_invalid) return fail("LLVM rejected optimized IR");
        return {};
    };
    // O0 debug metadata uses the already-proven whole-module inline path.
    // Ordinary native fragments instead import and expand required bodies
    // directly, without cloning the entire raw LLVM revision.
    const bool graph_inline = native_eligible && explicit_inlining && !program.debug;
    bool whole_inlined = false;
    if (explicit_inlining && !graph_inline) {
        auto forced = force_whole_inline();
        if (!forced) return std::unexpected(forced.error());
        whole_inlined = true;
    }
    // Opt-in resident executable emission uses private native unit products.
    // Other artifact types/debug/cross-target or mixed-language work keep the
    // established whole-module path unchanged.
    ObjectCleanup unit_archive{{}, false};
    bool native_archive = false;
    if (native_eligible) {
        llvm::SmallVector<char, 128> temporary_archive;
        if (auto error = llvm::sys::fs::createTemporaryFile("crucible-units", triple.isOSWindows() ? "lib" : "a", temporary_archive))
            return fail("could not create native unit archive: " + error.message());
        unit_archive.path = std::filesystem::path{std::string{temporary_archive.begin(), temporary_archive.end()}};
        unit_archive.temporary = true;
        NativeFragmentRevision revision;
        if (certificate) {
            revision.base = certificate->base;
            revision.generation = certificate->generation;
            revision.retained_module = unpublished && *unpublished && module == (*unpublished)->module.get();
            revision.exact_dirty_inputs = replay && replay->stable_fragment_inputs && revision.retained_module;
            if (revision.exact_dirty_inputs) revision.dirty = replay->dirty;
        }
        auto emitted = emit_native_units(*cache, *module, context, *target_machine, unit_archive.path,
            timings, stop, program.optimization == "O2", certificate ? &revision : nullptr, graph_inline, reclaim);
        if (!emitted && (!graph_inline || stop.stop_requested())) return std::unexpected(emitted.error());
        if (!emitted) timings.native_fallback = emitted.error().message();
        native_archive = emitted && *emitted;
    }
    if (native_eligible && !native_archive) {
        // Partial work is not a successful fragment publication.
        timings.native_units_total = timings.native_units_reused = timings.native_units_compiled = 0;
        timings.native_units_materialized = timings.native_workers = 0;
    }
    if (!native_archive && explicit_inlining && !whole_inlined) {
        // A whole-module expansion is the authoritative fallback for
        // unsupported native fragments or an expansion that LLVM rejected.
        auto forced = force_whole_inline();
        if (!forced) return std::unexpected(forced.error());
    }
    if (!native_archive && program.optimization == "O2") {
        isolate();
        auto optimized = optimize_native_module(*module, *target_machine, timings, stop);
        if (!optimized) return std::unexpected(optimized.error());
    }

    if (stop.stop_requested()) return fail("compilation cancelled");
    if (artifact == ArtifactKind::llvm_ir) {
        const auto output_begin = std::chrono::steady_clock::now();
        std::error_code output_error{};
        llvm::raw_fd_ostream stream{output.string(), output_error, llvm::sys::fs::OF_Text};
        if (output_error) {
            return fail("could not open LLVM IR output: " + output_error.message());
        }

        module->print(stream, nullptr);
        stream.flush();
        if (stream.has_error()) {
            return fail("failed while writing LLVM IR output");
        }

        timings.artifact_output = std::chrono::steady_clock::now() - output_begin;
        timings.artifact_emission = std::chrono::steady_clock::now() - emission_begin;
        return {};
    }

    if (artifact == ArtifactKind::bitcode) {
        const auto output_begin = std::chrono::steady_clock::now();
        std::error_code output_error{};
        llvm::raw_fd_ostream stream{output.string(), output_error, llvm::sys::fs::OF_None};
        if (output_error) {
            return fail("could not open bitcode output: " + output_error.message());
        }

        llvm::WriteBitcodeToFile(*module, stream);
        stream.flush();
        if (stream.has_error()) {
            return fail("failed while writing bitcode output");
        }

        timings.artifact_output = std::chrono::steady_clock::now() - output_begin;
        timings.artifact_emission = std::chrono::steady_clock::now() - emission_begin;
        return {};
    }

    if (artifact == ArtifactKind::static_library) {
        // Static-library emission may replace its exclusively owned module
        // while separating entry/test objects. This path is not a retained
        // executable revision.
        isolate();
        auto separated = emit_static_entry_objects(owned, program, identifiers, *target_machine, foreign_cleanup.paths, foreign_objects, stop);
        if (!separated) return std::unexpected(separated.error());
        module = owned.get();
    }

    std::filesystem::path object_path = native_archive ? unit_archive.path : output;
    const bool library = frontend::library::is_library(artifact);
    if (!native_archive && (artifact == ArtifactKind::executable || library)) {
        llvm::SmallVector<char, 128> temporary_path;
        const llvm::StringRef suffix = "obj";
        const std::error_code temporary_error = llvm::sys::fs::createTemporaryFile("crucible", suffix, temporary_path);
        if (temporary_error) {
            return fail("could not create temporary object file: " + temporary_error.message());
        }

        object_path = std::filesystem::path{std::string{temporary_path.begin(), temporary_path.end()}};
    }

    ObjectCleanup object_cleanup{object_path, !native_archive && (artifact == ArtifactKind::executable || library)};
    if (!native_archive) {
        isolate();
        auto emitted = emit_single_object(*module, *target_machine, artifact, object_path, timings, stop);
        if (!emitted) return std::unexpected(emitted.error());
    }
    timings.artifact_emission = std::chrono::steady_clock::now() - emission_begin;
    if (stop.stop_requested()) return fail("compilation cancelled");
    if (artifact == ArtifactKind::static_library) {
        std::shared_ptr<const std::string> captured;
        auto result=archive_objects(output, object_path, foreign_objects, program.native_objects,
            triple.isOSWindows() ? "obj" : "o", timings, stop,program.exported_thread_contracts.empty()?nullptr:&captured);
        if (result && captured) frontend::library::capture_thread_archive(output,std::move(captured));
        return result;
    }
    if (artifact != ArtifactKind::executable && artifact != ArtifactKind::shared_library) return {};
    if (explicit_linux_link)
        return link_linux_executable(*program.linux_link, object_path, output, timings, stop);

    // The exact archive bytes that justified an imported thread transition
    // must also supply the native implementation. Never re-open a mutable
    // library path after its producer evidence has been established.
    std::map<std::filesystem::path,std::filesystem::path> thread_archive_copies;
    auto exact_archives=program.verified_thread_archives;
    for (const auto& [link,bytes]:program.verified_source_global_archives) {
        if (auto prior=exact_archives.find(link);prior!=exact_archives.end()) {
            if (!bytes || !prior->second || *prior->second!=*bytes) return fail("conflicting verified native archive bytes");
        } else exact_archives.emplace(link,bytes);
    }
    for (const auto& [link,bytes]:exact_archives) {
        if (!bytes || std::find(program.native_links.begin(),program.native_links.end(),link)==program.native_links.end())
            return fail("verified thread archive lacks its native dependency");
        llvm::SmallVector<char,128> temporary;
        if (auto error=llvm::sys::fs::createTemporaryFile("crucible-thread-contract",triple.isOSWindows()?"lib":"a",temporary))
            return fail("could not create verified thread archive copy: "+error.message());
        const std::string filename{temporary.begin(),temporary.end()};
        foreign_cleanup.paths.emplace_back(filename);
        std::error_code error;
        llvm::raw_fd_ostream pinned(filename,error,llvm::sys::fs::OF_None);
        if (error) return fail("could not open verified thread archive copy: "+error.message());
        pinned.write(bytes->data(),bytes->size());pinned.close();
        if (pinned.has_error()) return fail("could not write verified thread archive copy");
        thread_archive_copies.emplace(link,filename);
    }
    const auto native_dependency=[&](const std::filesystem::path& link)->const std::filesystem::path& {
        if (auto at=thread_archive_copies.find(link);at!=thread_archive_copies.end()) return at->second;
        return link;
    };

#if defined(CRUCIBLE_HAS_COFF_LINKER)
    const char* machine = nullptr;
    switch (triple.getArch()) {
    case llvm::Triple::x86: machine = "/machine:x86"; break;
    case llvm::Triple::x86_64: machine = "/machine:x64"; break;
    case llvm::Triple::aarch64: machine = "/machine:arm64"; break;
    default: return fail("unsupported Windows MSVC target architecture");
    }
    // Static libraries may reference LLVM's arithmetic libcalls. Emit their
    // implementation once at the final native link, using the same target machine.
    if (triple.getArch() == llvm::Triple::x86_64) {
        const auto runtime_begin = std::chrono::steady_clock::now();
        llvm::SMDiagnostic runtime_diagnostic;
        auto runtime = llvm::parseAssemblyString(integer_runtime_ir, runtime_diagnostic, *context);
        if (!runtime) {
            runtime_diagnostic.print("Crucible integer runtime", llvm::errs());
            return fail("could not parse the internal integer runtime");
        }
        runtime->setTargetTriple(llvm_target_triple(triple));
        runtime->setDataLayout(target_machine->createDataLayout());
        if (llvm::verifyModule(*runtime, &llvm::errs())) {
            return fail("LLVM rejected the internal integer runtime");
        }

        llvm::SmallVector<char, 128> runtime_path;
        if (auto error = llvm::sys::fs::createTemporaryFile("crucible-runtime", "obj", runtime_path)) {
            return fail("could not create integer runtime object: " + error.message());
        }
        std::string runtime_filename{runtime_path.begin(), runtime_path.end()};
        foreign_cleanup.paths.emplace_back(runtime_filename);
        std::error_code runtime_error;
        llvm::raw_fd_ostream runtime_output{runtime_filename, runtime_error, llvm::sys::fs::OF_None};
        if (runtime_error) {
            return fail("could not open integer runtime object: " + runtime_error.message());
        }
        llvm::legacy::PassManager runtime_pipeline;
        if (target_machine->addPassesToEmitFile(runtime_pipeline, runtime_output, nullptr,
                                                llvm::CodeGenFileType::ObjectFile)) {
            return fail("LLVM cannot emit the internal integer runtime");
        }
        if (stop.stop_requested()) return fail("compilation cancelled");
        runtime_pipeline.run(*runtime);
        runtime_output.close();
        if (runtime_output.has_error()) {
            return fail("could not write the internal integer runtime");
        }
        foreign_objects.emplace_back(runtime_filename);
        timings.integer_runtime_emission = std::chrono::steady_clock::now() - runtime_begin;
    }

    std::vector<std::string> argument_storage{
        "lld-link", "/lldignoreenv", machine, "/nologo", "/subsystem:console", "/out:" + output.string(),
        "/defaultlib:libcmt", "/defaultlib:oldnames"};
    argument_storage.push_back(native_archive ? "/wholearchive:" + object_path.string() : object_path.string());
    if (program.debug) {
        auto pdb = output;
        if (artifact == ArtifactKind::executable) pdb.replace_extension(".pdb");
        else pdb += ".pdb";
        argument_storage.push_back("/DEBUG:FULL");
        argument_storage.push_back("/PDB:" + pdb.string());
        argument_storage.push_back("/PDBALTPATH:%_PDB%");
        if (!debugger_views.empty()) {
            // This is a private linker input, not a separately published
            // artifact. The PDB carries the visualization with its type info.
            llvm::SmallVector<char,128> temporary;
            if (auto error=llvm::sys::fs::createTemporaryFile("crucible-debug-view","natvis",temporary))
                return fail("could not create debugger view input: "+error.message());
            const std::string filename{temporary.begin(),temporary.end()};
            foreign_cleanup.paths.emplace_back(filename);
            std::ofstream visualizer(filename,std::ios::binary);
            visualizer.write(debugger_views.data(),static_cast<std::streamsize>(debugger_views.size()));
            visualizer.close();
            if (!visualizer) return fail("could not write debugger view input");
            argument_storage.push_back("/NATVIS:"+filename);
        }
    }
    if (artifact == ArtifactKind::shared_library) {
        argument_storage.push_back("/dll");
        argument_storage.push_back("/implib:"+frontend::library::link_path(output, artifact).string());
        for (const auto& function:program.functions)
            if (!function.external && !function.inline_imported && !function.native_symbol.empty() &&
                !intermediate::is_private_provider_abi_definition(program, identifiers, function))
                argument_storage.push_back("/export:"+function.native_symbol);
        for (usize index = 0; index < program.named_storage.size(); ++index) {
            const auto& global = program.named_storage[index];
            if (!program.thread_local_accessors.contains(index) && global.import_library.empty() && !global.external)
                argument_storage.push_back("/export:" + (global.native_symbol.empty()
                    ? program.library_name + "::storage::" + std::string(identifiers.find(global.name))
                    : global.native_symbol) + ",DATA");
        }
    }
    for (const auto& object:foreign_objects)argument_storage.push_back(object.string());
    for (const auto& link:program.native_links) {
        const bool verified_private = std::find(verified_archives.begin(),verified_archives.end(),link)!=verified_archives.end();
        argument_storage.push_back(verified_private ? "/wholearchive:"+native_dependency(link).string() : native_dependency(link).string());
    }
    for (const auto& path : frontend::library::msvc_library_paths())
        argument_storage.push_back("/libpath:" + path.string());

    llvm::SmallVector<const char*, 16> linker_arguments;
    for (const std::string& argument : argument_storage) {
        linker_arguments.push_back(argument.c_str());
    }

    const lld::DriverDef linker_driver{lld::WinLink, &lld::coff::link};
    if (stop.stop_requested()) return fail("compilation cancelled");
    const auto linking_begin = std::chrono::steady_clock::now();
    // The in-process COFF linker has process-wide driver state. It is not
    // reentrant even when independent LLVM code emission is concurrent.
    static std::mutex coff_linker_mutex;
    std::lock_guard linker_lock(coff_linker_mutex);
    if (stop.stop_requested()) return fail("compilation cancelled");
    const lld::Result linker_result{lld::lldMain(linker_arguments, llvm::outs(), llvm::errs(), linker_driver)};
    timings.linking = std::chrono::steady_clock::now() - linking_begin;
    std::error_code remove_error{};
    std::filesystem::remove(object_path, remove_error);
    if (linker_result.retCode != 0) {
        return fail("LLD failed to create the executable");
    }
    if (program.debug) {
        auto pdb = output;
        if (artifact == ArtifactKind::executable) pdb.replace_extension(".pdb");
        else pdb += ".pdb";
        if (!std::filesystem::is_regular_file(pdb)) return fail("LLD did not create the required debug PDB");
    }

    return {};
#elif defined(CRUCIBLE_LINKER_DRIVER)
    const auto tool = resolve_native_tool({"c++", "clang++", "g++"}, CRUCIBLE_LINKER_DRIVER);
    if (!tool) return fail("native C++ linker driver not found; supply c++, clang++ or g++ beside crucible or on PATH");
    const auto& linker = *tool;
    std::vector<std::string> argument_storage{linker};
    if (native_archive) argument_storage.push_back("-Wl,--whole-archive");
    argument_storage.push_back(object_path.string());
    if (native_archive) argument_storage.push_back("-Wl,--no-whole-archive");
    if (artifact == ArtifactKind::shared_library) {
#ifdef __APPLE__
        argument_storage.push_back("-dynamiclib");
#else
        argument_storage.push_back("-shared");
        argument_storage.push_back("-Wl,-soname,"+output.filename().string());
#endif
    }
#ifndef __APPLE__
    argument_storage.push_back("-Wl,-rpath,$ORIGIN");
#endif
    for (const auto& object:foreign_objects)argument_storage.push_back(object.string());
#if defined(__linux__)
    if (!program.native_links.empty())argument_storage.push_back("-Wl,--start-group");
    for (const auto& link : program.private_native_links) argument_storage.push_back("-Wl,--exclude-libs," + link.filename().string());
#endif
    for (const auto& link:program.native_links) {
        const bool verified_private = std::find(verified_archives.begin(),verified_archives.end(),link)!=verified_archives.end();
#if defined(__linux__)
        if (verified_private) argument_storage.push_back("-Wl,--whole-archive");
#endif
        argument_storage.push_back(native_dependency(link).string());
#if defined(__linux__)
        if (verified_private) argument_storage.push_back("-Wl,--no-whole-archive");
#endif
    }
#if defined(__linux__)
    if (!program.native_links.empty())argument_storage.push_back("-Wl,--end-group");
#endif
    argument_storage.push_back("-o");
    argument_storage.push_back(output.string());
    std::vector<llvm::StringRef> arguments;
    arguments.reserve(argument_storage.size());
    for (const std::string& argument : argument_storage) {
        arguments.emplace_back(argument);
    }
    if (stop.stop_requested()) return fail("compilation cancelled");
    const auto linking_begin = std::chrono::steady_clock::now();
    std::string linker_error;
    bool execution_failed = false;
    const int linker_result =
        execute_captured(linker, arguments, 0, linker_error, execution_failed);
    timings.linking = std::chrono::steady_clock::now() - linking_begin;
    std::error_code remove_error{};
    std::filesystem::remove(object_path, remove_error);
    if (execution_failed || linker_result != 0) {
        return fail(linker_error.empty() ? "system linker failed to create the executable" : "could not invoke system linker: " + linker_error);
    }

    return {};
#else
    std::error_code remove_error{};
    std::filesystem::remove(object_path, remove_error);
    return fail("executable linking requires a configured system linker driver");
#endif
}

core::Result<void> compile(const intermediate::Program& program, const std::filesystem::path& output,
    ArtifactKind artifact, const IdentifierTable& identifiers, CompilationTimings& timings, std::stop_token stop) {
    return compile_impl(program, output, artifact, identifiers, timings, nullptr, nullptr, stop);
}

core::Result<void> compile_incremental(const intermediate::Program& program, const std::filesystem::path& output,
    ArtifactKind artifact, const IdentifierTable& identifiers, CompilationTimings& timings,
    NativeBuildCache& cache, std::stop_token stop, const core::ReclaimResident& reclaim) {
    std::unique_ptr<NativeIRState> unpublished;
    auto result = compile_impl(program, output, artifact, identifiers, timings, &cache, &unpublished, stop, reclaim);
    if (result && !stop.stop_requested()) {
        timings.native_retained_ir_bytes = unpublished ? unpublished->charge : 0;
        cache.store_lowered_ir(std::move(unpublished));
    }
    return result;
}

core::Result<void> compile_verified_archives(const intermediate::Program& program, const std::filesystem::path& output,
    ArtifactKind artifact, const IdentifierTable& identifiers, CompilationTimings& timings,
    NativeBuildCache* cache, std::stop_token stop, const core::ReclaimResident& reclaim,
    const std::vector<std::filesystem::path>& verified_archives) {
    std::unique_ptr<NativeIRState> unpublished;
    auto result=compile_impl(program,output,artifact,identifiers,timings,cache,cache ? &unpublished : nullptr,
        stop,reclaim,verified_archives);
    if (cache && result && !stop.stop_requested()) {
        timings.native_retained_ir_bytes=unpublished ? unpublished->charge : 0;
        cache->store_lowered_ir(std::move(unpublished));
    }
    return result;
}

} // namespace backend
