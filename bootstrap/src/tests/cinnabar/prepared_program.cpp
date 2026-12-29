#include "driver/session/prepared_program.hpp"
#include "driver/daemon/runtime.hpp"
#include "tests/project.hpp"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <iostream>
#include <limits>

namespace {
using namespace driver;

constexpr auto native_executable = backend::ArtifactKind::executable;

std::string read_bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.good());
    return {std::istreambuf_iterator<char>(input), {}};
}

core::Result<void> compare_emitter(const intermediate::Program& program, const std::filesystem::path& output,
    backend::ArtifactKind artifact, const IdentifierTable& identifiers, backend::CompilationTimings& timings,
    std::stop_token stop) {
    auto ir = output;
    ir += ".ll";
    backend::CompilationTimings ir_timings;
    auto generated = backend::compile(program, ir, backend::ArtifactKind::llvm_ir, identifiers, ir_timings, stop);
    if (!generated) return generated;
    return backend::compile(program, output, artifact, identifiers, timings, stop);
}

CompilationResult prepare(CompilationSession& session) {
    return session.compile(CompileRequest{
        .diagnostics = {core::DiagnosticFormat::json},
        .validate_intermediate = true,
        .validation_target = native_executable,
        .prepare_semantics = true});
}

CompilationResult emit(CompilationSession& session, const std::filesystem::path& output,
    std::shared_ptr<const PreparedProgram> candidate = {}, std::stop_token stop = {}) {
    return session.compile(CompileRequest{
        .diagnostics = {core::DiagnosticFormat::json},
        .artifact = native_executable,
        .output = output,
        .cancellation = stop,
        .validate_intermediate = true,
        .prepare_semantics = true,
        .prepared = std::move(candidate)});
}

std::string template_source() {
    // Real distinct constant-parameter instantiations with a local class,
    // a generic function, and source registration across several files.
    std::string source = "include \"choice.cb\"; import \"choice.cb\";"
        "template<usize value> fn term() -> usize { return value; }"
        "fn main(i32 argc, char** argv) -> i32 { usize sum = 0;";
    for (unsigned index = 1; index <= 128; ++index)
        source += "sum += term<" + std::to_string(index) + ">();";
    return source + "if (sum != 8256) { return 1; } return choice(); }";
}

#ifdef _WIN32
constexpr auto executable_name = "result.exe";
#else
constexpr auto executable_name = "result";
#endif
} // namespace

#ifdef __linux__
TEST_CASE("Prepared whole semantics execute the same template-heavy native program as a cold compilation") {
    TempProject fixture;
    std::filesystem::create_directory(fixture.dir / "fallback");
    std::filesystem::create_directory(fixture.dir / "sources");
    fixture.write("main.cb", template_source());
    fixture.write("fallback/choice.cb", "fn choice() -> i32 { return 42; }");
    fixture.write("sources/extra.cb", "fn extra() -> i32 { return 5; }");
    ProjectSettings settings{.entry = fixture.dir / "main.cb",
        .source_paths = {fixture.dir / "fallback"}, .sources = {fixture.dir / "sources"}};
    settings.target.optimization = "O0";

    CompilationSession checker;
    checker.open_project(settings);
    const auto checked = prepare(checker);
    INFO(checked.diagnostics);
    REQUIRE(checked.status == CompilationStatus::success);
    REQUIRE(checked.prepared);
    REQUIRE(checked.timings.prepared_semantics == "retained");
    REQUIRE(checked.timings.prepared_semantic_bytes <= PreparedCharge::limit);
    REQUIRE(checked.timings.intermediate_passes == 1);
    REQUIRE(checked.prepared->program.functions.size() > 100);
    REQUIRE(std::any_of(checked.inputs.begin(), checked.inputs.end(), [](const auto& file) {
        return file.origin == DocumentOrigin::missing && file.path.filename() == "choice.cb";
    }));
    REQUIRE(std::any_of(checked.inputs.begin(), checked.inputs.end(), [](const auto& file) {
        return file.origin == DocumentOrigin::directory;
    }));
    // The prepared owner must survive destruction/replacement of all
    // mutable checker state and remain useful from a fresh session.
    checker.close_project();
    CompilationSession fresh(&compare_emitter);
    fresh.open_project(settings);
    const auto reused_output = fixture.dir / "reuse" / executable_name;
    auto reused = emit(fresh, reused_output, checked.prepared);
    INFO(reused.diagnostics);
    REQUIRE(reused.status == CompilationStatus::success);
    REQUIRE(reused.timings.prepared_semantics == "hit");
    REQUIRE(reused.timings.ast_files_built == 0);
    REQUIRE(reused.timings.files_parsed == 0);
    REQUIRE(reused.timings.intermediate_passes == 0);
    REQUIRE(reused.timings.backend_passes == 1);
    REQUIRE(driver::daemon::execute(reused_output) == 42);

    CompilationSession cold(&compare_emitter);
    cold.open_project(settings);
    const auto cold_output = fixture.dir / "cold" / executable_name;
    auto full = emit(cold, cold_output);
    INFO(full.diagnostics);
    REQUIRE(full.status == CompilationStatus::success);
    REQUIRE(full.timings.prepared_semantics == "no candidate");
    REQUIRE(full.timings.intermediate_passes == 1);
    REQUIRE(driver::daemon::execute(cold_output) == 42);
    REQUIRE(read_bytes(reused_output.string() + ".ll") == read_bytes(cold_output.string() + ".ll"));
    REQUIRE(reused.structured_diagnostics == full.structured_diagnostics);
    std::cout << "Template-heavy prepared check " << checked.timings.total.count()/1000000.0
              << "ms; cold emit " << full.timings.total.count()/1000000.0
              << "ms; reused emit " << reused.timings.total.count()/1000000.0
              << "ms; charged " << checked.timings.prepared_semantic_bytes << " bytes\n";

    // Match source identity, not timestamps: a same-length edit at the
    // same mtime must execute the new answer, even with an old candidate.
    const auto fallback = fixture.dir / "fallback/choice.cb";
    auto original_time = std::filesystem::last_write_time(fallback);
    fixture.write("fallback/choice.cb", "fn choice() -> i32 { return 43; }");
    std::filesystem::last_write_time(fallback, original_time);
    auto changed = emit(fresh, fixture.dir / "modified" / executable_name, checked.prepared);
    INFO(changed.diagnostics);
    REQUIRE(changed.status == CompilationStatus::success);
    REQUIRE(changed.timings.prepared_semantics == "input or graph mismatch");
    REQUIRE(changed.timings.intermediate_passes == 1);
    REQUIRE(driver::daemon::execute(*changed.artifact) == 43);

    // Restore the exact input and instead fill a captured higher-priority
    // negative include probe. Discovery must now choose the new file.
    fixture.write("fallback/choice.cb", "fn choice() -> i32 { return 42; }");
    fixture.write("choice.cb", "fn choice() -> i32 { return 44; }");
    auto shadowed = emit(fresh, fixture.dir / "shadowed" / executable_name, checked.prepared);
    INFO(shadowed.diagnostics);
    REQUIRE(shadowed.status == CompilationStatus::success);
    REQUIRE(shadowed.timings.prepared_semantics == "input or graph mismatch");
    REQUIRE(driver::daemon::execute(*shadowed.artifact) == 44);
    std::filesystem::remove(fixture.dir / "choice.cb");

    fixture.write("sources/added.cb", "fn added() -> i32 { return 6; }");
    auto added = emit(fresh, fixture.dir / "added" / executable_name, checked.prepared);
    INFO(added.diagnostics);
    REQUIRE(added.status == CompilationStatus::success);
    REQUIRE(added.timings.prepared_semantics == "input or graph mismatch");
    REQUIRE(added.timings.intermediate_passes == 1);
    std::filesystem::remove(fixture.dir / "sources/added.cb");

    // A changed but semantically inert configuration still invalidates.
    settings.defines.insert("CHANGED_CONFIG");
    fresh.open_project(settings);
    auto configured = emit(fresh, fixture.dir / "configured" / executable_name, checked.prepared);
    INFO(configured.diagnostics);
    REQUIRE(configured.status == CompilationStatus::success);
    REQUIRE(configured.timings.prepared_semantics == "input or graph mismatch");
    REQUIRE(configured.timings.intermediate_passes == 1);

    settings.defines.erase("CHANGED_CONFIG");
    fresh.open_project(settings);
    std::stop_source cancelled;
    cancelled.request_stop();
    auto stopped = emit(fresh, fixture.dir / "cancelled" / executable_name, checked.prepared, cancelled.get_token());
    REQUIRE(stopped.status == CompilationStatus::cancelled);
    REQUIRE_FALSE(stopped.artifact);
}

TEST_CASE("Prepared whole semantics retain ordinary source standard library and emit a real marker") {
    TempProject fixture;
    fixture.write("main.cb", "include <std>; import <std>;\n"
        "fn main(i32 argc, char** argv) -> i32 { i32 value = 42; "
        "discard std::println(std::out, f\"Value: {value}\"); return value; }");
    ProjectSettings settings{.entry = fixture.dir / "main.cb"};
    // CMake supplies the repository path; use its actual std and clib sources,
    // never a fabricated implementation or a precompiled CBI.
    settings.provider_paths = {std::filesystem::path(CRUCIBLE_TEST_SOURCE_PROVIDERS)};
    settings.target.optimization = "O0";
    settings.defines.insert("std::platform::Linux");
    CompilationSession checker;
    checker.open_project(settings);
    auto checked = prepare(checker);
    INFO(checked.diagnostics);
    REQUIRE(checked.status == CompilationStatus::success);
    REQUIRE(checked.prepared);
    CompilationSession fresh(&compare_emitter);
    fresh.open_project(settings);
    auto reused = emit(fresh, fixture.dir / "std-reuse" / executable_name, checked.prepared);
    INFO(reused.diagnostics);
    REQUIRE(reused.status == CompilationStatus::success);
    REQUIRE(reused.timings.prepared_semantics == "hit");
    REQUIRE(reused.timings.intermediate_passes == 0);
    REQUIRE(driver::daemon::execute(*reused.artifact) == 42);
    auto cold = emit(fresh, fixture.dir / "std-cold" / executable_name);
    INFO(cold.diagnostics);
    REQUIRE(cold.status == CompilationStatus::success);
    REQUIRE(driver::daemon::execute(*cold.artifact) == 42);
    REQUIRE(read_bytes(reused.artifact->string() + ".ll") == read_bytes(cold.artifact->string() + ".ll"));
}
#endif

TEST_CASE("Prepared whole semantics gate excludes diagnostics and unsupported phases") {
    core::Diagnostics diagnostics;
    REQUIRE(prepared_clean_diagnostics(diagnostics));
    diagnostics.warnings.push_back({{}, "warning with no source"});
    REQUIRE_FALSE(prepared_clean_diagnostics(diagnostics));
    diagnostics.warnings.clear();
    diagnostics.information.push_back({{}, "information"});
    REQUIRE_FALSE(prepared_clean_diagnostics(diagnostics));
    ProjectSettings settings;
    CompileRequest request{.validate_intermediate = true, .validation_target = native_executable};
    REQUIRE(prepared_configuration(settings, request, false));
    settings.target.debug = true;
    REQUIRE_FALSE(prepared_configuration(settings, request, false));
    settings.target.debug = false;
    settings.target.optimization = "O2";
    REQUIRE_FALSE(prepared_configuration(settings, request, false));
    settings.target.optimization = "O0";
    settings.tests = true;
    REQUIRE_FALSE(prepared_configuration(settings, request, false));
    settings.tests = false;
    request.semantic_highlighting = true;
    REQUIRE_FALSE(prepared_configuration(settings, request, false));
    request.semantic_highlighting = false;
    settings.interface_generators.emplace(".h", "external-tool");
    REQUIRE_FALSE(prepared_configuration(settings, request, false));
    PreparedCharge charge;
    charge.add(PreparedCharge::limit);
    REQUIRE(charge.fits());
    charge.add(1);
    REQUIRE_FALSE(charge.fits());
    charge.add(std::numeric_limits<usize>::max());
    REQUIRE_FALSE(charge.fits());
}
