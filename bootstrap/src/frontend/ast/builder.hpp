#pragma once

#include "core/diagnostic.hpp"
#include "frontend/ast/context.hpp"
#include "frontend/source.hpp"
#include "frontend/parser/tree.hpp"

namespace frontend::ast {

enum class CandidateEligibility : u08 {
    Eligible,
    ExplicitConstraintFailed
};

enum class BodyObligationResult : u08 {
    Satisfied,
    SelectedInstanceFailed
};

class ast_builder {
public:
    ast_builder(ast_context& context, SourceFileTable& sources, core::Diagnostics& diagnostics);

    core::Result<std::vector<Declaration::ID>> build(const syntax_tree& tree,
                                                      syntax_node::ID root, SourceFile::ID source);

    core::Result<void> index_environment(const syntax_tree&, syntax_node::ID, SourceFile::ID);

    CandidateEligibility evaluate_explicit_constraints(Declaration::ID candidate);
    BodyObligationResult validate_selected_instance(decl::FunctionInstance::ID instance);
    void record_resolved_reference(Expression::ID expression, Declaration::ID declaration);
    void record_resolved_call(Expression::ID expression, decl::FunctionInstance::ID instance);

private:
    struct build_state;
    struct EnvironmentEntry {
        std::string name;
        SourceSpan span;
        bool exported{};
        bool concept_declaration{};
        bool type_declaration{};
        bool namespace_declaration{};
        std::vector<std::string> requirements;
    };
    std::vector<EnvironmentEntry> environment;
    ast_context& context;
    SourceFileTable& sources;
    core::Diagnostics& diagnostics;
};

} // namespace frontend::ast
