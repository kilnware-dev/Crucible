#include "frontend/ast/storage.hpp"
#include <catch2/catch_test_macros.hpp>

TEST_CASE("Core AST storage rejects invalid identifiers") {
    {
        frontend::ast::ExpressionStorage storage;
        REQUIRE(!storage.contains(frontend::ast::Expression::ID{}));
        frontend::ast::Expression::ID invalid{
            frontend::ast::Expression::Kind{6}, frontend::ast::Expression::Index{1}, {}};
        REQUIRE(!storage.contains(invalid));
        frontend::ast::Expression::ID missing{
            frontend::ast::Expression::Kind{1}, frontend::ast::Expression::Index{1}, {}};
        REQUIRE(!storage.contains(missing));
    }
}
