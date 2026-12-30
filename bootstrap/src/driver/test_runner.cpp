#include "driver/test_runner.hpp"
#include "driver/test_progress_protocol.hpp"
#include "core/native_entry.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <vector>
#include <map>
#ifndef _WIN32
#include <ctime>
#include <cstddef>
#endif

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

core::Result<std::vector<NativeTest>> discover_native_tests(const intermediate::Program& program,
    const frontend::ast::ast_context& context, const frontend::SourceFileTable& sources,
    const IdentifierTable& identifiers) {
    using namespace intermediate;
    using K = frontend::Token::Kind;
    using Kind = frontend::ast::EntitySite::Kind;
    using Decl = frontend::ast::decl::Function;
    const auto error = [](SourceSpan span, std::string message) -> core::Result<std::vector<NativeTest>> {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, std::move(message)});
    };
    const Type ordinary {program.find_builtin(K::kw_void)->id};
    const auto& declarations = context.declarations.pool<Decl>();
    const auto function_kind = context.declarations.kind<Decl>();

    std::vector<NativeTest> tests;
    const auto directly_compiled = [&](SourceSpan span) {
        if (!span.file) return false;
        const auto& source = sources.get(span.file);
        return !source.imported_library_source && !source.interface_only && !source.foreign_source;
    };
    const auto test_name = [&](const EntityAttribute& attribute, std::string inferred) -> core::Result<std::string> {
        if (!attribute.value) return inferred;
        const auto& value = program.attribute_values.at(attribute.value.index());
        if (value.kind == AttributeValue::Kind::Null) return inferred;
        if (value.kind != AttributeValue::Kind::String || value.content.empty() ||
            value.content.find_first_of("\r\n\0", 0, 3) != std::string::npos)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, attribute.span,
                "test attribute expects a nonempty name string or null"});
        return value.content;
    };
    std::map<std::string, NativeHarness> harnesses;
    for (const auto& attribute : program.entity_attributes) {
        const auto& key = program.attribute_values.at(attribute.key.index());
        if (key.kind != AttributeValue::Kind::String || key.content != "test" ||
            !directly_compiled(attribute.span) || attribute.entity.kind != Kind::Class) continue;
        const ClassDefinition* instance = nullptr;
        for (const auto& cls : program.classes) {
            if ((cls.declaration.kind != attribute.entity.declaration.kind || cls.declaration.index != attribute.entity.declaration.index) || !cls.template_arguments.empty()) continue;
            if (instance) return error(attribute.span, "multiple test harness instances");
            instance = &cls;
        }
        if (!instance || instance->incomplete || instance->result_type || instance->unscoped_enum ||
            instance->scoped_enum || instance->untagged_union)
            return error(attribute.span, "test harness requires a concrete defined class");
        const std::string identity(identifiers.find(instance->name));
        const auto separator = identity.rfind("::");
        auto name = test_name(attribute, separator == std::string::npos ? identity : identity.substr(separator + 2));
        if (!name) return std::unexpected(name.error());
        if (!harnesses.emplace(identity, NativeHarness{instance->id, std::move(*name), attribute.span}).second)
            return error(attribute.span, "duplicate test harness attribute");
    }
    for (const auto& attribute : program.entity_attributes) {
        const auto& key = program.attribute_values.at(attribute.key.index());
        if (key.kind != AttributeValue::Kind::String || key.content != "test" ||
            !directly_compiled(attribute.span)) continue;
        if (attribute.entity.kind == Kind::Class) continue;
        if (attribute.entity.kind != Kind::Function || attribute.entity.declaration.kind != function_kind ||
            !attribute.entity.declaration.index)
            return error(attribute.span, "test attribute expects a class or function");
        const auto index = attribute.entity.declaration.index.index();
        const auto& declaration = declarations.at(index);
        if (!directly_compiled(declaration.span) || declaration.receiver_deduced ||
            declaration.kind != Decl::Kind::Ordinary || declaration.deleted || declaration.external ||
            !declaration.body.kind || declaration.infer_results ||
            !declaration.specialization_arguments.empty() ||
            !context.template_parameter_lists.at(declaration.template_parameters.index()).parameters.empty())
            return error(attribute.span, "test runner requires a directly defined non-template function with an explicit void success result");
        const Function* instance = nullptr;
        for (const auto& function : program.functions) {
            if (function.declaration.kind != function_kind || function.declaration.index != attribute.entity.declaration.index ||
                function.external || !function.template_arguments.empty() || !function.owner_arguments.empty()) continue;
            if (instance) return error(attribute.span, "test runner found multiple instances for a test");
            instance = &function;
        }
        if (!instance || instance->parameters.size() != (declaration.has_receiver ? 1u : 0u) || instance->blocks.empty())
            return error(attribute.span, "test runner requires a defined fn() -> void with optional typed returned or raised failures");
        const auto result = instance->return_type;
        const auto* transport = program.find(result.class_type);
        if (result != ordinary &&
            (result.pointer_depth || result.reference_access || !transport ||
                !transport->result_type || transport->result_alternatives.size() < 2 ||
                transport->result_alternatives.front() != ordinary))
            return error(attribute.span, "test runner requires a defined fn() -> void with optional typed returned or raised failures");
        if (identifiers.find(instance->name) == "main")
            return error(attribute.span, "the application entry cannot be a registered test");
        std::string identity(identifiers.find(instance->name));
        std::vector<NativeHarness> parents;
        std::string inferred = identity;
        if (declaration.has_receiver) {
            const auto* cls = program.find(instance->parameters.front().type.class_type);
            if (!cls) return error(attribute.span, "invalid test receiver class");
            const std::string owner(identifiers.find(cls->name));
            if (!harnesses.contains(owner)) return error(attribute.span, "test method belongs to no attributed harness");
            if (declaration.receiver_mutable || !instance->readonly_receiver)
                return error(declaration.span, "test harness receiver must be const; declare this instead of mut this");
            for (const auto& [scope, harness] : harnesses)
                if (scope == owner || owner.starts_with(scope + "::")) parents.push_back(harness);
            if (const auto separator = identity.rfind("::"); separator != std::string::npos)
                inferred = identity.substr(separator + 2);
        }
        auto name = test_name(attribute, std::move(inferred));
        if (!name) return std::unexpected(name.error());
        std::string display;
        for (const auto& harness : parents) display += harness.name + "::";
        display += *name;
        if (std::any_of(tests.begin(), tests.end(), [&](const NativeTest& test) { return test.name == display; }))
            return error(attribute.span, "duplicate test name: " + display);
        const bool standalone = parents.empty();
        tests.push_back({instance->id, std::move(display), declaration.span, {}, {}, std::move(parents), standalone});
    }
    std::sort(tests.begin(), tests.end(), [&](const NativeTest& a, const NativeTest& b) {
        const auto group_less = [](const auto& lhs, const auto& rhs) { return lhs.type.index() < rhs.type.index(); };
        if (std::lexicographical_compare(a.harnesses.begin(), a.harnesses.end(), b.harnesses.begin(), b.harnesses.end(), group_less)) return true;
        if (std::lexicographical_compare(b.harnesses.begin(), b.harnesses.end(), a.harnesses.begin(), a.harnesses.end(), group_less)) return false;
        const auto& af = sources.get(a.span.file).canonical_path;
        const auto& bf = sources.get(b.span.file).canonical_path;
        if (af != bf) return af < bf;
        return a.span.offset < b.span.offset;
    });

    return tests;
}

core::Result<void> install_test_entry(intermediate::Program& program,
    intermediate::Function::ID application, const std::vector<NativeTest>& tests,
    const frontend::SourceFileTable& sources, IdentifierTable& identifiers, bool library, std::string_view library_symbol, bool selective, bool proof_only, std::vector<intermediate::proof::HarnessBoundary>* proof_boundaries, intermediate::proof::TestDiagnosticProjection* proof_diagnostics) {
    using namespace intermediate;
    using K = frontend::Token::Kind;
    using Instr = Function::Instruction;
    using Block = Function::BasicBlock;
    using Term = Block::Terminator;

    const auto error = [](SourceSpan span, std::string message) -> core::Result<void> {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, std::move(message)});
    };
    const Type boolean {program.find_builtin(K::kw_bool)->id};
    const Type integer {program.find_builtin(K::kw_i32)->id};
    const Type character {program.find_builtin(K::kw_char)->id};
    const Type string {character.class_type, 1};
    const Type size_type {program.find_builtin(K::kw_usize)->id};
    const Type argv_type {string.class_type, 2};
    const Type ordinary {program.find_builtin(K::kw_void)->id};
    const Type void_pointer {ordinary.class_type, 1};
    const Type size {program.find_builtin(K::kw_usize)->id};
    const Type diagnostic_state {program.find_builtin(K::kw_u08)->id};
    const Type diagnostic_pointer {diagnostic_state.class_type, 1};
    // This is a private test-runtime ABI, not a language keyword or a special
    // case for the spelling of an assertion function. Its ordinary caller
    // supplies the message and already captured source-location coordinates.
    constexpr std::string_view report_symbol = "__crucible_test_report_failure_v1";
    bool diagnostics_requested = false;
    const std::string report_implementation = "$crucible.test.report." +
        (library ? std::string(library_symbol) : "application");
    const std::vector<Type> report_parameters {string, string, size, size, string};
    for (auto& function : program.functions) {
        const auto name = identifiers.find(function.name);
        const auto separator = name.rfind("::");
        const auto leaf = separator == std::string_view::npos ? name : name.substr(separator + 2);
        if (function.native_symbol != report_symbol &&
            (function.function_abi != "\"C\"" || leaf != report_symbol)) continue;
        if (!function.external || function.dynamic_import || function.c_variadic ||
            function.function_abi != "\"C\"" || function.return_type != ordinary ||
            function.parameters.size() != report_parameters.size() ||
            !std::equal(report_parameters.begin(), report_parameters.end(), function.parameters.begin(),
                [](Type type, const Function::Parameter& parameter) { return type == parameter.type; }))
            return error(function.span, "invalid or conflicting native test diagnostic ABI declaration");
        if (proof_only) {
            if (!proof_diagnostics) return error(function.span,"test proof diagnostic projection is unavailable");
            proof_diagnostics->reporters.insert(function.id.index());
        } else function.native_symbol = report_implementation;
        diagnostics_requested = true;
    }

    const auto declaration_location = [&](SourceSpan span) {
        const auto& file = sources.get(span.file);
        const auto offset = std::min(span.offset, file.contents.size());
        usize line = 1, column = 1;
        for (usize index = 0; index < offset; ++index) {
            const auto code = static_cast<unsigned char>(file.contents[index]);
            if (code == '\n') { ++line; column = 1; }
            else if ((code & 0xC0) != 0x80) ++column;
        }
        return frontend::source_path_to_utf8(file.diagnostic_path()) + ":" +
            std::to_string(line) + ":" + std::to_string(column);
    };
    const auto* source_entry = library || proof_only ? nullptr : program.find(application);
    const bool provider_entry = source_entry && source_entry->external &&
        std::string_view(source_entry->native_symbol).starts_with(core::archive_entry_prefix);
    if (!proof_only && !library && (!source_entry || (source_entry->external && !provider_entry)))
        return error({}, "test runner requires a defined Cinnabar application entry");
    if (program.functions.size() > std::numeric_limits<u32>::max() - 24)
        return error({}, "too many test runner functions or instructions");
    // Reserve conservatively for the fixed launcher, per-test branches,
    // and the typed-status report chain.
    if (selective && (proof_only || library || tests.empty() || tests.size() > max_selective_tests ||
        std::any_of(tests.begin(), tests.end(), [](const auto& t) { return !t.independently_reusable || t.status_function || !t.harnesses.empty(); })))
        return error({}, "invalid selective test runner configuration");
    u64 instruction_budget = 128 + (selective ? tests.size() * 160 : 0);
    for (const auto& test : tests) {
        instruction_budget += 220 + 64 * static_cast<u64>(test.raised_types.size()) + 160 * static_cast<u64>(test.harnesses.size());
        if (instruction_budget > std::numeric_limits<u32>::max())
            return error({}, "too many test runner functions or instructions");
        for (usize index=0; index<test.harnesses.size(); ++index) {
            const auto& harness=test.harnesses[index];
            const auto* initialize=program.find(harness.initialize);
            const auto* destroy=program.find(harness.destroy);
            if (!initialize || !destroy || initialize->parameters.size()!=(index ? 2u : 1u) ||
                destroy->parameters.size()!=1)
                return error(harness.span, "invalid test harness lifecycle adapters");
            if (index) {
                const auto type=initialize->parameters[1].type;
                if (type.class_type!=test.harnesses[index-1].type || type.pointer_depth!=1 ||
                    type.reference_access!=1)
                    return error(harness.span,"invalid const enclosing harness reference adapter");
            }
        }
        if (static_cast<bool>(test.status_function) != !test.raised_types.empty())
            return error(test.span, "invalid native test outcome adapter");
    }

    // Existing calls retain their original Function::IDs. Rename exactly the
    // validated entry and compatible global C declarations of its original
    // symbol (such as a preceding forward declaration). Qualified helpers,
    // foreign functions with different signatures and other symbols are not
    // part of that identity.
    if (!proof_only && !library && !provider_entry) {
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
    } else if (!proof_only && library) {
        for (const auto& function : program.functions)
            if (function.native_symbol == library_symbol || identifiers.find(function.name) == library_symbol)
                return error(function.span, "reserved library test entry symbol is already defined");
    }

    const auto external = [&](const char* name, Type result, std::vector<Type> parameters, std::string_view abi = "\"C\"") {
        Function function {};
        function.id = Function::ID {static_cast<u32>(program.functions.size() + 1)};
        function.name = identifiers.intern(name);
        function.native_symbol = name;
        function.function_abi = abi;
        function.external = true;
        function.return_type = result;
        for (auto parameter : parameters) function.parameters.push_back({.type = parameter});
        const auto id = function.id;
        program.functions.push_back(std::move(function));
        return id;
    };
    const auto puts = proof_only ? Function::ID{} : external("puts", integer, {string});
    const auto getenv = library || proof_only ? Function::ID{} : external("getenv", string, {string});
    const auto strcmp = library || proof_only ? Function::ID{} : external("strcmp", integer, {string, string});
    const auto fflush = proof_only ? Function::ID{} : external("fflush", integer, {void_pointer});
    const auto strlen = selective ? external("strlen", size_type, {string}) : Function::ID{};
    const auto fopen = selective ? external("fopen", void_pointer, {string, string}) : Function::ID{};
    const auto fputs = selective ? external("fputs", integer, {string, void_pointer}) : Function::ID{};
    const auto fputc = selective ? external("fputc", integer, {integer, void_pointer}) : Function::ID{};
    const auto fclose = selective ? external("fclose", integer, {void_pointer}) : Function::ID{};
    // Advisory progress events are produced by the actual generated lifecycle,
    // never by proof execution. Their timestamps come from the target's
    // monotonic clock, not the cadence of the parent's output pipe.
    const Type clock_integer{program.find_builtin(K::kw_i64)->id};
    const Type clock_pointer{clock_integer.class_type, 1};
    Function::ID progress_printer{}, monotonic_clock{};
    Type timestamp{};
    if (!proof_only) {
        progress_printer = external("printf", integer, {string});
        program.functions.at(progress_printer.index()).c_variadic = true;
#ifdef _WIN32
        // The native x64/ARM64 Windows ABI uses one calling convention.
        // On 32-bit Windows the WinAPI stdcall convention would need a
        // different declaration; preserve execution and mark timing absent.
        if constexpr (sizeof(void*) == 8) {
            // Use the platform ABI, not merely an equivalent machine
            // instruction sequence. The backend merges declarations only
            // when their lowered signatures and calling conventions agree,
            // including the provider's BOOL and mutable pointer types.
            monotonic_clock = external("QueryPerformanceCounter", integer, {clock_pointer}, "\"system\"");
            timestamp = clock_integer;
        }
#else
        // This bootstrap emits native host targets only. Model the actual
        // host POSIX timespec ABI, including scalar widths and padding.
        if constexpr (sizeof(timespec::tv_sec) == 8 && sizeof(timespec::tv_nsec) == 8 &&
            offsetof(timespec, tv_sec) == 0 && offsetof(timespec, tv_nsec) == 8 && sizeof(timespec) == 16) {
            ClassDefinition record{};
            record.id = Class::ID{static_cast<u32>(program.classes.size() + 1)};
            record.name = identifiers.intern("$crucible.test.timestamp");
            record.fields = {{{}, clock_integer, {}}, {{}, clock_integer, {}}};
            record.layout_complete = true;
            timestamp = Type{record.id};
            program.classes.push_back(std::move(record));
            monotonic_clock = external("clock_gettime", integer, {integer, Type{timestamp.class_type, 1}});
        }
#endif
    }
#ifdef _WIN32
    const auto clock_frequency = !monotonic_clock ? Function::ID{} : external("QueryPerformanceFrequency", integer, {clock_pointer}, "\"system\"");
#endif
    usize diagnostic_slot{};
    if (diagnostics_requested) {
        // The launcher executes steps serially. A diagnostic is associated
        // with its invoking thread's active step; a worker without a bound
        // context fails explicitly instead of racing another test's state.
        diagnostic_slot = program.globals.size();
        program.globals.push_back(diagnostic_state);
        program.thread_local_slots.insert(diagnostic_slot);
        if (proof_only) proof_diagnostics->slot=diagnostic_slot;
    }
    if (diagnostics_requested && !proof_only) {
        const auto printer = progress_printer;
        const auto abort = external("abort", ordinary, {});
        Function reporter{};
        reporter.id = Function::ID{static_cast<u32>(program.functions.size() + 1)};
        reporter.name = identifiers.intern(report_symbol);
        reporter.native_symbol = report_implementation;
        reporter.function_abi = "\"C\"";
        reporter.return_type = ordinary;
        for (auto parameter : report_parameters) reporter.parameters.push_back({.type = parameter});
        reporter.blocks = {Block{.id = Block::ID{1}}, Block{.id = Block::ID{2}}, Block{.id = Block::ID{3}}};
        reporter.has_return = true;
        u32 count{};
        auto emit_report = [&](usize block, Instr instruction) {
            instruction.result = Value::ID{++count};
            const auto result = instruction.result;
            reporter.blocks.at(block).instructions.push_back(std::move(instruction));
            return result;
        };
        std::vector<Value::ID> arguments;
        for (usize index = 0; index < report_parameters.size(); ++index)
            arguments.push_back(emit_report(0, Instr{.kind = Instr::Kind::Parameter,
                .type = report_parameters[index], .parameter_index = index}));
        const auto address = emit_report(0, Instr{.kind = Instr::Kind::GlobalAddress,
            .type = diagnostic_pointer, .field_index = diagnostic_slot});
        const auto state = emit_report(0, Instr{.kind = Instr::Kind::Load,
            .type = diagnostic_state, .arguments = {address}});
        const auto inactive = emit_report(0, Instr{.kind = Instr::Kind::Integer,
            .type = diagnostic_state, .integer = "0"});
        const auto invalid = emit_report(0, Instr{.kind = Instr::Kind::Binary, .type = boolean,
            .arguments = {state, inactive}, .operation = K::punc_equalequal, .operand_type = diagnostic_state});
        reporter.blocks.at(0).terminator = Term{.kind = Term::Kind::ConditionalBranch, .condition = invalid,
            .target = Block::ID{2}, .alternate_target = Block::ID{3}};
        const auto protocol_error = emit_report(1, Instr{.kind = Instr::Kind::String, .type = string,
            .pointer_constant = PointerConstant{.code_units = "Test diagnostic has no active runtime context"}});
        emit_report(1, Instr{.kind = Instr::Kind::Call, .type = integer, .callee = puts,
            .arguments = {protocol_error}});
        const auto protocol_streams = emit_report(1, Instr{.kind = Instr::Kind::NullPointer, .type = void_pointer});
        emit_report(1, Instr{.kind = Instr::Kind::Call, .type = integer, .callee = fflush,
            .arguments = {protocol_streams}});
        reporter.blocks.at(1).instructions.push_back(Instr{.kind = Instr::Kind::Call, .type = ordinary, .callee = abort});
        reporter.blocks.at(1).terminator = Term{.kind = Term::Kind::Unreachable};

        const auto failed_state = emit_report(2, Instr{.kind = Instr::Kind::Integer,
            .type = diagnostic_state, .integer = "2"});
        reporter.blocks.at(2).instructions.push_back(Instr{.kind = Instr::Kind::Store,
            .type = diagnostic_state, .arguments = {address, failed_state}});
        const auto format = emit_report(2, Instr{.kind = Instr::Kind::String, .type = string,
            .pointer_constant = PointerConstant{.code_units = "%s:%zu:%zu: %s (%s)\n"}});
        emit_report(2, Instr{.kind = Instr::Kind::Call, .type = integer, .callee = printer,
            .arguments = {format, arguments[1], arguments[2], arguments[3], arguments[0], arguments[4]}});
        const auto streams = emit_report(2, Instr{.kind = Instr::Kind::NullPointer, .type = void_pointer});
        emit_report(2, Instr{.kind = Instr::Kind::Call, .type = integer, .callee = fflush,
            .arguments = {streams}});
        reporter.blocks.at(2).terminator = Term{.kind = Term::Kind::Return};
        program.functions.push_back(std::move(reporter));
    }
    // The bootstrap supports native targets only: platform selection and
    // CompilationSession reject non-host target settings, and the backend uses
    // the LLVM default host triple. This is the target CRT as well as our CRT.
#ifdef _WIN32
    const auto clear_environment = library || proof_only ? Function::ID{} : external("_putenv_s", integer, {string, string});
#else
    const auto clear_environment = library || proof_only ? Function::ID{} : external("unsetenv", integer, {string});
#endif

    Function entry {};
    entry.id = Function::ID {static_cast<u32>(program.functions.size() + 1)};
    entry.name = identifiers.intern(proof_only ? "$crucible.proof.tests" : library ? library_symbol : "main");
    if (!proof_only && library) entry.native_symbol = library_symbol;
    if (!proof_only) entry.function_abi = "\"C\"";
    if (!tests.empty()) entry.span = tests.front().span;
    entry.return_type = integer;
    if (!library && !proof_only) entry.parameters = {{.type = integer}, {.type = argv_type}};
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
    const auto call = [&](Function::ID function, Type result, std::vector<Value::ID> args = {}, SourceSpan span = {}) {
        return emit(Instr {.kind = Instr::Kind::Call, .type = result, .span = span, .callee = function, .arguments = std::move(args)});
    };
    const auto flush_output = [&] {
        if (proof_only) return;
        // Flush C output streams without depending on the target CRT's
        // representation or symbol for stdout's FILE*.
        const auto all_streams = emit(Instr {.kind = Instr::Kind::NullPointer, .type = void_pointer});
        call(fflush, integer, {all_streams});
    };
    const auto report = [&](std::string value, bool flush = true) {
        if (proof_only) return;
        call(puts, integer, {string_value(std::move(value))});
        if (flush) flush_output();
    };
    const auto number = [&](std::string value) {
        return emit(Instr {.kind = Instr::Kind::Integer, .type = integer, .integer = std::move(value)});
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
    // Event records have a delimiter not used by normal line output. A
    // sequence of these events is advisory only; the exit code and exact
    // selective receipt remain the independent outcome protocol.
    Value::ID progress_active;
    const auto progress_begin = [&] {
        Block::ID next;
        if (progress_active) {
            const auto reporting = block();
            next = block();
            condition(progress_active,reporting,next);
            current=reporting;
        }
        return next;
    };
    const auto progress_end = [&](Block::ID next) {
        if (next) { branch(next); current=next; }
    };
    const auto event = [&](std::string value, bool flush = true) {
        if (proof_only) return;
        const auto next=progress_begin();
        report(std::string(test_progress_prefix) + std::move(value),flush);
        progress_end(next);
    };
    const auto hex = [](std::string_view value) {
        constexpr std::string_view digits = "0123456789abcdef";
        std::string encoded;
        for (const unsigned char c : value) {
            encoded += digits[c >> 4];
            encoded += digits[c & 15];
        }
        return encoded;
    };
    const auto metadata = [&] {
        if (proof_only) return;
        // Registration is static metadata. Send it as one batch before
        // sampling suite start, not one flush for every test.
        std::string records = "B " + std::to_string(tests.size());
        for (usize index = 0; index < tests.size(); ++index) {
            const auto& test = tests[index];
            std::string line = "R " + std::to_string(index) + " -";
            usize prefix_length = 0;
            for (const auto& harness : test.harnesses) prefix_length += harness.name.size() + 2;
            line += " " + hex(std::string_view(test.name).substr(prefix_length));
            for (const auto& harness : test.harnesses)
                line += " " + std::to_string(harness.type.index()) + ":" + hex(harness.name);
            // The complete label is losslessly reconstructed from the
            // actual parent labels and leaf, avoiding a second hex copy.
            records += "\n" + std::string(test_progress_prefix) + line;
        }
        event(std::move(records));
    };
    struct ClockReading { Value::ID tick, units, status; };
    struct TestStart { Value::ID tick, status; };
    const Type integer_pointer{integer.class_type,1};
#ifdef _WIN32
    Value::ID frequency_storage, frequency_status_storage;
    const auto prepare_clock = [&] {
        if (proof_only || !monotonic_clock) return;
        frequency_storage=emit(Instr{.kind=Instr::Kind::Allocate,.type=clock_pointer,.operand_type=clock_integer});
        frequency_status_storage=emit(Instr{.kind=Instr::Kind::Allocate,.type=integer_pointer,.operand_type=integer});
        const auto next=progress_begin();
        const auto zero=emit(Instr{.kind=Instr::Kind::Integer,.type=clock_integer,.integer="0"});
        emit(Instr{.kind=Instr::Kind::Store,.type=clock_integer,.arguments={frequency_storage,zero}});
        // QPC frequency is fixed for the system boot; sample it once for
        // this generated suite, not once for every start and end.
        const auto status=call(clock_frequency,integer,{frequency_storage});
        emit(Instr{.kind=Instr::Kind::Store,.type=integer,.arguments={frequency_status_storage,status}});
        progress_end(next);
    };
#else
    const auto prepare_clock = [] {};
#endif
    const auto read_clock = [&] {
        const auto storage = emit(Instr{.kind=Instr::Kind::Allocate,.type=Type{timestamp.class_type,1},.operand_type=timestamp});
        const auto zero = emit(Instr{.kind=Instr::Kind::Integer,.type=clock_integer,.integer="0"});
#ifdef _WIN32
        emit(Instr{.kind=Instr::Kind::Store,.type=clock_integer,.arguments={storage,zero}});
        const auto clock_status = call(monotonic_clock,integer,{storage});
        const auto frequency_status = emit(Instr{.kind=Instr::Kind::Load,.type=integer,.arguments={frequency_status_storage}});
        const auto tick = emit(Instr{.kind=Instr::Kind::Load,.type=clock_integer,.arguments={storage}});
        const auto units = emit(Instr{.kind=Instr::Kind::Load,.type=clock_integer,.arguments={frequency_storage}});
        const auto status = emit(Instr{.kind=Instr::Kind::Binary,.type=integer,.arguments={clock_status,frequency_status},.operation=K::punc_ampersand,.operand_type=integer});
#else
        const auto address = [&](usize index) {
            return emit(Instr{.kind=Instr::Kind::FieldAddress,.type=clock_pointer,.field_index=index,.arguments={storage},.operand_type=timestamp});
        };
        const auto seconds = address(0), nanoseconds = address(1);
        emit(Instr{.kind=Instr::Kind::Store,.type=clock_integer,.arguments={seconds,zero}});
        emit(Instr{.kind=Instr::Kind::Store,.type=clock_integer,.arguments={nanoseconds,zero}});
        const auto clock_status = call(monotonic_clock,integer,{number(std::to_string(CLOCK_MONOTONIC)),storage});
        const auto sec = emit(Instr{.kind=Instr::Kind::Load,.type=clock_integer,.arguments={seconds}});
        const auto nsec = emit(Instr{.kind=Instr::Kind::Load,.type=clock_integer,.arguments={nanoseconds}});
        const auto units = emit(Instr{.kind=Instr::Kind::Integer,.type=clock_integer,.integer="1000000000"});
        const auto whole = emit(Instr{.kind=Instr::Kind::Binary,.type=clock_integer,.arguments={sec,units},.operation=K::punc_star,.operand_type=clock_integer});
        const auto tick = emit(Instr{.kind=Instr::Kind::Binary,.type=clock_integer,.arguments={whole,nsec},.operation=K::punc_plus,.operand_type=clock_integer});
        const auto status = emit(Instr{.kind=Instr::Kind::Binary,.type=integer,.arguments={number("1"),clock_status},.operation=K::punc_plus,.operand_type=integer});
#endif
        return ClockReading{tick,units,status};
    };
    const auto timed_event = [&](std::string value, bool flush = true, TestStart start = {}) {
        if (proof_only) return;
        if (!monotonic_clock) {
            event(std::move(value) + " 0 0 0",flush);
            return;
        }
        const auto next=progress_begin();
        const auto reading=read_clock();
        auto format=std::string(test_progress_prefix) + "%s %lld %lld %d";
        if (start.tick) format += " %lld %d";
        format += "\n";
        std::vector<Value::ID> args{string_value(std::move(format)),string_value(std::move(value)),
            reading.tick,reading.units,reading.status};
        if (start.tick) {
            args.push_back(emit(Instr{.kind=Instr::Kind::Load,.type=clock_integer,.arguments={start.tick}}));
            args.push_back(emit(Instr{.kind=Instr::Kind::Load,.type=integer,.arguments={start.status}}));
        }
        call(progress_printer,integer,std::move(args));
        if (flush) flush_output();
        progress_end(next);
    };
    const auto start_test = [&](usize index) {
        TestStart start;
        if (proof_only) return start;
        // Always announce the next test before entering user code. Any
        // buffered result of the preceding test is drained by this flush.
        event("S " + std::to_string(index));
        if (!monotonic_clock) return start;
        start.tick=emit(Instr{.kind=Instr::Kind::Allocate,.type=clock_pointer,.operand_type=clock_integer});
        start.status=emit(Instr{.kind=Instr::Kind::Allocate,.type=integer_pointer,.operand_type=integer});
        const auto next=progress_begin();
        // Take the body start only AFTER the live start event was flushed.
        // A slow consumer/pipe cannot inflate this test's measured duration.
        const auto reading=read_clock();
        emit(Instr{.kind=Instr::Kind::Store,.type=clock_integer,.arguments={start.tick,reading.tick}});
        emit(Instr{.kind=Instr::Kind::Store,.type=integer,.arguments={start.status,reading.status}});
        progress_end(next);
        return start;
    };
    const auto legacy_result = [&](std::string message) {
        if (proof_only) return;
        report(std::move(message),false);
        if (progress_active) {
            // Direct legacy launches still flush each result immediately;
            // captured progress launches batch it with the next live start
            // (or a harness boundary / suite completion).
            const auto next=block(), flushing=block();
            condition(progress_active,next,flushing);
            current=flushing;
            flush_output();
            branch(next);
            current=next;
        }
    };
    const auto result_event = [&](usize index, char outcome, const std::string& message, TestStart start) {
        timed_event("E " + std::to_string(index) + " " + outcome + " " +
            (outcome=='P' ? "-" : hex(message)),false,start);
        legacy_result(message);
    };
    const auto harness_failure_event = [&](usize index, usize depth, std::string message) {
        if (!proof_only) event("A " + std::to_string(index) + " " + std::to_string(depth) + " " + hex(message),false);
        report(std::move(message));
    };
    if (!library && !proof_only) {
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
        const auto legacy_enabled = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
            .arguments = {comparison, number("0")}, .operation = K::punc_equalequal, .operand_type = integer});
        const auto progress_comparison = call(strcmp, integer, {selector, string_value(test_progress_mode)});
        const auto progress_enabled = emit(Instr{.kind=Instr::Kind::Binary,.type=boolean,
            .arguments={progress_comparison,number("0")},.operation=K::punc_equalequal,.operand_type=integer});
        const auto enabled = emit(Instr{.kind=Instr::Kind::Binary,.type=boolean,
            .arguments={legacy_enabled,progress_enabled},.operation=K::punc_pipe,.operand_type=boolean});
        if (selective) {
            const auto select_mode = block();
            condition(enabled, checking, select_mode);
            current = select_mode;
            const auto typed_number = [&](Type type, usize value) {
                return emit(Instr {.kind = Instr::Kind::Integer, .type = type, .integer = std::to_string(value)});
            };
            const auto load_character = [&](usize index) {
                const auto location = emit(Instr {.kind = Instr::Kind::PointerOffset, .type = string,
                    .arguments = {selector, typed_number(size_type, index)}, .operand_type = character});
                return emit(Instr {.kind = Instr::Kind::Load, .type = character, .arguments = {location}});
            };
            const auto equals = [&](Type type, Value::ID value, usize expected) {
                return emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
                    .arguments = {value, typed_number(type, expected)}, .operation = K::punc_equalequal, .operand_type = type});
            };
            const auto recognized = equals(character, load_character(0), test_selection_prefix);
            const auto validating = block(), invalid = block();
            condition(recognized, validating, running);
            current = validating;
            const auto length = call(strlen, size_type, {selector});
            const auto sized = equals(size_type, length, tests.size() + 1);
            const auto bits = block();
            condition(sized, bits, invalid);
            current = bits;
            // Decode all bits before clearing the selector, whose storage
            // could be invalidated by that operation. No test runs until the
            // entire selection is validated.
            std::vector<Value::ID> selected;
            selected.reserve(tests.size());
            for (usize index = 0; index < tests.size(); ++index) {
                const auto value = load_character(index + 1);
                const auto on = equals(character, value, '1');
                const auto off = equals(character, value, '0');
                selected.push_back(on);
                const auto valid = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
                    .arguments = {on, off}, .operation = K::punc_pipe, .operand_type = boolean});
                const auto next = block();
                condition(valid, next, invalid);
                current = next;
            }
#ifdef _WIN32
            const auto cleared = call(clear_environment, integer, {string_value(test_launch_environment), string_value("")});
#else
            const auto cleared = call(clear_environment, integer, {string_value(test_launch_environment)});
#endif
            const auto ready = block();
            condition(equals(integer, cleared, 0), ready, invalid);
            current = invalid;
            report("Invalid selective test invocation");
            ret(number("2"));
            current = ready;
            const auto receipt_path = call(getenv, string, {string_value(test_selection_receipt_environment)});
            const auto receipt_present = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
                .arguments = {receipt_path, null}, .operation = K::punc_exclamationequal, .operand_type = string});
            const auto opening_receipt = block();
            condition(receipt_present, opening_receipt, invalid);
            current = opening_receipt;
            const auto receipt_file = call(fopen, void_pointer, {receipt_path, string_value("wbx")});
            const auto no_file = emit(Instr {.kind = Instr::Kind::NullPointer, .type = void_pointer});
            const auto receipt_open = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
                .arguments = {receipt_file, no_file}, .operation = K::punc_exclamationequal, .operand_type = void_pointer});
            const auto opened_receipt = block(), receipt_failure = block(), close_failure = block();
            condition(receipt_open, opened_receipt, invalid);
            current = receipt_failure;
            call(fclose, integer, {receipt_file});
            branch(invalid);
            current = opened_receipt;
#ifdef _WIN32
            const auto receipt_cleared = call(clear_environment, integer, {string_value(test_selection_receipt_environment), string_value("")});
#else
            const auto receipt_cleared = call(clear_environment, integer, {string_value(test_selection_receipt_environment)});
#endif
            const auto recording = block();
            condition(equals(integer, receipt_cleared, 0), recording, receipt_failure);
            current = recording;
            call(fputs, integer, {string_value(test_selection_receipt_header), receipt_file});
            metadata();
            prepare_clock();
            timed_event("T");
            for (usize index = 0; index < tests.size(); ++index) {
                const auto run = block(), skip = block(), next = block();
                condition(selected[index], run, skip);
                current = skip;
                event("K " + std::to_string(index),false);
                call(fputc, integer, {number("48"), receipt_file});
                branch(next);
                current = run;
                const auto started = start_test(index);
                entry.blocks.at(current.index()).instructions.push_back(Instr {
                    .kind = Instr::Kind::Call, .type = ordinary, .callee = tests[index].function});
                result_event(index, 'P', "PASS " + tests[index].name,started);
                // A selected bit is recorded only after its call returned.
                call(fputc, integer, {number("49"), receipt_file});
                branch(next);
                current = next;
            }
            // Only this compiler-generated completion path returns the
            // reserved status. In the proof-closed fragment, user code
            // cannot terminate the process or write a forged verdict.
            timed_event("Z");
            call(fputs, integer, {string_value(test_selection_receipt_footer), receipt_file});
            const auto closed = call(fclose, integer, {receipt_file});
            const auto completed = block();
            condition(equals(integer, closed, 0), completed, close_failure);
            current = close_failure;
            ret(number("2"));
            current = completed;
            ret(number(std::to_string(test_selection_completed)));
        } else condition(enabled, checking, running);
        current = running;
        ret(call(application, integer, {argc, argv}));
        current = checking;
        progress_active = progress_enabled;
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

    metadata();
    prepare_clock();
    timed_event("T");

    // A harness has a conditional lifetime: only a successful constructor
    // opens its subtree, and teardown occurs exactly once on that path.
    const Type boolean_pointer{boolean.class_type, 1};
    const auto all_passed_storage = emit(Instr {.kind = Instr::Kind::Allocate, .type = boolean_pointer, .operand_type = boolean});
    if (proof_only && diagnostics_requested) {
        // Model the generated TLS's actual zero initialization before any
        // lifecycle step. This private slot is removed after verification.
        const auto address=emit(Instr{.kind=Instr::Kind::GlobalAddress,.type=diagnostic_pointer,
            .boolean=true,.field_index=diagnostic_slot,.operand_type=diagnostic_state});
        const auto zero=emit(Instr{.kind=Instr::Kind::Integer,.type=diagnostic_state,.integer="0"});
        entry.blocks.at(current.index()).instructions.push_back(Instr{.kind=Instr::Kind::Store,
            .type=diagnostic_state,.arguments={address,zero}});
    }
    const auto set_success = [&](bool passed) {
        const auto value = emit(Instr {.kind = Instr::Kind::Boolean, .type = boolean, .boolean = passed});
        entry.blocks.at(current.index()).instructions.push_back(Instr {.kind = Instr::Kind::Store,
            .type = boolean, .arguments = {all_passed_storage, value}});
    };
    set_success(true);
    const auto mark_failed = [&] { set_success(false); };
    if (tests.empty()) report("No tests discovered");
    const auto set_diagnostic_state = [&](const char* state) {
        if (!diagnostics_requested) return;
        const auto address = emit(Instr{.kind = Instr::Kind::GlobalAddress,
            .type = diagnostic_pointer, .field_index = diagnostic_slot});
        const auto value = emit(Instr{.kind = Instr::Kind::Integer, .type = diagnostic_state, .integer = state});
        entry.blocks.at(current.index()).instructions.push_back(Instr{.kind = Instr::Kind::Store,
            .type = diagnostic_state, .arguments = {address, value}});
    };
    const auto diagnostic_passed = [&] {
        if (!diagnostics_requested)
            return emit(Instr{.kind = Instr::Kind::Boolean, .type = boolean, .boolean = true});
        const auto address = emit(Instr{.kind = Instr::Kind::GlobalAddress,
            .type = diagnostic_pointer, .field_index = diagnostic_slot});
        const auto state = emit(Instr{.kind = Instr::Kind::Load, .type = diagnostic_state, .arguments = {address}});
        const auto expected = emit(Instr{.kind = Instr::Kind::Integer, .type = diagnostic_state, .integer = "1"});
        const auto passed = emit(Instr{.kind = Instr::Kind::Binary, .type = boolean,
            .arguments = {state, expected}, .operation = K::punc_equalequal, .operand_type = diagnostic_state});
        set_diagnostic_state("0");
        return passed;
    };
    const auto diagnose_step = [&](usize index, usize depth, std::string name) {
        if (!diagnostics_requested) return;
        const auto passed = diagnostic_passed();
        const auto fail = block(), next = block();
        condition(passed, next, fail);
        current = fail;
        mark_failed();
        harness_failure_event(index,depth,"FAIL " + name + ": diagnostic failure");
        branch(next);
        current = next;
    };
    const auto run_test = [&](usize test_index, const NativeTest& test, Value::ID receiver) {
        const auto started=start_test(test_index);
        std::vector<Value::ID> arguments;
        if (receiver) arguments.push_back(receiver);
        set_diagnostic_state("1");
        if (!test.status_function) {
            // Infallible void completion is success; no result value exists.
            entry.blocks.at(current.index()).instructions.push_back(Instr {
                .kind = Instr::Kind::Call, .type = ordinary, .span = test.span, .callee = test.function, .arguments = arguments});
            if (diagnostics_requested) {
                const auto passed = diagnostic_passed();
                const auto pass = block(), fail = block(), next = block();
                condition(passed, pass, fail);
                current = pass;
                result_event(test_index, 'P', "PASS " + test.name,started);
                branch(next);
                current = fail;
                mark_failed();
                result_event(test_index, 'F', "FAIL " + test.name + ": diagnostic failure",started);
                branch(next);
                current = next;
            } else result_event(test_index, 'P', "PASS " + test.name,started);
            return;
        }
        // The adapter converts an actual captured and destroyed returned
        // or raised alternative into its index. No user-level boolean convention.
        const auto status = call(test.status_function, integer, arguments, test.span);
        const auto ordinary_passed = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
            .arguments = {status, number("0")}, .operation = K::punc_equalequal, .operand_type = integer});
        auto passed = ordinary_passed;
        if (diagnostics_requested)
            passed = emit(Instr{.kind = Instr::Kind::Binary, .type = boolean,
                .arguments = {ordinary_passed, diagnostic_passed()}, .operation = K::punc_ampersand, .operand_type = boolean});
        const auto pass = block(), fail = block(), next = block();
        condition(passed, pass, fail);
        current = pass;
        result_event(test_index, 'P', "PASS " + test.name,started);
        branch(next);
        current = fail;
        mark_failed();
        if (diagnostics_requested) {
            const auto failed_diagnostic = block(), raised = block();
            condition(ordinary_passed, failed_diagnostic, raised);
            current = failed_diagnostic;
            result_event(test_index, 'F', "FAIL " + test.name + ": diagnostic failure",started);
            branch(next);
            current = raised;
        }
        const auto location = declaration_location(test.span);
        const auto* transport = program.find(program.find(test.function)->return_type.class_type);
        const std::string channel = transport->failure_transport ? ": raised " : ": returned ";
        for (usize index = 0; index < test.raised_types.size(); ++index) {
            const auto matched = block(), following = block();
            const auto selected = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
                .arguments = {status, number(std::to_string(index + 1))},
                .operation = K::punc_equalequal, .operand_type = integer});
            condition(selected, matched, following);
            current = matched;
            result_event(test_index, 'F', "FAIL " + test.name + channel + test.raised_types[index] + " (declared at " + location + ")",started);
            branch(next);
            current = following;
        }
        result_event(test_index, 'F', "FAIL " + test.name + ": invalid native test outcome",started);
        branch(next);
        current = next;
    };
    usize next_proof_group = 0;
    const auto run_group = [&](auto&& recurse, usize begin, usize end, usize depth, Value::ID enclosing,
                               Type enclosing_type, std::string prefix) -> void {
        for (usize index = begin; index < end;) {
            const auto& test = tests[index];
            if (test.harnesses.size() == depth) {
                run_test(index, test, enclosing);
                ++index;
                continue;
            }
            const auto& harness = test.harnesses[depth];
            usize following = index + 1;
            while (following < end && tests[following].harnesses.size() > depth &&
                   tests[following].harnesses[depth].type == harness.type) ++following;
            // The complete nested setup/subtree/cleanup is one use of its
            // enclosing harness. Record both endpoints, including failure.
            const auto group = next_proof_group++;
            if (proof_only && proof_boundaries && enclosing)
                proof_boundaries->push_back({current,entry.blocks.at(current.index()).instructions.size(),group,true,all_passed_storage,harness.span});
            const Type object{harness.type};
            const Type pointer{harness.type, 1};
            const auto storage = emit(Instr {.kind = Instr::Kind::Allocate, .type = pointer, .span = harness.span, .operand_type = object});
            std::vector<Value::ID> arguments{storage};
            if (enclosing) {
                const auto reference=program.find(harness.initialize)->parameters.at(1).type;
                const auto borrowed = emit(Instr {.kind = Instr::Kind::Conversion, .type = reference,
                    .arguments = {enclosing}, .conversion = Instr::ConversionKind::Identity, .operand_type = enclosing_type});
                arguments.push_back(borrowed);
            }
            const std::string name = prefix + harness.name;
            if (!proof_only) event("H " + std::to_string(index) + " " + std::to_string(depth));
            set_diagnostic_state("1");
            const auto status = call(harness.initialize, integer, std::move(arguments), harness.span);
            const auto setup_passed = diagnostic_passed();
            const auto initialized = emit(Instr {.kind = Instr::Kind::Binary, .type = boolean,
                .arguments = {status, number("0")}, .operation = K::punc_equalequal, .operand_type = integer});
            const auto ready = block(), failed = block(), after = block();
            condition(initialized, ready, failed);
            current = ready;
            if (diagnostics_requested) {
                // The constructor completed and thereby opened a lifetime, but
                // a failed setup invariant does not permit tests to use it.
                // Close that completed lifetime on both paths, exactly once.
                const auto usable = block(), setup_failure = block(), cleanup = block();
                condition(setup_passed, usable, setup_failure);
                current = setup_failure;
                mark_failed();
                harness_failure_event(index,depth,"FAIL " + name + ": harness setup diagnostic failure");
                for (usize blocked = index; blocked < following; ++blocked) {
                    event("X " + std::to_string(blocked),false);
                    legacy_result("BLOCKED " + tests[blocked].name);
                }
                branch(cleanup);
                current = usable;
                recurse(recurse, index, following, depth + 1, storage, pointer, name + "::");
                branch(cleanup);
                current = cleanup;
            } else recurse(recurse, index, following, depth + 1, storage, pointer, name + "::");
            if (!proof_only) event("D " + std::to_string(index) + " " + std::to_string(depth));
            set_diagnostic_state("1");
            entry.blocks.at(current.index()).instructions.push_back(Instr {.kind = Instr::Kind::Call,
                .type = ordinary, .span = harness.span, .callee = harness.destroy, .arguments = {storage}});
            diagnose_step(index,depth,name + " teardown");
            if (proof_only) entry.lifetime_ends.push_back({current, entry.blocks.at(current.index()).instructions.size(), storage, harness.span, Function::LifetimeEnd::Kind::Scope});
            branch(after);
            current = failed;
            if (proof_only) entry.lifetime_ends.push_back({current, 0, storage, harness.span, Function::LifetimeEnd::Kind::Scope});
            mark_failed();
            harness_failure_event(index,depth,"FAIL " + name + ": harness construction raised a failure (declared at " + declaration_location(harness.span) + ")");
            for (usize blocked = index; blocked < following; ++blocked) {
                event("X " + std::to_string(blocked),false);
                legacy_result("BLOCKED " + tests[blocked].name);
            }
            branch(after);
            current = after;
            if (proof_only && proof_boundaries && enclosing)
                proof_boundaries->push_back({current,0,group,false,all_passed_storage,harness.span});
            index = following;
        }
    };
    run_group(run_group, 0, tests.size(), 0, {}, {}, {});
    timed_event("Z");
    const auto all_passed = emit(Instr {.kind = Instr::Kind::Load, .type = boolean, .arguments = {all_passed_storage}});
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
