#pragma once

#include "frontend/ast/builder.hpp"
#include "frontend/ast/revision_rebase.hpp"
#include "frontend/parser/parser.hpp"
#include "intermediate/source_rebase.hpp"
#include <memory>
#include <map>

namespace driver {

// Captured before intermediate lowering mutates expressions/declarations.
// This is an optional additional cache: failure or memory pressure leaves the
// semantic Program cache independently usable.
struct RetainedAST {
    frontend::ast::ast_context context;
    frontend::ast::ast_builder::Environment environment;
    std::shared_ptr<const frontend::ast::RevisionRoots> roots;
    usize revisions{},charge{};
    static constexpr usize max_charge=48*1024*1024;
    static constexpr usize max_revisions=16;

    static usize estimate(const frontend::ast::ast_context& context,const frontend::ast::ast_builder::Environment& environment) {
        return 2*(frontend::ast::ast_storage_bytes(context)+environment.size()*sizeof(frontend::ast::ast_builder::EnvironmentEntry));
    }
    RetainedAST(frontend::ast::ast_context context,frontend::ast::ast_builder::Environment environment,usize revisions,usize charge,
        std::shared_ptr<const frontend::ast::RevisionRoots> previous_roots={})
        :context(std::move(context)),environment(std::move(environment)),
         roots(previous_roots?std::move(previous_roots):std::make_shared<const frontend::ast::RevisionRoots>(this->context)),revisions(revisions),charge(charge) {}
    static bool admissible(const frontend::ast::ast_context& context,usize revisions,usize charge) {
        return revisions<max_revisions&&charge<=max_charge&&context.resolved_references.empty()&&context.resolved_calls.empty();
    }
    static std::shared_ptr<const RetainedAST> capture(const frontend::ast::ast_context& context,
        const frontend::ast::ast_builder::Environment& environment,usize revisions=0) {
        const auto charge=estimate(context,environment);
        if(!admissible(context,revisions,charge))return {};
        return std::make_shared<const RetainedAST>(context,environment,revisions,charge);
    }
    static std::shared_ptr<const RetainedAST> capture_moved(frontend::ast::ast_context&& context,
        const frontend::ast::ast_builder::Environment& environment,usize revisions,
        std::shared_ptr<const frontend::ast::RevisionRoots> roots) {
        const auto charge=estimate(context,environment);
        if(!admissible(context,revisions,charge))return {};
        return std::make_shared<const RetainedAST>(std::move(context),environment,revisions,charge,std::move(roots));
    }

};

inline SourceSpan syntax_span(const frontend::syntax_tree& tree,const frontend::SourceFile& file,
    frontend::syntax_node::ID id) {
    const auto& node=tree.get(id);
    const auto begin=tree.position(node.begin),end=tree.position(node.end);
    auto index=[&](auto position){return position.token_index<file.tokens.size()?
        file.tokens[position.token_index].offset+position.byte_offset:file.contents.size();};
    const auto first=index(begin),last=index(end);
    return {first,last>=first?last-first:0,file.id};
}

inline std::map<usize,frontend::syntax_node::ID> ordinary_blocks(const frontend::syntax_tree& tree,
    const frontend::SourceFile& file) {
    std::map<usize,frontend::syntax_node::ID> result;
    using K=frontend::syntax_kind;
    for (usize index=0;index<tree.nodes.size();++index) {
        const auto kind=tree.nodes[index].kind;
        if(kind!=K::function&&kind!=K::fallible_function&&kind!=K::foreign_function)continue;
        const auto children=tree.children(frontend::syntax_node::ID{static_cast<u32>(index+1)});
        if(children.empty()||children.back().value.kind!=K::block)continue;
        const auto block=children.back().id;
        result.emplace(syntax_span(tree,file,block).offset,block);
    }
    return result;
}

inline bool restore_warnings(frontend::SourceFile& file,const frontend::syntax_tree& tree,
    const IdentifierTable& names) {
    file.warning_suppressions.clear();
    for(const auto& item:tree.warning_suppressions) {
        if(item.identifier_token>=file.tokens.size()||item.begin_token>=file.tokens.size()||
            !item.end_token||item.end_token>file.tokens.size())return false;
        const auto name=names.find(file.tokens[item.identifier_token].text);
        if(!core::known_warning_code(name))return false;
        const auto& last=file.tokens[item.end_token-1];
        file.warning_suppressions.push_back({std::string(name),file.tokens[item.begin_token].offset,last.offset+last.length});
    }
    return true;
}

} // namespace driver
