#pragma once

#include "intermediate/type.hpp"
#include "intermediate/pointer_constant.hpp"
#include <optional>
#include <memory>
#include <initializer_list>
#include <utility>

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
                                ResultAlternativeCheck, ResultPayload, FreePayload, Floating,
                                AbstractMemoryAdd, AbstractMemoryRemove, AbstractFieldRead, AbstractFieldWrite };
        enum class ConversionKind : u08 { Identity, NumericPromotion, Explicit };

        Kind kind{Kind::Integer};
        Value::ID result;
        Type type;
        SourceSpan span;
        std::string integer; // Numeric literal spelling for Integer and Floating.
        // Boolean literal, per-kind flag, or source-coordinate dependence
        // on String and Integer constants emitted by call-site intrinsics.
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
            // Only abstract bodies may attach a diagnostic to unreachable.
            std::optional<std::string> abstract_diagnostic;
        };

        ID id;
        std::vector<Instruction> instructions;
        Terminator terminator;
    };

    // Function-body storage can be retained across immutable semantic
    // revisions. Any mutable access first detaches this particular body;
    // lowering a new definition never writes through a prior snapshot.
    class Blocks {
        using Storage = std::vector<BasicBlock>;
        std::shared_ptr<Storage> body;
        const Storage& read() const noexcept {
            static const Storage empty;
            return body ? *body : empty;
        }
        Storage& write() {
            if (!body) body=std::make_shared<Storage>();
            else if (body.use_count()!=1) body=std::make_shared<Storage>(*body);
            return *body;
        }
    public:
        Blocks() = default;
        Blocks(std::initializer_list<BasicBlock> values) : body(std::make_shared<Storage>(values)) {}
        usize size() const noexcept { return read().size(); }
        bool empty() const noexcept { return read().empty(); }
        bool shares_with(const Blocks& other) const noexcept { return body==other.body; }
        const BasicBlock& at(usize index) const { return read().at(index); }
        BasicBlock& at(usize index) { return write().at(index); }
        const BasicBlock& operator[](usize index) const { return read()[index]; }
        BasicBlock& operator[](usize index) { return write()[index]; }
        const BasicBlock& front() const { return read().front(); }
        BasicBlock& front() { return write().front(); }
        auto begin() const noexcept { return read().begin(); }
        auto end() const noexcept { return read().end(); }
        auto begin() { return write().begin(); }
        auto end() { return write().end(); }
        void push_back(BasicBlock block) { write().push_back(std::move(block)); }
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
        struct Position { BasicBlock::ID block; usize instruction{}; };
        BasicBlock::ID begin_block;
        std::vector<Position> ends;
        Function::ID direct_constructor; // actual successful ordinary local construction
        bool generated_construction{}; // actual completed generated default storage
    };
    std::vector<DebugScope> debug_scopes;
    std::vector<DebugBinding> debug_bindings;

    // Proof-only source lifetime endpoints. They are indexed by IR position
    // and never emitted as runtime guards or instructions.
    struct LifetimeEnd {
        BasicBlock::ID block;
        usize before_instruction{};
        Value::ID address;
        SourceSpan span{};
        enum class Kind : u08 { Scope, Unsupported, DirectRelinquish, IndirectRelinquish, Discard, Abandon, MemberRelinquish, MemberEnd, CheckDestroy, DestroyMember, ConditionalScope, SumPayloadRelinquish, SumPayloadEnd, ReplaceMember, ReplaceLocal, TransferTemporary };
        Kind kind{Kind::Scope};
        usize member_index{}; // semantic field/element slot for ordinary destruction
        Value::ID relocation_destination{}; // actual generated sum/temporary transfer destination or assignment-only lexical replacement designation
    };
    std::vector<LifetimeEnd> lifetime_ends;

    // Placement begins/ends a typed lifetime; a count denotes a contiguous
    // range of elements. Metadata only, never a native initialization loop.
    struct LifetimeTransition {
        BasicBlock::ID block;
        usize before_instruction{};
        Value::ID address;
        Value::ID count;
        Type type;
        SourceSpan span;
        bool begin{};
    };
    std::vector<LifetimeTransition> lifetime_transitions;

    ID id;
    frontend::ast::Declaration::ID declaration;
    IdentifierTable::Symbol name;
    Type return_type{};
    std::vector<Parameter> parameters;
    Blocks blocks;
    SourceSpan span;
    bool has_return{};
    bool exported{};
    bool external{};
    bool abstract_contract{}; // blocks are proof-only when external is true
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
    // The declared function or owner has template parameters; its rich CBI
    // retains source rather than assigning a native instance symbol.
    bool source_replayed_template{};
    bool source_replayed_atomic_fence{}; // pure Cinnabar wrapper replayed in each source consumer
    bool source_defer_candidate{}; // optional independent source inference, not an ABI decision
    bool source_standalone_contracts_allowed{}; // exact conservative CBI publication gate; byte contracts have their own gate
    bool source_private_abi_callback{}; // compiler-owned internal source-only ABI, actual retained address use requires proof
    bool source_private_tls_accessor{}; // compiler-owned source-only per-thread initialization; actual-call root only
    bool source_replayed_caller_requirements{}; // source-only caller-bound lifetime closure; never link an archived body
};

} // namespace intermediate
