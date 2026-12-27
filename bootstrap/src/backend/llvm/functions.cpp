#include "intermediate/native_symbol.hpp"
#include <set>
#include "backend/llvm/lowering.hpp"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/ConvertUTF.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace backend {

core::Result<void> llvm_lowerer::lower_function(const intermediate::Function& function) {
    llvm::Function* generated = functions.at(function.id);
    if (!generated->empty()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, function.span,
                                           "duplicate definition for a generated function"});
    }

    blocks.clear();
    values.clear();
    for (const intermediate::Function::BasicBlock& block : function.blocks) {
        const std::string name = "block." + std::to_string(block.id.index());
        llvm::BasicBlock* generated_block = llvm::BasicBlock::Create(context, name, generated);
        blocks.emplace(block.id, generated_block);
    }

    // Block IDs are allocated while constructing control flow, not in
    // dominance order (a continuation can be allocated before its inputs).
    // Visit each CFG component in reverse postorder before lowering SSA uses.
    using Block = intermediate::Function::BasicBlock;
    std::vector<const Block*> order;
    std::set<usize> visited;
    for (const auto& root : function.blocks) {
        if (visited.contains(root.id.index())) continue;
        std::vector<std::pair<Block::ID, bool>> pending {{root.id, false}};
        std::vector<const Block*> postorder;
        while (!pending.empty()) {
            const auto [id, expanded] = pending.back();
            pending.pop_back();
            if (!id || id.index() >= function.blocks.size()) continue;
            const auto& block = function.blocks.at(id.index());
            if (expanded) {
                postorder.push_back(&block);
                continue;
            }
            if (!visited.insert(id.index()).second) continue;
            pending.emplace_back(id, true);
            const auto& term = block.terminator;
            if (term.kind == Block::Terminator::Kind::ConditionalBranch)
                pending.emplace_back(term.alternate_target, false);
            if (term.kind == Block::Terminator::Kind::Branch || term.kind == Block::Terminator::Kind::ConditionalBranch)
                pending.emplace_back(term.target, false);
        }
        order.insert(order.end(), postorder.rbegin(), postorder.rend());
    }
    for (const auto* block_pointer : order) {
        const auto& block = *block_pointer;
        llvm::IRBuilder<> builder {blocks.at(block.id)};
        for (const intermediate::Function::Instruction& instruction : block.instructions) {
            auto result = lower_instruction(instruction, builder);
            if (!result) {
                return std::unexpected(result.error());
            }

            if (*result != nullptr && !(*result)->getType()->isVoidTy()) {
                values.emplace(instruction.result, *result);
            }
        }

        const auto& terminator = block.terminator;
        if (terminator.kind == intermediate::Function::BasicBlock::Terminator::Kind::Return) {
            if (function.return_type.pointer_depth == 0 && builtin_kind(function.return_type) == frontend::Token::Kind::kw_void) {
                if (terminator.value) {
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, terminator.span,
                                                       "void function contains a return value"});
                }

                builder.CreateRetVoid();
            } else {
                const auto value = values.find(terminator.value);
                if (value == values.end()) {
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, terminator.span,
                                                       "non-void IR return refers to an undefined value"});
                }

                builder.CreateRet(value->second);
            }

            continue;
        }

        if (terminator.kind == intermediate::Function::BasicBlock::Terminator::Kind::Branch) {
            const auto target = blocks.find(terminator.target);
            if (target == blocks.end()) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, terminator.span,
                                                   "IR branch refers to an undefined block"});
            }

            builder.CreateBr(target->second);
            continue;
        }

        if (terminator.kind == intermediate::Function::BasicBlock::Terminator::Kind::ConditionalBranch) {
            const auto condition = values.find(terminator.condition);
            const auto target = blocks.find(terminator.target);
            const auto alternate = blocks.find(terminator.alternate_target);
            if (condition == values.end() || target == blocks.end() || alternate == blocks.end()) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, terminator.span,
                                                   "IR conditional branch refers to an undefined value or block"});
            }

            if (!condition->second->getType()->isIntegerTy(1)) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, terminator.span,
                                                   "IR conditional branch condition must be boolean"});
            }

            builder.CreateCondBr(condition->second, target->second, alternate->second);
            continue;
        }

        if (terminator.kind == intermediate::Function::BasicBlock::Terminator::Kind::Terminate) {
            auto* trap = llvm::Intrinsic::getOrInsertDeclaration(&module, llvm::Intrinsic::trap);
            builder.CreateCall(trap);
            builder.CreateUnreachable();
            continue;
        }

        if (terminator.kind == intermediate::Function::BasicBlock::Terminator::Kind::Unreachable) {
            builder.CreateUnreachable();
            continue;
        }

        return std::unexpected(core::Error{core::ErrorCode::SemanticError, terminator.span,
                                           "IR basic block has no terminator"});
    }

    if (llvm::verifyFunction(*generated, &llvm::errs())) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, function.span,
                                           "LLVM rejected a generated function"});
    }

    return {};
}

core::Result<void> llvm_lowerer::lower(std::stop_token stop) {
    const auto cancelled = [] {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, "compilation cancelled"});
    };
    if (stop.stop_requested()) return cancelled();
    auto class_declarations = declare_classes();
    if (!class_declarations) {
        return class_declarations;
    }

    if (stop.stop_requested()) return cancelled();
    auto class_bodies = lower_classes();
    if (!class_bodies) {
        return class_bodies;
    }

    for (usize index = 0; index < program.globals.size(); ++index) {
        if (stop.stop_requested()) return cancelled();
        auto* type = lower_type(program.globals[index]);
        if (!type || !type->isSized())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, {}, "invalid program storage type"});
        std::string symbol = "cinnabar.storage." + std::to_string(index);
        bool imported = false, dynamic = false, exported = false;
        if (index < program.named_storage.size()) {
            const auto& named = program.named_storage[index];
            imported = !named.import_library.empty() || named.external;
            dynamic = named.dynamic_import;
            exported = !program.library_name.empty() && !imported;
            if (!named.native_symbol.empty()) {
                symbol = named.native_symbol;
                exported = !imported;
                if (auto* existing = module.getNamedGlobal(symbol)) {
                    if (existing->getValueType() != type || (!imported && existing->hasInitializer()))
                        return std::unexpected(core::Error {core::ErrorCode::SemanticError, {}, "conflicting native storage symbol"});
                    if (!imported) {
                        existing->setInitializer(llvm::Constant::getNullValue(type));
                        existing->setDLLStorageClass(llvm::GlobalValue::DefaultStorageClass);
                    }
                    storage.push_back(existing);
                    continue;
                }
            } else if (imported || exported)
                symbol = (imported ? named.import_library : program.library_name) + "::storage::" + std::string(identifiers.find(named.name));
        }
        // The accessor owns TLS initialization and is the cross-module ABI.
        // Never import or export a raw Windows TLS data symbol.
        if (program.thread_local_accessors.contains(index)) {
            imported = false;
            exported = false;
            dynamic = false;
            symbol = "cinnabar.tls." + std::to_string(index);
        }
        auto* global = new llvm::GlobalVariable(module, type, false,
            imported || exported ? llvm::GlobalValue::ExternalLinkage : llvm::GlobalValue::InternalLinkage,
            imported ? nullptr : llvm::Constant::getNullValue(type), symbol);
        if (llvm::Triple(module.getTargetTriple()).isOSWindows() && imported && dynamic)
            global->setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
        if (program.thread_local_slots.contains(index))
            global->setThreadLocalMode(llvm::GlobalVariable::GeneralDynamicTLSModel);
        storage.push_back(global);
    }

    if (stop.stop_requested()) return cancelled();
    auto declarations = declare_functions();
    if (!declarations) {
        return declarations;
    }

    for (auto id : program.startup_functions)
        llvm::appendToGlobalCtors(module, functions.at(id), 65535);
    for (const intermediate::Function& function : program.functions) {
        if (stop.stop_requested()) return cancelled();
        if (function.external) continue;
        auto lowered = lower_function(function);
        if (!lowered) {
            return lowered;
        }
    }
    return {};
}

core::Result<void> lower_to_llvm(const intermediate::Program& program, llvm::Module& module,
                                 llvm::LLVMContext& context, const IdentifierTable& identifiers, std::stop_token stop) {
    return llvm_lowerer{program, module, context, identifiers}.lower(stop);
}

} // namespace backend
