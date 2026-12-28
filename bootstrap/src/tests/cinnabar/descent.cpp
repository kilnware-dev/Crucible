#include "frontend/lexer/lexer.hpp"
#include "frontend/parser/parser.hpp"

#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>

TEST_CASE("Recursive descent regression") {
    IdentifierTable identifiers;

    using K = frontend::Token::Kind;
    const auto check = [&](bool condition, const char* message) {
        INFO(message);
        CHECK(condition);
    };
    const auto parse = [&](std::string_view source) {
        return frontend::parse_source(frontend::lex(source, identifiers));
    };
    for (const auto* source : {
        "fn main() -> i32 { return 1 + 2 * 3; }",
        "meta const u32 value = 7;",
        "namespace win32 { export meta const u32 INFINITE = 0xffffffff; }",
        "export meta const u32 u32::max = 4294967295;",
        "export fn rtvk_mutex_lock(mut Mutex* mutex) -> void;",
        "fn value(i32 argument) -> i32; fn value(i32 argument) -> i32 { return argument; }",
        "fn value(i32 argument = 42) -> i32 { return argument; }",
        "using Pointer = (extern \"system\" fn(i32, mut void*) -> void)*;",
        "using Nested = Box<Box<i32>>;",
        "requires Ready<i32> fn f() {}",
        "requires concept { fn i32::ready(); } fn f() {}",
        "template<typename T> class Box { using element = T; void | T storage; requires Ready<T> fn reset(mut this) {} }",
        "class C { using number = i32; number n; } fn f() { void | i32 result = g(); }",
        "fn f(void | i32 value) { value ?? { case void: return; case i32: return; }; }",
        "fn f(i32 x) -> i32 { return x >> 2; }",
        "class Handle; fn f() -> Handle* { return Handle*(usize(6)); }",
        "fn f(i32 x) -> i32 { return (x) + 1; }",
        "export extern \"C\" fn vkGetInstanceProcAddr(void* instance, char* name) -> void*;",
        "class C { public: i32 value; fn C() : this.value = 1 {} }",
        "class C { fn operator *(auto this) -> auto(this) i32& { return this.value; } i32 value; }",
        "class C { fn operator ->(this) -> C* { return this.ptr; } C* ptr; }",
        "class C { fn operator *(this) -> i32 { return 1; } fn operator *(this, i32 factor) -> i32 { return factor; } }",
        "class C { fn operator&(this, i32 mask) -> i32 { return mask; } }",
        "class C; fn operator&(C left, C right) -> C;",
        "fn f(C& value) -> C* { return &value; }",
        "fn f(i32 left, i32 right) -> i32 { return left & right; }",
        "class Proxy { fn operator ->(this) -> C& { return this.value; } C value; }",
        "class C { fn operator ->(auto this) -> auto(this) C* ! Missing { return this.ptr; } C* ptr; }",
        "fn f(mut i32& source) -> auto(source) i32& { auto(source) i32 local = 1; return source; }",
        "fn f(mut i32& source) -> mut i32& { return @source; }",
        "fn f(mut i32& source) { accept(@source); }",
        "fn f(C& value) { (*value).field = 1; value->field = 2; value->method(); }",
        "template<typename T, usize N> class Storage { T[N] values; };",
        "enum Colour : u08 { Red, Green } enum class Status : i32 { Ready, Pending }",
        "enum Colour : u08; enum class Status : i32; class Widget;",
        "namespace example { ; class Outer { ; class Inner {};; }; enum class E : i32 {};; }",
        "fn f() { ;; }",
        "fn f() { true.member; }",
        "export namespace api { fn f() {} }",
        "export { import \"api.cb\"; class C {} }",
        "export extern \"C\" namespace api { fn f(); enum class E : i32 {} }",
        "extern \"C\" { export fn f() {} extern \"system\" { dynamic fn g(); } }",
        "extern \"C\" i32 count; extern \"C\" i32 count = 0;",
        "fn f() { value ?? { case void: i32 n = 1; yield; case failure error: i32 n = 2; raise $error; }; }",
        "fn f(i32 n) { switch (n) { case 0: n = 1; fallthrough; case 1: break; } }",
        "fn f() { char c = 'A'; wchar w; dchar d; i32[0] empty; }",
        "fn f() -> usize { return #sizeof(i32[0]); }",
        "module namespace api { fn f() {} }",
        "fn f() { @items[index].update(); }"
    }) {
        auto result = parse(source);
        INFO(source);
        if (result.failure) {
            INFO(result.failure->context << ": " << result.failure->detail
                << " at token " << result.failure->token_index);
            CHECK_FALSE(result.failure.has_value());
        }
        CHECK(result.roots.size() == 1);
        if (result.roots.empty()) continue;
        std::vector<frontend::syntax_node::ID> pending{result.roots.front()};
        while (!pending.empty()) {
            auto id = pending.back();
            pending.pop_back();
            for (auto child : result.tree.child_ids(id)) {
                check(child.index() < result.tree.nodes.size(), "invalid child node");
                if (child.index() < result.tree.nodes.size()) pending.push_back(child);
            }

        }
    }
    {
        auto result = parse("fn f(i32 a, i32 b) -> i32 { return a + b * 3; }");
        using S = frontend::syntax_kind;
        usize binary_count = 0;
        for (const auto& node : result.tree.nodes) {
            if (node.kind != S::binary_expression) continue;
            ++binary_count;
            const auto children = std::span<const frontend::syntax_node::ID>(result.tree.edges)
                .subspan(node.first_child, node.child_count);
            check(children.size() == 3, "binary expression has exactly two operands and an operator");
            if (children.size() != 3) continue;
            if (result.tree.get(children[1]).terminal == K::punc_plus)
                check(result.tree.get(children[2]).kind == S::binary_expression,
                    "multiplication must be nested below addition");
        }
        check(binary_count == 2, "one syntax node per binary operator");
    }
    for (const auto* source : {
        "extern \"C\" export namespace api {}",
        "extern \"system\" export { fn f(); }",
        "class C { fn operator&() {} }",
        "template<> requires IsType<i32> class C;"
    }) {
        auto result = parse(source);
        check(result.roots.empty() && result.failure && !result.failure->detail.empty(), source);
    }
    for (const auto* source : {
        "class C { fn operator&() {} }",
        "class C { fn operator&(this) -> i32 { return 1; } }",
        "class C { fn operator&(mut this) -> i32 { return 1; } }",
        "class C { fn operator&(C value) -> i32 { return 1; } }",
        "class C { fn operator&(this, i32 first, i32 second) -> i32 { return first; } }",
        "class C { delete fn operator&(this); }",
        "class C; fn operator&(C value) -> i32;",
        "class C; fn operator&(C value) -> i32 { return 1; }",
        "template<typename T> fn operator&(T value) -> i32 { return 1; }"
    }) {
        auto result = parse(source);
        INFO(source);
        REQUIRE(result.roots.empty());
        REQUIRE(result.failure);
        CHECK(result.failure->detail.find("unary address-of cannot be overloaded") != std::string::npos);
    }
    for (const auto* source : {
        "meta const u32 u32 = 7;",
        "enum Colour { Red }",
        "enum class Status { Ready }",
        "enum Colour : u08",
        "enum class Status : i32",
        "class Widget",
        "export ;",
    }) {
        auto result = parse(source);
        check(result.roots.empty() && result.failure.has_value(), source);
    }
    {
        auto result = parse("class C {};; enum class E : i32 {};");
        if (!result.roots.empty()) {
            using S = frontend::syntax_kind;
            const auto body = result.tree.children(result.roots.front()).front().id;
            const auto entries = result.tree.children(body);
            check(entries.size() == 5, "semicolons are independent declaration-list entries");
            if (entries.size() == 5) {
                for (usize index : {1u, 2u, 4u}) {
                    const auto item = result.tree.children(entries.at(index).id).front();
                    check(item.value.kind == S::expression_statement, "standalone semicolon is an empty statement");
                }
                for (usize index : {0u, 3u}) {
                    const auto item = result.tree.children(entries.at(index).id).front();
                    check(result.tree.children(item.id).back().value.terminal == K::punc_rbrace,
                        "type definition ends at its closing brace");
                }
            }
        } else check(false, "parse type definitions with standalone semicolons");
    }
    {
        auto result = parse("class Broken { i32 module; }");
        check(result.roots.empty() && result.failure && result.failure->context == "class field declaration" &&
              result.failure->expected == std::vector<K>{K::identifier}, "reserved identifier diagnostic");
    }
    {
        auto result = parse("fn f() -> i32 { return 42 }");
        check(result.roots.empty() && result.failure && result.failure->expected == std::vector<K>{K::punc_semicolon},
              "missing return semicolon diagnostic");
    }
    {
        auto result = parse("using Nested = Box<Box<i32>>;");
        bool first = false, second = false;
        for (const auto& node : result.tree.nodes) {
            if (node.terminal != K::punc_rchevron) continue;
            const auto begin = result.tree.position(node.begin), end = result.tree.position(node.end);
            first |= begin.byte_offset == 0 && end.byte_offset == 1 && begin.token_index == end.token_index;
            second |= begin.byte_offset == 1 && end.byte_offset == 0 && begin.token_index + 1 == end.token_index;
        }
        check(first && second, "nested template closer must preserve both source offsets");
    }
    {
        std::string source;
        for (int i = 0; i < 2048; ++i)
            source += "export class S" + std::to_string(i) + " { i32 field; void* data; }\n";
        auto small = parse(source);
        auto large = parse(source + source);
        check(!small.roots.empty() && !large.roots.empty(), "large declaration lists");
        check(large.statistics.descent_nodes <= small.statistics.descent_nodes * 2,
              "syntax node allocation must scale linearly for repeated declarations");
    }
}

TEST_CASE("mutable receiver designation is a this expression under the prefix marker") {
    IdentifierTable identifiers;
    auto parsed = frontend::parse_source(frontend::lex(
        "class C { fn borrow(mut this) -> mut C& { return @this; } }", identifiers));
    REQUIRE_FALSE(parsed.failure);
    REQUIRE(parsed.roots.size() == 1);
    using S = frontend::syntax_kind;
    using K = frontend::Token::Kind;
    usize marker_count = 0;
    for (const auto& node : parsed.tree.nodes) {
        if (node.kind != S::prefix_expression) continue;
        auto children = std::span<const frontend::syntax_node::ID>(parsed.tree.edges)
            .subspan(node.first_child, node.child_count);
        if (children.size() != 2 || parsed.tree.get(children.front()).terminal != K::punc_at) continue;
        ++marker_count;
        CHECK(parsed.tree.get(children.back()).kind == S::this_expression);
    }
    CHECK(marker_count == 1);
}

TEST_CASE("Literal identifier splices preserve their original source ranges") {
    IdentifierTable identifiers;
    frontend::LexicalCache cache;
    const auto source = std::string("fn #identifier(\"hello\")() {}");
    auto direct = frontend::lex(source, identifiers);
    cache.update(source);
    auto cached = cache.copy_tokens(identifiers);
    REQUIRE(direct.size() == cached.size());
    CHECK(direct[1].kind == frontend::Token::Kind::identifier);
    CHECK(identifiers.find(direct[1].text) == "hello");
    CHECK(direct[1].offset == 3);
    CHECK(source.substr(direct[1].offset, direct[1].length) == "#identifier(\"hello\")");
    CHECK(cached[1].text == direct[1].text);
    CHECK(cached[1].length == direct[1].length);
    cache.update("fn #identifier(\"world\")() {}");
    auto edited = cache.copy_tokens(identifiers);
    CHECK(identifiers.find(edited[1].text) == "world");
    CHECK_FALSE(frontend::parse_source(edited).failure.has_value());
    CHECK_FALSE(frontend::identifier_token("return", identifiers).has_value());
    CHECK_FALSE(frontend::identifier_token("a b", identifiers).has_value());
    CHECK_FALSE(frontend::identifier_token("#identifier(\"foo\")", identifiers).has_value());
}
