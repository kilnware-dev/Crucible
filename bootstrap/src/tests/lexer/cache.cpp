#include "frontend/lexer/lexer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <random>
#include <string>

TEST_CASE("Incremental lexical cache matches a full lex") {
    frontend::LexicalCache cache;
    auto compare = [&](std::string_view text) {
        INFO("source: " << text);
        cache.update(text);
        IdentifierTable expected_ids, actual_ids;
        std::vector<frontend::Token> expected_comments;
        const auto expected = frontend::lex(text, expected_ids, &expected_comments);
        const auto actual = cache.copy_tokens(actual_ids);
        REQUIRE(expected.size() == actual.size());
        for (usize i = 0; i < expected.size(); ++i) {
            REQUIRE(expected[i].kind == actual[i].kind);
            REQUIRE(expected[i].offset == actual[i].offset);
            REQUIRE(expected[i].length == actual[i].length);
            REQUIRE(bool(expected[i].text) == bool(actual[i].text));
            if (expected[i].text) REQUIRE(expected_ids.find(expected[i].text) == actual_ids.find(actual[i].text));
        }
        REQUIRE(expected_comments.size() == cache.comments().size());
        for (usize i = 0; i < expected_comments.size(); ++i) {
            REQUIRE(expected_comments[i].offset == cache.comments()[i].offset);
            REQUIRE(expected_comments[i].length == cache.comments()[i].length);
        }
    };
    std::string source = "fn main() -> i32 {\n";
    for (int i = 0; i < 500; ++i) source += "  discard 12; // comment\n";
    source += "return 0;\n}";
    compare(source);
    source.replace(source.find("12"), 2, "123");
    compare(source);
    REQUIRE(cache.relexed_tokens() < 15);
    compare(source);
    REQUIRE(cache.relexed_tokens() == 0);
    compare("fn f() { /* a\nb */ discard R\"tag(a\nb)tag\"; }");
    compare("fn f() { /* a\nb  discard R\"tag(a\nb)tag\"; }");
    compare("fn f() { /* a\nb */ discard R\"tag(a\nb)tag\"; }");
    compare("fn f() { discard \"\"\"a\nb\"\"\"; }");
    compare("fn f() { discard \"\"\"a\nb\"\"; }");
    compare("fn f() { discard \"\"\"a\nb\"\"\"; }");

    std::mt19937 rng(42);
    const std::string alphabet = "abR8u0123\n\r /*\\\"'<>;_#.+-";
    source = "fn f() { discard R\"x(abc)x\"; /* comment */ return; }";
    compare(source);
    for (int i = 0; i < 5000; ++i) {
        auto pos = rng() % (source.size() + 1);
        if (!source.empty() && pos < source.size() && rng() % 2) source.erase(pos, 1 + rng() % 3);
        else source.insert(pos, 1, alphabet[rng() % alphabet.size()]);
        compare(source);
    }
}
