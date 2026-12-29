#pragma once

#include "backend/llvm/process.hpp"
#include "intermediate/program.hpp"
#include "core/diagnostic.hpp"
#include <llvm/TargetParser/Triple.h>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <stop_token>

namespace backend {

struct ForeignCleanup {
    std::vector<std::filesystem::path> paths;
    ~ForeignCleanup() { for (const auto& path : paths) { std::error_code ec; std::filesystem::remove(path, ec); } }
};

inline core::Result<void> compile_foreign_sources(const intermediate::Program& program,
    const llvm::Triple& triple, std::vector<std::filesystem::path>& cleanup,
    std::vector<std::filesystem::path>& foreign_objects, std::stop_token stop) {
    const auto fail = [](std::string message) -> core::Result<void> {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    for (const auto& source:program.foreign_sources) {
        if (stop.stop_requested()) return fail("compilation cancelled");
        auto executable = llvm::sys::findProgramByName(source.compiler);
        if (!executable || !llvm::sys::fs::can_execute(*executable))
            return fail("configured external compiler not found: "+source.compiler);
        llvm::SmallVector<char, 128> temporary_source, temporary_object;
        if (auto ec = llvm::sys::fs::createTemporaryFile("crucible-foreign", source.path.extension().string().substr(1), temporary_source))return fail(ec.message());
        auto staged = std::filesystem::path(std::string(temporary_source.begin(), temporary_source.end())); cleanup.push_back(staged);
        if (auto ec = llvm::sys::fs::createTemporaryFile("crucible-foreign", "obj", temporary_object))return fail(ec.message());
        auto object = std::filesystem::path(std::string(temporary_object.begin(), temporary_object.end())); cleanup.push_back(object);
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
    return {};
}

} // namespace backend
