#include "driver/test_runner.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

namespace driver {

bool is_test_root(const intermediate::Program& program,
    const frontend::ast::ast_context& context, const intermediate::instantiation::InstanceKey& root) {
    using Decl = frontend::ast::decl::Function;
    if (root.declaration.kind != context.declarations.kind<Decl>() || !root.declaration.index) return false;
    const auto& declaration = context.declarations.pool<Decl>().at(root.declaration.index.index());
    // Exported and foreign-linkage functions may be referenced by native
    // consumers not represented in this target's Cinnabar call graph.
    if (declaration.exported || declaration.native_extern || !declaration.function_abi.empty()) return false;
    return std::any_of(program.entity_attributes.begin(), program.entity_attributes.end(), [&](const auto& attribute) {
        if (attribute.entity.kind != frontend::ast::EntitySite::Kind::Function ||
            attribute.entity.declaration != root.declaration) return false;
        const auto& key = program.attribute_values.at(attribute.key.index());
        return key.kind == intermediate::AttributeValue::Kind::String && key.content == "test";
    });
}

core::Result<void> install_test_entry(intermediate::Program& program,
    intermediate::Function::ID application,
    const frontend::ast::ast_context& context, const frontend::SourceFileTable& sources,
    IdentifierTable& identifiers, bool library) {
    using namespace intermediate;
    using K = frontend::Token::Kind;
    using Kind = frontend::ast::EntitySite::Kind;
    using Decl = frontend::ast::decl::Function;
    using Instr = Function::Instruction;
    using Block = Function::BasicBlock;
    using Term = Block::Terminator;

    const auto error = [](SourceSpan span, std::string message) -> core::Result<void> {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, std::move(message)});
    };
    const Type boolean {program.find_builtin(K::kw_bool)->id};
    const Type integer {program.find_builtin(K::kw_i32)->id};
    const Type string {program.find_builtin(K::kw_char)->id, 1};
    const Type argv_type {string.class_type, 2};
    const Type void_pointer {program.find_builtin(K::kw_void)->id, 1};
    const auto& declarations = context.declarations.pool<Decl>();
    const auto function_kind = context.declarations.kind<Decl>();

    struct Test {
        Function::ID function;
        std::string name;
        SourceSpan span;
    };
    std::vector<Test> tests;
    const auto directly_compiled = [&](SourceSpan span) {
        if (!span.file) return false;
        const auto& source = sources.get(span.file);
        return !source.imported_library_source && !source.interface_only && !source.foreign_source;
    };
    for (const auto& attribute : program.entity_attributes) {
        const auto& key = program.attribute_values.at(attribute.key.index());
        if (key.kind != AttributeValue::Kind::String || key.content != "test" ||
            !directly_compiled(attribute.span)) continue;
        if (attribute.entity.kind != Kind::Function || attribute.entity.declaration.kind != function_kind ||
            !attribute.entity.declaration.index)
            return error(attribute.span, "test runner expects a free function");
        const auto index = attribute.entity.declaration.index.index();
        const auto& declaration = declarations.at(index);
        if (!directly_compiled(declaration.span) || declaration.owner_class || declaration.has_receiver ||
            declaration.kind != Decl::Kind::Ordinary || declaration.deleted || declaration.external ||
            !declaration.body.kind || declaration.infer_results || declaration.infer_failures || !declaration.failure_types.empty() ||
            !declaration.specialization_arguments.empty() ||
            !context.template_parameter_lists.at(declaration.template_parameters.index()).parameters.empty())
            return error(attribute.span, "test runner requires a directly defined non-template free function with an explicit result and no raised failures");
        const Function* instance = nullptr;
        for (const auto& function : program.functions) {
            if (function.declaration.kind != function_kind || function.declaration.index != attribute.entity.declaration.index ||
                function.external || !function.template_arguments.empty() || !function.owner_arguments.empty()) continue;
            if (instance) return error(attribute.span, "test runner found multiple instances for a test");
            instance = &function;
        }
        if (!instance || instance->parameters.size() || instance->return_type != boolean || instance->blocks.empty())
            return error(attribute.span, "test runner requires a defined fn() -> bool");
        if (identifiers.find(instance->name) == "main")
            return error(attribute.span, "the application entry cannot be a Boolean test");
        tests.push_back({instance->id, std::string(identifiers.find(instance->name)), declaration.span});
    }
    std::sort(tests.begin(), tests.end(), [&](const Test& a, const Test& b) {
        const auto& af = sources.get(a.span.file).canonical_path;
        const auto& bf = sources.get(b.span.file).canonical_path;
        if (af != bf) return af < bf;
        return a.span.offset < b.span.offset;
    });

    const auto* source_entry = library ? nullptr : program.find(application);
    if (!library && (!source_entry || source_entry->external))
        return error({}, "test runner requires a defined Cinnabar application entry");
    if (program.functions.size() > std::numeric_limits<u32>::max() - 6 ||
        tests.size() > (std::numeric_limits<u32>::max() - 48) / 12)
        return error({}, "too many test runner functions or instructions");

    // Existing calls retain their original Function::IDs. Rename exactly the
    // validated entry and compatible global C declarations of its original
    // symbol (such as a preceding forward declaration). Qualified helpers,
    // foreign functions with different signatures and other symbols are not
    // part of that identity.
    if (!library) {
        const auto same_entry_declaration = [&](const Function& candidate) {
            if (!candidate.external || candidate.name != source_entry->name ||
                candidate.function_abi != source_entry->function_abi ||
                (!candidate.native_symbol.empty() && candidate.native_symbol != "main") ||
                candidate.return_type != source_entry->return_type ||
                candidate.parameters.size() != source_entry->parameters.size()) return false;
            for (usize index = 0; index < candidate.parameters.size(); ++index)
                if (candidate.parameters[index].type != source_entry->parameters[index].type) return false;
            return true;
        };
        for (auto& function : program.functions)
            if (function.id == application || same_entry_declaration(function))
                function.native_symbol = "$crucible.application.entry";
    } else {
        for (const auto& function : program.functions)
            if (function.native_symbol == library_test_entry || identifiers.find(function.name) == library_test_entry)
                return error(function.span, "reserved library test entry symbol is already defined");
    }

    const auto external = [&](const char* name, Type result, std::vector<Type> parameters) {
        Function function {};
        function.id = Function::ID {static_cast<u32>(program.functions.size() + 1)};
        function.name = identifiers.intern(name);
        function.native_symbol = name;
        function.function_abi = "\"C\"";
        function.external = true;
        function.return_type = result;
        for (auto parameter : parameters) function.parameters.push_back({.type = parameter});
        const auto id = function.id;
        program.functions.push_back(std::move(function));
        return id;
    };
    const auto puts = external("puts", integer, {string});
    const auto getenv = library ? Function::ID{} : external("getenv", string, {string});
    const auto strcmp = library ? Function::ID{} : external("strcmp", integer, {string, string});
    const auto fflush = external("fflush", integer, {void_pointer});
    // The bootstrap supports native targets only: platform selection and
    // CompilationSession reject non-host target settings, and the backend uses
    // the LLVM default host triple. This is the target CRT as well as our CRT.
#ifdef _WIN32
    const auto clear_environment = library ? Function::ID{} : external("_putenv_s", integer, {string, string});
#else
    const auto clear_environment = library ? Function::ID{} : external("unsetenv", integer, {string});
#endif

    Function entry {};
    entry.id = Function::ID {static_cast<u32>(program.functions.size() + 1)};
    entry.name = identifiers.intern(library ? library_test_entry : "main");
    if (library) entry.native_symbol = library_test_entry;
    entry.function_abi = "\"C\"";
    entry.return_type = integer;
    if (!library) entry.parameters = {{.type = integer}, {.type = argv_type}};
    entry.has_return = true;
    const auto block = [&] {
        const Block::ID id {static_cast<u32>(entry.blocks.size() + 1)};
        entry.blocks.push_back(Block {.id = id});
        return id;
    };
    Block::ID current = block();
    u32 value_count = 0;
    const auto emit = [&](Instr instruction) {
        instruction.result = Value::ID {++value_count};
        const auto value = instruction.result;
        entry.blocks.at(current.index()).instructions.push_back(std::move(instruction));
        return value;
    };
    const auto string_value = [&](std::string value) {
        return emit(Instr {.kind = Instr::Kind::String, .type = string,
            .pointer_constant = PointerConstant {.code_units = std::move(value)}});
    };
    const auto call = [&](Function::ID function, Type result, std::vector<Value::ID> args = {}) {
        return emit(Instr {.kind = Instr::Kind::Call, .type = result, .callee = function, .arguments = std::move(args)});
    };
    const auto report = [&](std::string value) {
        call(puts, integer, {string_value(std::move(value))});
        // fflush(NULL) flushes C output streams without relying on a
        // platform-specific representation or symbol for stdout's FILE*.
        const auto all_streams = emit(Instr {.kind = Instr::Kind::NullPointer, .type = void_pointer});
        call(fflush, integer, {all_streams});
    };
    const auto number = [&](const char* value) {
        return emit(Instr {.kind = Instr::Kind::Integer, .type = integer, .integer = value});
    };
    const auto branch = [&](Block::ID target) {
        entry.blocks.at(current.index()).terminator = Term {.kind = Term::Kind::Branch, .target = target};
    };
    const auto condition = [&](Value::ID value, Block::ID yes, Block::ID no) {
        entry.blocks.at(current.index()).terminator = Term {.kind = Term::Kind::ConditionalBranch,
            .condition = value, .target = yes, .alternate_target = no};
    };
    const auto ret = [&](Value::ID value) {
        entry.blocks.at(current.index()).terminator = Term {.kind = Term::Kind::Return, .value = value};
    };
    if (!library) {
        const auto argc = emit(Instr {.kind = Instr::Kind::Parameter, .type = integer, .parameter_index = 0});
        const auto argv = emit(Instr {.kind = Instr::Kind::Parameter, .type = argv_type, .parameter_index = 1});
        const auto selector = call(getenv, string, {string_value(test_launch_environment)});
        const auto null = emit(Instr {.kind = Instr::Kind::NullPointer, .type = string});
        const auto present = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
            .arguments = {selector, null}, .operation = K::punc_exclamationequal, .operand_type = string});
        const auto selecting = block();
        const auto checking = block();
        const auto running = block();
        condition(present, selecting, running);
        current = selecting;
        const auto comparison = call(strcmp, integer, {selector, string_value("1")});
        const auto enabled = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
            .arguments = {comparison, number("0")}, .operation = K::punc_equalequal, .operand_type = integer});
        condition(enabled, checking, running);
        current = running;
        ret(call(application, integer, {argc, argv}));
        current = checking;
        // The launcher key chooses this entry, not a persistent test-process
        // setting. Consume it before invoking user code so later child launches
        // do not accidentally choose their own test entry.
#ifdef _WIN32
        const auto cleared = call(clear_environment, integer, {string_value(test_launch_environment), string_value("")});
#else
        const auto cleared = call(clear_environment, integer, {string_value(test_launch_environment)});
#endif
        const auto zero = number("0");
        const auto removed = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
            .arguments = {cleared, zero}, .operation = K::punc_equalequal, .operand_type = integer});
        const auto ready = block(), setup_failure = block();
        condition(removed, ready, setup_failure);
        current = setup_failure;
        report("Test launcher could not clear its environment selector");
        ret(number("2"));
        current = ready;
    }

    // Accumulate success in SSA. Every test runs even if a prior test failed.
    auto all_passed = emit(Instr {.kind = Instr::Kind::Boolean, .type = boolean, .boolean = true});
    if (tests.empty()) report("No tests discovered");
    for (const auto& test : tests) {
        const auto passed = call(test.function, boolean);
        all_passed = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
            .arguments = {all_passed, passed}, .operation = K::punc_ampersand, .operand_type = boolean});
        const auto pass = block(), fail = block(), next = block();
        condition(passed, pass, fail);
        current = pass;
        report("PASS " + test.name);
        branch(next);
        current = fail;
        report("FAIL " + test.name);
        branch(next);
        current = next;
    }
    const auto success = block(), failure = block();
    condition(all_passed, success, failure);
    current = success;
    ret(number("0"));
    current = failure;
    ret(number("1"));
    program.functions.push_back(std::move(entry));
    return {};
}

} // namespace driver
