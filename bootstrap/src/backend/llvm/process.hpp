#pragma once

#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>

namespace backend {

inline int execute_captured(llvm::StringRef executable, llvm::ArrayRef<llvm::StringRef> arguments,
    unsigned timeout, std::string& error, bool& failed) {
    llvm::SmallVector<char, 128> stdout_path, stderr_path;
    struct Logs {
        llvm::SmallVector<char, 128>& out;
        llvm::SmallVector<char, 128>& err;
        ~Logs() {
            if (!out.empty()) llvm::sys::fs::remove(llvm::StringRef(out.data(), out.size()));
            if (!err.empty()) llvm::sys::fs::remove(llvm::StringRef(err.data(), err.size()));
        }
    } logs{stdout_path, stderr_path};
    const auto create = [&](llvm::SmallVectorImpl<char>& path) {
        return llvm::sys::fs::createTemporaryFile("crucible-tool", "log", path);
    };
    if (auto ec = create(stdout_path)) { error = ec.message(); failed = true; return -1; }
    if (auto ec = create(stderr_path)) { error = ec.message(); failed = true; return -1; }
    const llvm::StringRef out(stdout_path.data(), stdout_path.size()), err(stderr_path.data(), stderr_path.size());
    const std::array<std::optional<llvm::StringRef>, 3> redirects{std::nullopt, out, err};
    const auto code = llvm::sys::ExecuteAndWait(executable, arguments, std::nullopt, redirects, timeout, 0,
        &error, &failed);
    const auto read = [](llvm::StringRef path) {
        std::ifstream input(std::filesystem::u8path(path.str()), std::ios::binary);
        std::string text;
        char buffer[8192];
        constexpr std::size_t limit = 1024 * 1024;
        while (input && text.size() < limit) {
            input.read(buffer, std::min<std::size_t>(sizeof(buffer), limit - text.size()));
            text.append(buffer, static_cast<std::size_t>(input.gcount()));
        }
        if (input.peek() != std::char_traits<char>::eof()) text += "\n[child log truncated]\n";
        return text;
    };
    auto output = read(out);
    auto diagnostics = read(err);
    if (!failed && code == 0) {
        if (!output.empty()) std::cerr << output << std::flush;
        if (!diagnostics.empty()) std::cerr << diagnostics << std::flush;
    } else {
        if (!output.empty()) error += "\n" + output;
        if (!diagnostics.empty()) error += "\n" + diagnostics;
    }
    return code;
}

} // namespace backend
