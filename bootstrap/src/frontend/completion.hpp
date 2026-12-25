#pragma once

#include "frontend/ast/context.hpp"
#include "frontend/source.hpp"

namespace frontend {

// Immutable editor snapshot. No parser or lowering state is consulted after construction.
class CompletionIndex {
public:
    struct Item {
        std::string label, detail, sort, replacement;
        int kind{};
        usize begin{}, end{};
    };
    struct Hover { std::string text; usize begin{}, end{}; };

    CompletionIndex(std::shared_ptr<const IdentifierTable> identifiers,
                    std::shared_ptr<const SourceFileTable> sources, const ast::ast_context& context);
    std::vector<Item> complete(const std::filesystem::path&, usize offset) const;
    std::optional<Hover> hover(const std::filesystem::path&, usize offset) const;

private:
    struct Symbol {
        std::string name, detail, type, owner;
        int kind{};
        SourceSpan span{}, visibility{};
        bool exported{}, forward{}, private_member{}, instance{};
        usize local_begin{}, local_end{};
    };
    struct Scope {
        SourceFile::ID file;
        usize begin{}, end{};
        std::string prefix, owner;
        bool local{};
    };
    std::shared_ptr<const IdentifierTable> identifiers;
    std::shared_ptr<const SourceFileTable> sources;
    std::vector<Symbol> symbols;
    std::vector<Scope> scopes;
    const SourceFile* file_at(const std::filesystem::path&) const;
    Scope scope_at(SourceFile::ID, usize) const;
    void recover(const SourceFile&);
};

}
