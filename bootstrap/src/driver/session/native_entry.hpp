#pragma once

#include "frontend/ast/context.hpp"
#include "frontend/source.hpp"
#include "intermediate/program.hpp"

#include <llvm/BinaryFormat/Magic.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Error.h>

#include <set>
#include <span>

namespace driver {

// Inspect the same captured bytes that the build will link. The archive index
// alone is insufficient: COFF import libraries and data symbols cannot supply
// the executable's native C entry point.
inline core::Result<usize> archive_main_count(
    const std::filesystem::path& path, const frontend::SourceFileTable::Reader& reader) {
    auto bytes = reader(path);
    if (!bytes || llvm::identify_magic(llvm::StringRef(*bytes)) != llvm::file_magic::archive)
        return 0;
    const auto fail = [&](llvm::Error error) -> core::Result<usize> {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, {},
            "cannot inspect native entry in " + path.string() + ": " + llvm::toString(std::move(error))});
    };
    const auto identifier = path.string();
    auto archive = llvm::object::Archive::create(llvm::MemoryBufferRef(*bytes, identifier));
    if (!archive) return fail(archive.takeError());

    // A thin archive refers to separately mutable files outside this capture.
    if ((*archive)->isThin()) return 0;

    usize count = 0;
    for (const auto& indexed : (*archive)->symbols()) {
        if (indexed.getName() != "main") continue;
        auto member = indexed.getMember();
        if (!member) return fail(member.takeError());
        auto binary = member->getAsBinary();
        if (!binary) return fail(binary.takeError());
        const auto* object = llvm::dyn_cast<llvm::object::ObjectFile>(binary->get());
        if (!object) continue;
        for (const auto& symbol : object->symbols()) {
            auto name = symbol.getName();
            if (!name) return fail(name.takeError());
            if (*name != "main") continue;
            auto flags = symbol.getFlags();
            if (!flags) return fail(flags.takeError());
            auto type = symbol.getType();
            if (!type) return fail(type.takeError());
            using S = llvm::object::BasicSymbolRef;
            if ((*flags & S::SF_Undefined) == 0 && (*flags & S::SF_Global) != 0 &&
                *type == llvm::object::SymbolRef::ST_Function) ++count;
        }
    }
    return count;
}

inline core::Result<intermediate::Function::ID> validate_native_entry(
    const intermediate::Program& program, const frontend::ast::ast_context& context,
    const frontend::SourceFileTable& sources, const IdentifierTable& identifiers,
    const frontend::SourceFileTable::Reader& reader, bool executable, bool editor_only,
    std::span<const std::filesystem::path> editor_links) {
    const auto fail = [](SourceSpan span, std::string message) -> core::Result<intermediate::Function::ID> {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, std::move(message)});
    };
    using K = frontend::Token::Kind;
    const auto primitive = [&](intermediate::Type type, K kind, u32 depth) {
        const auto* definition = program.find(type.class_type);
        return definition && !definition->declaration.index && definition->builtin_type == kind &&
            type.pointer_depth == depth && !type.reference_access && !type.mutable_pointers;
    };
    const auto& declarations = context.declarations.pool<frontend::ast::decl::Function>();
    intermediate::Function::ID entry;
    for (const auto& fn : program.functions) {
        if (!fn.id || fn.external || identifiers.find(fn.name) != "main") continue;
        if (fn.span.file && sources.get(fn.span.file).imported_library_source) continue;
        if (entry) return fail(fn.span, "multiple definitions of executable entry point");
        entry = fn.id;
        bool declares_failures = false;
        if (fn.declaration.kind == context.declarations.kind<frontend::ast::decl::Function>() && fn.declaration.index) {
            const auto& declaration = declarations.at(fn.declaration.index.index());
            declares_failures = declaration.infer_failures || !declaration.failure_types.empty();
        }
        if (declares_failures || !primitive(fn.return_type, K::kw_i32, 0) || fn.parameters.size() != 2 ||
            !primitive(fn.parameters[0].type, K::kw_i32, 0) || !primitive(fn.parameters[1].type, K::kw_char, 2)) {
            return fail(fn.span,
                "executable entry point must be fn main(i32, char**) -> i32 without a failure declaration");
        }
    }
    // Static libraries may supply main, but are never required to. Validate
    // their Cinnabar signature before emitting an archive.
    if (!executable) return entry;

    std::set<std::filesystem::path> visited;
    usize linked_entries = 0;
    const auto links = editor_only ? editor_links :
        std::span<const std::filesystem::path>{program.native_links};
    for (const auto& link : links) {
        if (!visited.insert(frontend::SourceFileTable::canonicalize(link)).second) continue;
        auto count = archive_main_count(link, reader);
        if (!count) return std::unexpected(count.error());
        linked_entries += *count;
        if (linked_entries > 1 || (entry && linked_entries))
            return fail({}, "multiple definitions of executable entry point");
    }
    if (!entry && !linked_entries && program.foreign_sources.empty()) {
        // Source-only editor analysis intentionally does not build dependency
        // archives. A visible provider definition will be validated when its
        // own artifact builds, and checked again against the archive above.
        if (editor_only)
            for (const auto& declaration : declarations)
                if (declaration.span.file && declaration.body.kind &&
                    identifiers.find(declaration.name) == "main" &&
                    sources.get(declaration.span.file).imported_library_source) return entry;
        return fail({}, "executable target must define main");
    }
    return entry;
}

} // namespace driver
