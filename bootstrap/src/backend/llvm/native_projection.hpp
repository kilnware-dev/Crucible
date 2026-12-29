#pragma once

#include <llvm/IR/Module.h>
#include <llvm/IR/ModuleSlotTracker.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace backend {

// LLVM's complete textual IR records are the immutable semantic input.
// This is not a lossy structural hash: attributes, types, layout, metadata,
// constants and instruction operands all remain represented. Each record is
// compared once with its previous exact bytes, then shared by dependent units.
using NativeRecord = std::shared_ptr<const std::string>;
struct NativeGlobalRecords {
    NativeRecord definition;
    NativeRecord prototype;
};
struct NativeProjection {
    std::string context;
    std::unordered_map<std::string, NativeGlobalRecords> symbols;
};

inline NativeRecord native_record(std::string_view text, const NativeRecord& previous = {}) {
    if (previous && *previous == text) return previous;
    return std::make_shared<const std::string>(text);
}

// The module writer emits global variables and functions in list order.
// Use its complete IR once, not one writer/bitcode encoder per physical unit.
// Fail closed to full native unit serialization on unrecognized top-level
// syntax, incomplete records, anonymous globals, or any mismatch with the
// source module's global/function list.
inline std::optional<NativeProjection> project_native_records(const llvm::Module& module,
    const NativeProjection* old, std::stop_token stop = {}) {
    for (const auto& global : module.global_values())
        if (!global.hasName()) return std::nullopt;
    if (stop.stop_requested()) return std::nullopt;

    std::string text;
    llvm::raw_string_ostream stream(text);
    module.print(stream, nullptr);
    stream.flush();
    // Bound the immutable record table retained across revisions. Larger
    // programs safely use the existing exact bitcode cache path.
    if (text.size() > 64 * 1024 * 1024) return std::nullopt;

    NativeProjection projection;
    llvm::ModuleSlotTracker slots(&module, false);
    const auto operand = [&](const llvm::GlobalValue& value) {
        std::string spelling;
        llvm::raw_string_ostream out(spelling);
        value.printAsOperand(out, false, slots);
        out.flush();
        return spelling;
    };
    auto global = module.global_begin(), global_end = module.global_end();
    auto function = module.begin(), function_end = module.end();
    auto prior = [&](llvm::StringRef name) -> const NativeGlobalRecords* {
        if (!old) return nullptr;
        auto match = old->symbols.find(name.str());
        return match == old->symbols.end() ? nullptr : &match->second;
    };
    const auto register_record = [&](llvm::StringRef name, std::string_view definition,
        std::string_view prototype) {
        const auto* previous = prior(name);
        NativeGlobalRecords records;
        records.definition = native_record(definition, previous ? previous->definition : NativeRecord{});
        records.prototype = definition == prototype ? records.definition :
            native_record(prototype, previous ? previous->prototype : NativeRecord{});
        return projection.symbols.emplace(name.str(), std::move(records)).second;
    };

    // LLVM escapes newlines in symbol names, byte strings and metadata.
    // These are physical lines; a function's closing brace is at column zero.
    const std::string_view ir(text);
    size_t position = 0;
    const auto line = [&] {
        const auto begin = position;
        const auto end = ir.find('\n', position);
        position = end == std::string_view::npos ? ir.size() : end + 1;
        return ir.substr(begin, position - begin);
    };
    while (position < ir.size()) {
        if (stop.stop_requested()) return std::nullopt;
        const auto begin = position;
        const auto header = line();
        if (header.starts_with('@')) {
            if (global == global_end || !header.starts_with(operand(*global) + " =") ||
                !register_record(global++->getName(), header, header))
                return std::nullopt;
            continue;
        }
        const bool definition = header.starts_with("define ");
        if (definition || header.starts_with("declare ")) {
            if (function == function_end || function->isDeclaration() == definition ||
                header.find(operand(*function) + "(") == std::string_view::npos)
                return std::nullopt;
            if (definition) {
                if (!header.ends_with(" {\n")) return std::nullopt;
                bool closed = false;
                while (position < ir.size()) {
                    if (line() == "}\n") { closed = true; break; }
                    if (stop.stop_requested()) return std::nullopt;
                }
                if (!closed) return std::nullopt;
            }
            if (!register_record(function++->getName(), ir.substr(begin, position - begin), header))
                return std::nullopt;
            continue;
        }
        // Comments and spacing are not IR. All other top-level state is
        // retained verbatim; including all identified type/attribute/metadata
        // records is conservative when unrelated new types are introduced.
        if (header == "\n" || header.starts_with(';')) continue;
        if (!(header.starts_with("source_filename = ") || header.starts_with("target ") ||
            header.starts_with('%') || header.starts_with("attributes #") ||
            header.starts_with('!')))
            return std::nullopt;
        projection.context.append(header);
    }
    if (global != global_end || function != function_end) return std::nullopt;
    return projection;
}

enum class NativeRecordRole : unsigned char { definition, imported, declaration };
struct NativeUnitRecord {
    NativeRecordRole role{};
    NativeRecord data;
    bool operator==(const NativeUnitRecord&) const = default;
};

} // namespace backend
