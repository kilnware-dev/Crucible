#include "driver/compilation_session.hpp"
#include "driver/daemon/runtime.hpp"
#include "frontend/lexer/lexer.hpp"
#include "tests/project.hpp"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <fstream>
#include <iostream>

namespace {
driver::ParseCache::Result parse(std::string_view text) {
    IdentifierTable identifiers;
    return std::make_shared<const frontend::parse_result>(
        frontend::parse_source(frontend::lex(text, identifiers)));
}

std::string read(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.good());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
}

TEST_CASE("Syntax cache shares immutable trees and accounts replacements") {
    using namespace driver;
    constexpr auto initial = "fn value() -> i32 { return 1; }";
    constexpr auto changed = "fn value() -> i32 { return 2; }";
    auto first = parse(initial), second = parse(changed);
    REQUIRE_FALSE(first->roots.empty());
    REQUIRE_FALSE(second->roots.empty());
    ParseCache cache(1024 * 1024, 2);
    REQUIRE(cache.remember("a.cb", initial, first));
    const auto charge = cache.retained_bytes();
    REQUIRE(charge > 0);
    REQUIRE(cache.find("a.cb", initial) == first);
    for (unsigned i = 0; i < 200; ++i) {
        REQUIRE_FALSE(cache.find("a.cb", changed));
        REQUIRE(cache.remember("a.cb", changed, second));
        REQUIRE_FALSE(cache.find("a.cb", initial));
        REQUIRE(cache.remember("a.cb", initial, first));
        REQUIRE(cache.retained_bytes() == charge);
    }
    REQUIRE(cache.remember("b.cb", initial, first));
    auto borrowed = cache.find("b.cb", initial);
    REQUIRE_FALSE(cache.remember("c.cb", changed, second));
    REQUIRE(cache.find("a.cb", initial) == first);
    cache.retain_paths({"a.cb", "c.cb"});
    REQUIRE(cache.size() == 1);
    REQUIRE(cache.retained_bytes() == charge);
    REQUIRE(borrowed == first);
    REQUIRE(cache.remember("c.cb", changed, second));
    REQUIRE_FALSE(cache.remember("c.cb", "fn {", parse("fn {")));
    REQUIRE_FALSE(cache.find("c.cb", "fn {"));
    REQUIRE(cache.size() == 1);
    ParseCache tiny(charge - 1, 128);
    REQUIRE_FALSE(tiny.remember("a.cb", initial, first));
    REQUIRE(tiny.retained_bytes() == 0);
}

TEST_CASE("Syntax cache keeps admitted trees through oversized scans") {
    using namespace driver;
    TempProject project;
    std::string imports;
    for (unsigned index = 0; index < 139; ++index) {
        const auto stem = "helper" + std::to_string(index);
        project.write(stem + ".cb", "fn " + stem + "() -> i32 { return 1; }");
        imports += "include \"" + stem + ".cb\";\n";
    }
    const auto entry = project.dir / "main.cb";
    const auto body = [](int code) {
        return "fn main(i32 argc, char** argv) -> i32 { return " + std::to_string(code) + "; }";
    };
    project.write("main.cb", imports + body(42));
    CompilationSession session(&backend::compile);
    session.open_project(ProjectSettings{.entry = entry});
    frontend::SourceFileTable::LexicalCaches lexical;
    ParseCache syntax;
    const auto build_ir = [&](std::string_view filename) {
        return session.compile(CompileRequest{.artifact = backend::ArtifactKind::llvm_ir,
            .output = project.dir / filename, .lexical_caches = &lexical, .parse_cache = &syntax});
    };
    const auto cold = build_ir("cold.ll");
    INFO(cold.diagnostics);
    REQUIRE(cold.status == CompilationStatus::success);
    REQUIRE(cold.timings.files_parsed == 140);
    REQUIRE(cold.timings.syntax_cache_entries_after == 128);
    REQUIRE(cold.timings.syntax_cache_bypassed == 12);
    const auto warm = build_ir("warm.ll");
    REQUIRE(warm.status == CompilationStatus::success);
    REQUIRE(warm.timings.files_reused == 128);
    REQUIRE(warm.timings.files_parsed == 12);
    REQUIRE(warm.timings.ast_files_built == 140);
    REQUIRE(warm.timings.syntax_cache_evicted == 0);
    REQUIRE(warm.timings.syntax_cache_bytes_after == cold.timings.syntax_cache_bytes_after);
    REQUIRE(read(project.dir / "warm.ll") == read(project.dir / "cold.ll"));
    session.update_document(entry, imports + body(43));
    const auto edited = build_ir("edited.ll");
    INFO(edited.diagnostics);
    REQUIRE(edited.status == CompilationStatus::success);
    REQUIRE(edited.timings.files_reused == 127);
    REQUIRE(edited.timings.files_parsed == 13);
    REQUIRE(edited.timings.syntax_cache_entries_after == 128);
    REQUIRE(edited.timings.syntax_cache_evicted == 1);
    REQUIRE(edited.timings.syntax_cache_bytes_after == warm.timings.syntax_cache_bytes_after);

    CompilationSession clean(&backend::compile);
    clean.open_project(ProjectSettings{.entry = entry});
    clean.update_document(entry, imports + body(43));
    const auto oracle = clean.request_artifact(backend::ArtifactKind::llvm_ir, project.dir / "oracle.ll");
    REQUIRE(oracle.status == CompilationStatus::success);
    REQUIRE(read(project.dir / "edited.ll") == read(project.dir / "oracle.ll"));
    std::cout << "140-file cold:\n";
    cold.timings.print(std::cout);
    std::cout << "140-file unchanged semantic recheck:\n";
    warm.timings.print(std::cout);
    std::cout << "140-file one-line edit:\n";
    edited.timings.print(std::cout);

    // Check an actual native executable, not just generated LLVM text.
    const auto native = session.compile(CompileRequest{.artifact = backend::ArtifactKind::executable,
        .output = project.dir / "app.exe", .lexical_caches = &lexical, .parse_cache = &syntax});
    INFO(native.diagnostics);
    REQUIRE(native.status == CompilationStatus::success);
    REQUIRE(native.artifact.has_value());
    REQUIRE(driver::daemon::execute(*native.artifact) == 43);
}
