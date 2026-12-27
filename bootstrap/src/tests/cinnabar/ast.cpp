#include "frontend/ast/builder.hpp"
#include "frontend/ast/context.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/parser/parser.hpp"
#include <catch2/catch_test_macros.hpp>

TEST_CASE("Cinnabar AST construction") {
    IdentifierTable identifiers;
    frontend::SourceFileTable sources(identifiers);
    const auto source = sources.add(std::filesystem::path{__FILE__}, "fn main() -> i32 { return (42); }");
    const auto& file = sources.get(source);

    auto parsed =
        frontend::parse_source(file.tokens);
    REQUIRE(parsed.roots.size() == 1);

    frontend::ast::ast_context context;
    core::Diagnostics diagnostics;
    frontend::ast::ast_builder builder(context, sources, diagnostics);
    auto declarations = builder.build(parsed.tree, parsed.roots.front(), source);
    REQUIRE((declarations && declarations->size() == 1));
    const auto& function = context.declarations.get<frontend::ast::decl::Function>(declarations->front());
    REQUIRE(identifiers.find(function.name) == "main");
    REQUIRE(function.function_abi == "\"C\"");
    REQUIRE(context.types.builtin(function.return_type).kind == frontend::Token::Kind::kw_i32);
    REQUIRE(context.template_parameter_lists.at(function.template_parameters.index()).parameters.empty());
    const auto& body = context.statements.get<frontend::ast::stmt::Block>(function.body);
    REQUIRE(body.statements.size() == 1);
    const auto& statement = context.statements.get<frontend::ast::stmt::Return>(body.statements.front());
    const auto& literal = context.expressions.get<frontend::ast::expr::Integer>(statement.expression);
    REQUIRE(identifiers.find(literal.digits) == "42");
    REQUIRE((statement.expression.span.offset == 27 && statement.expression.span.length == 2));

    const auto reference_source =
        sources.add(std::filesystem::path{__FILE__}.parent_path() / "grammar.cpp", "fn f(i32 x) -> i32 { return x; }");
    const auto& reference_file = sources.get(reference_source);
    auto reference_parse = frontend::parse_source(reference_file.tokens);
    REQUIRE(reference_parse.roots.size() == 1);
    auto reference_declarations =
        builder.build(reference_parse.tree, reference_parse.roots.front(), reference_source);
    REQUIRE(reference_declarations);
    const auto& reference_function =
        context.declarations.get<frontend::ast::decl::Function>(reference_declarations->front());
    const auto& reference_body = context.statements.get<frontend::ast::stmt::Block>(reference_function.body);
    const auto& reference_return =
        context.statements.get<frontend::ast::stmt::Return>(reference_body.statements.front());
    const auto& reference = context.expressions.get<frontend::ast::expr::Reference>(reference_return.expression);
    REQUIRE(identifiers.find(reference.name) == "x");
}

TEST_CASE("class AST retains member functions and their owner") {
    IdentifierTable identifiers{};
    frontend::SourceFileTable sources{identifiers};
    const auto source = sources.add(std::filesystem::path{__FILE__},
                                    "class Counter { public: fn value(this) -> i32 { return 1; } }");
    const auto& file = sources.get(source);

    auto parsed = frontend::parse_source(file.tokens);
    REQUIRE(parsed.roots.size() == 1);

    frontend::ast::ast_context context{};
    core::Diagnostics diagnostics{};
    frontend::ast::ast_builder builder{context, sources, diagnostics};
    auto declarations = builder.build(parsed.tree, parsed.roots.front(), source);
    REQUIRE(declarations);

    const auto& class_declaration = context.declarations.pool<frontend::ast::decl::Class>().front();
    REQUIRE(class_declaration.methods.size() == 1);
    const auto& method = context.declarations.pool<frontend::ast::decl::Function>().at(
        class_declaration.methods.front().index());
    REQUIRE(method.owner_class == class_declaration.id);
    REQUIRE(identifiers.find(method.name) == "Counter::value");
}

TEST_CASE("AST retains every top-level declaration and constructor initializer") {
    IdentifierTable identifiers{};
    frontend::SourceFileTable sources{identifiers};
    const auto source = sources.add(std::filesystem::path{__FILE__},
        "class Counter { i32 value; fn Counter(i32 initial) : this.value = initial {} } "
        "fn main() -> i32 { return 0; }");
    const auto& file = sources.get(source);

    auto parsed = frontend::parse_source(file.tokens);
    REQUIRE(parsed.roots.size() == 1);

    frontend::ast::ast_context context{};
    core::Diagnostics diagnostics{};
    frontend::ast::ast_builder builder{context, sources, diagnostics};
    auto declarations = builder.build(parsed.tree, parsed.roots.front(), source);
    REQUIRE(declarations);
    REQUIRE(declarations->size() == 3);

    const auto& class_declaration = context.declarations.pool<frontend::ast::decl::Class>().front();
    REQUIRE(class_declaration.methods.size() == 1);
    const auto& constructor = context.declarations.pool<frontend::ast::decl::Function>().at(
        class_declaration.methods.front().index());
    REQUIRE(constructor.kind == frontend::ast::decl::Function::Kind::Constructor);
    REQUIRE(constructor.has_receiver);
    REQUIRE(constructor.receiver_mutable);
    REQUIRE(constructor.constructor_initializers.size() == 1);

    const auto& main_function = context.declarations.pool<frontend::ast::decl::Function>().back();
    REQUIRE(identifiers.find(main_function.name) == "main");
}



TEST_CASE("qualified namespace declarations preserve the complete prefix") {
    IdentifierTable identifiers;
    frontend::SourceFileTable sources(identifiers);
    const auto source = sources.add(std::filesystem::path{__FILE__},
        "namespace std::io { namespace detail::internal { fn f() {} } }"
        "namespace std { namespace io { fn g() {} } }");

    auto parsed = frontend::parse_source(sources.get(source).tokens);
    REQUIRE(parsed.roots.size() == 1);
    frontend::ast::ast_context context;
    core::Diagnostics diagnostics;
    frontend::ast::ast_builder builder(context, sources, diagnostics);
    auto indexed = builder.index_environment(parsed.tree, parsed.roots.front(), source);
    INFO((indexed ? "" : indexed.error().message()));
    REQUIRE(indexed);
    auto declarations = builder.build(parsed.tree, parsed.roots.front(), source);
    INFO((declarations ? "" : declarations.error().message()));
    REQUIRE(declarations);
    REQUIRE(declarations->size() == 2);
    REQUIRE(identifiers.find(context.declarations.get<frontend::ast::decl::Function>(declarations->at(0)).name)
        == "std::io::detail::internal::f");
    REQUIRE(identifiers.find(context.declarations.get<frontend::ast::decl::Function>(declarations->at(1)).name)
        == "std::io::g");
}

TEST_CASE("Templated class forward declaration retains its parameters") {
    IdentifierTable identifiers;
    frontend::SourceFileTable sources{identifiers};
    const auto source = sources.add(std::filesystem::path{__FILE__},
        "template<typename T, usize N> class vec;");

    auto parsed = frontend::parse_source(sources.get(source).tokens);
    REQUIRE(parsed.roots.size() == 1);
    frontend::ast::ast_context context;
    core::Diagnostics diagnostics;
    frontend::ast::ast_builder builder{context, sources, diagnostics};
    REQUIRE(builder.build(parsed.tree, parsed.roots.front(), source));
    const auto& cls = context.declarations.pool<frontend::ast::decl::Class>().front();
    REQUIRE(cls.incomplete);
    REQUIRE(context.template_parameter_lists.at(cls.template_parameters.index()).parameters.size() == 2);
}

TEST_CASE("Special members have implicit mutable receivers") {
    for (const auto* code : {"class Item { fn Item(mut this) {} }", "class Item { fn Item(this) {} }", "class Item { fn ~Item(this) {} }", "class Item { fn ~Item(mut this) {} }", "class Item { fn ~Item(i32 n) {} }"}) {
        IdentifierTable identifiers;
        frontend::SourceFileTable sources(identifiers);
        auto source = sources.add(std::filesystem::path{__FILE__}, code);
        auto parsed = frontend::parse_source(sources.get(source).tokens);
        REQUIRE(!parsed.roots.empty());
        frontend::ast::ast_context context;
        core::Diagnostics diagnostics;
        frontend::ast::ast_builder builder(context, sources, diagnostics);
        REQUIRE_FALSE(builder.build(parsed.tree, parsed.roots.front(), source));
    }
    IdentifierTable identifiers;
    frontend::SourceFileTable sources(identifiers);
    auto source = sources.add(std::filesystem::path{__FILE__},
        "class Item { i32 n; fn Item() { this.n = 1; } fn ~Item() { this.n = 0; } fn read(this) -> i32 { return this.n; } fn write(mut this) { this.n = 2; } }");
    auto parsed = frontend::parse_source(sources.get(source).tokens);
    REQUIRE(!parsed.roots.empty());
    frontend::ast::ast_context context;
    core::Diagnostics diagnostics;
    frontend::ast::ast_builder builder(context, sources, diagnostics);
    REQUIRE(builder.build(parsed.tree, parsed.roots.front(), source));
    const auto& methods = context.declarations.pool<frontend::ast::decl::Function>();
    REQUIRE(methods.size() == 4);
    REQUIRE(methods.at(0).has_receiver);
    REQUIRE(methods.at(0).receiver_mutable);
    REQUIRE(methods.at(1).has_receiver);
    REQUIRE(methods.at(1).receiver_mutable);
    REQUIRE(methods.at(2).has_receiver);
    REQUIRE_FALSE(methods.at(2).receiver_mutable);
    REQUIRE(methods.at(3).has_receiver);
    REQUIRE(methods.at(3).receiver_mutable);
}

TEST_CASE("entry failure declarations are semantic errors, even when no failure is raised") {
    for (const char* text : {
        "fn main(i32 argc, char** argv) -> i32 ! var { return 0; }",
        "fn main(i32 argc, char** argv) -> i32 ! bool { return 0; }"
    }) {
        IdentifierTable identifiers;
        frontend::SourceFileTable sources(identifiers);
        auto source = sources.add(std::filesystem::path{__FILE__}, text);
        auto parsed = frontend::parse_source(sources.get(source).tokens);
        REQUIRE(parsed.roots.size() == 1);
        frontend::ast::ast_context context;
        core::Diagnostics diagnostics;
        frontend::ast::ast_builder builder(context, sources, diagnostics);
        auto declarations = builder.build(parsed.tree, parsed.roots.front(), source);
        REQUIRE_FALSE(declarations);
        REQUIRE(declarations.error().code() == core::make_error_code(core::ErrorCode::SemanticError));
    }
}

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
