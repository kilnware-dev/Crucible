#include "frontend/ast/builder.hpp"

namespace frontend::ast {

ast_builder::ast_builder(ast_context& context, SourceFileTable& sources, core::Diagnostics& diagnostics)
    : context(context), sources(sources), diagnostics(diagnostics) {}

void ast_builder::record_resolved_reference(Expression::ID expression, Declaration::ID declaration) {
    context.resolved_references.push_back(ResolvedReference{expression, declaration});
}

void ast_builder::record_resolved_call(Expression::ID expression, decl::FunctionInstance::ID instance) {
    context.resolved_calls.push_back(ResolvedCall{expression, instance});
}

} // namespace frontend::ast
