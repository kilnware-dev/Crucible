#include "frontend/ast/storage.hpp"
#include "intermediate/statement_lowering.hpp"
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

TEST_CASE("Lexical lookup preserves scope floor and addressability") {
    using namespace intermediate;
    IdentifierTable identifiers;
    const auto name = identifiers.intern("value");
    const auto hidden_name = identifiers.intern("hidden");
    const auto absent = identifiers.intern("absent");
    std::vector<std::vector<LocalBinding>> scopes{
        {{.name = name, .address = Value::ID{1}}, {.name = hidden_name, .address = Value::ID{2}}},
        {{.name = name, .address = Value::ID{3}}, {.name = name, .value = Value::ID{4}, .relocated = true}}
    };
    REQUIRE(lookup_local(scopes, 0, name, LocalLookupMode::read) == &scopes[1][1]);
    REQUIRE(lookup_local(scopes, 0, name, LocalLookupMode::all) == &scopes[1][1]);
    REQUIRE(lookup_local(scopes, 0, name, LocalLookupMode::addressable) == &scopes[1][0]);
    REQUIRE(lookup_local(scopes, 1, hidden_name, LocalLookupMode::all) == nullptr);
    REQUIRE(lookup_local(scopes, 0, hidden_name, LocalLookupMode::addressable) == &scopes[0][1]);
    REQUIRE(lookup_local(scopes, 0, absent, LocalLookupMode::read) == nullptr);
    REQUIRE(lookup_local(scopes, scopes.size(), name, LocalLookupMode::all) == nullptr);
    scopes[1].erase(scopes[1].begin());
    REQUIRE(lookup_local(scopes, 0, name, LocalLookupMode::addressable) == &scopes[0][0]);
    REQUIRE(lookup_local(scopes, 1, name, LocalLookupMode::addressable) == nullptr);
}
