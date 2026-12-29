#include "core/diagnostic.hpp"
#include "frontend/source.hpp"
#include "frontend/parser/parser.hpp"
#include "frontend/ast/builder.hpp"

#include <catch2/catch_test_macros.hpp>
#include <algorithm>

TEST_CASE("diagnostics keep gutters aligned across blank context lines") {
    const std::string source = "include \"std.cb\";\n\nfn main() -> i32 {\n    return (89;\n}\n";
    const usize error_offset = source.find("89");
    core::Diagnostics diagnostics{};
    diagnostics.errors.emplace_back(core::ErrorCode::UnexpectedToken,
                                    SourceSpan{error_offset, 2, frontend::SourceFile::ID{1}},
                                    "unexpected token; expected ')'");
    core::DiagnosticOptions options{};
    options.color_depth = core::DiagnosticColorDepth::ansi16;

    const std::string rendered = core::render_diagnostics(source, "sample.cb", diagnostics, options);

    REQUIRE(rendered.find("sample.cb(4,13): error CAT1001") != std::string::npos);
    REQUIRE(rendered.find(" 2  │ ") != std::string::npos);
    REQUIRE(rendered.find(" 3  │ fn main() -> i32 {") != std::string::npos);
    REQUIRE(rendered.find(" 4  │     return (89;") != std::string::npos);
    REQUIRE(rendered.find("\x1b[31m‾‾\x1b[0m") != std::string::npos);
}

TEST_CASE("localized warning suppression is lexical and never suppresses errors") {
    const std::string text = "fn main() -> i32 { i32 x;\n#ignore(CAT2001) x = 1;\nx = 2; return x; }";
    IdentifierTable identifiers;
    frontend::SourceFileTable files(identifiers);
    auto id = files.add("suppression.cb", text);
    auto parsed = frontend::parse_source(files.get(id).tokens);
    REQUIRE(parsed.roots.size() == 1);
    frontend::ast::ast_context context;
    core::Diagnostics diagnostics;
    frontend::ast::ast_builder builder(context, files, diagnostics);
    REQUIRE(builder.build(parsed.tree, parsed.roots.front(), id));

    auto hidden = SourceSpan {text.find("x = 1"), 1, id};
    auto visible = SourceSpan {text.find("x = 2"), 1, id};
    diagnostics.warnings.push_back({hidden, "hidden warning"});
    diagnostics.warnings.push_back({visible, "visible warning"});
    diagnostics.errors.emplace_back(core::ErrorCode::SemanticError, hidden, "preserved error");

    REQUIRE(frontend::warning_suppressed(files, diagnostics.warnings.front()));
    REQUIRE_FALSE(frontend::warning_suppressed(files, diagnostics.warnings.back()));
    const auto rendered = frontend::render_source_diagnostics(files, diagnostics);
    REQUIRE(rendered.find("hidden warning") == std::string::npos);
    REQUIRE(rendered.find("visible warning") != std::string::npos);
    REQUIRE(rendered.find("preserved error") != std::string::npos);
    core::DiagnosticOptions options;
    options.format = core::DiagnosticFormat::json;
    const auto json = frontend::render_source_diagnostics(files, diagnostics, options);
    REQUIRE(json.find("hidden warning") == std::string::npos);
    REQUIRE(json.find("visible warning") != std::string::npos);
    REQUIRE(json.find("preserved error") != std::string::npos);
    const auto warning = json.find("CAT2001");
    REQUIRE(warning != std::string::npos);
    REQUIRE(json.find("CAT2001", warning + 1) == std::string::npos);
    REQUIRE(json.find("CAT1006") != std::string::npos);
}

TEST_CASE("diagnostics render leading blank lines before the marked source line") {
    for (const std::string prefix : {"", "\n", "\n\n", "\r\n"}) {
        const std::string source = prefix + "wrong\n";
        core::Diagnostics diagnostics;
        diagnostics.errors.emplace_back(core::ErrorCode::SemanticError,
            SourceSpan{prefix.size(), 5, frontend::SourceFile::ID{1}}, "invalid declaration");
        core::DiagnosticOptions options;
        options.color_depth = core::DiagnosticColorDepth::ansi16;
        const auto rendered = core::render_diagnostics(source, "sample.cb", diagnostics, options);
        const auto line = std::to_string(std::count(prefix.begin(), prefix.end(), '\n') + 1);
        REQUIRE(rendered.find("sample.cb(" + line + ",1): error CAT1006") != std::string::npos);
        if (!prefix.empty()) REQUIRE(rendered.find(" 1  │ \n") != std::string::npos);
        REQUIRE(rendered.find(" " + line + "  │ wrong\n") != std::string::npos);
        REQUIRE(rendered.find("\x1b[31m‾‾‾‾‾\x1b[0m") != std::string::npos);
        REQUIRE(rendered.size() < 1024);
    }
}

TEST_CASE("diagnostics remain bounded for empty input and a marked blank line") {
    core::Diagnostics diagnostics;
    diagnostics.errors.emplace_back(core::ErrorCode::SemanticError,
        SourceSpan{0, 0, frontend::SourceFile::ID{1}}, "empty declaration");
    core::DiagnosticOptions options;
    options.color_depth = core::DiagnosticColorDepth::ansi16;
    const auto empty = core::render_diagnostics("", "sample.cb", diagnostics, options);
    REQUIRE(empty.find("sample.cb(1,1): error CAT1006") != std::string::npos);
    REQUIRE(empty.size() < 1024);
    const auto blank = core::render_diagnostics("\nnext\n", "sample.cb", diagnostics, options);
    REQUIRE(blank.find(" 1  │ \n") != std::string::npos);
    REQUIRE(blank.find("\x1b[31m‾\x1b[0m") != std::string::npos);
    REQUIRE(blank.find(" 2  │ next") != std::string::npos);
    REQUIRE(blank.size() < 1024);
}

TEST_CASE("Build failures have no invented file location or caret") {
    IdentifierTable identifiers;
    frontend::SourceFileTable files(identifiers);
    const auto id = files.add("sample.cb", "shader source");
    core::Diagnostics build;
    build.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{}, "configured tool not found (shader.rtsl)");
    const auto text = frontend::render_source_diagnostics(files, build);
    REQUIRE(text == "error CAT1007: configured tool not found (shader.rtsl)\n");
    core::DiagnosticOptions json; json.format = core::DiagnosticFormat::json;
    REQUIRE(frontend::render_source_diagnostics(files, build, json).find("location") == std::string::npos);
    build.errors.emplace_back(core::ErrorCode::UnexpectedToken, SourceSpan{0, 1, id}, "actual source token");
    REQUIRE(frontend::render_source_diagnostics(files, build).find("sample.cb(1,1): error CAT1001") != std::string::npos);
    REQUIRE(frontend::render_source_diagnostics(files, build, json).find("\"location\"") != std::string::npos);
}
