#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/expr/binary.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/boolean.hpp"
#include "core/integer_literal.hpp"
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringRef.h>
#include <functional>

#include <algorithm>
#include <string>

namespace intermediate {

core::Result<std::optional<usize>> ast_lowerer::lookup_constant(IdentifierTable::Symbol name,
    IdentifierTable::Symbol enclosing, SourceSpan span) {
    auto& names = sources.identifier_table();
    const std::string spelling(names.find(name));
    std::string scope(names.find(enclosing));
    auto separator = scope.rfind("::");
    scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
    for (;;) {
        std::optional<usize> result;
        const auto candidate = scope + spelling;
        for (usize index = 0; index < context.qualified_constants.size(); ++index) {
            const auto& constant = context.qualified_constants[index];
            if (names.find(constant.name) != candidate ||
                !frontend::declaration_visible_at(sources, constant.span, constant.exported, span, true)) continue;
            if (result)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "ambiguous qualified constant"});
            result = index;
        }
        // A nearer ordinary variable stops lookup of an outer meta constant.
        for (const auto& global : context.globals) {
            if (names.find(global.name) == candidate &&
                frontend::declaration_visible_at(sources, global.declaration.span, global.exported, span, true)) {
                if (result)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "ambiguous constant and variable name"});
                return std::optional<usize>{};
            }
        }
        if (result || scope.empty()) return result;
        scope.resize(scope.size() - 2);
        separator = scope.rfind("::");
        scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
    }
}

core::Result<void> ast_lowerer::validate_constants() {
    constant_values.resize(context.qualified_constants.size());
    evaluating_constants.resize(context.qualified_constants.size(), false);
    for (usize index = 0; index < context.qualified_constants.size(); ++index) {
        const auto& constant = context.qualified_constants[index];
        for (usize prior = 0; prior < index; ++prior) {
            const auto& previous = context.qualified_constants[prior];
            if (previous.name == constant.name &&
                (frontend::declaration_visible_at(sources, previous.span, previous.exported, constant.span, true) ||
                 frontend::declaration_visible_at(sources, constant.span, constant.exported, previous.span, true)))
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, constant.span, "duplicate qualified constant declaration"});
        }
        for (const auto& global : context.globals) {
            if (global.name == constant.name &&
                (frontend::declaration_visible_at(sources, global.declaration.span, global.exported, constant.span, true) ||
                 frontend::declaration_visible_at(sources, constant.span, constant.exported, global.declaration.span, true)))
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, constant.span, "constant and variable have the same name"});
        }
        auto evaluated = evaluate_constant(index);
        if (!evaluated) return std::unexpected(evaluated.error());
    }
    return {};
}

core::Result<ast_lowerer::EvaluatedConstant> ast_lowerer::evaluate_constant(usize index) {
    using K = frontend::Token::Kind;
    using frontend::ast::Expression;
    constexpr unsigned width = 258;
    const auto& constant = context.qualified_constants.at(index);
    const auto error = [&](const char* message) {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, constant.span, message});
    };
    if (constant_values.at(index)) return *constant_values[index];
    if (evaluating_constants.at(index)) return error("cyclic qualified constant initializer");
    evaluating_constants[index] = true;
    struct Reset {
        std::vector<bool>& flags;
        usize index;
        ~Reset() { flags[index] = false; }
    } reset {evaluating_constants, index};
    auto target = resolve_type(constant.type, {}, constant.span);
    if (!target) return std::unexpected(target.error());

    const auto bits = [&](Type type) -> unsigned {
        if (type.pointer_depth || type.reference_access) return 0;
        switch (builtin_kind(type)) {
        case K::kw_bool: return 1;
        case K::kw_i08: case K::kw_u08: case K::kw_char: return 8;
        case K::kw_i16: case K::kw_u16: case K::kw_wchar: return 16;
        case K::kw_i32: case K::kw_u32: case K::kw_dchar: return 32;
        case K::kw_i64: case K::kw_u64: return 64;
        case K::kw_i128: case K::kw_u128: return 128;
        case K::kw_usize: case K::kw_ptrdiff: return sizeof(void*) * 8;
        default: return 0;
        }
    };
    const auto signed_type = [&](Type type) {
        switch (builtin_kind(type)) {
        case K::kw_i08: case K::kw_i16: case K::kw_i32: case K::kw_i64:
        case K::kw_i128: case K::kw_ptrdiff: return true;
        default: return false;
        }
    };
    if (!bits(*target)) return error("qualified constant evaluator currently requires an integer or Boolean value");
    struct Number { llvm::APInt value; Type type; };
    const auto parse = [&](std::string digits) -> core::Result<llvm::APInt> {
        auto radix = core::normalize_integer_digits(digits);
        const bool negative = !digits.empty() && digits.front() == '-';
        if (negative || (!digits.empty() && digits.front() == '+')) digits.erase(0, 1);
        llvm::APInt magnitude;
        if (digits.empty() || llvm::StringRef(digits).getAsInteger(radix, magnitude) || magnitude.getActiveBits() >= width - 1)
            return error("invalid or excessively wide integer constant");
        auto value = magnitude.zextOrTrunc(width);
        return negative ? -value : value;
    };
    const auto fit = [&](Number number, Type type, bool explicit_conversion) -> core::Result<Number> {
        if (!bits(type)) return error("constant conversion requires an integer or Boolean type");
        if (number.type != Type{} && number.type != type && !explicit_conversion)
            return error("constant initializer has a different concrete type");
        if (builtin_kind(type) == K::kw_bool) {
            if (number.type != type && !explicit_conversion) return error("Boolean constant requires a Boolean initializer");
            return Number {llvm::APInt(width, !number.value.isZero()), type};
        }
        const unsigned n = bits(type);
        const auto minimum = signed_type(type) ? llvm::APInt::getSignedMinValue(n).sext(width) : llvm::APInt(width, 0);
        const auto maximum = signed_type(type) ? llvm::APInt::getSignedMaxValue(n).sext(width) : llvm::APInt::getMaxValue(n).zext(width);
        if (number.value.slt(minimum) || number.value.sgt(maximum)) {
            if (!explicit_conversion || signed_type(type)) return error("integer constant is out of range");
            number.value = number.value.trunc(n).zext(width);
        }
        number.type = type;
        return number;
    };
    std::function<core::Result<Number>(Expression::ID)> evaluate;
    evaluate = [&](Expression::ID id) -> core::Result<Number> {
        if (id.kind == context.expressions.kind<frontend::ast::expr::Integer>()) {
            auto value = parse(std::string(sources.identifier_table().find(context.expressions.get<frontend::ast::expr::Integer>(id).digits)));
            if (!value) return std::unexpected(value.error());
            return Number {*value, {}};
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::Boolean>())
            return Number {llvm::APInt(width, context.expressions.get<frontend::ast::expr::Boolean>(id).value), builtin_type(K::kw_bool)};
        if (id.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
            const auto name = context.expressions.get<frontend::ast::expr::Reference>(id).name;
            auto found = lookup_constant(name, constant.name, id.span);
            if (!found) return std::unexpected(found.error());
            if (!*found) return error("constant initializer refers to an unavailable constant");
            auto other = evaluate_constant(**found);
            if (!other) return std::unexpected(other.error());
            auto number = parse(other->integer);
            if (!number) return std::unexpected(number.error());
            return Number {*number, other->type};
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::Conversion>()) {
            const auto& conversion = context.expressions.get<frontend::ast::expr::Conversion>(id);
            auto value = evaluate(conversion.operand);
            if (!value) return value;
            auto type = resolve_type(conversion.target, {}, id.span);
            if (!type) return std::unexpected(type.error());
            return fit(*value, *type, true);
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
            const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(id);
            auto value = evaluate(unary.operand);
            if (!value) return value;
            if (unary.operation == K::punc_exclamation && value->type == builtin_type(K::kw_bool))
                return Number {llvm::APInt(width, value->value.isZero()), value->type};
            if (value->type == builtin_type(K::kw_bool)) return error("invalid Boolean constant operation");
            switch (unary.operation) {
            case K::punc_plus: break;
            case K::punc_minus: value->value = -value->value; break;
            case K::punc_tilde: value->value = ~value->value; break;
            default: return error("invalid unary constant operation");
            }
            if (value->type != Type{}) {
                if (!signed_type(value->type)) value->value = value->value.trunc(bits(value->type)).zext(width);
                return fit(*value, value->type, false);
            }
            return value;
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::Binary>()) {
            const auto& binary = context.expressions.get<frontend::ast::expr::Binary>(id);
            auto left = evaluate(binary.left);
            if (!left) return left;
            if (binary.operation == K::punc_ampersandampersand || binary.operation == K::punc_pipepipe) {
                if (left->type != builtin_type(K::kw_bool)) return error("logical constant requires Boolean operands");
                if ((binary.operation == K::punc_ampersandampersand && left->value.isZero()) ||
                    (binary.operation == K::punc_pipepipe && !left->value.isZero())) return left;
                auto right = evaluate(binary.right);
                if (!right) return right;
                if (right->type != left->type) return error("logical constant requires Boolean operands");
                return right;
            }
            auto right = evaluate(binary.right);
            if (!right) return right;
            const bool shift = binary.operation == K::punc_lchevron_lchevron || binary.operation == K::punc_rchevron_rchevron;
            const auto type = left->type != Type{} ? left->type : (shift ? Type{} : right->type);
            if (type != Type{}) {
                auto contextual = fit(*left, type, false);
                if (!contextual) return contextual;
                left = contextual;
                if (!shift) {
                    contextual = fit(*right, type, false);
                    if (!contextual) return contextual;
                    right = contextual;
                }
            }
            const auto a = left->value, b = right->value;
            const auto boolean = [&](bool result) { return Number {llvm::APInt(width, result), builtin_type(K::kw_bool)}; };
            llvm::APInt result(width, 0);
            bool overflow = false;
            switch (binary.operation) {
            case K::punc_equalequal: return boolean(a == b);
            case K::punc_exclamationequal: return boolean(a != b);
            case K::punc_lchevron: return boolean(a.slt(b));
            case K::punc_lchevron_equal: return boolean(a.sle(b));
            case K::punc_rchevron: return boolean(a.sgt(b));
            case K::punc_rchevron_equal: return boolean(a.sge(b));
            case K::punc_plus: result = a.sadd_ov(b, overflow); break;
            case K::punc_minus: result = a.ssub_ov(b, overflow); break;
            case K::punc_star: result = a.smul_ov(b, overflow); break;
            case K::punc_slash: case K::punc_percent:
                if (b.isZero() || (a.isMinSignedValue() && b.isAllOnes())) return error("invalid constant division");
                if (type == Type{} && binary.operation == K::punc_slash && !a.srem(b).isZero())
                    return error("nonintegral meta constant quotient");
                result = binary.operation == K::punc_slash ? a.sdiv(b) : a.srem(b);
                break;
            case K::punc_ampersand: result = a & b; break;
            case K::punc_pipe: result = a | b; break;
            case K::punc_caretequal: return error("assignment is not a constant operation");
            case K::punc_caret: result = a ^ b; break;
            case K::punc_lchevron_lchevron: case K::punc_rchevron_rchevron: {
                const auto limit = type == Type{} ? width : bits(type);
                if (b.isNegative() || b.getLimitedValue(limit) >= limit) return error("invalid constant shift count");
                const auto count = static_cast<unsigned>(b.getZExtValue());
                result = binary.operation == K::punc_lchevron_lchevron ? a.shl(count) : a.ashr(count);
                if (type == Type{} && binary.operation == K::punc_lchevron_lchevron && result.ashr(count) != a)
                    return error("meta integer expression exceeds evaluator width");
                if (type != Type{} && binary.operation == K::punc_lchevron_lchevron) {
                    result = signed_type(type) ? result.trunc(bits(type)).sext(width) : result.trunc(bits(type)).zext(width);
                }
                break;
            }
            default: return error("expression is not an integer constant operation");
            }
            if (overflow) return error("meta integer expression exceeds evaluator width");
            if (type == builtin_type(K::kw_bool)) return error("invalid Boolean constant arithmetic");
            if (type != Type{}) {
                if (!signed_type(type)) result = result.trunc(bits(type)).zext(width);
                return fit(Number {result, type}, type, false);
            }
            return Number {result, {}};
        }
        return error("initializer is not a supported constant expression");
    };
    auto value = evaluate(constant.initializer);
    if (!value) return std::unexpected(value.error());
    auto converted = fit(*value, *target, false);
    if (!converted) return std::unexpected(converted.error());
    llvm::SmallString<48> digits;
    converted->value.toString(digits, 10, true);
    EvaluatedConstant result {*target, digits.str().str()};
    constant_values[index] = result;
    return result;
}


Value::ID ast_lowerer::global_address(FunctionBuild& build, usize slot, Type type, SourceSpan span) {
    auto pointer = type;
    ++pointer.pointer_depth;
    pointer.reference_access = 0;
    const auto value = make_value(build, pointer, span);
    Function::Instruction address{};
    address.kind = Function::Instruction::Kind::GlobalAddress;
    address.result = value;
    address.type = pointer;
    address.operand_type = type;
    address.field_index = slot;
    address.span = span;
    append_instruction(build, std::move(address));
    return value;
}

core::Result<std::optional<LValue>> ast_lowerer::lookup_global(FunctionBuild& build,
    IdentifierTable::Symbol name, SourceSpan span) {
    auto& names = sources.identifier_table();
    const std::string spelling(names.find(name));
    std::string scope(names.find(build.function.name));
    auto separator = scope.rfind("::");
    scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
    for (;;) {
        const auto candidate = scope + spelling;
        // A nearer meta constant is not storage and hides an outer variable.
        for (const auto& constant : context.qualified_constants)
            if (names.find(constant.name) == candidate &&
                frontend::declaration_visible_at(sources, constant.span, constant.exported, span, true))
                return std::optional<LValue>{};
        for (usize index = 0; index < context.globals.size(); ++index) {
            const auto& global = context.globals[index];
            if (names.find(global.name) != candidate) continue;
            const auto definition = global.declaration.span;
            if (!frontend::declaration_visible_at(sources, definition, global.exported, span, true)) continue;
            if (global.private_member) {
                const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
                if (!build.owner_class || classes.at(build.owner_class.index()).name != global.owner)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "shared member is private"});
            }
            const auto type = program.globals.at(index);
            if (type == Type{})
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "global type is not yet known"});
            const auto& variable = context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
            const auto* syntax = type_syntax(variable.type);
            bool readonly = syntax && !syntax->pointer_depth && syntax->qualifier == frontend::Token::Kind::kw_const;
            if (syntax && !syntax->pointer_depth && syntax->qualifier == frontend::Token::Kind::kw_auto) {
                auto mut = global_mutability(name, build.function.name, build.owner_class, span);
                if (!mut) return std::unexpected(mut.error());
                if (*mut) readonly = !**mut;
            }
            Value::ID address;
            if (const auto accessor = program.thread_local_accessors.find(index); accessor != program.thread_local_accessors.end()) {
                auto pointer = type;
                ++pointer.pointer_depth;
                pointer.reference_access = 0;
                address = make_value(build, pointer, span);
                Function::Instruction call{};
                call.kind = Function::Instruction::Kind::Call;
                call.type = pointer;
                call.result = address;
                call.callee = accessor->second;
                call.span = span;
                append_instruction(build, std::move(call));
            } else address = global_address(build, index, type, span);
            auto designated = type;
            if (type.reference_access) {
                readonly = type.reference_access == 1;
                const auto slot_address = address;
                address = make_value(build, type, span);
                Function::Instruction load{};
                load.kind = Function::Instruction::Kind::Load;
                load.type = type;
                load.result = address;
                // The slot contains the reference's designated address.
                load.arguments = {slot_address};
                load.span = span;
                append_instruction(build, std::move(load));
                designated.reference_access = 0;
                designated.remove_pointers();
            }
            sources.mark(span, variable.name, core::SemanticKind::variable, false,
                sources.declaration_name(definition, variable.name, core::SemanticKind::variable), type_definition(designated));
            return std::optional<LValue>{LValue{address, designated, readonly}};
        }
        if (scope.empty()) break;
        scope.resize(scope.size() - 2);
        separator = scope.rfind("::");
        scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
    }
    return std::optional<LValue>{};
}

core::Result<void> ast_lowerer::promote_program_storage(FunctionBuild& build, LocalBinding& binding,
    usize slot, SourceSpan span, bool thread_local_storage) {
    if (!binding.address)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "program storage requires an address"});
    if (binding.borrowed) {
        auto type = binding.type;
        ++type.pointer_depth;
        type.reference_access = binding.readonly ? 1 : 2;
        program.globals.at(slot) = type;
        const auto target = global_address(build, slot, type, span);
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = type;
        store.arguments = {target, binding.address};
        store.span = span;
        append_instruction(build, std::move(store));
        return {};
    }
    // The existing initialization path constructs directly in the binding's
    // allocation. Change that allocation to a module storage address.
    bool found = false;
    for (auto& block : build.function.blocks) {
        for (auto& instruction : block.instructions) {
            if (instruction.result != binding.address || instruction.kind != Function::Instruction::Kind::Allocate) continue;
            instruction.kind = Function::Instruction::Kind::GlobalAddress;
            instruction.field_index = slot;
            found = true;
        }
    }
    if (!found)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "program storage has no object allocation"});
    program.globals.at(slot) = binding.type;
    binding.borrowed = true;
    binding.destruction_flag = {};

    // Use the C runtime exit stack rather than a fixed destructor list:
    // lazy locals and eager globals can interleave during initialization.
    FunctionBuild cleanup{};
    cleanup.function.name = sources.identifier_table().intern("$program_cleanup");
    cleanup.function.return_type = builtin_type(frontend::Token::Kind::kw_void);
    cleanup.function.program_lifetime_helper = true;
    cleanup.function.span = span;
    cleanup.current_block = add_block(cleanup);
    const auto address = global_address(cleanup, slot, binding.type, span);
    auto destroyed = destroy_object(cleanup, binding.type, address, span);
    if (!destroyed) return destroyed;
    if (cleanup.function.blocks.size() == 1 && cleanup.function.blocks.front().instructions.size() == 1) return {};
    cleanup.function.blocks.at(cleanup.current_block.index()).terminator = {
        .kind = Function::BasicBlock::Terminator::Kind::Return, .span = span};
    cleanup.function.id = Function::ID{static_cast<u32>(program.functions.size() + 1)};
    const auto callee = cleanup.function.id;
    program.functions.push_back(std::move(cleanup.function));
    Function::Instruction registration{};
    registration.kind = Function::Instruction::Kind::RegisterDestruction;
    registration.callee = callee;
    registration.boolean = thread_local_storage;
    registration.span = span;
    append_instruction(build, std::move(registration));
    return {};
}

core::Result<void> ast_lowerer::lower_global_variables() {
    program.globals.resize(context.globals.size());
    program.named_storage.reserve(context.globals.size());
    for (usize index = 0; index < context.globals.size(); ++index) {
        const auto& global = context.globals[index];
        const auto& variable = context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
        const auto& source = sources.get(global.declaration.span.file);
        std::string native_symbol;
        if (!global.foreign_abi.empty()) {
            const std::string name(sources.identifier_table().find(global.name));
            const auto separator = name.rfind("::");
            native_symbol = separator == std::string::npos ? name : name.substr(separator + 2);
        }
        const bool imported = source.imported_library_source;
        program.named_storage.push_back({global.name, imported ? source.library_owner : "",
            source.library_dynamic, native_symbol, global.external});
        if (variable.type) {
            auto type = resolve_type(variable.type, {}, global.declaration.span);
            if (!type) return std::unexpected(type.error());
            program.globals[index] = *type;
        }
        if (!native_symbol.empty() && (program.globals[index] == Type{} || program.globals[index].reference_access))
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, global.declaration.span,
                "foreign storage requires an explicit object type"});
        for (usize previous = 0; previous < index; ++previous) {
            const auto& prior = context.globals[previous];
            const auto& previous_storage = program.named_storage[previous];
            if (prior.name != global.name &&
                (native_symbol.empty() || previous_storage.native_symbol != native_symbol)) continue;
            if (native_symbol.empty() || previous_storage.native_symbol.empty())
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, global.declaration.span, "duplicate global definition"});
            const auto& prior_variable = context.declarations.get<frontend::ast::decl::Variable>(prior.declaration);
            const auto* prior_syntax = type_syntax(prior_variable.type);
            const auto* current_syntax = type_syntax(variable.type);
            const bool prior_readonly = prior_syntax && prior_syntax->qualifier == frontend::Token::Kind::kw_const;
            const bool readonly = current_syntax && current_syntax->qualifier == frontend::Token::Kind::kw_const;
            if (prior.foreign_abi != global.foreign_abi || program.globals[previous] != program.globals[index] ||
                prior_readonly != readonly)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, global.declaration.span,
                    "conflicting foreign variable declarations"});
            const auto& prior_source = sources.get(prior.declaration.span.file);
            if (!prior.external && !prior_source.imported_library_source && !global.external && !imported)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, global.declaration.span,
                    "duplicate foreign variable definition"});
        }
    }
    if (context.globals.empty()) return {};
    // Reserve all accessor IDs before lowering any initializer: an initializer
    // can refer to an explicitly typed TLS declared elsewhere.
    for (usize index = 0; index < context.globals.size(); ++index) {
        const auto& global = context.globals[index];
        const auto& variable = context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
        if (!variable.thread_local_storage) continue;
        program.thread_local_slots.insert(index);
        const auto& named = program.named_storage[index];
        Function accessor{};
        accessor.id = Function::ID{static_cast<u32>(program.functions.size() + 1)};
        accessor.name = global.name;
        accessor.span = global.declaration.span;
        accessor.external = !named.import_library.empty();
        accessor.dynamic_import = named.dynamic_import;
        if (accessor.external) accessor.native_symbol = named.import_library + "::tls::" + std::string(sources.identifier_table().find(global.name));
        else accessor.native_symbol = "$tls::" + std::string(sources.identifier_table().find(global.name));
        accessor.return_type = program.globals[index];
        ++accessor.return_type.pointer_depth;
        accessor.return_type.reference_access = 0;
        program.thread_local_accessors.emplace(index, accessor.id);
        program.functions.push_back(std::move(accessor));
    }
    FunctionBuild startup{};
    startup.function.return_type = builtin_type(frontend::Token::Kind::kw_void);
    startup.ordinary_return_type = startup.function.return_type;
    startup.function.program_lifetime_helper = true;
    startup.current_block = add_block(startup);
    startup.scopes.emplace_back();
    std::vector<usize> order;
    for (usize index = 0; index < context.globals.size(); ++index) order.push_back(index);
    std::stable_sort(order.begin(), order.end(), [&](usize left, usize right) {
        const auto l = context.globals[left].declaration.span;
        const auto r = context.globals[right].declaration.span;
        return l.file == r.file ? l.offset < r.offset : l.file.index() < r.file.index();
    });
    for (auto index : order) {
        const auto& global = context.globals[index];
        const bool imported = !program.named_storage[index].import_library.empty();
        if (global.external || (imported && program.globals[index] != Type{})) continue;
        startup.function.name = global.name;
        startup.owner_class = {};
        if (global.owner) {
            for (const auto& cls : context.declarations.pool<frontend::ast::decl::Class>())
                if (cls.name == global.owner && !cls.incomplete) startup.owner_class = cls.id;
        }
        if (imported) {
            // Rich interfaces preserve syntax, not the inferred type. Lower
            // solely to determine the type; never emit the producer's initializer.
            FunctionBuild inference{};
            inference.function.name = global.name;
            inference.function.return_type = startup.function.return_type;
            inference.ordinary_return_type = startup.ordinary_return_type;
            inference.owner_class = startup.owner_class;
            inference.current_block = add_block(inference);
            inference.scopes.emplace_back();
            auto inferred = lower_statement(inference, global.initializer);
            if (!inferred) return inferred;
            program.globals[index] = inference.scopes.back().back().type;
            if (const auto accessor = program.thread_local_accessors.find(index); accessor != program.thread_local_accessors.end()) {
                auto& signature = program.functions.at(accessor->second.index()).return_type;
                signature = program.globals[index];
                ++signature.pointer_depth;
                signature.reference_access = 0;
            }
            continue;
        }
        if (const auto accessor = program.thread_local_accessors.find(index); accessor != program.thread_local_accessors.end()) {
            FunctionBuild initialize{};
            initialize.function = program.functions.at(accessor->second.index());
            initialize.ordinary_return_type = startup.ordinary_return_type;
            initialize.owner_class = startup.owner_class;
            initialize.current_block = add_block(initialize);
            initialize.scopes.emplace_back();
            const auto span = global.declaration.span;
            const auto bool_type = builtin_type(frontend::Token::Kind::kw_bool);
            const usize guard_slot = program.globals.size();
            program.globals.push_back(bool_type);
            program.thread_local_slots.insert(guard_slot);
            const auto guard = global_address(initialize, guard_slot, bool_type, span);
            const auto test = make_value(initialize, bool_type, span);
            Function::Instruction load{};
            load.kind = Function::Instruction::Kind::Load;
            load.result = test;
            load.type = bool_type;
            load.arguments = {guard};
            load.span = span;
            append_instruction(initialize, std::move(load));
            const auto origin = initialize.current_block;
            initialize.current_block = add_block(initialize);
            const auto first_use = initialize.current_block;
            auto initialized = lower_statement(initialize, global.initializer);
            if (!initialized) return initialized;
            auto promoted = promote_program_storage(initialize, initialize.scopes.back().back(), index, span, true);
            if (!promoted) return promoted;
            set_destruction_flag(initialize, guard, true, span);
            const auto initialized_block = initialize.current_block;
            const auto continuation = add_block(initialize);
            initialize.function.blocks.at(origin.index()).terminator = {
                .kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch, .condition = test,
                .target = continuation, .alternate_target = first_use, .span = span};
            initialize.function.blocks.at(initialized_block.index()).terminator = {
                .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = continuation, .span = span};
            initialize.current_block = continuation;
            const auto address = global_address(initialize, index, program.globals[index], span);
            initialize.function.return_type = initialize.value_types.at(address);
            initialize.function.blocks.at(continuation.index()).terminator = {
                .kind = Function::BasicBlock::Terminator::Kind::Return, .value = address, .span = span};
            program.functions.at(accessor->second.index()) = std::move(initialize.function);
            continue;
        }
        auto initialized = lower_statement(startup, global.initializer);
        if (!initialized) return initialized;
        auto promoted = promote_program_storage(startup, startup.scopes.back().back(), index, global.declaration.span);
        if (!promoted) return promoted;
        startup.scopes.back().clear();
    }
    startup.function.name = sources.identifier_table().intern("$program_startup");
    startup.function.blocks.at(startup.current_block.index()).terminator = {
        .kind = Function::BasicBlock::Terminator::Kind::Return};
    startup.function.id = Function::ID{static_cast<u32>(program.functions.size() + 1)};
    program.startup_functions.push_back(startup.function.id);
    program.functions.push_back(std::move(startup.function));
    return {};
}

core::Result<void> ast_lowerer::lower_shared_variable(FunctionBuild& build,
    const frontend::ast::decl::Variable& variable, SourceSpan span) {
    const auto bool_type = builtin_type(frontend::Token::Kind::kw_bool);
    const usize guard_slot = program.globals.size();
    program.globals.push_back(bool_type);
    if (variable.thread_local_storage) program.thread_local_slots.insert(guard_slot);
    const auto guard = global_address(build, guard_slot, bool_type, span);
    const auto test = make_value(build, bool_type, span);
    Function::Instruction load{};
    load.kind = Function::Instruction::Kind::Load;
    load.result = test;
    load.type = bool_type;
    load.span = span;
    load.arguments = {guard};
    append_instruction(build, std::move(load));
    const auto origin = build.current_block;
    const auto initialize = add_block(build);
    build.current_block = initialize;
    auto initialized = lower_variable(build, variable, span);
    if (!initialized) return initialized;
    auto& binding = build.scopes.back().back();
    const usize slot = program.globals.size();
    program.globals.push_back(binding.type);
    if (variable.thread_local_storage) program.thread_local_slots.insert(slot);
    auto promoted = promote_program_storage(build, binding, slot, span, variable.thread_local_storage);
    if (!promoted) return promoted;
    set_destruction_flag(build, guard, true, span);
    const auto initialized_block = build.current_block;
    const auto continuation = add_block(build);
    build.function.blocks.at(initialized_block.index()).terminator = {
        .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = continuation, .span = span};
    build.function.blocks.at(origin.index()).terminator = {
        .kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch, .condition = test,
        .target = continuation, .alternate_target = initialize, .span = span};
    build.current_block = continuation;
    const auto storage_type = program.globals.at(slot);
    binding.address = global_address(build, slot, storage_type, span);
    if (storage_type.reference_access) {
        const auto designated = make_value(build, storage_type, span);
        Function::Instruction load{};
        load.kind = Function::Instruction::Kind::Load;
        load.type = storage_type;
        load.result = designated;
        load.arguments = {binding.address};
        load.span = span;
        append_instruction(build, std::move(load));
        binding.address = designated;
    }
    binding.value = {};
    return {};
}

} // namespace intermediate
