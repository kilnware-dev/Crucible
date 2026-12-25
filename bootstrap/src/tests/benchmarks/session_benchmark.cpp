#include "driver/compilation_session.hpp"
#include <iostream>
#include <fstream>
#include <iterator>
#include <chrono>
#ifdef CRUCIBLE_SESSION_BENCHMARK_MAIN
void report(const char* label, const driver::CompilationResult& r) {
    auto us = [](auto t) { return std::chrono::duration_cast<std::chrono::microseconds>(t).count(); };
    std::cout << label << " status=" << r.exit_code() << " rev=" << r.revision
              << " files=" << r.timings.files_parsed << " tokens=" << r.timings.tokens_lexed
              << " syntax_nodes=" << r.timings.parser_statistics.descent_nodes
              << " parse_us=" << us(r.timings.parsing) << " ast_us=" << us(r.timings.ast_construction)
              << " total_us=" << us(r.timings.total) << " symbols=" << r.timings.interner_symbols << '\n' << std::flush;
    if (r.exit_code()) std::cout << r.diagnostics << "\n";
}
// Standalone benchmark for the supplied parse_stress/main.cb project.
// Build with CRUCIBLE_SESSION_BENCHMARK_MAIN and link the existing
// core/frontend/intermediate and compilation_session translation units.
int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: session-benchmark <parse_stress/main.cb>\n";
        return 2;
    }
    auto entry = std::filesystem::absolute(argv[1]);
    auto chunk = entry.parent_path() / "chunk_00.cb";
    std::ifstream input(chunk, std::ios::binary);
    std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    auto index = contents.find("= 0;");
    if (index == std::string::npos) return 2;
    contents.replace(index, 4, "= 1;");
    driver::CompilationSession session;
    session.open_project(driver::ProjectSettings{.entry = entry});
    for (int i = 0; i<3; i++) {
        driver::CompilationSession oracle;
        oracle.open_project(driver::ProjectSettings{.entry = entry});
        report("cold", oracle.check());
    }
    report("initial", session.check());
    for (int i = 0; i<3; i++) report("warm", session.check());
    session.update_document(chunk, contents);
    auto edited = session.check();
    report("edit", edited);
    driver::CompilationSession clean;
    clean.open_project(driver::ProjectSettings{.entry = entry});
    clean.update_document(chunk, contents);
    auto fresh = clean.check();
    report("fresh-edit", fresh);
    if (edited.status != driver::CompilationStatus::success || edited.status != fresh.status || edited.diagnostics != fresh.diagnostics ||
       edited.timings.parser_statistics.descent_nodes != fresh.timings.parser_statistics.descent_nodes) return 1;
}

#endif // CRUCIBLE_SESSION_BENCHMARK_MAIN
