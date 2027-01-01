#pragma once

#include "core/diagnostic.hpp"
#include "intermediate/program.hpp"
#include "intermediate/object_layout.hpp"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/CallingConv.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/DIBuilder.h>
#include <memory>

#include <string>
#include <stop_token>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <span>

namespace backend {

llvm::CallingConv::ID calling_convention(const llvm::Module& module, std::string_view abi);

// These maps index the immutable LLVM declaration/storage frontier. A
// semantically certified body replay may keep them and replace only those
// function bodies, never re-create class layouts or native signatures.
struct NativeLiteralSlot {
    llvm::GlobalVariable* global{};
    bool symbolic{};
};
using NativeLiteralSlots = std::unordered_map<intermediate::Value::ID, NativeLiteralSlot, intermediate::Value::ID::Hash>;
using NativeFunctionLiterals = std::unordered_map<intermediate::Function::ID, NativeLiteralSlots,
    intermediate::Function::ID::Hash>;

struct RetainedLoweringState {
    std::vector<llvm::GlobalVariable*> storage;
    std::unordered_map<intermediate::PointerConstant, llvm::GlobalVariable*, intermediate::PointerConstant::Hash> pointer_literals;
    std::unordered_map<intermediate::Function::ID, llvm::Function*, intermediate::Function::ID::Hash> functions;
    std::unordered_map<intermediate::Class::ID, llvm::StructType*, intermediate::Class::ID::Hash> classes;
    std::unordered_set<llvm::GlobalVariable*> literal_globals;
    NativeFunctionLiterals literal_slots;
    bool complete_literal_slots = true;
};

struct LoweredBodyReplay {
    std::vector<const llvm::GlobalValue*> dirty;
    usize bodies{};
    bool stable_fragment_inputs{}, verify_whole_module = true;
};

class llvm_lowerer {
public:
    llvm_lowerer(const intermediate::Program& program, llvm::Module& module, llvm::LLVMContext& context,
                 const IdentifierTable& identifiers, RetainedLoweringState* retained = nullptr);

    core::Result<void> lower(std::stop_token stop = {});
    core::Result<intermediate::ObjectLayouts> object_layouts();
    core::Result<LoweredBodyReplay> replay(std::span<const intermediate::Function::ID> dirty,
        std::stop_token stop = {});

private:
    const intermediate::Program& program;
    llvm::Module& module;
    llvm::LLVMContext& context;
    const IdentifierTable& identifiers;
    std::unique_ptr<llvm::DIBuilder> debug_builder;
    std::unordered_map<usize, llvm::DIFile*> debug_files;
    std::unordered_map<usize, std::vector<usize>> debug_lines;
    llvm::DICompileUnit* debug_unit{};
    llvm::DISubprogram* debug_function{};
    std::unordered_map<intermediate::Class::ID, llvm::DICompositeType*, intermediate::Class::ID::Hash> debug_classes;
    std::unordered_map<intermediate::Class::ID, llvm::DICompositeType*, intermediate::Class::ID::Hash> debug_forward_classes;
    std::unordered_map<intermediate::Class::ID, bool, intermediate::Class::ID::Hash> debug_record_shapes;
    bool debug_record_shape(intermediate::Class::ID id);
    llvm::DIType* debug_object_type(intermediate::Type type, bool allow_forward = false);
    llvm::DIType* debug_record_type(intermediate::Type type);
    void initialize_debug();
    void begin_debug_function(const intermediate::Function& function, llvm::Function& generated);
    void debug_location(llvm::IRBuilder<>& builder, SourceSpan span, SourceSpan owner);
    RetainedLoweringState local_state;
    RetainedLoweringState& state;
    const bool retain_literals;
    bool replaying{};
    intermediate::Function::ID current_function;
    NativeFunctionLiterals previous_literals;
    std::unordered_map<llvm::GlobalVariable*, intermediate::PointerConstant> assigned_symbolic;
    std::unordered_set<const llvm::GlobalValue*> literal_changes;
    decltype(RetainedLoweringState::storage)& storage;
    decltype(RetainedLoweringState::pointer_literals)& pointer_literals;
    decltype(RetainedLoweringState::functions)& functions;
    decltype(RetainedLoweringState::classes)& classes;
    std::unordered_map<intermediate::Function::BasicBlock::ID, llvm::BasicBlock*, intermediate::Function::BasicBlock::ID::Hash> blocks;
    std::unordered_map<intermediate::Value::ID, llvm::Value*, intermediate::Value::ID::Hash> values;

    llvm::Type* lower_type(const intermediate::Type& type) const;
    frontend::Token::Kind builtin_kind(const intermediate::Type& type) const noexcept;
    bool is_signed_integer(frontend::Token::Kind type) const noexcept;
    bool is_floating(frontend::Token::Kind type) const noexcept;
    std::string function_name(const intermediate::Function& function) const;
    core::Result<void> declare_classes();
    core::Result<void> lower_classes();
    core::Result<void> declare_functions();
    core::Result<void> lower_function(const intermediate::Function& function);
    llvm::GlobalVariable* reuse_literal(const intermediate::Function::Instruction&, llvm::Constant*, bool symbolic);
    void remember_literal(const intermediate::Function::Instruction&, llvm::GlobalVariable*, bool symbolic);
    bool bind_symbolic(const intermediate::PointerConstant&, llvm::GlobalVariable*);
    core::Result<llvm::Value*> lower_instruction(const intermediate::Function::Instruction& instruction,
                                                 llvm::IRBuilder<>& builder);
};

core::Result<void> lower_to_llvm(const intermediate::Program& program, llvm::Module& module,
                                 llvm::LLVMContext& context, const IdentifierTable& identifiers, std::stop_token stop = {},
                                 RetainedLoweringState* retained = nullptr);

} // namespace backend
