#pragma once

#include "intermediate/type.hpp"
#include "intermediate/pointer_constant.hpp"
#include <optional>

#include <string>
#include <vector>

namespace intermediate {

struct Function {
    using ID = identifier<Function>;

    struct Parameter {
        Type type;
        IdentifierTable::Symbol name;
        SourceSpan span;
    };

    struct Instruction {
        enum class Kind : u08 { Integer, Boolean, NullPointer, String, ZeroInitialize, SizeOf, AlignOf, Parameter, FunctionAddress, VirtualFunctionAddress, IndirectCall, Call, Binary, Conversion,
                                Allocate, GlobalAddress, RegisterDestruction, Load, Store, FieldAddress, PointerOffset, MakeResult,
                                ResultAlternativeCheck, ResultPayload, FreePayload, Floating };
        enum class ConversionKind : u08 { Identity, NumericPromotion, Explicit };

        Kind kind{Kind::Integer};
        Value::ID result;
        Type type;
        SourceSpan span;
        std::string integer; // Numeric literal spelling for Integer and Floating.
        bool boolean{};
        std::string string_literal;
        usize parameter_index{};
        usize field_index{};
        usize result_alternative_index{};
        Function::ID callee;
        std::vector<Value::ID> arguments;
        frontend::Token::Kind operation{frontend::Token::Kind::none};
        ConversionKind conversion{ConversionKind::Identity};
        Type operand_type;
        std::optional<PointerConstant> pointer_constant;
    };

    struct BasicBlock {
        using ID = identifier<BasicBlock>;

        struct Terminator {
            enum class Kind : u08 { None, Return, Branch, ConditionalBranch, Unreachable, Terminate };

            Kind kind{Kind::None};
            Value::ID value;
            Value::ID condition;
            ID target;
            ID alternate_target;
            SourceSpan span;
        };

        ID id;
        std::vector<Instruction> instructions;
        Terminator terminator;
    };

    // Instruction-boundary source identities, captured only for opt-in O0 debugging.
    struct DebugScope {
        SourceSpan span;
        usize parent{};
        usize begin{};
        usize end{};
    };
    struct DebugBinding {
        IdentifierTable::Symbol name;
        Type type;
        Value::ID address;
        SourceSpan declaration;
        usize scope{};
        usize ordinal{};
        usize parameter{}; // One-based source parameter, zero for locals.
        usize begin{};
        std::optional<usize> end;
        bool excluded{};
    };
    std::vector<DebugScope> debug_scopes;
    std::vector<DebugBinding> debug_bindings;

    ID id;
    frontend::ast::Declaration::ID declaration;
    IdentifierTable::Symbol name;
    Type return_type{};
    std::vector<Parameter> parameters;
    std::vector<BasicBlock> blocks;
    SourceSpan span;
    bool has_return{};
    bool exported{};
    bool external{};
    std::string function_abi;
    std::string native_symbol;
    bool native_extern{};
    bool c_variadic{};
    std::vector<instantiation::TemplateArgument> template_arguments;
    std::vector<instantiation::TemplateArgument> owner_arguments;
    bool readonly_receiver{};
    bool dynamic_import{};
    bool program_lifetime_helper{};
    bool anonymous_lambda{};
    bool meta_inline{};
    bool inline_imported{};
};

} // namespace intermediate
