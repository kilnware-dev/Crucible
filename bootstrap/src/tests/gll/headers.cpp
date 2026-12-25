#include "frontend/ast/builder.hpp"
#include "frontend/ast/context.hpp"
#include <catch2/catch_test_macros.hpp>

TEST_CASE("AST context and builder setup") {
    IdentifierTable identifiers{};
    frontend::SourceFileTable sources{identifiers};
    frontend::ast::ast_context context{};
    core::Diagnostics diagnostics{};
    frontend::ast::ast_builder builder{context, sources, diagnostics};

    REQUIRE(context.declarations.pool<frontend::ast::decl::Function>().empty());
    REQUIRE(context.declarations.pool<frontend::ast::decl::Class>().empty());
    REQUIRE(diagnostics.errors.empty());
}
