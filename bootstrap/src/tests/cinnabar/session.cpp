#include "driver/compilation_session.hpp"
#include "core/native_target.hpp"
#include "tests/project.hpp"
#include "frontend/meta_selection.hpp"
#include "intermediate/proof/suspended_state.hpp"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <fstream>
#include <random>
#include <stop_token>

namespace {
core::DiagnosticOptions json_diagnostics() {
    core::DiagnosticOptions options;
    options.format = core::DiagnosticFormat::json;
    return options;
}
}

TEST_CASE("Suspended proof outcome restores exact additions, deletions and ordered histories") {
    using namespace intermediate::proof;
    State baseline;
    for (Id id=1;id<=600;++id) {
        Region region;region.kind=RegionKind::Stack;region.alive=Liveness::Live;
        region.extent=Interval::constant(static_cast<i64>(id));
        baseline.regions.emplace(id,region);
        Value value;value.symbol=id;value.range=region.extent;
        baseline.symbols.emplace(id,value);baseline.intervals.emplace(id,value.range);
    }
    baseline.next_id=2000;
    baseline.set_interval(50,{1,10});REQUIRE(baseline.refine_disjunction(50,{{1,2},{7,10}}));
    baseline.symbols.at(60).range={0,10};baseline.symbols.at(61).range={1,2};
    baseline.set_interval(60,{0,10});baseline.set_interval(61,{1,2});
    REQUIRE(baseline.install_scalar_relation(60,61,{{{0,2},1},{{3,6},2},{{7,10},1}}));
    baseline.disjoint={{1,2},{2,3}};baseline.less_equal={{1,2},{2,3}};baseline.strict_less={{1,2}};
    baseline.pointer_offsets.emplace(601,AffineBound{{{1,1}},2});
    const std::array<u64,6> first_expression{1,2,3,4,5,6};
    baseline.integer_expression_values.emplace(first_expression,1);
    baseline.assumptions={"first","second"};baseline.requirements={"first"};baseline.effects={"first","different","last"};
    State altered=baseline;
    altered.regions.erase(7);altered.regions.at(8).alive=Liveness::Dead;altered.regions.emplace(901,Region{});
    altered.symbols.erase(11);altered.symbols.at(12).range=Interval::constant(99);altered.symbols.emplace(902,Value{});
    altered.intervals.erase(3);altered.intervals.at(4)=Interval::constant(22);altered.intervals.emplace(903,Interval::constant(88));
    altered.disjoint.erase({1,2});altered.disjoint.emplace(1,3);
    altered.less_equal.erase({2,3});altered.less_equal.emplace(3,4);
    altered.strict_less.clear();altered.strict_less.emplace(4,5);
    altered.pointer_offsets.at(601).constant=7;altered.pointer_offsets.emplace(602,AffineBound{});
    altered.integer_expression_values.erase(first_expression);altered.integer_expression_values.emplace(std::array<u64,6>{6,5,4,3,2,1},2);
    altered.assumptions={"first","new","last"};altered.requirements.clear();altered.effects={"first","replacement","last","extra"};
    REQUIRE(altered.exclude_disjunctive_value(50,8));
    REQUIRE(altered.narrow_interval(61,Interval::constant(1)));
    REQUIRE(altered.excludes_disjunctive_value(60,5));
    altered.next_id=2001;altered.native_abort_observer=true;
    const auto exact=[&](const State& actual,const State& expected) {
        REQUIRE(actual.regions==expected.regions);REQUIRE(actual.symbols==expected.symbols);REQUIRE(actual.intervals==expected.intervals);
        REQUIRE(actual.integer_disjunctions==expected.integer_disjunctions);
        REQUIRE(actual.unary_scalar_relations==expected.unary_scalar_relations);
        REQUIRE(actual.disjoint==expected.disjoint);REQUIRE(actual.less_equal==expected.less_equal);REQUIRE(actual.strict_less==expected.strict_less);
        REQUIRE(actual.pointer_offsets==expected.pointer_offsets);REQUIRE(actual.integer_expression_values==expected.integer_expression_values);
        REQUIRE(actual.assumptions==expected.assumptions);REQUIRE(actual.requirements==expected.requirements);REQUIRE(actual.effects==expected.effects);
        REQUIRE(actual.next_id==expected.next_id);REQUIRE(actual.native_abort_observer==expected.native_abort_observer);
    };
    OutcomeState first(baseline),second(altered);
    SuspendedStateStorage codec("roundtrip");codec.pack(first,3);codec.pack(second,4);
    if (!std::getenv("CRUCIBLE_DISABLE_SUSPENDED_STATE_PACKING")) {
        REQUIRE(SuspendedStateStorage::shared_baseline(first));
        REQUIRE(SuspendedStateStorage::shared_baseline(first)==SuspendedStateStorage::shared_baseline(second));
    }
    OutcomeState sibling=second;
    const auto base=SuspendedStateStorage::shared_baseline(second);
    exact(first.get(),baseline);exact(second.get(),altered);
    second.get().regions.at(9).alive=Liveness::Dead;
    State changed=altered;changed.regions.at(9).alive=Liveness::Dead;
    SuspendedStateStorage::repack(second,base);
    SourceSpan span{};span.offset=17;
    SuspendedStateStorage::record_call_invalidation(second,9,span);changed.regions.at(9).invalidating_call=span;
    exact(second.get(),changed);exact(sibling.get(),altered);
    second.get().set_interval(50,{0,20});
    REQUIRE_FALSE(second.get().integer_disjunctions.contains(50));
    REQUIRE((second.get().intervals.at(50)==Interval{0,20}));
    REQUIRE(sibling.get().integer_disjunctions.contains(50));
    second.get().set_interval(60,{4,5});
    REQUIRE_FALSE(second.get().unary_scalar_relations.contains(61));
    REQUIRE((second.get().intervals.at(61)==Interval{1,2}));
    REQUIRE(sibling.get().unary_scalar_relations.contains(61));
    State edges;
    constexpr i64 minimum=std::numeric_limits<i64>::min(),maximum=std::numeric_limits<i64>::max();
    edges.set_interval(1,{minimum,maximum});
    REQUIRE(edges.refine_disjunction(1,{{minimum,minimum},{minimum+1,minimum+1},{maximum,maximum}}));
    REQUIRE(edges.integer_disjunctions.at(1).size()==2);
    REQUIRE(edges.exclude_disjunctive_value(1,minimum));
    REQUIRE((edges.intervals.at(1)==Interval{minimum+1,maximum}));
    REQUIRE(edges.exclude_disjunctive_value(1,maximum));
    REQUIRE_FALSE(edges.integer_disjunctions.contains(1));
    REQUIRE(edges.intervals.at(1)==Interval::constant(minimum+1));
}

TEST_CASE("Intermediate function body revisions share until mutation") {
    using Function=intermediate::Function;
    Function original;
    original.blocks.push_back(Function::BasicBlock{.id=Function::BasicBlock::ID{1}});
    original.blocks.front().instructions.push_back(Function::Instruction{.integer="7"});
    const auto previous=original;
    REQUIRE(previous.blocks.shares_with(original.blocks));
    original.blocks.front().instructions.front().integer="8";
    REQUIRE_FALSE(previous.blocks.shares_with(original.blocks));
    REQUIRE(previous.blocks.front().instructions.front().integer=="7");
    REQUIRE(original.blocks.front().instructions.front().integer=="8");
    const auto next=original;
    original.blocks.push_back(Function::BasicBlock{.id=Function::BasicBlock::ID{2}});
    REQUIRE(next.blocks.size()==1);
    REQUIRE(original.blocks.size()==2);
}

TEST_CASE("Ordinary direct compilation sessions verify state by default") {
    using namespace driver;
    TempProject fixture;
    const auto entry = fixture.dir / "main.cb";
    const std::string invalid =
        "fn main(i32 argc, char** argv) -> i32 { i32* p = nullptr; return *p; }";
    fixture.write("main.cb", invalid);
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = entry});
    const auto checked = session.check();
    REQUIRE(checked.settings->state_proofs);
    REQUIRE(checked.status == CompilationStatus::diagnostics_error);
    REQUIRE(checked.diagnostics.find("CAT1010") != std::string::npos);
    REQUIRE_FALSE(checked.artifact);
    const auto direct = session.compile();
    REQUIRE(direct.status == CompilationStatus::diagnostics_error);
    REQUIRE(direct.diagnostics.find("CAT1010") != std::string::npos);

    session.open_project(ProjectSettings{.entry = entry, .state_proofs = false});
    const auto legacy = session.validate();
    REQUIRE_FALSE(legacy.settings->state_proofs);
    REQUIRE(legacy.status == CompilationStatus::success);
    REQUIRE(legacy.state_proofs.empty());
}

TEST_CASE("Compilation session revisions and clean diagnostic equivalence") {
    using namespace driver;
    TempProject fixture;
    const auto entry = fixture.dir / "main.cb";
    const std::string good = "fn main(i32 argc, char** argv) -> i32 { return 42; }";
    const std::string bad = "fn main(i32 argc, char** argv) -> i32 { return 42 }";
    fixture.write("main.cb", good);
    CompilationSession session;
    const auto opened = session.open_project(ProjectSettings{.entry = entry});
    auto initial = session.check(json_diagnostics());
    REQUIRE(initial.status == CompilationStatus::success);
    REQUIRE(initial.revision == opened);
    REQUIRE((initial.settings && initial.settings->entry == std::filesystem::weakly_canonical(entry)));
    REQUIRE(initial.inputs.size() == 1);
    REQUIRE(initial.inputs.front().origin == DocumentOrigin::disk);
    REQUIRE(*initial.inputs.front().contents == good);
    REQUIRE(initial.timings.files_lexed == 1);
    REQUIRE(initial.timings.files_parsed == 1);
    REQUIRE(initial.timings.ast_files_built == 1);
    const auto warm = session.check(json_diagnostics());
    REQUIRE(warm.revision == initial.revision);
    REQUIRE(warm.inputs.front().version == initial.inputs.front().version);
    REQUIRE(warm.inputs.front().contents == initial.inputs.front().contents);
    REQUIRE(warm.timings.interner_symbols == initial.timings.interner_symbols);
    REQUIRE(warm.timings.parser_statistics.descent_nodes == initial.timings.parser_statistics.descent_nodes);

    const auto edited = session.update_document(entry, bad);
    REQUIRE(edited > opened);
    REQUIRE(session.update_document(entry, bad) == edited);
    auto invalid = session.check(json_diagnostics());
    REQUIRE(invalid.status == CompilationStatus::diagnostics_error);
    REQUIRE(invalid.revision == edited);
    REQUIRE(invalid.inputs.front().origin == DocumentOrigin::editor);
    REQUIRE(*initial.inputs.front().contents == good); // old snapshot remains immutable

    CompilationSession clean;
    clean.open_project(ProjectSettings{.entry = entry});
    clean.update_document(entry, bad);
    auto oracle = clean.check(json_diagnostics());
    REQUIRE(oracle.status == invalid.status);
    REQUIRE(oracle.diagnostics == invalid.diagnostics);

    fixture.write("main.cb", "fn main(i32 argc, char** argv) -> i32 { return 9; }");
    REQUIRE(session.check(json_diagnostics()).diagnostics == invalid.diagnostics);
    const auto closed = session.close_document(entry);
    auto restored = session.check(json_diagnostics());
    REQUIRE(restored.status == CompilationStatus::success);
    REQUIRE(restored.revision == closed);
    REQUIRE(restored.diagnostics.empty());
    REQUIRE(restored.inputs.front().origin == DocumentOrigin::disk);

    fixture.write("main.cb", bad);
    auto disk_edit = session.check(json_diagnostics());
    REQUIRE(disk_edit.revision > restored.revision);
    REQUIRE(disk_edit.status == CompilationStatus::diagnostics_error);
    REQUIRE(disk_edit.diagnostics == oracle.diagnostics);

    const auto removed = session.remove_document(entry);
    auto deleted = session.check(json_diagnostics());
    REQUIRE(deleted.status == CompilationStatus::input_error);
    REQUIRE(deleted.revision == removed);
    REQUIRE(deleted.inputs.front().origin == DocumentOrigin::deleted);
    REQUIRE(std::filesystem::exists(entry)); // tombstone is not a disk write
    session.close_document(entry);
    std::filesystem::remove(entry);
    auto missing = session.check(json_diagnostics());
    REQUIRE(missing.status == CompilationStatus::input_error);
    REQUIRE(missing.inputs.front().origin == DocumentOrigin::missing);
    fixture.write("main.cb", good);
    auto recovered = session.check(json_diagnostics());
    REQUIRE(recovered.status == CompilationStatus::success);
    REQUIRE(recovered.revision > missing.revision);
    REQUIRE(recovered.diagnostics.empty());

    std::stop_source cancelled;
    cancelled.request_stop();
    REQUIRE(session.check(json_diagnostics(), cancelled.get_token()).status == CompilationStatus::cancelled);
    REQUIRE(session.revision() == recovered.revision);
    session.close_project();
    REQUIRE(session.check().status == CompilationStatus::input_error);
    REQUIRE(session.open_project(ProjectSettings{.entry = entry}) > recovered.revision);
    REQUIRE(session.check().status == CompilationStatus::success);
}

TEST_CASE("Compilation session replaces registration closure and supports virtual files") {
    using namespace driver;
    TempProject fixture;
    const auto entry = fixture.dir / "main.cb";
    const auto included = fixture.dir / "extra.cb";
    fixture.write("main.cb", "include \"extra.cb\"; import \"extra.cb\"; fn main(i32 argc, char** argv) -> i32 { return 0; }");
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = entry});
    auto missing = session.check(json_diagnostics());
    REQUIRE(missing.status == CompilationStatus::diagnostics_error);
    REQUIRE(missing.inputs.size() == 2);
    session.update_document(included, "fn helper() -> i32 { return 1; }");
    auto present = session.check(json_diagnostics());
    REQUIRE(present.status == CompilationStatus::success);
    REQUIRE(present.timings.files_lexed == 2);
    REQUIRE(present.timings.files_parsed == 2);
    REQUIRE(!std::filesystem::exists(included));
    session.remove_document(included);
    auto deleted = session.check(json_diagnostics());
    REQUIRE(deleted.status == CompilationStatus::diagnostics_error);
    REQUIRE(deleted.diagnostics == missing.diagnostics);

    session.update_document(entry, "fn main(i32 argc, char** argv) -> i32 { return 0; }");
    auto unregistered = session.check(json_diagnostics());
    REQUIRE(unregistered.status == CompilationStatus::success);
    REQUIRE(unregistered.inputs.size() == 1);
    REQUIRE(unregistered.timings.files_parsed == 1);
    REQUIRE(unregistered.diagnostics.empty());
}

TEST_CASE("Compilation session reclaims historical interner between revisions") {
    using namespace driver;
    TempProject fixture;
    const auto entry = fixture.dir / "main.cb";
    fixture.write("main.cb", "fn main(i32 argc, char** argv) -> i32 { return 1; }");
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = entry, .interner_byte_limit = 1});
    auto first = session.check();
    REQUIRE(first.status == CompilationStatus::success);
    for (int i = 0; i < 10; ++i) {
        session.update_document(entry, "fn main(i32 argc, char** argv) -> i32 { return " + std::to_string(i + 10) + "; }");
        auto next = session.check();
        REQUIRE(next.status == CompilationStatus::success);
        REQUIRE(next.timings.interner_reclaimed);
        REQUIRE(next.timings.interner_symbols == first.timings.interner_symbols);
    }
}

namespace {
// This is only an IR observation seam, not a native backend substitute.
// It deliberately returns an error so no result can claim a native artifact.
std::vector<std::string> observed_ir;
std::size_t emission_attempts{};
core::Result<void> observe_ir(const intermediate::Program& program, const std::filesystem::path&,
                             backend::ArtifactKind, const IdentifierTable& identifiers, backend::CompilationTimings&, std::stop_token) {
    ++emission_attempts;
    observed_ir.clear();
    for (const auto& function : program.functions) {
        observed_ir.emplace_back(identifiers.find(function.name));
        for (const auto& block : function.blocks) {
            for (const auto& instruction : block.instructions) {
                observed_ir.push_back(std::to_string(static_cast<unsigned>(instruction.kind)) + ":" + instruction.integer);
            }
            observed_ir.push_back("terminator:" + std::to_string(static_cast<unsigned>(block.terminator.kind)));
        }
    }
    return std::unexpected(core::Error(core::ErrorCode::UnsupportedFeature, {}, "test stopped before native emission"));
}
}

TEST_CASE("Compilation session lowers current revision before artifact request") {
    using namespace driver;
    TempProject fixture;
    const auto entry = fixture.dir / "main.cb";
    const auto output = fixture.dir / "main.obj";
    fixture.write("main.cb", "fn main(i32 argc, char** argv) -> i32 { return 12; }");
    CompilationSession session{&observe_ir};
    session.open_project(ProjectSettings{.entry = entry});
    auto validation = session.validate();
    REQUIRE(validation.status == CompilationStatus::success);
    REQUIRE(validation.timings.intermediate_passes == 1);
    REQUIRE(validation.timings.backend_passes == 0);
    auto first = session.request_artifact(backend::ArtifactKind::object, output);
    REQUIRE(first.status == CompilationStatus::diagnostics_error); // deliberate observer rejection
    REQUIRE(!first.artifact);
    REQUIRE(first.timings.intermediate_passes == 1);
    REQUIRE(first.timings.backend_passes == 1);
    REQUIRE(first.diagnostics.find("test stopped before native emission") != std::string::npos);
    const auto initial_ir = observed_ir;
    REQUIRE(!initial_ir.empty());
    const auto before = emission_attempts;
    session.update_document(entry, "fn main(i32 argc, char** argv) -> i32 { return 13 }");
    auto invalid = session.request_artifact(backend::ArtifactKind::object, output);
    REQUIRE(invalid.status == CompilationStatus::diagnostics_error);
    REQUIRE(invalid.timings.backend_passes == 0);
    REQUIRE(emission_attempts == before);
    session.update_document(entry, "fn main(i32 argc, char** argv) -> i32 { return 13; }");
    auto edited = session.request_artifact(backend::ArtifactKind::object, output);
    REQUIRE(edited.status == CompilationStatus::diagnostics_error);
    REQUIRE(edited.timings.backend_passes == 1);
    REQUIRE(observed_ir != initial_ir);
    const auto revised_ir = observed_ir;
    CompilationSession clean{&observe_ir};
    clean.open_project(ProjectSettings{.entry = entry});
    clean.update_document(entry, "fn main(i32 argc, char** argv) -> i32 { return 13; }");
    const auto oracle = clean.request_artifact(backend::ArtifactKind::object, output);
    REQUIRE(oracle.status == edited.status);
    REQUIRE(observed_ir == revised_ir);
    REQUIRE(!std::filesystem::exists(output));
}

TEST_CASE("Non-void results require explicit discard unless the outer expression permits it") {
    using namespace driver;
    TempProject fixture;
    auto entry = fixture.dir / "main.cb";
    const std::string declarations = R"(
fn required() -> i32 { return 7; }
fn optional() -> discard i32 { return 8; }
fn nothing() {}
extern "C" fn puts(char* text) -> discard i32;
class Example {
    fn required(this) -> i32 { return 1; }
    fn optional(this) -> discard i32 { return 2; }
}
)";
    fixture.write("main.cb", declarations + "fn main(i32 argc, char** argv) -> i32 { return 0; }");
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = entry, .state_proofs = false});
    for (const std::string body : {
        "discard required(); optional(); (optional()); nothing(); puts(\"ok\");",
        "i32 x = 0; x = required(); ++x; for (x = 0; x < 2; ++x) {}",
        "Example x; x.optional(); discard x.required();",
        "for (optional(); false; optional()) {}"
    }) {
        INFO(body);
        session.update_document(entry, declarations + "fn main(i32 argc, char** argv) -> i32 { " + body + " return 0; }");
        auto result = session.validate(json_diagnostics());
        INFO(result.diagnostics);
        REQUIRE(result.status == CompilationStatus::success);
    }
    for (const std::string body : {
        "required();", "7;", "i32 x = 1; x;", "optional() + 1;",
        "i32 x = 1; (x = 2) + 1;", "Example x; x.required();",
        "for (required(); false; optional()) {}",
        "for (i32 i = 0; i < 1; required()) {}"
    }) {
        INFO(body);
        session.update_document(entry, declarations + "fn main(i32 argc, char** argv) -> i32 { " + body + " return 0; }");
        auto result = session.validate(json_diagnostics());
        INFO(result.diagnostics);
        REQUIRE(result.status == CompilationStatus::diagnostics_error);
        REQUIRE(result.diagnostics.find("unused non-void result") != std::string::npos);
    }
}

TEST_CASE("Function pointers retain signatures through storage and indirect calls") {
    using namespace driver;
    TempProject fixture;
    fixture.write("main.cb", R"cb(
        using Signature = fn(i32) -> i32;
        using Callback = Signature*;
        using System = (extern "system" fn(i32) -> i32)*;
        fn increment(i32 x) -> i32 { return x + 1; }
        fn increment(i64 x) -> i64 { return x + 1; }
        extern "system" fn sys(i32 x) -> i32 { return x; }
        fn select() -> Callback { return &increment; }
        fn apply(Callback cb, i32 x) -> i32 { return cb(x); }
        class Holder { public: Callback cb; };
        fn main(i32 argc, char** argv) -> i32 {
            Callback p = &increment;
            System q = &sys;
            Holder h;
            h.cb = p;
            i32 a = h.cb(1);
            i32 b = apply(&increment, a);
            i32 c = select()(b);
            return q(c);
        }
    )cb");
    CompilationSession session(&backend::compile);
    session.open_project(ProjectSettings{.entry = fixture.dir / "main.cb", .state_proofs = false});
    REQUIRE(session.validate().status == CompilationStatus::success);
    REQUIRE(session.request_artifact(backend::ArtifactKind::object, fixture.dir / "callbacks.obj").status ==
            CompilationStatus::success);
}

TEST_CASE("Unresolved member on a boolean literal is a semantic error") {
    TempProject fixture;
    fixture.write("main.cb", "fn main(i32 argc, char** argv) -> i32 { return true.member; }");
    driver::CompilationSession session;
    session.open_project(driver::ProjectSettings{.entry = fixture.dir / "main.cb"});
    const auto result = session.validate(json_diagnostics());
    INFO(result.diagnostics);
    REQUIRE(result.status == driver::CompilationStatus::diagnostics_error);
    REQUIRE(result.diagnostics.find("CAT1006") != std::string::npos);
}

TEST_CASE("Invalid function pointer and opaque handle operations are diagnosed") {
    using namespace driver;
    TempProject fixture;
    fixture.write("main.cb", "");
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = fixture.dir / "main.cb"});
    for (const auto* body : {
        "Callback p = &other;",
        "Callback p = &f; p = p + 1;",
        "Callback p = &f; ++p;",
        "Callback p = &system_f;",
        "Handle h; Other o = h;",
        "Handle h; h = h + 1;",
        "Status s = 1;",
        "Status s = Status::GOOD; s = s + s;"
    }) {
        session.update_document(fixture.dir / "main.cb", std::string{
            "using Callback = (fn(i32) -> i32)*; "
            "using Handle = class Handle_t*; using Other = class Other_t*; "
            "enum class Status : i32 { GOOD = 0 }; "
            "fn f(i32 x) -> i32 { return x; } "
            "fn other(i64 x) -> i64 { return x; } "
            "extern \"system\" fn system_f(i32 x) -> i32 { return x; } "
            "fn main(i32 argc, char** argv) -> i32 { "} + body + " return 0; }");
        REQUIRE(session.validate().status == CompilationStatus::diagnostics_error);
    }
}

TEST_CASE("Wide strings lower to null-terminated UTF-16 data") {
    using namespace driver;
    TempProject fixture;
    fixture.write("main.cb",
        "extern \"C\" fn consume(wchar* text); "
        "fn main(i32 argc, char** argv) -> i32 { consume(L\"Hi\"); return 0; }");
    CompilationSession session(&backend::compile);
    session.open_project(ProjectSettings{.entry = fixture.dir / "main.cb", .state_proofs = false});
    const auto ir = fixture.dir / "wide.ll";
    REQUIRE(session.request_artifact(backend::ArtifactKind::llvm_ir, ir).status == CompilationStatus::success);
    std::ifstream input(ir);
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    REQUIRE(text.find("[3 x i16]") != std::string::npos);
    REQUIRE(text.find("i16 72, i16 105, i16 0") != std::string::npos);
}


TEST_CASE("Meta selection chooses source registration per build variant") {
    TempProject fixture;
    fixture.write("main.cb", R"cb(
concept Selected { typename std::platform::Windows; }
meta if (Selected) { include "selected.cb"; }
else { include "missing.cb"; }
fn main(i32 argc, char** argv) -> i32 { return 0; }
)cb");
    fixture.write("selected.cb", R"cb(
concept Selected { typename std::platform::Windows; }
meta if (!Selected) { include "also-missing.cb"; }
)cb");
    driver::CompilationSession session;
    driver::ProjectSettings settings{.entry = fixture.dir / "main.cb"};
    settings.defines = {"std::platform::Windows"};
    session.open_project(settings);
    REQUIRE(session.check().status == driver::CompilationStatus::success);
    settings.defines.clear();
    session.open_project(settings);
    REQUIRE(session.check().status != driver::CompilationStatus::success);
}

TEST_CASE("Meta dependency selection preserves offsets and comments") {
    const std::string source = "/*\n#ifdef NOT_A_DIRECTIVE\n*/\n"
        "concept Selected { typename std::platform::Windows; }\r\n"
        "meta if (Selected) { include \"active.cb\"; }\r\n"
        "else { include \"inactive.cb\"; }\r\n";
    IdentifierTable identifiers;
    auto result = frontend::select_meta_dependencies(source, identifiers, {"std::platform::Windows"});
    REQUIRE(result.size() == source.size());
    REQUIRE(result.find("active.cb") == source.find("active.cb"));
    REQUIRE(result.find("inactive.cb") == std::string::npos);
    REQUIRE(result.find("#ifdef NOT_A_DIRECTIVE") == source.find("#ifdef NOT_A_DIRECTIVE"));
    for (usize i = 0; i < source.size(); ++i)
        if (source[i] == '\r' || source[i] == '\n') REQUIRE(result[i] == source[i]);
}

TEST_CASE("Templated type requirements do not select bootstrap dependencies") {
    const std::string source = R"cb(
template<typename T> concept HasType { typename Match<T>::type; }
concept Windows { typename std::platform::Windows; }
meta if (Windows) {
    include <std_win32>;
} else {
    include <std_linux>;
}
)cb";
    IdentifierTable identifiers;
    auto windows = frontend::select_meta_dependencies(source, identifiers, {"std::platform::Windows"});
    auto linux_selection = frontend::select_meta_dependencies(source, identifiers, {});
    CHECK(windows.find("Match<T>::type") == source.find("Match<T>::type"));
    CHECK(linux_selection.find("Match<T>::type") == source.find("Match<T>::type"));
    CHECK(windows.find("std_win32") == source.find("std_win32"));
    CHECK(windows.find("std_linux") == std::string::npos);
    CHECK(linux_selection.find("std_win32") == std::string::npos);
    CHECK(linux_selection.find("std_linux") == source.find("std_linux"));
}

TEST_CASE("Inline type concepts select bootstrap dependencies") {
    const std::string source = R"cb(
meta if (concept { typename std::platform::Windows; typename ::std::platform::Host; }) {
    include <std_win32>;
} else {
    include <std_linux>;
}
meta if (!concept { typename std::platform::Windows; }) {
    include <fallback>;
}
)cb";
    IdentifierTable identifiers;
    frontend::LexicalCache cache;
    auto windows = frontend::select_meta_dependencies(source, identifiers,
        {"std::platform::Windows", "std::platform::Host"}, &cache);
    REQUIRE(windows.size() == source.size());
    CHECK(windows.find("std_win32") == source.find("std_win32"));
    CHECK(windows.find("std_linux") == std::string::npos);
    CHECK(windows.find("fallback") == std::string::npos);
    auto linux_selection = frontend::select_meta_dependencies(source, identifiers, {}, &cache);
    CHECK(linux_selection.find("std_win32") == std::string::npos);
    CHECK(linux_selection.find("std_linux") == source.find("std_linux"));
    CHECK(linux_selection.find("fallback") == source.find("fallback"));
    auto partial = frontend::select_meta_dependencies(source, identifiers,
        {"std::platform::Windows"});
    CHECK(partial.find("std_win32") == std::string::npos);
    CHECK(partial.find("std_linux") == source.find("std_linux"));
    CHECK(partial.find("fallback") == std::string::npos);
    CHECK_THROWS(frontend::select_meta_dependencies(
        "meta if (concept { typename std::platform::Windows }) { include <bad>; }",
        identifiers, {}));
}

TEST_CASE("Inline bootstrap concepts compose as constraint operands") {
    const std::string source = R"cb(
concept Windows { typename std::platform::Windows; }
meta if ((Windows && !concept { typename std::platform::Linux; }) ||
         concept { typename std::platform::Override; }) {
    include <std_win32>;
} else {
    include <fallback>;
}
)cb";
    IdentifierTable identifiers;
    for (const auto& types : {frontend::GlobalDefines{"std::platform::Windows"},
                             frontend::GlobalDefines{"std::platform::Override"}}) {
        auto result = frontend::select_meta_dependencies(source, identifiers, types);
        CHECK(result.find("std_win32") == source.find("std_win32"));
        CHECK(result.find("fallback") == std::string::npos);
    }
    auto result = frontend::select_meta_dependencies(source, identifiers,
        {"std::platform::Windows", "std::platform::Linux"});
    CHECK(result.find("std_win32") == std::string::npos);
    CHECK(result.find("fallback") == source.find("fallback"));
}

TEST_CASE("Preprocessor directives are not Cinnabar source selection") {
    TempProject fixture;
    fixture.write("main.cb", "");
    driver::CompilationSession session;
    session.open_project(driver::ProjectSettings{.entry = fixture.dir / "main.cb"});
    for (const auto* directive : {"#define LOCAL\n", "#ifdef X\n", "#else\n",
                                  "#ifdef X\n#endif\n", "#ifndef X\n#endif\n"}) {
        INFO(directive);
        session.update_document(fixture.dir / "main.cb",
            std::string(directive) + "fn main(i32 argc, char** argv) -> i32 { return 0; }");
        const auto result = session.check(json_diagnostics());
        INFO(result.diagnostics);
        INFO(result.message);
        // The specification requires rejection, not a particular driver status.
        // An input rejection must still explain the error; accepting a balanced
        // conditional directive is a language defect, not an allowed outcome.
        CHECK((result.status == driver::CompilationStatus::diagnostics_error ||
               result.status == driver::CompilationStatus::input_error));
        CHECK_FALSE((result.diagnostics.empty() && result.message.empty()));
    }
}

TEST_CASE("Qualified calls in namespaces respect relative imports and disk edits") {
    using namespace driver;
    TempProject fixture;
    std::filesystem::create_directory(fixture.dir / "windows");
    fixture.write("clib.cb", "namespace clib { export extern \"C\" fn puts(char* text) -> discard i32; }");
    fixture.write("windows/clib.cb", "namespace clib { export fn platform() -> i32 { return 1; } }");
    fixture.write("main.cb", "include \"clib.cb\"; include \"windows/clib.cb\"; include \"windows/memory.cb\"; import \"windows/memory.cb\"; fn main(i32 argc, char** argv) -> i32 { return std::probe(); }");
    const auto body = "namespace std { export fn probe() -> i32 { clib::puts(\"malloc called\"); return clib::platform(); } }";
    fixture.write("windows/memory.cb", std::string("import \"clib.cb\"; ") + body);
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = fixture.dir / "main.cb", .state_proofs = false});
    const auto missing = session.validate(json_diagnostics());
    INFO(missing.diagnostics);
    INFO(missing.message);
    REQUIRE(missing.status == CompilationStatus::diagnostics_error);
    REQUIRE(missing.diagnostics.find("clib::puts") != std::string::npos);
    REQUIRE(missing.diagnostics.find("exported declaration is not imported here") != std::string::npos);
    fixture.write("windows/memory.cb", std::string("import \"../clib.cb\"; import \"clib.cb\"; ") + body);
    const auto fixed = session.validate(json_diagnostics());
    INFO(fixed.diagnostics);
    INFO(fixed.message);
    REQUIRE(fixed.revision > missing.revision);
    REQUIRE(fixed.status == CompilationStatus::success);
}

TEST_CASE("Incomplete import diagnostic points to the import keyword") {
    TempProject fixture;
    fixture.write("main.cb", "import\n\nnamespace std::io {}\n");
    driver::CompilationSession session;
    session.open_project(driver::ProjectSettings{.entry = fixture.dir / "main.cb"});
    const auto result = session.check(json_diagnostics());
    REQUIRE(result.status == driver::CompilationStatus::diagnostics_error);
    REQUIRE(result.diagnostics.find("missing import target") != std::string::npos);
    REQUIRE(result.diagnostics.find("lchevron") == std::string::npos);
}

TEST_CASE("Manifest platform concepts select only the active dependency") {
    TempProject fixture;
    fixture.write("main.cb", R"cb(
concept Windows { typename std::platform::Windows; }
concept Linux { typename std::platform::Linux; }
meta if (Windows) { include "windows.cb"; }
else if (Linux) { include "linux.cb"; }
else { include "missing.cb"; }
fn main(i32 argc, char** argv) -> i32 { return 0; }
)cb");
    fixture.write("windows.cb", "");
    fixture.write("linux.cb", "");
    driver::CompilationSession session;
    driver::ProjectSettings settings{.entry = fixture.dir / "main.cb"};
    settings.defines = {"std::platform::Windows"};
    session.open_project(settings);
    REQUIRE(session.check().status == driver::CompilationStatus::success);
    settings.defines = {"std::platform::Linux"};
    session.open_project(settings);
    REQUIRE(session.check().status == driver::CompilationStatus::success);
    settings.defines.clear();
    session.open_project(settings);
    REQUIRE(session.check().status != driver::CompilationStatus::success);
}

TEST_CASE("Layout intrinsics at the beginning of a line are not directives") {
    const std::string source = "#sizeof(i32)\n#alignof(i32)\n";
    REQUIRE(frontend::preprocess(source, {}) == source);
}

TEST_CASE("Leading attributes are language tokens, not preprocessor directives") {
    const std::string source = "#[\"key\"]\r\nclass C {}\n    #[\"member\": 3]\n";
    REQUIRE(frontend::preprocess(source, {}) == source);
    REQUIRE_THROWS(frontend::preprocess("#include <foo>\n", {}));
}

TEST_CASE("Syntax diagnostics recover at independent semicolon boundaries") {
    using namespace driver;
    TempProject fixture;
    fixture.write("main.cb", "fn main(i32 argc, char** argv) -> i32 { return +; return +; return 0; }");
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = fixture.dir / "main.cb"});
    const auto result = session.check(json_diagnostics());
    REQUIRE(result.status == CompilationStatus::diagnostics_error);
    const auto first = result.diagnostics.find("CAT1001");
    REQUIRE(first != std::string::npos);
    REQUIRE(result.diagnostics.find("CAT1001", first + 7) != std::string::npos);
}

TEST_CASE("Cached syntax is rebuilt against the current semantic environment") {
    using namespace driver;
    TempProject fixture;
    fixture.write("main.cb", "include \"api.cb\"; import \"api.cb\"; fn main(i32 argc, char** argv) -> i32 { return value(); }");
    fixture.write("api.cb", "export fn value() -> i32 { return 1; }");
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = fixture.dir / "main.cb"});
    frontend::SourceFileTable::LexicalCaches lexical;
    ParseCache syntax;
    auto compile = [&] {
        return session.compile(CompileRequest{.diagnostics = json_diagnostics(), .validate_intermediate = true,
            .lexical_caches = &lexical, .parse_cache = &syntax});
    };
    REQUIRE(compile().status == CompilationStatus::success);
    session.update_document(fixture.dir / "api.cb", "export fn changed() -> i32 { return 1; }");
    auto invalid = compile();
    REQUIRE(invalid.status == CompilationStatus::diagnostics_error);
    REQUIRE(invalid.timings.files_reused == 1);
    CompilationSession oracle;
    oracle.open_project(ProjectSettings{.entry = fixture.dir / "main.cb"});
    oracle.update_document(fixture.dir / "api.cb", "export fn changed() -> i32 { return 1; }");
    REQUIRE(invalid.diagnostics == oracle.validate(json_diagnostics()).diagnostics);
}

TEST_CASE("Lexical and syntax caches retain a many-file target by bytes") {
    using namespace driver;
    TempProject fixture;
    std::string main;
    constexpr usize count = 314;
    for (usize index = 0; index < count; ++index) {
        const auto name = "part_" + std::to_string(index) + ".cb";
        main += "include \"" + name + "\"; import \"" + name + "\"; ";
        fixture.write(name, "export fn value_" + std::to_string(index) + "() -> i32 { return 1; }");
    }
    fixture.write("main.cb", main + "fn main() -> i32 { return value_0(); }");
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = fixture.dir / "main.cb", .state_proofs = false});
    frontend::SourceFileTable::LexicalCaches lexical;
    ParseCache syntax;
    auto compile = [&] {
        return session.compile(CompileRequest{.diagnostics = json_diagnostics(), .validate_intermediate = true,
            .lexical_caches = &lexical, .parse_cache = &syntax});
    };
    REQUIRE(compile().status == CompilationStatus::success);
    REQUIRE(lexical.size() == count + 1);
    REQUIRE(syntax.size() == count + 1);
    session.update_document(fixture.dir / "part_0.cb", "export fn value_0() -> i32 { return 2; }");
    const auto changed = compile();
    REQUIRE(changed.status == CompilationStatus::success);
    REQUIRE(changed.timings.files_lexed == 1);
    REQUIRE(changed.timings.files_parsed == 1);
    REQUIRE(changed.timings.files_reused == count);
    REQUIRE(lexical.retained_bytes() <= lexical.limit);
    REQUIRE(syntax.retained_bytes() <= syntax.limit);
}

TEST_CASE("Retained cache replaces accounting and evicts cold entries individually") {
    struct Payload {
        std::size_t retained;
        std::size_t retained_bytes() const { return retained; }
    };
    RetainedCache<Payload> cache;
    cache.insert("a", Payload{8 * 1024 * 1024});
    cache.insert("b", Payload{8 * 1024 * 1024});
    const auto original = cache.retained_bytes();
    cache.insert("a", Payload{4 * 1024 * 1024});
    REQUIRE(cache.retained_bytes() == original - 4 * 1024 * 1024);
    REQUIRE(cache.find("a") != nullptr);
    cache.insert("c", Payload{22 * 1024 * 1024});
    REQUIRE(cache.find("b") == nullptr);
    REQUIRE(cache.find("a") != nullptr);
    REQUIRE(cache.find("c") != nullptr);
    REQUIRE(cache.evictions() == 1);
    REQUIRE(cache.retained_bytes() <= cache.limit);
    REQUIRE(cache.take("c").has_value());
    REQUIRE(cache.find("c") == nullptr);
    REQUIRE(cache.retained_bytes() < 5 * 1024 * 1024);
    cache.insert("a", Payload{cache.limit});
    REQUIRE(cache.size() == 0);
    REQUIRE(cache.retained_bytes() == 0);
}

TEST_CASE("Checking an executable validates its entry without emitting an artifact") {
    using namespace driver;
    TempProject fixture;
    fixture.write("main.cb", "fn main(i64 argc, char** argv) -> i32 { return 0; }");
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = fixture.dir / "main.cb"});
    auto request = CompileRequest{.validate_intermediate = true, .validation_target = backend::ArtifactKind::executable};
    const auto invalid = session.compile(request);
    REQUIRE(invalid.status == CompilationStatus::diagnostics_error);
    REQUIRE_FALSE(invalid.artifact.has_value());
    session.update_document(fixture.dir / "main.cb", "fn helper() -> i32 { return 0; }");
    REQUIRE(session.compile(request).status == CompilationStatus::diagnostics_error);
    session.update_document(fixture.dir / "main.cb", "fn main(i32 argc, char** argv) -> i32 ! var { return 0; }");
    REQUIRE(session.compile(request).status == CompilationStatus::diagnostics_error);
    session.update_document(fixture.dir / "main.cb", "fn main(i32 argc, char** argv) -> i32 { return 0; }");
    const auto valid = session.compile(request);
    REQUIRE(valid.status == CompilationStatus::success);
    REQUIRE_FALSE(valid.artifact.has_value());
}


TEST_CASE("Attribute metadata preserves canonical entity and value-reference identity") {
    using namespace driver;
    using Kind = intermediate::AttributeValue::Kind;
    TempProject fixture;
    auto entry = fixture.dir / "main.cb";
    fixture.write("main.cb", R"(
meta const char* text = "a\0b";
#["declaration": text]
#["marker"]
class item;
#["definition": text]
#["inline": "a\0b"]
#["null": nullptr]
class item {}
#[1+2: true]
fn main(i32 argc, char** argv) -> i32 { return 0; }
)");
    const auto observe = +[](const intermediate::Program& program, const std::filesystem::path&,
        backend::ArtifactKind, const IdentifierTable&, backend::CompilationTimings&, std::stop_token) -> core::Result<void> {
        REQUIRE(program.entity_attributes.size() == 6);
        const auto find = [&](std::string_view key) -> const intermediate::EntityAttribute& {
            auto found = std::find_if(program.entity_attributes.begin(), program.entity_attributes.end(), [&](const auto& attribute) {
                const auto& value = program.attribute_values.at(attribute.key.index());
                return value.kind == Kind::String && value.content == key;
            });
            REQUIRE(found != program.entity_attributes.end());
            return *found;
        };
        const auto& declaration = find("declaration");
        const auto& definition = find("definition");
        const auto& inline_value = find("inline");
        REQUIRE(declaration.entity == definition.entity);
        REQUIRE(declaration.entity == inline_value.entity);
        const auto& marker = find("marker");
        const auto& explicit_null = find("null");
        REQUIRE(marker.entity == declaration.entity);
        REQUIRE(explicit_null.entity == declaration.entity);
        REQUIRE_FALSE(marker.value);
        REQUIRE(explicit_null.value);
        REQUIRE(program.attribute_values.at(explicit_null.value.index()).kind == Kind::Null);
        REQUIRE(declaration.value == definition.value);
        REQUIRE(declaration.value != inline_value.value);
        const auto& first = program.attribute_values.at(declaration.value.index());
        const auto& second = program.attribute_values.at(inline_value.value.index());
        REQUIRE(first.kind == Kind::String);
        REQUIRE(first.content == std::string("a\0b", 3));
        REQUIRE(intermediate::attribute_keys_equal(first, second));
        return std::unexpected(core::Error(core::ErrorCode::UnsupportedFeature, {}, "attribute observation complete"));
    };
    CompilationSession session{observe};
    session.open_project(ProjectSettings{.entry = entry});
    auto result = session.request_artifact(backend::ArtifactKind::object, fixture.dir / "main.obj");
    REQUIRE(result.status == CompilationStatus::diagnostics_error);
    REQUIRE(result.diagnostics.find("attribute observation complete") != std::string::npos);
}

TEST_CASE("Native test metadata creates an alternate entry only in an enabled profile") {
    using namespace driver;
    TempProject fixture;
    const auto entry = fixture.dir / "main.cb";
    fixture.write("main.cb", R"(
class test_failure {}
#["test"]
fn positive() -> void;
fn positive() -> void {}
#["test": false]
fn negative() -> void ! test_failure { raise test_failure(); }
#["test": "metadata"]
fn annotated() -> void { return; }
#["test": nullptr]
fn null_annotation() -> void {}
#["ordinary"]
fn disabled() -> bool { return false; }
namespace helper { fn main() -> i32 { return 7; } }
fn main(i32 argc, char** argv) -> i32;
fn main(i32 argc, char** argv) -> i32 { return helper::main(); }
)");
    // The product backend receives one complete Program per build.
    const auto emitter = +[](const intermediate::Program& program, const std::filesystem::path& output,
        backend::ArtifactKind, const IdentifierTable& identifiers, backend::CompilationTimings&, std::stop_token)
        -> core::Result<void> {
        std::ofstream out(output, std::ios::binary);
        for (const auto& function : program.functions) {
            out << identifiers.find(function.name) << ' ' << function.native_symbol << '\n';
            for (const auto& block : function.blocks)
                for (const auto& instruction : block.instructions)
                    if (instruction.pointer_constant)
                        out << instruction.pointer_constant->code_units << '\n';
        }
        return {};
    };
    CompilationSession session(emitter);
    ProjectSettings settings {.entry = entry};
    settings.tests = true;
    auto non_native = settings;
    non_native.target.triple = "wasm32-unknown-unknown";
    REQUIRE_THROWS(session.open_project(non_native));
    session.open_project(settings);
    const auto debug = fixture.dir / "debug.exe";
    REQUIRE(session.request_artifact(backend::ArtifactKind::executable, debug).status == CompilationStatus::success);
    const auto read = [](const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    };
    const auto debug_ir = read(debug);
    REQUIRE(debug_ir.find("main $crucible.application.entry") != std::string::npos);
    REQUIRE(debug_ir.find("helper::main \n") != std::string::npos);
    REQUIRE(debug_ir.find("helper::main $crucible.application.entry") == std::string::npos);
    REQUIRE(debug_ir.find("PASS positive") != std::string::npos);
    REQUIRE(debug_ir.find("FAIL negative: raised test_failure") != std::string::npos);
    REQUIRE(debug_ir.find("declared at ") != std::string::npos);
    REQUIRE(debug_ir.find("$crucible.test.outcome.") != std::string::npos);
    REQUIRE(debug_ir.find("PASS annotated") != std::string::npos);
    REQUIRE(debug_ir.find("PASS null_annotation") != std::string::npos);
    REQUIRE(debug_ir.find("FAIL disabled") == std::string::npos);
    settings.tests = false;
    session.open_project(settings);
    const auto release = fixture.dir / "release.exe";
    REQUIRE(session.request_artifact(backend::ArtifactKind::executable, release).status == CompilationStatus::success);
    const auto release_ir = read(release);
    REQUIRE(release_ir.find("main ") != std::string::npos);
    REQUIRE(release_ir.find("$crucible.application.entry") == std::string::npos);
    REQUIRE(release_ir.find("$crucible.test.outcome.") == std::string::npos);
    REQUIRE(release_ir.find("positive ") == std::string::npos);
    REQUIRE(release_ir.find("negative ") == std::string::npos);
    REQUIRE(release_ir.find("annotated ") == std::string::npos);
    REQUIRE(release_ir.find("null_annotation ") == std::string::npos);
    REQUIRE(release_ir.find("disabled ") != std::string::npos);
    session.update_document(entry, R"(
#["test"]
fn inferred_only() -> var { return true; }
#["test": false]
fn ordinarily_referenced() -> var { return true; }
#["test"]
export fn exported_test() -> bool { return true; }
#["test"]
extern "C" fn native_test() -> bool { return true; }
fn main(i32 argc, char** argv) -> i32 {
    if (ordinarily_referenced()) { return 0; }
    return 1;
}
)");
    REQUIRE(session.request_artifact(backend::ArtifactKind::executable, release).status == CompilationStatus::success);
    const auto inferred_release = read(release);
    REQUIRE(inferred_release.find("inferred_only ") == std::string::npos);
    REQUIRE(inferred_release.find("ordinarily_referenced ") != std::string::npos);
    REQUIRE(inferred_release.find("exported_test ") != std::string::npos);
    REQUIRE(inferred_release.find("native_test ") != std::string::npos);
}

TEST_CASE("A malformed native test is diagnosed without writing an executable") {
    using namespace driver;
    TempProject fixture;
    fixture.write("main.cb", R"(
#["test"]
fn wrong(i32 value) -> void {}
fn main(i32 argc, char** argv) -> i32 { return 0; }
)");
    const auto emitter = +[](const intermediate::Program&, const std::filesystem::path&,
        backend::ArtifactKind, const IdentifierTable&, backend::CompilationTimings&, std::stop_token)
        -> core::Result<void> {
        FAIL("malformed test should not reach artifact emission");
        return {};
    };
    CompilationSession session(emitter);
    ProjectSettings settings {.entry = fixture.dir / "main.cb"};
    settings.tests = true;
    session.open_project(settings);
    const auto output = fixture.dir / "wrong.exe";
    for (const auto* definition : {
        "fn wrong(i32 value) -> void {}",
        "fn wrong() -> bool { return true; }",
        "fn wrong() -> i32 { return 7; }",
        "fn wrong() -> void | i32 { return 7; }"
    }) {
        session.update_document(fixture.dir / "main.cb", std::string("#[\"test\"]\n") + definition +
            "\nfn main(i32 argc, char** argv) -> i32 { return 0; }\n");
        const auto checked = session.compile(CompileRequest{.validate_intermediate = true,
            .validation_target = backend::ArtifactKind::executable});
        REQUIRE(checked.status == CompilationStatus::diagnostics_error);
        REQUIRE(checked.diagnostics.find("test runner requires a defined fn() -> void") != std::string::npos);
        REQUIRE_FALSE(checked.artifact.has_value());
        const auto result = session.request_artifact(backend::ArtifactKind::executable, output);
        REQUIRE(result.status == CompilationStatus::diagnostics_error);
        REQUIRE(result.diagnostics.find("test runner requires a defined fn() -> void") != std::string::npos);
        REQUIRE_FALSE(std::filesystem::exists(output));
    }
}

TEST_CASE("Omitted attribute values survive source-backed library interfaces") {
    using namespace driver;
    TempProject fixture;
    fixture.write("library.cb", "module metadata { include \"api.cb\"; import \"api.cb\"; }");
    fixture.write("api.cb", "#[\"marker\"] export fn answer() -> i32 { return 7; }");
    fixture.write("app.cb", "include <metadata>; import <metadata>; fn main(i32 argc, char** argv) -> i32 { return answer(); }");
    const auto emit_archive = +[](const intermediate::Program&, const std::filesystem::path& output,
        backend::ArtifactKind, const IdentifierTable&, backend::CompilationTimings&, std::stop_token) -> core::Result<void> {
        std::ofstream out(output, std::ios::binary);
        out << "test archive contents";
        return {};
    };
    CompilationSession producer(emit_archive);
    ProjectSettings library {.entry = fixture.dir / "library.cb"};
    library.library_name = "metadata";
    producer.open_project(library);
#ifdef _WIN32
    const auto archive = fixture.dir / "metadata.lib";
#else
    const auto archive = fixture.dir / "metadata.a";
#endif
    REQUIRE(producer.request_artifact(backend::ArtifactKind::static_library, archive).status == CompilationStatus::success);
    const auto observe = +[](const intermediate::Program& program, const std::filesystem::path&,
        backend::ArtifactKind, const IdentifierTable&, backend::CompilationTimings&, std::stop_token) -> core::Result<void> {
        auto marker = std::find_if(program.entity_attributes.begin(), program.entity_attributes.end(), [&](const auto& attribute) {
            const auto& key = program.attribute_values.at(attribute.key.index());
            return key.kind == intermediate::AttributeValue::Kind::String && key.content == "marker";
        });
        REQUIRE(marker != program.entity_attributes.end());
        REQUIRE_FALSE(marker->value);
        return std::unexpected(core::Error(core::ErrorCode::UnsupportedFeature, {}, "omitted metadata observed after import"));
    };
    CompilationSession consumer(observe);
    ProjectSettings app {.entry = fixture.dir / "app.cb"};
    app.project_libraries.emplace("metadata", fixture.dir);
    consumer.open_project(app);
    const auto imported = consumer.request_artifact(backend::ArtifactKind::object, fixture.dir / "app.obj");
    REQUIRE(imported.status == CompilationStatus::diagnostics_error);
    REQUIRE(imported.diagnostics.find("omitted metadata observed after import") != std::string::npos);
    consumer.update_document(app.entry, "include <metadata>; import <metadata>; #[\"marker\": 9] fn answer() -> i32; fn main(i32 argc, char** argv) -> i32 { return answer(); }");
    const auto duplicate = consumer.validate();
    REQUIRE(duplicate.status == CompilationStatus::diagnostics_error);
    REQUIRE(duplicate.diagnostics.find("duplicate attribute key") != std::string::npos);
}

TEST_CASE("Key-only attributes preserve parser and editor semantic snapshots") {
    using namespace driver;
    TempProject fixture;
    fixture.write("main.cb", "#[\"marker\"] fn main(i32 argc, char** argv) -> i32 { return 0; }");
    CompilationSession session;
    session.open_project(ProjectSettings{.entry = fixture.dir / "main.cb"});
    const auto valid = session.compile(CompileRequest{.validate_intermediate = true, .semantic_highlighting = true});
    REQUIRE(valid.status == CompilationStatus::success);
    REQUIRE(valid.semantic.contains(std::filesystem::weakly_canonical(fixture.dir / "main.cb")));
    session.update_document(fixture.dir / "main.cb", "#[\"marker\":] fn main(i32 argc, char** argv) -> i32 { return 0; }");
    REQUIRE(session.compile(CompileRequest{.validate_intermediate = true, .semantic_highlighting = true}).status ==
        CompilationStatus::diagnostics_error);
}

TEST_CASE("Explicit x64 Windows and Linux targets emit their own object format") {
    using namespace driver;
    if (!core::x64_windows_linux_target(core::native_target_triple())) return;
    TempProject fixture;
    fixture.write("main.cb", R"(
meta if (concept { typename WINDOWS; typename std::platform::Windows; }) {
    extern "C" fn platform_marker() -> i32 { return 11; }
} else if (concept { typename LINUX; typename std::platform::Linux; }) {
    extern "C" fn platform_marker() -> i32 { return 22; }
}
extern "system" fn external_value(i32 n) -> i32;
extern "C" fn entry(i32 n) -> i32 { return external_value(n) + platform_marker(); }
)");
    const auto read = [](const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    };
    for (bool windows : {true, false}) {
        ProjectSettings settings {.entry = fixture.dir / "main.cb", .state_proofs = false};
        settings.target.triple = windows ? "x86_64-pc-windows-msvc" : "x86_64-unknown-linux-gnu";
        settings.defines.insert(windows ? "std::platform::Windows" : "std::platform::Linux");
        CompilationSession session(&backend::compile);
        session.open_project(settings);
        const auto object = fixture.dir / (windows ? "target.obj" : "target.o");
        const auto emitted = session.request_artifact(backend::ArtifactKind::object, object);
        INFO(emitted.message << emitted.diagnostics);
        REQUIRE(emitted.status == CompilationStatus::success);
        const auto bytes = read(object);
        REQUIRE(bytes.size() > 64);
        if (windows) {
            REQUIRE(static_cast<unsigned char>(bytes[0]) == 0x64);
            REQUIRE(static_cast<unsigned char>(bytes[1]) == 0x86);
        } else {
            REQUIRE(bytes.substr(0, 4) == std::string("\x7f" "ELF", 4));
            REQUIRE(bytes[4] == 2);
            REQUIRE(bytes[5] == 1);
            REQUIRE(static_cast<unsigned char>(bytes[18]) == 62);
            REQUIRE(bytes[19] == 0);
        }
        const auto ir = fixture.dir / "target.ll";
        const auto lowered = session.request_artifact(backend::ArtifactKind::llvm_ir, ir);
        INFO(lowered.message << lowered.diagnostics);
        REQUIRE(lowered.status == CompilationStatus::success);
        const auto text = read(ir);
        REQUIRE(text.find(windows ? "x86_64-pc-windows-msvc" : "x86_64-unknown-linux-gnu") != std::string::npos);
        REQUIRE(text.find(windows ? "ret i32 11" : "ret i32 22") != std::string::npos);
        if (windows) REQUIRE(text.find("win64cc") != std::string::npos);
        if (!core::native_target_matches(core::resolve_target_triple(settings.target.triple))) {
            REQUIRE(lowered.settings);
            REQUIRE(lowered.settings->defines.contains(windows ? "WINDOWS" : "LINUX"));
            REQUIRE_FALSE(lowered.settings->defines.contains(windows ? "LINUX" : "WINDOWS"));
            const auto executable = fixture.dir / "unsupported.exe";
            REQUIRE(session.request_artifact(backend::ArtifactKind::executable, executable).message ==
                    (windows ? "cross-target linking and library interfaces are not supported" :
                        "cross-target Linux linking requires linker, sysroot, crt-directory and dynamic-linker"));
            REQUIRE_FALSE(std::filesystem::exists(executable));
            const auto library = fixture.dir / "unsupported.cbi";
            REQUIRE(session.request_artifact(backend::ArtifactKind::library_interface, library).message ==
                    "cross-target linking and library interfaces are not supported");
            REQUIRE_FALSE(std::filesystem::exists(library));
            session.update_document(settings.entry, "include <std>; fn unused() {}");
            const auto dependency = session.request_artifact(backend::ArtifactKind::object, object);
            REQUIRE(dependency.status == CompilationStatus::diagnostics_error);
            REQUIRE(dependency.diagnostics.find("cross-target Cinnabar library dependencies are not supported") != std::string::npos);
        }
    }
}

TEST_CASE("Explicit Linux linking fails closed without a provisioned target CRT") {
    using namespace driver;
    if (!core::x64_windows_linux_target(core::native_target_triple())) return;
    TempProject fixture;
    fixture.write("main.cb", "fn main(i32 argc, char** argv) -> i32 { return 7; }");
    ProjectSettings settings {.entry = fixture.dir / "main.cb"};
    settings.target.triple = "x86_64-unknown-linux-gnu";
    settings.linux_link = intermediate::LinuxLinkSettings{
        fixture.dir / "missing-linker", fixture.dir / "sysroot", "/usr/lib64", "/lib64/ld-linux-x86-64.so.2"};
    std::filesystem::create_directories(settings.linux_link->sysroot);
    CompilationSession session(&backend::compile);
    session.open_project(settings);
    const auto output = fixture.dir / "app";
    const auto missing_linker = session.request_artifact(backend::ArtifactKind::executable, output);
    REQUIRE(missing_linker.status == CompilationStatus::diagnostics_error);
    REQUIRE(missing_linker.diagnostics.find("configured Linux linker does not exist") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(output));
    // A regular file is enough to get to the sysroot check. It must not be
    // invoked as a program when the target startup files are missing.
    fixture.write("missing-linker", "not a linker");
    const auto missing_crt = session.request_artifact(backend::ArtifactKind::executable, output);
    REQUIRE(missing_crt.status == CompilationStatus::diagnostics_error);
    REQUIRE(missing_crt.diagnostics.find("missing or non-confined Linux sysroot file") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(output));
    settings.linux_link->crt_directory = "/../outside";
    session.open_project(settings);
    const auto escaped = session.request_artifact(backend::ArtifactKind::executable, output);
    REQUIRE(escaped.status == CompilationStatus::diagnostics_error);
    REQUIRE(escaped.diagnostics.find("Linux target path cannot escape its sysroot") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(output));

    settings.linux_link->crt_directory.clear();
    REQUIRE_THROWS_AS(session.open_project(settings), std::invalid_argument);
}

TEST_CASE("Address-of cannot be overloaded but binary bitwise and remains valid") {
    using namespace driver;
    TempProject fixture;
    const auto entry = fixture.dir / "main.cb";
    const auto output = fixture.dir / "invalid";
    CompilationSession session(&backend::compile);
    session.open_project(ProjectSettings{.entry = entry});
    for (const std::string declaration : {
        "class C { fn operator&() {} }",
        "class C { public: fn operator&(this) -> i32 { return 1; } }",
        "class C { public: fn operator&(mut this) -> i32 { return 1; } }",
        "class C {} fn operator&(C value) -> i32 { return 1; }",
        "class C; fn operator&(C value) -> i32;"
    }) {
        session.update_document(entry, declaration + " fn main(i32 argc, char** argv) -> i32 { return 0; }");
        const auto result = session.compile(CompileRequest{
            .artifact = backend::ArtifactKind::executable, .output = output,
            .validate_intermediate = true});
        INFO(declaration << ": " << result.structured_diagnostics);
        REQUIRE(result.status == CompilationStatus::diagnostics_error);
        REQUIRE(result.structured_diagnostics.find("unary address-of cannot be overloaded") != std::string::npos);
        REQUIRE_FALSE(result.artifact);
        REQUIRE_FALSE(std::filesystem::exists(output));
    }

    session.update_document(entry,
        "class C { public: i32 bits; fn C(i32 value) : this.bits = value {} "
        "fn operator&(this, i32 mask) -> i32 { return this.bits & mask; } }\n"
        "enum class Flags : i32 { First, Second } "
        "fn operator&(Flags left, Flags right) -> Flags { return (Flags)((i32)left & (i32)right); }\n"
        "fn identity(i32 number) -> i32 { return number; }\n"
        "fn main(i32 argc, char** argv) -> i32 { C value(7); C* pointer = &value; "
        "(fn(i32) -> i32)* call = &identity; "
        "if ((value & 3) != 3 || pointer->bits != 7 || call(0) != 0) { return 1; } "
        "if ((Flags::First & Flags::Second) != (Flags)0) { return 2; } return 0; }");
    const auto valid = session.compile(CompileRequest{.validate_intermediate = true});
    INFO(valid.structured_diagnostics);
    REQUIRE(valid.status == CompilationStatus::success);
}
