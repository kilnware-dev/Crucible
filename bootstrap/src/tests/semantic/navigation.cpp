#include "driver/compilation_session.hpp"

#include "tests/project.hpp"
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <iostream>
#include <nlohmann/json.hpp>

TEST_CASE("Semantic navigation and definition locations") {
    TempProject fixture;
    const auto root = std::filesystem::weakly_canonical(fixture.dir);
    const auto main = root / "main.cb", api = root / "api.cb";
    const std::string source = "include \"api.cb\"; import \"api.cb\";\n"
        "fn main(i32 argc, char** argv) -> i32 { Thing item(1); i32 n = 1; { i32 n = 2; discard n; } discard Thing(3); return helper(n) + item.get() + item.value; }\n";
    const std::string library = "export class Thing { public: i32 value; fn Thing(i32 initial) : this.value = initial {} fn get(this) -> i32 { return this.value; } }\n"
        "export fn helper(i32 n) -> i32 { return n; }\n";

    driver::CompilationSession session;
    session.open_project(driver::ProjectSettings{.entry = main});
    session.update_document(main, source);
    session.update_document(api, library);
    frontend::SourceFileTable::LexicalCaches lex_cache;
    auto run = [&] {
        auto result = session.compile(driver::CompileRequest{.validate_intermediate = true,
            .semantic_highlighting = true, .lexical_caches = &lex_cache});
        if (result.status != driver::CompilationStatus::success) std::cerr << result.message << "\n" << result.diagnostics;
        REQUIRE(result.status == driver::CompilationStatus::success);
        return result;
    };
    auto result = run();
    auto at = [&](const auto& file, usize offset) -> const driver::CompilationResult::Navigation& {
        for (const auto& entry : result.navigation.at(file))
            if (entry.offset == offset) return entry;
        std::cerr << "No navigation record at " << file << ":" << offset << "\n";
        throw std::runtime_error("missing navigation record");
    };
    auto check = [](const auto& location, const auto& file, usize offset) {
        REQUIRE((location && location->path == file && location->offset == offset));
    };
    check(at(main, source.find("include")).definition, api, 0);
    check(at(main, source.find("import")).definition, api, 0);
    check(at(main, source.find("helper")).definition, api, library.find("helper"));
    check(at(main, source.find("n)")).definition, main, source.find("n ="));
    check(at(main, source.find("n; }")).definition, main, source.find("n = 2"));
    check(at(main, source.find("Thing(3)")).definition, api, library.find("Thing(i32"));
    check(at(main, source.find("Thing(3)")).type_definition, api, library.find("Thing"));
    check(at(main, source.find("get()")).definition, api, library.find("get(this"));
    check(at(main, source.find("value;")).definition, api, library.find("value;"));
    check(at(main, source.find("item.get")).type_definition, api, library.find("Thing"));
    bool constructor_is_type = false;
    for (const auto& mark : result.semantic.at(api))
        if (mark.offset == library.find("Thing(i32")) constructor_is_type = mark.kind == core::SemanticKind::class_name;
    REQUIRE(constructor_is_type);
    bool call_is_type = false;
    for (const auto& mark : result.semantic.at(main))
        if (mark.offset == source.find("Thing(3)")) call_is_type = mark.kind == core::SemanticKind::class_name;
    REQUIRE(call_is_type);
    check(at(main, source.find("item")).type_definition, api, library.find("Thing"));
    check(at(main, source.find("Thing")).definition, api, library.find("Thing"));
    check(at(api, library.rfind("n;")).definition, api, library.find("n)"));

    // Repeated analysis reuses lexical tokens but rebuilds semantic identities.
    auto repeated = run();
    REQUIRE(repeated.timings.tokens_lexed == 0);
    session.update_document(main, "// prefix\n" + source);
    result = run();
    check(at(main, source.find("helper") + 10).definition, api, library.find("helper"));
    check(at(main, source.find("import") + 10).definition, api, 0);

    // Registration and imports obey the same ordered search paths, including
    // overlays which do not yet exist on disk.
    const auto first = root / "first", second = root / "second";
    const auto chosen = first / "unit.cb", shadowed = second / "unit.cb";
    const auto modules = root / "modules.cb";
    const auto module_source = "module Outer { module Inner { import \"unit.cb\"; } }\n";
    const std::string consumer =
        "include \"unit.cb\"; include \"modules.cb\"; import <Outer::Inner>;\n"
        "fn main(i32 argc, char** argv) -> i32 { return helper(2); }\n";
    session.open_project(driver::ProjectSettings{.entry = main, .source_paths = {first, second}});
    session.update_document(main, consumer);
    session.update_document(chosen, "export fn helper(i32 n) -> i32 { return n; }\n");
    session.update_document(shadowed, "export fn shadow() -> i32 { return 1; }\n");
    session.update_document(modules, module_source);
    result = run();
    check(at(main, 0).definition, chosen, 0);
    check(at(main, consumer.find("import")).definition, modules, std::string_view(module_source).find("Inner"));
    check(at(modules, std::string_view(module_source).find("import")).definition, chosen, 0);
    check(at(main, consumer.find("helper")).definition, chosen, 10);

    // Source registration links survive an unrelated parse failure. An
    // existing but unregistered file must NOT become an import destination.
    const std::string broken = "include \"unit.cb\"; import \"api.cb\"; fn broken(";
    session.update_document(api, library);
    session.update_document(main, broken);
    result = session.compile(driver::CompileRequest{.validate_intermediate = true, .semantic_highlighting = true});
    REQUIRE(result.status != driver::CompilationStatus::success);
    check(at(main, 0).definition, chosen, 0);
    for (const auto& entry : result.navigation.at(main))
        REQUIRE(entry.offset != broken.find("import"));

    // An ambiguous module name has no destination, even if a similarly
    // spelled module was found in the registration graph.
    session.update_document(main, consumer);
    session.update_document(modules, std::string(module_source) + module_source);
    result = session.compile(driver::CompileRequest{.validate_intermediate = true, .semantic_highlighting = true});
    REQUIRE(result.status != driver::CompilationStatus::success);
    for (const auto& entry : result.navigation.at(main))
        REQUIRE(entry.offset != consumer.find("import"));

    // A project source contract has a virtual compiler identity. Navigation
    // must return the actual source path and declaration, not a .source-N.cb
    // path which does not exist on disk.
    const auto contract = root / "contract.cb", implementation = root / "implementation.cb";
    const std::string contract_source = "module Shared { include \"implementation.cb\"; import \"implementation.cb\"; }\n";
    const std::string implementation_source = "export fn answer() -> i32 { return 42; }\n";
    const std::string app = "include <contract>; import <Shared>; fn main(i32 argc, char** argv) -> i32 { return answer(); }";
    driver::ProjectSettings settings{.entry = main};
    settings.project_contracts.emplace("contract", contract);
    session.open_project(std::move(settings));
    session.update_document(main, app);
    session.update_document(contract, contract_source);
    session.update_document(implementation, implementation_source);
    result = run();
    check(at(main, 0).definition, contract, 0);
    check(at(main, app.find("import")).definition, contract, contract_source.find("Shared"));
    check(at(main, app.find("answer")).definition, implementation, implementation_source.find("answer"));
    check(at(contract, contract_source.find("import")).definition, implementation, 0);

    // A native project dependency has no CBI on a clean workspace. Resolve
    // its source interface using its own search paths, not the consumer's.
    const auto dep_entry = root / "dep" / "main.cb";
    const auto dep_unit = root / "dep-src" / "unit.cb";
    const auto missing_cbi = root / "unbuilt" / "dep.cbi";
    const std::string dep_source = "module Dep { include \"unit.cb\"; import \"unit.cb\"; }";
    const std::string dep_app = "include <dep>; import <Dep>; fn main(i32 argc, char** argv) -> i32 { return answer(); }";
    driver::ProjectSettings clean{.entry = main};
    clean.editor_only = true;
    clean.project_libraries["dep"] = missing_cbi.parent_path();
    clean.editor_projects["dep"] = frontend::library::ProjectSource{
        .entry = dep_entry, .source_paths = {dep_unit.parent_path()}, .defines = frontend::native_defines()};
    session.open_project(clean);
    session.update_document(main, dep_app);
    session.update_document(dep_entry, dep_source);
    session.update_document(dep_unit, implementation_source);
    REQUIRE(!std::filesystem::exists(missing_cbi));
    result = run();
    check(at(main, 0).definition, dep_entry, 0);
    check(at(main, dep_app.find("import")).definition, dep_entry, dep_source.find("Dep"));
    check(at(main, dep_app.find("answer")).definition, dep_unit, implementation_source.find("answer"));
    session.update_document(dep_unit, "// edit\n" + implementation_source);
    result = run();
    check(at(main, dep_app.find("answer")).definition, dep_unit, implementation_source.find("answer") + 8);
    REQUIRE(!std::filesystem::exists(missing_cbi));
    // A stale built descriptor cannot override current workspace sources.
    session.update_document(missing_cbi, "not a valid CBI");
    result = run();
    check(at(main, dep_app.find("answer")).definition, dep_unit, implementation_source.find("answer") + 8);
    session.close_document(missing_cbi);
    // The same workspace cannot produce a native binary from editor-only
    // declarations. Ordinary compilation still checks the built interface.
    auto native_result = session.compile(driver::CompileRequest{.validate_intermediate = true});
    REQUIRE(native_result.status != driver::CompilationStatus::success);
    REQUIRE(native_result.diagnostics.find("project library has no built interface: dep") != std::string::npos);

    // Library dependency identifiers and module names are distinct. Source
    // providers expose the actual resolved entry and module declaration.
    const auto provider = root / "provider.cb", payload = root / "payload.cb";
    const std::string provider_source =
        "module Provided { include \"payload.cb\"; import \"payload.cb\"; }";
    const std::string provided_app =
        "include <provider>; import <Provided>; fn main(i32 argc, char** argv) -> i32 { return answer(); }";
    driver::ProjectSettings provider_settings{.entry = main};
    provider_settings.library_paths.push_back(root);
    session.open_project(std::move(provider_settings));
    session.update_document(main, provided_app);
    session.update_document(provider, provider_source);
    session.update_document(payload, implementation_source);
    result = run();
    check(at(main, 0).definition, provider, 0);
    check(at(main, provided_app.find("import")).definition, provider, provider_source.find("Provided"));
    check(at(main, provided_app.find("answer")).definition, payload, implementation_source.find("answer"));

    // Binary descriptors have no original source path. Open the descriptor
    // for a library/module directive, but never offer a fabricated source
    // definition for a symbol whose physical source is not available.
    const auto descriptor = root / "binary.cbi";
    frontend::library::Interface interface;
    interface.name = "binary";
    interface.abi = frontend::library::host_abi();
    interface.sources.push_back({.contents = implementation_source});
    interface.source_modules["Binary"] = {0};
    const std::string binary_app =
        "include <binary>; import <Binary>; fn main(i32 argc, char** argv) -> i32 { return answer(); }";
    driver::ProjectSettings binary_settings{.entry = main};
    binary_settings.library_paths.push_back(root);
    session.open_project(std::move(binary_settings));
    session.update_document(main, binary_app);
    session.update_document(descriptor, frontend::library::encode(interface));
    result = run();
    check(at(main, 0).definition, descriptor, 0);
    check(at(main, binary_app.find("import")).definition, descriptor, 0);
    for (const auto& entry : result.navigation.at(main))
        REQUIRE((entry.offset != binary_app.find("answer") || !entry.definition));

    // Source paths in the language use UTF-8 rather than the Windows ANSI
    // code page. The same decoded path is used for registration and F12.
    const auto unicode_path = root / std::filesystem::path(u8"caf\u00e9.cb");
    const std::string unicode_app = "include \"caf\xc3\xa9.cb\"; import \"caf\xc3\xa9.cb\"; fn main(i32 argc, char** argv) -> i32 { return answer(); }";
    session.open_project(driver::ProjectSettings{.entry = main});
    session.update_document(main, unicode_app);
    session.update_document(unicode_path, implementation_source);
    result = run();
    check(at(main, 0).definition, unicode_path, 0);
    check(at(main, unicode_app.find("import")).definition, unicode_path, 0);
    check(at(main, unicode_app.find("answer")).definition, unicode_path, implementation_source.find("answer"));

    // Fallible constructors: use the same typed transport at the definition
    // and call, and only expose the destination on successful construction.
    const std::string fallible =
        "class Item { public: i32 value; fn Item(i32 n) ! bool { "
        "if (n == 0) { raise true; } this.value = n; } }\n"
        "fn forward() ! bool { Item value(0); }\n"
        "fn main(i32 argc, char** argv) -> i32 { discard Item(0) ?? { case bool failure: return 0; }; return 1; }";
    session.open_project(driver::ProjectSettings{.entry = main});
    session.update_document(main, fallible);
    result = run();
    session.update_document(main,
        "class Item { fn Item() ! bool { raise true; } } "
        "fn main(i32 argc, char** argv) -> i32 { discard Item(); return 1; }");
    result = session.compile(driver::CompileRequest{.validate_intermediate = true, .semantic_highlighting = true});
    REQUIRE(result.status != driver::CompilationStatus::success);
    REQUIRE(result.diagnostics.find("unhandled raised failure") != std::string::npos);

    // Distinct empty classes are distinct failure alternatives, not enum
    // values. A successful construction establishes the usual object.
    session.update_document(main,
        "class Invalid {} class Unavailable {} "
        "class Item { public: i32 value; fn Item(i32 n) ! Invalid | Unavailable { "
        "if (n == 0) { raise Invalid(); } if (n == 1) { raise Unavailable(); } this.value = n; } } "
        "fn main(i32 argc, char** argv) -> i32 { Item value = Item(2) ?? { case Invalid: return 1; case Unavailable: return 2; }; return value.value - 2; }");
    result = run();

    // Compiled interfaces are native external declarations, not foreign ABI
    // calls. A Cinnabar failure signature must survive the round trip.
    frontend::library::Interface native;
    native.name = "native";
    native.abi = frontend::library::host_abi();
    native.sources.push_back({.contents = "export fn maybe() -> i32 ! bool { raise true; }"});
    native.sources.front().symbols.emplace(0, "native::maybe");
    native.source_modules["Native"] = {0};
    driver::ProjectSettings native_settings{.entry = main};
    native_settings.library_paths.push_back(root);
    session.open_project(std::move(native_settings));
    session.update_document(root / "native.cbi", frontend::library::encode(native));
    session.update_document(main, "include <native>; import <Native>; fn main(i32 argc, char** argv) -> i32 { return maybe() ?? { case bool failure: return 0; }; }");
    result = run();

    // A native CBI constructor has an external symbol and a real typed
    // failure transport. The consumer must not treat it as a foreign call.
    native.sources.front().contents =
        "export class Invalid {} export class Unavailable {} "
        "export class Item { public: fn Item() ! Invalid | Unavailable { raise Invalid(); } }";
    session.update_document(root / "native.cbi", frontend::library::encode(native));
    session.update_document(main,
        "include <native>; import <Native>; fn main(i32 argc, char** argv) -> i32 { "
        "discard Item() ?? { case Invalid: return 0; case Unavailable: return 1; }; return 2; }");
    result = run();
}

TEST_CASE("Independent function body errors are reported in one target") {
    TempProject fixture;
    const auto main = std::filesystem::weakly_canonical(fixture.dir) / "main.cb";
    driver::CompilationSession session(&backend::compile);
    session.open_project(driver::ProjectSettings{.entry = main});
    session.update_document(main,
        "fn first() -> i32 { return unknown_first; }\n"
        "fn second() -> i32 { return unknown_second; }\n"
        "fn main(i32 argc, char** argv) -> i32 { return 0; }\n");

    for (bool editor : {false, true}) {
        auto result = session.compile(driver::CompileRequest{
            .diagnostics = {.format = core::DiagnosticFormat::json},
            .validate_intermediate = true, .semantic_highlighting = editor});
        REQUIRE(result.status == driver::CompilationStatus::diagnostics_error);
        REQUIRE(result.diagnostics.find("unknown_first") != std::string::npos);
        REQUIRE(result.diagnostics.find("unknown_second") != std::string::npos);
    }

    const auto artifact = main.parent_path() / "should-not-exist.exe";
    auto build = session.compile(driver::CompileRequest{
        .artifact = backend::ArtifactKind::executable, .output = artifact,
        .validate_intermediate = true});
    REQUIRE(build.status == driver::CompilationStatus::diagnostics_error);
    REQUIRE(build.diagnostics.find("unknown_first") != std::string::npos);
    REQUIRE(build.diagnostics.find("unknown_second") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(artifact));

    session.update_document(main,
        "fn first() -> i32 { return 1; }\n"
        "fn second() -> i32 { return 2; }\n"
        "fn main(i32 argc, char** argv) -> i32 { return first() + second() - 3; }\n");
    REQUIRE(session.validate().status == driver::CompilationStatus::success);
}


TEST_CASE("Independent root diagnostics are bounded and disclose unchecked roots") {
    TempProject fixture;
    const auto root = std::filesystem::weakly_canonical(fixture.dir);
    const auto main = root / "main.cb";
    driver::CompilationSession session(&backend::compile);
    session.open_project(driver::ProjectSettings{.entry = main});

    const auto source = [](int count) {
        std::string text;
        for (int i = 0; i < count; ++i) {
            text += "fn problem_" + std::to_string(i) + "() -> i32 { return unknown_"
                + std::to_string(i) + "; }\n";
        }
        text += "fn main(i32 argc, char** argv) -> i32 { return 0; }\n";
        return text;
    };
    const auto occurrences = [](const std::string& value, const std::string& needle) {
        std::size_t count = 0;
        for (std::size_t at = 0; (at = value.find(needle, at)) != std::string::npos; at += needle.size()) {
            ++count;
        }
        return count;
    };
    for (bool editor : {false, true}) {
        session.update_document(main, source(7));
        const auto seven = session.compile(driver::CompileRequest{
            .diagnostics = {.format = core::DiagnosticFormat::json},
            .validate_intermediate = true, .semantic_highlighting = editor});
        REQUIRE(seven.status == driver::CompilationStatus::diagnostics_error);
        REQUIRE(occurrences(seven.diagnostics, "\"severity\":\"error\"") == 7);
        REQUIRE(seven.diagnostics.find("unknown_6") != std::string::npos);
        REQUIRE(seven.diagnostics.find("remaining function roots were not checked") == std::string::npos);
        const auto repeated = session.compile(driver::CompileRequest{
            .diagnostics = {.format = core::DiagnosticFormat::json},
            .validate_intermediate = true, .semantic_highlighting = editor});
        REQUIRE(repeated.diagnostics == seven.diagnostics);

        const auto other = root / "other.cb";
        session.update_document(main,
            "include \"other.cb\";\n"
            "fn first() -> i32 { return unknown_a; }\n"
            "fn second() -> i32 { return unknown_b; }\n"
            "fn main(i32 argc, char** argv) -> i32 { return 0; }\n");
        session.update_document(other,
            "fn third() -> i32 { return unknown_c; }\n"
            "fn fourth() -> i32 { return unknown_d; }\n"
            "fn fifth() -> i32 { return unknown_e; }\n"
            "fn sixth() -> i32 { return unknown_f; }\n"
            "fn seventh() -> i32 { return unknown_g; }\n");
        const auto across_files = session.compile(driver::CompileRequest{
            .diagnostics = {.format = core::DiagnosticFormat::json},
            .validate_intermediate = true, .semantic_highlighting = editor});
        REQUIRE(across_files.status == driver::CompilationStatus::diagnostics_error);
        REQUIRE(occurrences(across_files.diagnostics, "\"severity\":\"error\"") == 7);
        REQUIRE(across_files.diagnostics.find("unknown_a") != std::string::npos);
        REQUIRE(across_files.diagnostics.find("unknown_g") != std::string::npos);
        REQUIRE(across_files.diagnostics.find("other.cb") != std::string::npos);

        session.update_document(main,
            "fn bad() -> i32 { return unknown_dependency; }\n"
            "fn dependent() -> i32 { return bad(); }\n"
            "fn independent() -> i32 { return unknown_independent; }\n"
            "fn main(i32 argc, char** argv) -> i32 { return 0; }\n");
        const auto dependency = session.compile(driver::CompileRequest{
            .diagnostics = {.format = core::DiagnosticFormat::json},
            .validate_intermediate = true, .semantic_highlighting = editor});
        REQUIRE(dependency.status == driver::CompilationStatus::diagnostics_error);
        REQUIRE(occurrences(dependency.diagnostics, "\"severity\":\"error\"") == 2);
        REQUIRE(occurrences(dependency.diagnostics, "unknown_dependency") == 1);
        REQUIRE(occurrences(dependency.diagnostics, "unknown_independent") == 1);

        std::stop_source cancellation;
        cancellation.request_stop();
        const auto cancelled = session.compile(driver::CompileRequest{
            .cancellation = cancellation.get_token(),
            .validate_intermediate = true, .semantic_highlighting = editor});
        REQUIRE(cancelled.status == driver::CompilationStatus::cancelled);

        session.update_document(main, source(40));
        const auto many = session.compile(driver::CompileRequest{
            .diagnostics = {.format = core::DiagnosticFormat::json},
            .validate_intermediate = true, .semantic_highlighting = editor});
        REQUIRE(many.status == driver::CompilationStatus::diagnostics_error);
        REQUIRE(occurrences(many.diagnostics, "\"severity\":\"error\"") == 32);
        REQUIRE(many.diagnostics.find("remaining function roots were not checked") != std::string::npos);
        REQUIRE(many.diagnostics.find("unknown_32") == std::string::npos);
        REQUIRE(many.diagnostics.size() < 65536);

        const auto artifact = root / "invalid";
        const auto build = session.compile(driver::CompileRequest{
            .artifact = backend::ArtifactKind::executable, .output = artifact,
            .validate_intermediate = true});
        INFO("build message: " << build.message << "; diagnostics: " << build.diagnostics);
        REQUIRE(build.status == driver::CompilationStatus::diagnostics_error);
        REQUIRE_FALSE(std::filesystem::exists(artifact));

        session.update_document(main, "fn main(i32 argc, char** argv) -> i32 { return 0; }\n");
        const auto valid = session.compile(driver::CompileRequest{
            .validate_intermediate = true, .semantic_highlighting = editor});
        REQUIRE(valid.status == driver::CompilationStatus::success);
        REQUIRE(valid.diagnostics.empty());
    }
}


TEST_CASE("Independent straight-line semantic diagnostics preserve poisoned lexical identities") {
    using Json = nlohmann::json;
    TempProject fixture;
    const auto root = std::filesystem::weakly_canonical(fixture.dir);
    const auto main = root / "main.cb";
    driver::CompilationSession session(&backend::compile);
    session.open_project(driver::ProjectSettings{.entry = main});
    const std::string source =
        "fn hidden() -> i32 { return 1; }\n"
        "fn accept(i32 n) -> void {}\n"
        "fn main(i32 argc, char** argv) -> i32 {\n"
        "    i32 hidden = true;\n"
        "    discard hidden();\n"
        "    i32 dependent = hidden;\n"
        "    mut i32 n = 1;\n"
        "    n = false;\n"
        "    discard n;\n"
        "    accept(true);\n"
        "    missing_call();\n"
        "    i32 independent = false;\n"
        "    return 0;\n"
        "}\n";
    const auto errors = [](const driver::CompilationResult& result) {
        auto json = Json::parse(result.structured_diagnostics);
        std::vector<Json> found;
        for (auto& entry : json.at("diagnostics")) {
            if (entry.at("severity") == "error") { found.push_back(entry); }
        }
        return found;
    };
    for (bool editor : {false, true}) {
        const std::string prefix = editor ? "// revision change\n" : "";
        session.update_document(main, prefix + source);
        const auto result = session.compile(driver::CompileRequest{
            .diagnostics = {.format = core::DiagnosticFormat::json},
            .validate_intermediate = true, .semantic_highlighting = editor});
        INFO(result.structured_diagnostics);
        REQUIRE(result.revision == session.revision());
        REQUIRE(result.status == driver::CompilationStatus::diagnostics_error);
        const auto found = errors(result);
        REQUIRE(found.size() == 5);
        for (std::string_view statement : {"i32 hidden = true;", "n = false;", "accept(true);",
            "missing_call();", "i32 independent = false;"}) {
            const auto start = prefix.size() + source.find(statement);
            REQUIRE(std::ranges::any_of(found, [&](const Json& error) {
                const auto& location = error.at("location");
                const auto offset = location.at("start_byte").get<usize>();
                return offset >= start && offset < start + statement.size();
            }));
        }
        REQUIRE(result.structured_diagnostics.find("diagnostic recovery reached") == std::string::npos);
        REQUIRE_FALSE(result.artifact);
    }

    const auto output = root / "invalid";
    const auto build = session.compile(driver::CompileRequest{
        .artifact = backend::ArtifactKind::executable, .output = output,
        .validate_intermediate = true});
    REQUIRE(build.status == driver::CompilationStatus::diagnostics_error);
    REQUIRE_FALSE(std::filesystem::exists(output));

    for (const std::string boundary : {
        "if (true) { i32 nested = false; }",
        "discard &bad;",
        "return 0;",
        "discard argv;",
        "i32* pointer;",
        "discard bad.member;",
        "discard Scope::function();",
        "i32 bad = 1;"}) {
        session.update_document(main, "fn main(i32 argc, char** argv) -> i32 { i32 bad = true; " +
            boundary + " i32 later = false; return 0; }");
        const auto result = session.compile(driver::CompileRequest{.validate_intermediate = true});
        INFO(boundary << ": " << result.structured_diagnostics);
        REQUIRE(result.status == driver::CompilationStatus::diagnostics_error);
        REQUIRE(errors(result).size() == 1);
        REQUIRE(result.structured_diagnostics.find("diagnostic recovery reached") != std::string::npos);
    }

    // Valid scalar calls and references in the prefix are checked normally.
    session.update_document(main,
        "fn copy(i32 n) -> i32 { return n; }\n"
        "fn main(i32 argc, char** argv) -> i32 { mut i32 n = copy(1); n = 2; "
        "i32 bad = false; discard copy(n); i32 later = true; return n; }");
    const auto prefix_result = session.compile(driver::CompileRequest{.validate_intermediate = true});
    INFO(prefix_result.structured_diagnostics);
    REQUIRE(errors(prefix_result).size() == 2);
    REQUIRE(prefix_result.structured_diagnostics.find("diagnostic recovery reached") == std::string::npos);

    // A reference-parameter call (even if its argument is poison) is a frontier.
    session.update_document(main,
        "fn inspect(i32& value) -> void {}\n"
        "fn main(i32 argc, char** argv) -> i32 { i32 bad = false; inspect(bad); i32 later = true; return 0; }");
    const auto reference_call = session.compile(driver::CompileRequest{.validate_intermediate = true});
    INFO(reference_call.structured_diagnostics);
    REQUIRE(errors(reference_call).size() == 1);
    REQUIRE(reference_call.structured_diagnostics.find("diagnostic recovery reached") != std::string::npos);

    // A nested branch *before* the first failure is also a replay frontier.
    session.update_document(main,
        "fn main(i32 argc, char** argv) -> i32 { if (true) { discard argc; } i32 bad = false; i32 later = true; return 0; }");
    const auto branch_prefix = session.compile(driver::CompileRequest{.validate_intermediate = true});
    REQUIRE(errors(branch_prefix).size() == 1);
    REQUIRE(branch_prefix.structured_diagnostics.find("diagnostic recovery reached") != std::string::npos);

    // Mixed root/statement work shares one cap; neither queue can monopolize it.
    const auto other = root / "other.cb";
    std::string mixed = "include \"other.cb\";\nfn main(i32 argc, char** argv) -> i32 {\n";
    std::string roots;
    for (usize index = 0; index < 40; ++index) {
        mixed += "i32 invalid_" + std::to_string(index) + " = false;\n";
        roots += "fn problem_" + std::to_string(index) + "() -> i32 { return unknown_" +
            std::to_string(index) + "; }\n";
    }
    mixed += "return 0; }\n";
    session.update_document(main, mixed);
    session.update_document(other, roots);
    const auto many = session.compile(driver::CompileRequest{.validate_intermediate = true});
    INFO(many.structured_diagnostics);
    const auto mixed_errors = errors(many);
    REQUIRE(mixed_errors.size() == 32);
    REQUIRE(std::ranges::any_of(mixed_errors, [&](const Json& error) {
        return error.at("location").at("path").get<std::string>().ends_with("main.cb") &&
            error.at("location").at("start_byte").get<usize>() >= mixed.find("invalid_1");
    }));
    REQUIRE(std::ranges::any_of(mixed_errors, [](const Json& error) {
        return error.at("location").at("path").get<std::string>().ends_with("other.cb");
    }));
    REQUIRE(many.structured_diagnostics.find("semantic diagnostic limit reached") != std::string::npos);
    const auto repeated = session.compile(driver::CompileRequest{.validate_intermediate = true});
    REQUIRE(repeated.structured_diagnostics == many.structured_diagnostics);

    session.update_document(main, "fn main(i32 argc, char** argv) -> i32 { i32 good = 1; return good; }");
    REQUIRE(session.validate().status == driver::CompilationStatus::success);
}
