#include "frontend/visibility_cache.hpp"
#include "frontend/completion.hpp"
#include "frontend/source_registration.hpp"
#include "frontend/ast/builder.hpp"
#include "frontend/parser/parser.hpp"

#include "tests/project.hpp"
#include <catch2/catch_test_macros.hpp>
#include <iostream>

TEST_CASE("Semantic completion and hover") {
    TempProject fixture;
    const auto root = std::filesystem::weakly_canonical(fixture.dir);
    const auto main = root / "main.cb", api = root / "api.cb", modules = root / "modules.cb";
    const std::string library =
        "namespace std {\n"
        "export class Vector { private: i32 secret; public: i32 length; fn size(this) -> i32 { return this.length; } }\n"
        "export template <typename T> class Box { public: T element; }\n"
        "export fn helper(i32 n) -> i32 { return n; }\n"
        "fn hidden() -> i32 { return 0; }\n"
        "export concept Marker { typename Vector; }\n"
        "}\n";
    // Hover offsets below are byte offsets in the exact fixture text.
    // Avoid Windows text-mode CRLF conversion of this LF string.
    std::ofstream(api, std::ios::binary) << library;
    std::ofstream(modules) << "include \"api.cb\"; module std { module vector { import \"api.cb\"; } }";
    auto build = [&](const std::string& code) {
        auto ids = std::make_shared<IdentifierTable>();
        auto files = std::make_shared<frontend::SourceFileTable>(*ids);
        auto entry = files->add(main, code);
        files->collect_semantic = true;
        core::Diagnostics diagnostics;
        frontend::register_source_closure(*files, entry, {}, diagnostics);

        frontend::ast::ast_context context;
        frontend::ast::ast_builder builder(context, *files, diagnostics);
        std::vector<std::pair<frontend::SourceFile::ID, frontend::parse_result>> parsed;
        for (auto& f : files->all()) {
            auto result = frontend::parse_source(f->tokens);
            if (result.roots.empty()) continue;
            auto indexed = builder.index_environment(result.tree, result.roots.front(), f->id);
            if (!indexed) diagnostics.errors.push_back(indexed.error());
            parsed.emplace_back(f->id, std::move(result));
        }
        for (auto& [id, result] : parsed) {
            auto built = builder.build(result.tree, result.roots.front(), id);
            if (built) files->get(id).completion_parsed = true;
            else diagnostics.errors.push_back(built.error());
        }
        if (auto id = files->find(api)) {
            if (!files->get(*id).completion_parsed) std::cerr << frontend::render_source_diagnostics(*files, diagnostics);
            REQUIRE(files->get(*id).completion_parsed);
        }
        files->seal_snapshot();
        return frontend::CompletionIndex(ids, files, context);
    };
    auto has = [](const auto& items, std::string_view label) {
        return std::any_of(items.begin(), items.end(), [&](const auto& item) { return item.label == label; });
    };
    const std::string start = "include \"modules.cb\";\n";
    const std::string qualified = start + "import <std::vector>; fn main(i32 argc, char** argv) -> i32 { std::";
    auto index = build(qualified);
    auto items = index.complete(main, qualified.size());
    REQUIRE((has(items, "Vector") && has(items, "helper") && !has(items, "hidden")));
    auto unimported = start + "fn main(i32 argc, char** argv) -> i32 { std::";
    REQUIRE(build(unimported).complete(main, unimported.size()).empty());
    const std::string base = start + "import <std::vector>; class Example : std::";
    items = build(base).complete(main, base.size());
    REQUIRE((has(items, "Vector") && has(items, "Marker") && !has(items, "helper")));
    const std::string types = start + "import <std::vector>; fn example() -> std::";
    items = build(types).complete(main, types.size());
    REQUIRE((has(items, "Vector") && !has(items, "helper")));
    const std::string object = start + "import <std::vector>; fn main(i32 argc, char** argv) -> i32 { std::Vector item; item.";
    items = build(object).complete(main, object.size());
    REQUIRE((has(items, "length") && has(items, "size") && !has(items, "secret") && !has(items, "helper")));
    const std::string generic = start + "import <std::vector>; fn main(i32 argc, char** argv) -> i32 { std::Box<i32> item; item.";
    items = build(generic).complete(main, generic.size());
    REQUIRE((has(items, "element") && !has(items, "helper")));
    const std::string inferred = start + "import <std::vector>; fn main(i32 argc, char** argv) -> i32 { var item = std::Vector(); item.";
    items = build(inferred).complete(main, inferred.size());
    REQUIRE((has(items, "size") && !has(items, "secret")));
    const std::string locals = "fn main(i32 param) -> i32 { i32 number = 1; { i32 nested = 2; } nu";
    items = build(locals).complete(main, locals.size());
    REQUIRE((has(items, "number") && !has(items, "nested")));
    REQUIRE((items.front().label == "number" && items.front().begin == locals.size() - 2 && items.front().end == locals.size()));
    const std::string comments = "fn main(i32 argc, char** argv) -> i32 { // helper";
    REQUIRE(build(comments).complete(main, comments.size()).empty());
    auto hover = build(qualified + "helper").hover(main, qualified.size() + 2);
    REQUIRE((hover && hover->text.find("helper") != std::string::npos));
    const std::string valid = start + "import <std::vector>; fn main(i32 argc, char** argv) -> i32 { i32 number = 1; return std::helper(number); }";
    auto parsed_index = build(valid);
    auto valid_items = parsed_index.complete(main, valid.find("helper(number)") + 2);
    REQUIRE((has(valid_items, "helper") && !has(valid_items, "hidden")));
    auto declaration_hover = parsed_index.hover(api, library.find("helper") + 2);
    INFO((declaration_hover ? declaration_hover->text : "<no hover>"));
    REQUIRE((declaration_hover && declaration_hover->text.find("fn std::helper(i32 n) -> i32") != std::string::npos));
    std::cout << "Completion visibility, context, members, scopes, replacement and hover passed.\n";
}

TEST_CASE("Visibility cache matches exact import frontiers and lexical contexts") {
    TempProject fixture;
    IdentifierTable identifiers;
    frontend::SourceFileTable sources(identifiers);
    const auto main = sources.add(fixture.dir / "main.cb", std::string(256, ' '));
    const auto first = sources.add(fixture.dir / "first.cb", std::string(256, ' '));
    const auto second = sources.add(fixture.dir / "second.cb", std::string(256, ' '));
    const auto third = sources.add(fixture.dir / "third.cb", std::string(256, ' '));
    // Deliberately unsorted and tied edges, including zero as a real offset.
    sources.get(main).imports = {{second, 40, false}, {first, 0, false}, {third, 40, false}};
    sources.get(first).imports = {{third, 8, true}};
    sources.get(second).modules.push_back({"Shared", 10, {}, {}, 90});
    auto& modules = sources.get(main).modules;
    modules.push_back({"Outer", 100, {{second, 150, false}, {first, 120, false}},
        {{"Shared", 150, false}}, 210});
    modules.push_back({"Inner", 160, {{second, 180, false}}, {}, 190});

    frontend::VisibilityCache cache(sources);
    const auto visible = [&](SourceSpan declaration, bool exported, usize offset, bool forward = false) {
        const SourceSpan use{offset, 0, main};
        const bool actual = cache.visible_at(declaration, exported, use, forward);
        CHECK(actual == frontend::declaration_visible_at(sources, declaration, exported, use, forward));
        return actual;
    };
    CHECK(visible({1, 0, first}, true, 0));
    CHECK_FALSE(visible({1, 0, second}, true, 39));
    CHECK(visible({1, 0, third}, true, 1)); // exported transitive file edge
    CHECK(visible({1, 0, second}, true, 40));
    CHECK_FALSE(visible({1, 0, first}, false, 40));
    CHECK_FALSE(visible({1, 0, first}, true, 101));
    CHECK(visible({1, 0, first}, true, 120));
    CHECK(visible({20, 0, second}, false, 150)); // module context allows non-exported declaration
    CHECK_FALSE(visible({20, 0, second}, false, 161)); // nested context has its own edges
    CHECK(visible({1, 0, second}, true, 180));
    CHECK_FALSE(visible({20, 0, second}, false, 180)); // ordinary file import is not module import
    CHECK(visible({20, 0, second}, false, 200));
    CHECK_FALSE(visible({130, 0, main}, false, 125));
    CHECK(visible({130, 0, main}, false, 125, true)); // same-context direct order remains live
    CHECK(visible({130, 0, main}, false, 140));
    // Visit every frontier in reverse order after warming earlier keys.
    for (usize offset : {220, 200, 190, 189, 180, 179, 161, 160, 150, 149, 120, 119, 101, 100, 40, 39, 0}) {
        for (auto file : {main, first, second, third})
            for (usize declaration_offset : {1, 20, 130, 170})
                for (bool exported : {false, true})
                    (void)visible({declaration_offset, 0, file}, exported, offset);
    }
}
