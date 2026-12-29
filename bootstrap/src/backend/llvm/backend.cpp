#include "backend/llvm/backend.hpp"
#include "backend/llvm/process.hpp"
#include "backend/llvm/static_entry.hpp"
#include "backend/llvm/lowering.hpp"
#include "backend/llvm/integer_runtime.hpp"
#include "frontend/library/interface.hpp"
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
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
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
#include <optional>
#include <string>
#include <system_error>
#include <vector>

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
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::InitializeNativeTargetAsmParser();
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

core::Result<void> compile(const intermediate::Program& program, const std::filesystem::path& output,
                           ArtifactKind artifact, const IdentifierTable& identifiers, CompilationTimings& timings,
                           std::stop_token stop) {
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
        if (!program.foreign_sources.empty() || !program.native_links.empty() ||
            !program.runtime_libraries.empty() || !program.library_name.empty())
            return fail("cross-target native dependencies are not supported");
    }
    auto created = target_machine_for(triple, program.optimization);
    if (!created) return std::unexpected(created.error());
    auto target_machine = std::move(*created);
    auto context = std::make_unique<llvm::LLVMContext>();
    auto module = std::make_unique<llvm::Module>("Cinnabar", *context);
    module->setTargetTriple(llvm_target_triple(triple));
    module->setDataLayout(target_machine->createDataLayout());
    if (foreign_target && (module->getDataLayout().getPointerSize() != program.target_layout.pointer_size ||
        module->getDataLayout().getPointerABIAlignment(0).value() != program.target_layout.pointer_alignment ||
        module->getDataLayout().getABITypeAlign(llvm::Type::getInt128Ty(*context)).value() != program.target_layout.integer128_alignment))
        return fail("target layout disagrees with semantic compilation");
    timings.llvm_setup = std::chrono::steady_clock::now() - begin;

    const auto lowering_begin = std::chrono::steady_clock::now();
    auto lowered = lower_to_llvm(program, *module, *context, identifiers, stop);
    timings.ir_lowering = std::chrono::steady_clock::now() - lowering_begin;
    if (!lowered) {
        return std::unexpected(lowered.error());
    }


    if (stop.stop_requested()) return fail("compilation cancelled");
    const auto verification_begin = std::chrono::steady_clock::now();
    const bool invalid = llvm::verifyModule(*module, &llvm::errs());
    timings.verification = std::chrono::steady_clock::now() - verification_begin;
    if (invalid) {
        return fail("LLVM rejected the generated module");
    }


    std::error_code filesystem_error{};
    if (!output.parent_path().empty()) {
        std::filesystem::create_directories(output.parent_path(), filesystem_error);
    }

    if (filesystem_error) {
        return fail("could not create output directory: " + filesystem_error.message());
    }

    if (!program.foreign_sources.empty() && artifact != ArtifactKind::executable && !frontend::library::is_library(artifact))
        return fail("mixed-language targets require an executable, static or shared library output");
    if (stop.stop_requested()) return fail("compilation cancelled");
    const auto emission_begin = std::chrono::steady_clock::now();
    struct ForeignCleanup {
        std::vector<std::filesystem::path> paths;
        ~ForeignCleanup() { for (const auto& path:paths) { std::error_code ec; std::filesystem::remove(path, ec); } }
    } foreign_cleanup;
    std::vector<std::filesystem::path> foreign_objects;
    const auto foreign_begin = std::chrono::steady_clock::now();
    for (const auto& source:program.foreign_sources) {
        if (stop.stop_requested()) return fail("compilation cancelled");
        auto executable = llvm::sys::findProgramByName(source.compiler);
        if (!executable || !llvm::sys::fs::can_execute(*executable))
            return fail("configured external compiler not found: "+source.compiler);
        llvm::SmallVector<char, 128> temporary_source, temporary_object;
        if (auto ec = llvm::sys::fs::createTemporaryFile("crucible-foreign", source.path.extension().string().substr(1), temporary_source))return fail(ec.message());
        auto staged = std::filesystem::path(std::string(temporary_source.begin(), temporary_source.end())); foreign_cleanup.paths.push_back(staged);
        if (auto ec = llvm::sys::fs::createTemporaryFile("crucible-foreign", "obj", temporary_object))return fail(ec.message());
        auto object = std::filesystem::path(std::string(temporary_object.begin(), temporary_object.end())); foreign_cleanup.paths.push_back(object);
        {std::ofstream out(staged, std::ios::binary); out.write(source.contents.data(), static_cast<std::streamsize>(source.contents.size())); out.close(); if (!out)return fail("cannot stage foreign source snapshot");}
        auto compiler_name = std::filesystem::path(*executable).stem().string();
        std::transform(compiler_name.begin(), compiler_name.end(), compiler_name.begin(),
            [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        std::vector<std::string> storage{*executable};
        if (compiler_name == "cl") {
            if (!triple.isWindowsMSVCEnvironment())return fail("MSVC frontend requires a Windows MSVC target");
            // cl inherits the existing developer environment (INCLUDE, LIB, PATH).
            // /MT matches the static CRT used by Crucible's native linker.
            const bool c_source = source.path.extension() == ".c";
            storage.insert(storage.end(), {"/nologo", "/c", "/MT", program.optimization == "O2" ? "/O2":"/Od",
                c_source ? "/TC":"/TP", "/I"+source.path.parent_path().string(), "/Fo"+object.string()});
            if (!c_source)storage.push_back("/EHsc");
            for (const auto& path:program.native_include_paths)storage.push_back("/I"+path.string());
            storage.push_back(staged.string());
        } else {
            // Clang accepts an explicit target; native cc/c++ (including GCC)
            // use the host target selected by the existing build environment.
            if (compiler_name.starts_with("clang"))storage.push_back("--target="+triple.str());
            storage.insert(storage.end(), {"-c", program.optimization == "O2" ? "-O2":"-O0", "-iquote",
                source.path.parent_path().string(), staged.string(), "-o", object.string()});
            if (triple.isWindowsMSVCEnvironment()) storage.push_back("-fms-runtime-lib=static");
            else storage.push_back("-fPIC");
            for (const auto& path:program.native_include_paths) { storage.push_back("-I"); storage.push_back(path.string()); }
        }
        std::vector<llvm::StringRef> arguments; for (const auto& arg:storage)arguments.emplace_back(arg);
        std::string error; bool failed{}; int code = execute_captured(*executable, arguments, 30, error, failed);
        if (failed || code != 0)return fail("external compiler failed for "+source.path.string() + " (exit " + std::to_string(code) + "): "+error);
        foreign_objects.push_back(std::move(object));
    }
    if (stop.stop_requested()) return fail("compilation cancelled");
    if (!program.foreign_sources.empty()) timings.foreign_frontend = std::chrono::steady_clock::now() - foreign_begin;
    if (program.optimization == "O2") {
        const auto optimization_begin = std::chrono::steady_clock::now();
        llvm::LoopAnalysisManager loops;
        llvm::FunctionAnalysisManager functions;
        llvm::CGSCCAnalysisManager cgscc;
        llvm::ModuleAnalysisManager modules;
        llvm::PassBuilder passes(target_machine.get());
        passes.registerModuleAnalyses(modules); passes.registerCGSCCAnalyses(cgscc);
        passes.registerFunctionAnalyses(functions); passes.registerLoopAnalyses(loops);
        passes.crossRegisterProxies(loops, functions, cgscc, modules);
        auto pipeline = passes.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2);
        (void)pipeline.run(*module, modules);
        timings.optimization = std::chrono::steady_clock::now() - optimization_begin;
        const auto optimized_verification_begin = std::chrono::steady_clock::now();
        const bool optimized_invalid = llvm::verifyModule(*module, &llvm::errs());
        timings.optimized_verification = std::chrono::steady_clock::now() - optimized_verification_begin;
        if (optimized_invalid) return fail("LLVM rejected optimized IR");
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
        auto separated = emit_static_entry_objects(module, program, identifiers, *target_machine, foreign_cleanup.paths, foreign_objects, stop);
        if (!separated) return std::unexpected(separated.error());
    }

    std::filesystem::path object_path = output;
    const bool library = frontend::library::is_library(artifact);
    if (artifact == ArtifactKind::executable || library) {
        llvm::SmallVector<char, 128> temporary_path;
        const llvm::StringRef suffix = "obj";
        const std::error_code temporary_error = llvm::sys::fs::createTemporaryFile("crucible", suffix, temporary_path);
        if (temporary_error) {
            return fail("could not create temporary object file: " + temporary_error.message());
        }

        object_path = std::filesystem::path{std::string{temporary_path.begin(), temporary_path.end()}};
    }

    struct ObjectCleanup {
        std::filesystem::path path;
        bool temporary;
        ~ObjectCleanup() { if (temporary) { std::error_code ec; std::filesystem::remove(path, ec); } }
    } object_cleanup{object_path, artifact == ArtifactKind::executable || library};
    std::error_code object_error{};
    llvm::raw_fd_ostream native_output{object_path.string(), object_error, llvm::sys::fs::OF_None};
    if (object_error) {
        return fail("could not open native artifact output: " + object_error.message());
    }

    const auto codegen_begin = std::chrono::steady_clock::now();
    llvm::legacy::PassManager pipeline{};
    const llvm::CodeGenFileType file_type = artifact == ArtifactKind::assembly
        ? llvm::CodeGenFileType::AssemblyFile : llvm::CodeGenFileType::ObjectFile;
    if (target_machine->addPassesToEmitFile(pipeline, native_output, nullptr, file_type)) {
        return fail("LLVM cannot emit the requested native artifact for this target");
    }

    if (stop.stop_requested()) return fail("compilation cancelled");
    pipeline.run(*module);
    timings.native_codegen = std::chrono::steady_clock::now() - codegen_begin;
    const auto output_begin = std::chrono::steady_clock::now();
    native_output.flush();
    if (native_output.has_error()) {
        return fail("failed while writing native artifact");
    }

    native_output.close();
    timings.artifact_output = std::chrono::steady_clock::now() - output_begin;
    timings.artifact_emission = std::chrono::steady_clock::now() - emission_begin;
    if (stop.stop_requested()) return fail("compilation cancelled");
    if (artifact == ArtifactKind::static_library) {
        const auto archiving = std::chrono::steady_clock::now();
#if defined(CRUCIBLE_ARCHIVER)
        std::string archiver{CRUCIBLE_ARCHIVER};
#else
#ifdef _WIN32
        auto tool = llvm::sys::findProgramByName("llvm-lib");
#else
        auto tool = llvm::sys::findProgramByName("llvm-ar");
#endif
        if (!tool) { std::error_code e; std::filesystem::remove(object_path, e); return fail("LLVM archive tool not found"); }
        std::string archiver = *tool;
#endif
        auto temporary = output; temporary += ".new";
        std::error_code cleanup; std::filesystem::remove(temporary, cleanup);
#ifdef _WIN32
        std::vector<std::string> storage{archiver, "/nologo", "/out:"+temporary.string(), object_path.string()};
#else
        std::vector<std::string> storage{archiver, "rcs", temporary.string(), object_path.string()};
#endif
        for (const auto& object:foreign_objects)storage.push_back(object.string());
        std::vector<llvm::StringRef> arguments;
        for (const auto& item:storage)arguments.emplace_back(item);
        std::string error; bool failed{};
        const int result = execute_captured(archiver, arguments, 0, error, failed);
        std::filesystem::remove(object_path, cleanup);
        timings.linking = std::chrono::steady_clock::now() - archiving;
        if (failed || result != 0) { std::filesystem::remove(temporary, cleanup); return fail("LLVM archive creation failed: "+error); }
        // Avoid retaining obsolete archive members on rebuild.
        std::filesystem::rename(temporary, output, cleanup);
        if (cleanup) { std::filesystem::remove(temporary, cleanup); return fail("cannot publish static library"); }
        return {};
    }
    if (artifact != ArtifactKind::executable && artifact != ArtifactKind::shared_library) return {};
    if (explicit_linux_link)
        return link_linux_executable(*program.linux_link, object_path, output, timings, stop);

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
        "/defaultlib:libcmt", "/defaultlib:oldnames", object_path.string()};
    if (program.debug) {
        auto pdb = output; pdb += ".pdb";
        argument_storage.push_back("/DEBUG:FULL");
        argument_storage.push_back("/PDB:" + pdb.string());
        argument_storage.push_back("/PDBALTPATH:%_PDB%");
    }
    if (artifact == ArtifactKind::shared_library) {
        argument_storage.push_back("/dll");
        argument_storage.push_back("/implib:"+frontend::library::link_path(output, artifact).string());
        for (const auto& function:program.functions)
            if (!function.external && !function.native_symbol.empty())argument_storage.push_back("/export:"+function.native_symbol);
        for (usize index = 0; index < program.named_storage.size(); ++index) {
            const auto& global = program.named_storage[index];
            if (!program.thread_local_accessors.contains(index) && global.import_library.empty() && !global.external)
                argument_storage.push_back("/export:" + (global.native_symbol.empty()
                    ? program.library_name + "::storage::" + std::string(identifiers.find(global.name))
                    : global.native_symbol) + ",DATA");
        }
    }
    for (const auto& object:foreign_objects)argument_storage.push_back(object.string());
    for (const auto& link:program.native_links)argument_storage.push_back(link.string());
    for (const auto& path : frontend::library::msvc_library_paths())
        argument_storage.push_back("/libpath:" + path.string());

    llvm::SmallVector<const char*, 16> linker_arguments;
    for (const std::string& argument : argument_storage) {
        linker_arguments.push_back(argument.c_str());
    }

    const lld::DriverDef linker_driver{lld::WinLink, &lld::coff::link};
    if (stop.stop_requested()) return fail("compilation cancelled");
    const auto linking_begin = std::chrono::steady_clock::now();
    const lld::Result linker_result{lld::lldMain(linker_arguments, llvm::outs(), llvm::errs(), linker_driver)};
    timings.linking = std::chrono::steady_clock::now() - linking_begin;
    std::error_code remove_error{};
    std::filesystem::remove(object_path, remove_error);
    if (linker_result.retCode != 0) {
        return fail("LLD failed to create the executable");
    }
    if (program.debug) {
        auto pdb = output; pdb += ".pdb";
        if (!std::filesystem::is_regular_file(pdb)) return fail("LLD did not create the required debug PDB");
    }

    return {};
#elif defined(CRUCIBLE_LINKER_DRIVER)
    std::string linker{CRUCIBLE_LINKER_DRIVER};
    std::vector<std::string> argument_storage{linker};
    argument_storage.push_back(object_path.string());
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
#endif
    for (const auto& link:program.native_links)argument_storage.push_back(link.string());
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

} // namespace backend
