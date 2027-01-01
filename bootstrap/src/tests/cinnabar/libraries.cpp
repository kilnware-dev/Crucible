#include "driver/compilation_session.hpp"
#include "frontend/library/interface.hpp"
#include "frontend/library/format.hpp"
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <random>

namespace {
struct Fixture {
    std::filesystem::path root;
    Fixture() { std::random_device random; for (int i = 0; i<20; ++i) { root = std::filesystem::temp_directory_path() / ("crucible-lib-"+std::to_string(random())); if (std::filesystem::create_directory(root))return; }throw std::runtime_error("temp directory"); }
    ~Fixture() { std::error_code ec; std::filesystem::remove_all(root, ec); }
    void write(std::string_view name, std::string_view data)const{auto path = root / name; std::filesystem::create_directories(path.parent_path()); std::ofstream out(path, std::ios::binary); out<<data; if (!out)throw std::runtime_error("write fixture");}
};
std::vector<std::string> symbols;
std::vector<std::filesystem::path> links;
std::size_t imported_count{};
core::Result<void> observer(const intermediate::Program& program, const std::filesystem::path& output,
                            backend::ArtifactKind kind, const IdentifierTable&, backend::CompilationTimings&, std::stop_token) {
    symbols.clear(); links = program.native_links; imported_count = 0;
    for (const auto& function:program.functions)if (!function.native_symbol.empty()) {
        symbols.push_back(function.native_symbol); if (function.external)++imported_count;
    }
    // Marker only: exercises the actual interface, IR and publication path.
    // Native libraries are not faked as successful machine-code tests.
    std::ofstream out(output, std::ios::binary); out<<"marker"; out.close();
    if (kind == backend::ArtifactKind::shared_library) {
        auto link = frontend::library::link_path(output, kind);
        if (link != output) { std::ofstream lib(link, std::ios::binary); lib<<"import marker"; }
    }
    return {};
}
}

TEST_CASE("One current CBI schema round-trips compact and source interfaces") {
    using namespace frontend::library;
    Interface compact;
    compact.name = "sample";
    compact.abi = host_abi();
    compact.link_file = "sample.lib";
    compact.runtime_file = "sample.dll";
    compact.link_fingerprint = "6:1234";
    compact.runtime_fingerprint = "6:5678";
    compact.dependencies = {"dependency"};
    compact.native_packages = {"kernel32"};
    compact.functions = {Function{
        .name = "answer",
        .symbol = "sample::answer(i32)->i32",
        .result = {frontend::Token::Kind::kw_i32, 0},
        .parameters = {{frontend::Token::Kind::kw_i32, 0}},
        .discardable = true,
        .function_abi = "\"C\""
    }};
    compact.modules = {{"sample", {0}}};

    Interface rich = compact;
    rich.functions.clear();
    rich.modules.clear();
    rich.sources = {
        SourceRecord{
            .contents = "module sample { include \"body.cb\"; }",
            .imports = {{1, 16, true}},
            .module_imports = {{"dependency", 0, false}},
        },
        SourceRecord{
            .contents = "#[\"producer-key\": 7] export fn answer() -> i32;",
            .symbols = {{0, "sample::answer()->i32"}}
        }
    };
    rich.source_modules = {{"sample", {1}}};

    for (const auto& interface : {compact, rich}) {
        auto bytes = encode(interface);
        REQUIRE(bytes.starts_with(std::string(cbi_schema) + "\n"));
        REQUIRE(encode(decode(bytes)) == bytes);
        for (auto obsolete : {"CINNABAR-CBI-1", "CINNABAR-CBI-2", "CINNABAR-CBI-3",
                              "CINNABAR-CBI-4", "CINNABAR-CBI-5", "CINNABAR-CBI-6",
                              "CINNABAR-CBI-7", "CINNABAR-CBI-9", "invalid"}) {
            auto rejected = bytes;
            rejected.replace(0, cbi_schema.size(), obsolete);
            REQUIRE_THROWS_AS(decode(rejected), std::runtime_error);
        }
    }
}

TEST_CASE("Compiled library interface and provider resolve actual module calls") {
    using namespace driver;
    Fixture f;
    f.write("math/main.cb", "module math { include \"arithmetic.cb\"; import \"arithmetic.cb\"; }");
    f.write("math/arithmetic.cb", "export fn add(i32 a, i32 b) -> i32 { return a + b; } fn private_fn() -> i32 { return 7; }");
    auto output = f.root / "math"/"math.lib";
    CompilationSession library(&observer);
    ProjectSettings settings{.entry = f.root / "math/main.cb"};
    settings.library_name = "math";
    library.open_project(settings);
    auto built = library.request_artifact(backend::ArtifactKind::static_library, output);
    REQUIRE(built.status == CompilationStatus::success);
    REQUIRE(symbols.size() == 1);
    auto exported = symbols.front();
    REQUIRE(std::filesystem::is_regular_file(f.root / "math/math.cbi"));
    f.write("app.cb", "include <math>; import <math>; fn main(i32 argc, char** argv) -> i32 { return add(2, 3); }");
    CompilationSession app(&observer);
    ProjectSettings consumer{.entry = f.root / "app.cb"};
    consumer.provider_paths = {f.root};
    app.open_project(consumer);
    auto linked = app.request_artifact(backend::ArtifactKind::executable, f.root / "app.exe");
    REQUIRE(linked.status == CompilationStatus::success);
    REQUIRE(imported_count == 1);
    REQUIRE(symbols.front() == exported);
    REQUIRE(links.size() == 1);
    REQUIRE(links.front() == std::filesystem::weakly_canonical(output));
    app.update_document(f.root / "app.cb", "include <math>; fn main(i32 argc, char** argv) -> i32 { return add(2, 3); }");
    REQUIRE(app.validate().status == CompilationStatus::diagnostics_error);
    app.update_document(f.root / "app.cb", "import <math>; fn main(i32 argc, char** argv) -> i32 { return add(2, 3); }");
    REQUIRE(app.validate().status == CompilationStatus::diagnostics_error);
    app.update_document(f.root / "app.cb", "include <math>; import <math>; fn main(i32 argc, char** argv) -> i32 { return private_fn(); }");
    REQUIRE(app.validate().status == CompilationStatus::diagnostics_error);
    app.close_document(f.root / "app.cb");
    std::ifstream descriptor(f.root / "math/math.cbi", std::ios::binary);
    std::string current{std::istreambuf_iterator<char>(descriptor), {}};
    descriptor.close();
    REQUIRE(current.starts_with(std::string(frontend::library::cbi_schema) + "\n"));
    auto obsolete = current;
    obsolete.replace(0, frontend::library::cbi_schema.size(), "CINNABAR-CBI-7");
    f.write("math/math.cbi", obsolete);
    auto rejected = app.validate();
    REQUIRE(rejected.status == CompilationStatus::diagnostics_error);
    REQUIRE(rejected.diagnostics.find("rebuild the library") != std::string::npos);
    REQUIRE(rejected.diagnostics.find("math.cbi") != std::string::npos);
    f.write("math/math.cbi", current);
    REQUIRE(app.validate().status == CompilationStatus::success);
    f.write("math/math.lib", "bad pairing");
    REQUIRE(app.validate().status == CompilationStatus::diagnostics_error);
}

TEST_CASE("Handwritten extern C interface binds an explicit native library") {
    using namespace driver;
    Fixture f;
    f.write("zlib/module.cb", "module zlib { include \"api.cb\"; import \"api.cb\"; }");
    f.write("zlib/api.cb", "export extern \"C\" fn compress_bound(usize count) -> usize;");
    f.write("native/lib/zlib.lib", "foreign native marker");
    CompilationSession adapter;
    ProjectSettings settings{.entry = f.root / "zlib/module.cb"};
    settings.library_name = "zlib"; settings.foreign_link = f.root / "native/lib/zlib.lib";
    adapter.open_project(settings);
    auto generated = adapter.request_artifact(backend::ArtifactKind::library_interface, f.root / "zlib/zlib.cbi");
    REQUIRE(generated.status == CompilationStatus::success);
    REQUIRE(generated.timings.backend_passes == 0);
    f.write("app.cb", "include <zlib>; import <zlib>; fn main(i32 argc, char** argv) -> i32 { return (i32)compress_bound(1); }");
    CompilationSession app(&observer); ProjectSettings consumer{.entry = f.root / "app.cb"}; consumer.library_paths = {f.root}; app.open_project(consumer);
    auto built = app.request_artifact(backend::ArtifactKind::executable, f.root / "app.exe");
    REQUIRE(built.status == CompilationStatus::success);
    REQUIRE(imported_count == 1);
    REQUIRE(symbols.front() == "compress_bound");
    REQUIRE(links.front() == std::filesystem::weakly_canonical(f.root / "native/lib/zlib.lib"));
}

TEST_CASE("Shared library provider tracks native import and runtime artifacts") {
    using namespace driver;
    Fixture f;
    f.write("shared/main.cb", "module shared_api { include \"api.cb\"; import \"api.cb\"; }");
    f.write("shared/api.cb", "export fn answer() -> i32 { return 42; }");
    CompilationSession library(&observer);
    ProjectSettings settings{.entry = f.root / "shared/main.cb"}; settings.library_name = "shared_api"; library.open_project(settings);
    auto dll = f.root / "shared/shared_api.dll";
    REQUIRE(library.request_artifact(backend::ArtifactKind::shared_library, dll).status == CompilationStatus::success);
    f.write("consumer/main.cb", "include <shared_api>; import <shared_api>; fn main(i32 argc, char** argv) -> i32 { return answer(); }");
    CompilationSession app(&observer); ProjectSettings consumer{.entry = f.root / "consumer/main.cb"}; consumer.library_paths = {f.root / "shared"}; app.open_project(consumer);
    REQUIRE(app.request_artifact(backend::ArtifactKind::executable, f.root / "consumer/app.exe").status == CompilationStatus::success);
    REQUIRE(std::filesystem::is_regular_file(f.root / "consumer/shared_api.dll"));
    f.write("shared/shared_api.dll", "mismatch");
    REQUIRE(app.validate().status == CompilationStatus::diagnostics_error);
}

TEST_CASE("Cinnabar provider paths resolve in declared order") {
    using namespace driver;
    Fixture f;
    f.write("entry.cb", "module answer { include \"api.cb\"; import \"api.cb\"; }");
    f.write("api.cb", "export fn answer() -> i32 { return 7; }");
    f.write("consumer.cb", "include <answer>; import <answer>; fn main(i32 argc, char** argv) -> i32 { return answer(); }");
    for (auto provider:{"first", "second"}) {
        std::filesystem::create_directories(f.root / provider);
        CompilationSession library(&observer); ProjectSettings settings{.entry = f.root / "entry.cb"}; settings.library_name = "answer"; library.open_project(settings);
        REQUIRE(library.request_artifact(backend::ArtifactKind::static_library, f.root / provider / "answer.lib").status == CompilationStatus::success);
    }
    CompilationSession app(&observer); ProjectSettings settings{.entry = f.root / "consumer.cb"};
    settings.provider_paths = {f.root / "missing", f.root / "second", f.root / "first"}; app.open_project(settings);
    REQUIRE(app.request_artifact(backend::ArtifactKind::executable, f.root / "app.exe").status == CompilationStatus::success);
    REQUIRE(links.size() == 1);
    REQUIRE(links.front() == std::filesystem::weakly_canonical(f.root / "second/answer.lib"));
}

TEST_CASE("Rich static interfaces preserve classes and templates alongside native functions") {
    using namespace driver;
    Fixture f;
    f.write("entry.cb", "module data { include \"api.cb\"; import \"api.cb\"; }");
    f.write("api.cb", "export class Marker {} export template<typename T> fn identity(T x) -> T { return x; } export fn answer() -> i32 { return 7; }");
    auto output = f.root / "data.lib";
    CompilationSession library(&observer); ProjectSettings settings{.entry = f.root / "entry.cb"}; settings.library_name = "data"; library.open_project(settings);
    REQUIRE(library.request_artifact(backend::ArtifactKind::static_library, output).status == CompilationStatus::success);
    REQUIRE(symbols.size() == 1);
    const auto symbol = symbols.front();
    f.write("consumer.cb", "include <data>; import <data>; fn main(i32 argc, char** argv) -> i32 { i32 x = answer(); return identity(x); }");
    CompilationSession app(&observer); ProjectSettings consumer{.entry = f.root / "consumer.cb"}; consumer.provider_paths = {f.root}; app.open_project(consumer);
    REQUIRE(app.request_artifact(backend::ArtifactKind::executable, f.root / "app.exe").status == CompilationStatus::success);
    REQUIRE(imported_count == 1);
    REQUIRE(symbols.front() == symbol);
}

TEST_CASE("Directory provider discovers source libraries without native interfaces") {
    using namespace driver;
    Fixture f;
    f.write("libs/math/main.cb", "module mathematics { include \"api.cb\"; import \"api.cb\"; }");
    f.write("libs/math/api.cb", "export fn answer() -> i32 { return 7; }");
    f.write("app.cb", "include <math>; import <mathematics>; fn main(i32 argc, char** argv) -> i32 { return answer(); }");
    CompilationSession app(&observer); ProjectSettings settings{.entry = f.root / "app.cb"};
    settings.providers = {{frontend::library::Provider::Kind::directory, f.root / "missing"}, {frontend::library::Provider::Kind::directory, f.root / "libs"}};
    app.open_project(settings);
    REQUIRE(app.request_artifact(backend::ArtifactKind::executable, f.root / "app.exe").status == CompilationStatus::success);
    REQUIRE(links.empty());
    app.update_document(f.root / "app.cb", "import <mathematics>; fn main(i32 argc, char** argv) -> i32 { return answer(); }");
    REQUIRE(app.validate().status == CompilationStatus::diagnostics_error);
}

TEST_CASE("Registered C sources use the configured frontend, not the Cinnabar parser") {
    using namespace driver;
    Fixture f;
    f.write("native.c", "int answer(void) { return 7; }");
    f.write("app.cb", "include \"native.c\"; extern \"C\" fn answer() -> i32; fn main(i32 argc, char** argv) -> i32 { return answer(); }");
    CompilationSession app(&observer); ProjectSettings settings{.entry = f.root / "app.cb"}; settings.frontends = {{".c", "cc"}};
    app.open_project(settings);
    REQUIRE(app.validate().status == CompilationStatus::success);
    const auto background = app.compile(CompileRequest{.artifact = backend::ArtifactKind::executable, .output = f.root / "app.exe"});
    REQUIRE(background.external_work_deferred);
    REQUIRE(background.status == CompilationStatus::diagnostics_error);
    REQUIRE(app.request_artifact(backend::ArtifactKind::executable, f.root / "app.exe").status == CompilationStatus::success);
    // Actual C compiler execution is intentionally not performed by the marker emitter.
}

TEST_CASE("Explicit native interfaces retain transitive link and runtime artifacts") {
    using namespace driver;
    Fixture f;
    CompilationSession adapter;
    for (const std::string name:{"compress", "helper", "base"}) {
        f.write("bindings/"+name+"/main.cb", "module "+name+" { include \"api.cb\"; import \"api.cb\"; }");
        f.write("bindings/"+name+"/api.cb", "export extern \"C\" fn "+name+"_value() -> i32;");
        f.write("native/"+name+".lib", "native marker");
        ProjectSettings binding{.entry = f.root / "bindings" / name / "main.cb"};
        binding.library_name = name;
        binding.foreign_link = f.root / "native" / (name+".lib");
        if (name == "compress") {
            f.write("native/compress.dll", "runtime marker");
            binding.foreign_runtime = f.root / "native/compress.dll";
        }
        adapter.open_project(binding);
        REQUIRE(adapter.request_artifact(backend::ArtifactKind::library_interface, f.root / "bindings" / (name+".cbi")).status == CompilationStatus::success);
    }
    f.write("higher/main.cb", "include <compress>; include <helper>; include <base>; module higher { include \"api.cb\"; import \"api.cb\"; }");
    f.write("higher/api.cb", "import <compress>; import <helper>; import <base>; export fn size() -> i32 { return compress_value() + helper_value() + base_value(); }");
    CompilationSession app(&observer);
    ProjectSettings settings{.entry = f.root / "higher/main.cb"};
    settings.library_name = "higher";
    settings.library_paths = {f.root / "bindings"};
    app.open_project(settings);
    REQUIRE(app.request_artifact(backend::ArtifactKind::static_library, f.root / "higher/higher.lib").status == CompilationStatus::success);
    REQUIRE(links.size() == 3);
    std::ifstream input(f.root / "higher/higher.cbi", std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(input), {}};
    auto dependencies = frontend::library::decode(bytes).dependencies;
    REQUIRE(dependencies.size() == 3);
    for (const std::string name:{"compress", "helper", "base"}) {
        REQUIRE(std::find(dependencies.begin(), dependencies.end(), name) != dependencies.end());
    }
    f.write("consumer.cb", "include <higher>; import <higher>; fn main(i32 argc, char** argv) -> i32 { return size(); }");
    settings.entry = f.root / "consumer.cb";
    settings.library_name.clear();
    settings.library_paths = {f.root / "higher", f.root / "bindings"};
    app.open_project(settings);
    std::filesystem::create_directories(f.root / "consumer");
    REQUIRE(app.request_artifact(backend::ArtifactKind::executable, f.root / "consumer/app.exe").status == CompilationStatus::success);
    REQUIRE(links.size() == 4);
    for (const std::string name:{"compress", "helper", "base"}) {
        auto path = std::filesystem::weakly_canonical(f.root / "native" / (name+".lib"));
        REQUIRE(std::find(links.begin(), links.end(), path) != links.end());
    }
    REQUIRE(std::filesystem::is_regular_file(f.root / "consumer/compress.dll"));
}

TEST_CASE("Rich library dependencies preserve private import scope") {
    using namespace driver;
    Fixture f;
    f.write("base/main.cb", "module base { include \"api.cb\"; import \"api.cb\"; }");
    f.write("base/api.cb", "export fn baseValue() -> i32 { return 7; }");
    f.write("upper/main.cb", "include <base>; module upper { include \"api.cb\"; import \"api.cb\"; }");
    f.write("upper/api.cb", "import <base>; export class Marker {} export fn value() -> i32 { return baseValue(); }");
    CompilationSession session(&observer); ProjectSettings settings{.entry = f.root / "base/main.cb"}; settings.library_name = "base"; session.open_project(settings);
    REQUIRE(session.request_artifact(backend::ArtifactKind::static_library, f.root / "base/base.lib").status == CompilationStatus::success);
    settings.entry = f.root / "upper/main.cb"; settings.library_name = "upper"; settings.library_paths = {f.root / "base"}; session.open_project(settings);
    REQUIRE(session.request_artifact(backend::ArtifactKind::static_library, f.root / "upper/upper.lib").status == CompilationStatus::success);
    f.write("consumer.cb", "include <upper>; import <upper>; fn main(i32 argc, char** argv) -> i32 { return value(); }");
    settings.entry = f.root / "consumer.cb"; settings.library_name.clear(); settings.library_paths.push_back(f.root / "upper"); session.open_project(settings);
    REQUIRE(session.request_artifact(backend::ArtifactKind::executable, f.root / "app.exe").status == CompilationStatus::success);
    REQUIRE(links.size() == 2); REQUIRE(links.front().filename() == "upper.lib"); REQUIRE(links.back().filename() == "base.lib");
    session.update_document(settings.entry, "include <upper>; import <base>; fn main(i32 argc, char** argv) -> i32 { return baseValue(); }");
    REQUIRE(session.validate().status == CompilationStatus::diagnostics_error);
}

TEST_CASE("Explicit source directories collect native files and track additions") {
    using namespace driver;
    Fixture f; f.write("main.cb", "extern \"C\" fn native() -> i32; fn main(i32 argc, char** argv) -> i32 { return native(); }");
    f.write("native/a.cpp", "extern \"C\" int native() { return 7; }");
    f.write("native/config.h", "#define ANSWER 7");
    CompilationSession session(&observer); ProjectSettings settings{.entry = f.root / "main.cb"}; settings.sources = {f.root / "native"}; settings.frontends = {{".c", "cc"}, {".cpp", "c++"}};
    session.open_project(settings); auto first = session.validate(); REQUIRE(first.status == CompilationStatus::success);
    f.write("native/b.c", "int another(void) { return 0; }"); auto second = session.validate(); REQUIRE(second.status == CompilationStatus::success); REQUIRE(second.revision != first.revision);
    REQUIRE(std::any_of(second.inputs.begin(), second.inputs.end(), [](const auto& input) { return input.path.filename() == "b.c"; }));
    f.write("native/config.h", "#define ANSWER 8"); auto third = session.validate(); REQUIRE(third.revision != second.revision);
    REQUIRE(session.request_artifact(backend::ArtifactKind::executable, f.root / "app.exe").status == CompilationStatus::success);
}

TEST_CASE("Discard marker survives a compact library interface") {
    using namespace driver;
    Fixture f;
    f.write("math/main.cb", "module math { include \"api.cb\"; import \"api.cb\"; }");
    f.write("math/api.cb", "export fn optional() -> discard i32 { return 1; } export fn required() -> i32 { return 2; }");
    CompilationSession library(&observer);
    ProjectSettings settings{.entry = f.root / "math/main.cb"};
    settings.library_name = "math";
    library.open_project(settings);
    REQUIRE(library.request_artifact(backend::ArtifactKind::static_library, f.root / "math/math.lib").status == CompilationStatus::success);
    f.write("app.cb", "include <math>; import <math>; fn main(i32 argc, char** argv) -> i32 { optional(); return 0; }");
    CompilationSession app(&observer);
    ProjectSettings consumer{.entry = f.root / "app.cb"};
    consumer.provider_paths = {f.root};
    app.open_project(consumer);
    REQUIRE(app.validate().status == CompilationStatus::success);
    app.update_document(f.root / "app.cb", "include <math>; import <math>; fn main(i32 argc, char** argv) -> i32 { required(); return 0; }");
    auto rejected = app.validate();
    REQUIRE(rejected.status == CompilationStatus::diagnostics_error);
    REQUIRE(rejected.diagnostics.find("unused non-void result") != std::string::npos);
}

TEST_CASE("Source-backed CBI preserves opaque handles, enum identity and system callbacks") {
    using namespace driver;
    Fixture f;
    f.write("entry.cb", "include \"api.cb\"; module native_api { import \"api.cb\"; }");
    f.write("api.cb", R"cb(
        export using Handle = class Handle_t*;
        export using Alias = Handle;
        export using Other = class Other_t*;
        export enum class Message : u32 { CLOSE = 16 };
        export enum class Flags : u32 {};
        export using Callback = (extern "system" fn(Handle, Message) -> i32)*;
        export class Window { public: Callback callback; Handle handle; };
        export extern "system" fn invoke(Callback callback, Alias handle, Flags flags) -> i32;
        export fn get_handle() -> Alias { return nullptr; }
        export extern "system" fn default_callback(Handle handle, Message message) -> i32 { return (i32)message; }
    )cb");
    CompilationSession library(&observer);
    ProjectSettings settings{.entry = f.root / "entry.cb"};
    settings.library_name = "native_api";
    library.open_project(settings);
    REQUIRE(library.request_artifact(backend::ArtifactKind::static_library, f.root / "native_api.lib").status ==
            CompilationStatus::success);
    f.write("consumer.cb", R"cb(
        include <native_api>; import <native_api>;
        extern "system" fn callback(Handle handle, Message message) -> i32 { return (i32)message; }
        fn main(i32 argc, char** argv) -> i32 {
            Window w;
            w.callback = &default_callback;
            w.handle = get_handle();
            i32 value = w.callback(w.handle, Message::CLOSE);
            return invoke(&callback, w.handle, (Flags)value);
        }
    )cb");
    CompilationSession consumer(&observer);
    ProjectSettings imported{.entry = f.root / "consumer.cb"};
    imported.provider_paths = {f.root};
    consumer.open_project(imported);
    REQUIRE(consumer.request_artifact(backend::ArtifactKind::executable, f.root / "app.exe").status ==
            CompilationStatus::success);
    consumer.update_document(f.root / "consumer.cb",
        "include <native_api>; import <native_api>; fn main(i32 argc, char** argv) -> i32 { Handle h; Other o = h; return 0; }");
    REQUIRE(consumer.validate().status == CompilationStatus::diagnostics_error);
}

TEST_CASE("Nested modules survive interface serialization and retain selective visibility") {
    using namespace driver;
    Fixture f;
    f.write("api/main.cb", "include \"io.cb\"; include \"other.cb\"; module api { module io { import \"io.cb\"; } import \"other.cb\"; }");
    f.write("api/io.cb", "export fn read() -> i32 { return 7; }");
    f.write("api/other.cb", "export fn other() -> i32 { return 9; }");
    CompilationSession library;
    ProjectSettings settings{.entry = f.root / "api/main.cb"};
    settings.library_name = "api"; library.open_project(settings);
    REQUIRE(library.request_artifact(backend::ArtifactKind::library_interface, f.root / "api/api.cbi").status == CompilationStatus::success);
    f.write("app.cb", "include <api>; import <api::io>; fn main(i32 argc, char** argv) -> i32 { return read(); }");
    CompilationSession app;
    ProjectSettings consumer{.entry = f.root / "app.cb"}; consumer.library_paths = {f.root}; app.open_project(consumer);
    REQUIRE(app.validate().status == CompilationStatus::success);
    app.update_document(f.root / "app.cb", "include <api>; import <api::io>; fn main(i32 argc, char** argv) -> i32 { return other(); }");
    REQUIRE(app.validate().status == CompilationStatus::diagnostics_error);
    app.update_document(f.root / "app.cb", "include <api>; import <api>; fn main(i32 argc, char** argv) -> i32 { return read()+other(); }");
    REQUIRE(app.validate().status == CompilationStatus::success);
}

TEST_CASE("Explicit native links resolve without a Cinnabar interface") {
    using namespace driver;
    Fixture f;
    f.write("app.cb", "fn main(i32 argc, char** argv) -> i32 { return 0; }");
    for (auto path:{"native/compress.lib", "native/helper.lib", "native/base.lib"})f.write(path, "native marker");
    CompilationSession app(&observer);
    ProjectSettings settings{.entry = f.root / "app.cb"};
    settings.native_links = {f.root / "native/compress.lib", f.root / "native/helper.lib", f.root / "native/base.lib", f.root / "native/compress.lib"};
    app.open_project(settings);
    REQUIRE(app.request_artifact(backend::ArtifactKind::executable, f.root / "app.exe").status == CompilationStatus::success);
    REQUIRE(links.size() == 3);
    REQUIRE(links.front().filename() == "compress.lib");
    REQUIRE(links.back().filename() == "base.lib");
    std::filesystem::remove(f.root / "native/helper.lib");
    REQUIRE(app.validate().status == CompilationStatus::diagnostics_error);
}

TEST_CASE("Explicit shared-library exports do not require a public module") {
    using namespace driver;
    Fixture f;
    f.write("plugin.cb", "export extern \"C\" fn answer() -> i32 { return 42; } fn hidden() -> i32 { return 7; }");
    CompilationSession library(&observer);
    ProjectSettings settings{.entry = f.root / "plugin.cb"};
    settings.library_name = "plugin";
    library.open_project(settings);
    REQUIRE(library.request_artifact(backend::ArtifactKind::shared_library, f.root / "plugin.dll").status == CompilationStatus::success);
    REQUIRE(symbols.size() == 1);
    REQUIRE(symbols.front() == "answer");
}

#ifdef __linux__
TEST_CASE("Thread forwarding CBI requires exact same-process producer bytes") {
    using namespace driver;
    namespace library=frontend::library;
    Fixture f;
    f.write("bridge/main.cb", "module bridge { include \"api.cb\"; import \"api.cb\"; }");
    f.write("bridge/api.cb", R"CB(#["state": {"operation": "spawn", "family": "pthread", "handle": "handle", "entry": "entry", "context": "context", "success": 0, "arguments": {"attributes": nullptr}}]
extern "C" fn pthread_create(mut usize* handle, void* attributes, (extern "C" fn(mut void*) -> mut void*)* entry, mut void* context) -> i32;
#["state": {"operation": "join", "family": "pthread", "handle": "handle", "success": 0, "arguments": {"result": nullptr}}]
extern "C" fn pthread_join(usize handle, void mut** result) -> i32;
export fn start(mut usize& handle, (extern "C" fn(mut void*) -> mut void*)* callback, mut void* context) -> i32 {
    return pthread_create(&handle, nullptr, callback, context);
}
export fn join_thread(usize handle) -> i32 { return pthread_join(handle, nullptr); }
)CB");
    CompilationSession producer(&backend::compile);
    ProjectSettings settings{.entry=f.root/"bridge/main.cb"};settings.library_name="bridge";settings.state_proofs=true;
    producer.open_project(settings);
    const auto archive=f.root/"bridge/bridge.a";
    const auto built=producer.request_artifact(backend::ArtifactKind::static_library,archive);
    INFO(built.diagnostics);
    REQUIRE(built.status==CompilationStatus::success);
    const auto descriptor=f.root/"bridge/bridge.cbi";
    const auto read=[](const std::filesystem::path& path) {
        std::ifstream input(path,std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input),{});
    };
    const auto actual_descriptor=read(descriptor),actual_archive=read(archive);
    REQUIRE(library::checked_thread_evidence(descriptor,actual_descriptor,actual_archive).size()==2);
    REQUIRE(library::checked_thread_evidence(descriptor,actual_descriptor+"\n",actual_archive).empty());
    auto modified=actual_archive+"forged archive bytes";
    auto forged_descriptor=actual_descriptor;
    const auto original_pair=library::artifact_fingerprint(actual_archive);
    const auto at=forged_descriptor.find(original_pair);
    REQUIRE(at!=std::string::npos);
    forged_descriptor.replace(at,original_pair.size(),library::artifact_fingerprint(modified));
    REQUIRE(library::checked_thread_evidence(descriptor,forged_descriptor,modified).empty());
    f.write("app.cb", R"CB(include <bridge>; import <bridge>;
#["state": {"operation": "terminate"}]
extern "C" fn abort();
extern "C" fn worker(mut void* context) -> mut void* { mut i32* value = (mut i32*)context; *value = 7; return nullptr; }
fn main(i32 argc, char** argv) -> i32 {
    i32 value = 2; usize thread;
    if (start(@thread, &worker, &value) != 0) { return 0; }
    if (join_thread(thread) != 0) { abort(); }
    return value - 7;
}
)CB");
    CompilationSession consumer(&backend::compile);
    ProjectSettings app{.entry=f.root/"app.cb"};app.library_paths={f.root/"bridge"};app.state_proofs=true;
    consumer.open_project(app);
    const auto run=[&]{return consumer.request_artifact(backend::ArtifactKind::executable,f.root/"app");};
    auto checked=run();INFO(checked.diagnostics);REQUIRE(checked.status==CompilationStatus::success);
    f.write("bridge/bridge.cbi",actual_descriptor+"\n");
    checked=run();REQUIRE(checked.status==CompilationStatus::diagnostics_error);
    f.write("bridge/bridge.a",modified);f.write("bridge/bridge.cbi",forged_descriptor);
    checked=run();REQUIRE(checked.status==CompilationStatus::diagnostics_error);
    f.write("bridge/bridge.a",actual_archive);f.write("bridge/bridge.cbi",actual_descriptor);
    checked=run();INFO(checked.diagnostics);REQUIRE(checked.status==CompilationStatus::success);
}
#endif
