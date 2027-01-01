#pragma once

#include "backend/llvm/backend.hpp"
#include "backend/llvm/process.hpp"
#include <llvm/Support/FileSystem.h>
#include <chrono>
#include <fstream>

namespace backend {

struct ObjectCleanup {
    std::filesystem::path path;
    bool temporary;
    ~ObjectCleanup() { if (temporary) { std::error_code ec; std::filesystem::remove(path, ec); } }
};

inline core::Result<void> archive_objects(const std::filesystem::path& output,
    const std::filesystem::path& object_path, const std::vector<std::filesystem::path>& foreign_objects,
    const std::vector<std::shared_ptr<const std::string>>& native_objects,
    llvm::StringRef object_extension, CompilationTimings& timings, std::stop_token stop,
    std::shared_ptr<const std::string>* captured_thread_archive = nullptr) {
    const auto fail = [](std::string message) -> core::Result<void> {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    const auto archiving = std::chrono::steady_clock::now();
#if defined(CRUCIBLE_ARCHIVER)
    constexpr llvm::StringLiteral configured_archiver{CRUCIBLE_ARCHIVER};
#else
    constexpr llvm::StringLiteral configured_archiver{""};
#endif
#ifdef _WIN32
    const auto tool = resolve_native_tool({"llvm-lib"}, configured_archiver);
    if (!tool) return fail("native archive tool not found; supply llvm-lib.exe beside crucible or on PATH");
#else
    const auto tool = resolve_native_tool({"llvm-ar", "ar"}, configured_archiver);
    if (!tool) return fail("native archive tool not found; supply llvm-ar or ar beside crucible or on PATH");
#endif
    const auto& archiver = *tool;
    auto temporary = output; temporary += ".new";
    std::error_code cleanup; std::filesystem::remove(temporary, cleanup);
#ifdef _WIN32
    std::vector<std::string> storage{archiver, "/nologo", "/out:"+temporary.string(), object_path.string()};
#else
    std::vector<std::string> storage{archiver, "rcs", temporary.string(), object_path.string()};
#endif
    for (const auto& object:foreign_objects)storage.push_back(object.string());
    struct NativeObjects {
        std::vector<std::filesystem::path> paths;
        ~NativeObjects() { for (const auto& path : paths) { std::error_code ec; std::filesystem::remove(path, ec); } }
    } generated;
    for (const auto& bytes : native_objects) {
        if (stop.stop_requested()) return fail("compilation cancelled");
        if (!bytes || bytes->empty()) return fail("missing generated native object snapshot");
        llvm::SmallVector<char, 128> temporary_object;
        if (auto ec = llvm::sys::fs::createTemporaryFile("crucible-generated", object_extension, temporary_object))
            return fail("cannot stage generated native object: " + ec.message());
        auto path = std::filesystem::u8path(std::string(temporary_object.begin(), temporary_object.end()));
        generated.paths.push_back(path);
        std::ofstream out(path, std::ios::binary);
        out.write(bytes->data(), static_cast<std::streamsize>(bytes->size()));
        out.close();
        if (!out) return fail("cannot write generated native object snapshot");
        storage.push_back(std::string(temporary_object.begin(), temporary_object.end()));
    }
    std::vector<llvm::StringRef> arguments;
    for (const auto& item:storage)arguments.emplace_back(item);
    std::string error; bool failed{};
    const int result = execute_captured(archiver, arguments, 0, error, failed);
    timings.linking = std::chrono::steady_clock::now() - archiving;
    if (failed || result != 0) { std::filesystem::remove(temporary, cleanup); return fail("LLVM archive creation failed: "+error); }
    if (captured_thread_archive) {
        const auto length=std::filesystem::file_size(temporary,cleanup);
        if (cleanup || length>16*1024*1024) {std::filesystem::remove(temporary,cleanup);return fail("thread forwarding archive exceeds bounded producer evidence");}
        std::ifstream input(temporary,std::ios::binary);
        std::string bytes(static_cast<usize>(length),'\0');
        if (!input.read(bytes.data(),static_cast<std::streamsize>(length))) {
            std::filesystem::remove(temporary,cleanup);return fail("cannot capture compiler-emitted thread archive");
        }
        *captured_thread_archive=std::make_shared<const std::string>(std::move(bytes));
    }
    // Avoid retaining obsolete archive members on rebuild.
    std::filesystem::rename(temporary, output, cleanup);
    if (cleanup) { std::filesystem::remove(temporary, cleanup); return fail("cannot publish static library"); }
    return {};
}

} // namespace backend
