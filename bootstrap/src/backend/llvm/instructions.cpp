#include "frontend/narrow_string.hpp"
#include "core/integer_literal.hpp"
#include "core/intrinsic.hpp"
#include "intermediate/native_symbol.hpp"
#include <set>
#include <algorithm>
#include "backend/llvm/lowering.hpp"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/ConvertUTF.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Verifier.h>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace backend {

// A retained symbolic pointer map must be injective in the current
// semantic identities. Rebased source offsets can change these identities;
// retaining the previous map verbatim could accidentally alias a different
// source literal that moved into the old coordinate.
bool llvm_lowerer::bind_symbolic(const intermediate::PointerConstant& literal, llvm::GlobalVariable* global) {
    auto existing = pointer_literals.find(literal);
    if (existing != pointer_literals.end()) return existing->second == global;
    auto reverse = assigned_symbolic.find(global);
    if (reverse != assigned_symbolic.end() && reverse->second != literal) return false;
    pointer_literals.emplace(literal, global);
    assigned_symbolic.emplace(global, literal);
    return true;
}

void llvm_lowerer::remember_literal(const intermediate::Function::Instruction& op,
    llvm::GlobalVariable* global, bool symbolic) {
    if (!retain_literals) return;
    state.literal_globals.insert(global);
    if (!current_function || !op.result ||
        !state.literal_slots[current_function].emplace(op.result, NativeLiteralSlot{global, symbolic}).second)
        state.complete_literal_slots = false;
}

llvm::GlobalVariable* llvm_lowerer::reuse_literal(const intermediate::Function::Instruction& op,
    llvm::Constant* initializer, bool symbolic) {
    if (!replaying) return nullptr;
    auto function = previous_literals.find(current_function);
    if (function == previous_literals.end()) return nullptr;
    auto slot = function->second.find(op.result);
    if (slot == function->second.end() || slot->second.symbolic != symbolic) return nullptr;
    auto* global = slot->second.global;
    if (!state.literal_globals.contains(global) || !global->hasInitializer() ||
        global->getValueType() != initializer->getType() ||
        (symbolic && assigned_symbolic.contains(global))) return nullptr;
    if (global->getInitializer() != initializer) {
        // Changing private literal bytes in place preserves the symbol
        // identity and prototype of same-sized string edits. The old
        // function bodies have already been removed, so a remaining use
        // belongs to another identity and forbids modifying this object.
        global->removeDeadConstantUsers();
        if (!global->use_empty()) return nullptr;
        global->setInitializer(initializer);
        literal_changes.insert(global);
    }
    return global;
}

core::Result<llvm::Value*> llvm_lowerer::lower_instruction(const intermediate::Function::Instruction& instruction,
                                                           llvm::IRBuilder<>& builder) {
    if (instruction.kind == intermediate::Function::Instruction::Kind::AbstractMemoryAdd ||
        instruction.kind == intermediate::Function::Instruction::Kind::AbstractMemoryRemove ||
        instruction.kind == intermediate::Function::Instruction::Kind::AbstractFieldRead ||
        instruction.kind == intermediate::Function::Instruction::Kind::AbstractFieldWrite)
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, instruction.span,
            "proof-only abstract state effect reached native lowering"});
    if (instruction.kind == intermediate::Function::Instruction::Kind::SizeOf ||
        instruction.kind == intermediate::Function::Instruction::Kind::AlignOf) {
        auto* measured = lower_type(instruction.operand_type);
        auto* result = lower_type(instruction.type);
        if (!measured || !measured->isSized() || !result || !result->isIntegerTy())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "cannot measure this object type"});
        const auto& layout = module.getDataLayout();
        const auto amount = instruction.kind == intermediate::Function::Instruction::Kind::SizeOf
            ? layout.getTypeAllocSize(measured).getFixedValue() : layout.getABITypeAlign(measured).value();
        return llvm::ConstantInt::get(result, amount);
    }
    if (instruction.kind == intermediate::Function::Instruction::Kind::Integer) {
        llvm::Type* type = lower_type(instruction.type);
        if (type == nullptr || !type->isIntegerTy()) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, instruction.span,
                                               "integer literals currently require an integer result type"});
        }

        const unsigned width = llvm::cast<llvm::IntegerType>(type)->getBitWidth();
        auto digits = instruction.integer;
        const auto radix = core::normalize_integer_digits(digits);
        const bool negative = !digits.empty() && digits.front() == '-';
        if (negative || (!digits.empty() && digits.front() == '+')) digits.erase(0, 1);
        llvm::APInt magnitude;
        if (digits.empty() || llvm::StringRef(digits).getAsInteger(radix, magnitude) || magnitude.getActiveBits() > width)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span, "invalid or out-of-range integer literal"});
        auto value = magnitude.zextOrTrunc(width);
        if (negative) value = -value;
        return llvm::ConstantInt::get(context, value);
    }
    if (instruction.kind == intermediate::Function::Instruction::Kind::Floating) {
        auto* type = lower_type(instruction.type);
        if (!type || !type->isFloatingPointTy()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "floating literal requires a floating-point result type"});
        }
        return llvm::ConstantFP::get(type, llvm::StringRef{instruction.integer});
    }
    if (instruction.kind == intermediate::Function::Instruction::Kind::Boolean) {
        llvm::Type* type = lower_type(instruction.type);
        if (type == nullptr || !type->isIntegerTy(1)) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "boolean literal requires the bool type"});
        }

        return llvm::ConstantInt::get(type, instruction.boolean ? 1 : 0);
    }
    if (instruction.kind == intermediate::Function::Instruction::Kind::NullPointer) {
        llvm::Type* type = lower_type(instruction.type);
        if (type == nullptr || !type->isPointerTy()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "nullptr requires a pointer IR type"});
        }

        return llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(type));
    }
    if (instruction.kind == intermediate::Function::Instruction::Kind::ZeroInitialize) {
        llvm::Type* type = lower_type(instruction.type);
        if (type == nullptr || type->isVoidTy() || type->isFunctionTy()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR zero initialization has an invalid value type"});
        }
        return llvm::Constant::getNullValue(type);
    }
    if (instruction.kind == intermediate::Function::Instruction::Kind::String) {
        if (instruction.pointer_constant) {
            const auto& literal = *instruction.pointer_constant;
            if (auto found = pointer_literals.find(literal); found != pointer_literals.end()) {
                remember_literal(instruction, found->second, true);
                return found->second;
            }
            auto* initializer = llvm::ConstantDataArray::getString(context, literal.code_units, true);
            auto* object = reuse_literal(instruction, initializer, true);
            if (!object) {
                object = builder.CreateGlobalString(literal.code_units, "constant.string", 0, &module);
                if (replaying) literal_changes.insert(object);
            }
            if (replaying) {
                if (!bind_symbolic(literal, object))
                    return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, instruction.span,
                        "could not preserve symbolic literal identity"});
            } else {
                pointer_literals.emplace(literal, object);
            }
            remember_literal(instruction, object, true);
            return object;
        }
        const std::string_view spelling = instruction.string_literal;
        // Ordinary, raw and multiline narrow strings share the same decoder
        // as symbolic template arguments. Only the other encodings use the
        // existing wide-literal path, never a failed narrow decoding.
        const auto encoding = frontend::string_literal_encoding(spelling);
        std::string value;
        if (encoding == frontend::StringLiteralEncoding::narrow) {
            auto decoded = frontend::decode_narrow_string(spelling);
            if (!decoded)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                    "invalid narrow string literal code-unit encoding"});
            value = std::move(*decoded);
        } else if (encoding == frontend::StringLiteralEncoding::wide) {
            value = decode_string_literal(spelling);
        } else {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                "invalid string literal encoding prefix"});
        }
        if (builtin_kind(instruction.type) == frontend::Token::Kind::kw_wchar) {
            llvm::SmallVector<llvm::UTF16, 32> utf16;
            if (!llvm::convertUTF8ToUTF16String(value, utf16))
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span, "invalid UTF-8 string literal"});
            utf16.push_back(0);
            auto* data = llvm::ConstantDataArray::get(context, llvm::ArrayRef<llvm::UTF16>(utf16));
            auto* global = reuse_literal(instruction, data, false);
            if (!global) {
                global = new llvm::GlobalVariable(module, data->getType(), true,
                    llvm::GlobalValue::PrivateLinkage, data, "wstring");
                global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
                if (replaying) literal_changes.insert(global);
            }
            remember_literal(instruction, global, false);
            return global;
        }
        auto* initializer = llvm::ConstantDataArray::getString(context, value, true);
        auto* global = reuse_literal(instruction, initializer, false);
        if (!global) {
            global = builder.CreateGlobalString(value, "string", 0, &module);
            if (replaying) literal_changes.insert(global);
        }
        remember_literal(instruction, global, false);
        return global;
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::Parameter) {
        llvm::Function* parent = builder.GetInsertBlock()->getParent();
        if (instruction.parameter_index >= parent->arg_size()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR parameter index is outside the function signature"});
        }

        auto argument = parent->arg_begin();
        std::advance(argument, static_cast<std::ptrdiff_t>(instruction.parameter_index));
        return &*argument;
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::Load) {
        if (instruction.arguments.size() != 1) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR load instruction requires one pointer operand"});
        }

        const auto address = values.find(instruction.arguments.front());
        llvm::Type* type = lower_type(instruction.type);
        if (address == values.end() || type == nullptr || !address->second->getType()->isPointerTy()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR load instruction has an invalid pointer or result type"});
        }

        return builder.CreateLoad(type, address->second, "load");
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::GlobalAddress) {
        auto* global = storage.at(instruction.field_index);
        if (!global) return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span, "unknown program storage slot"});
        return global;
    }
    if (instruction.kind == intermediate::Function::Instruction::Kind::RegisterDestruction) {
        auto* cleanup = functions.at(instruction.callee);
        auto* ptr = builder.getPtrTy();
        if (instruction.boolean && llvm::Triple(module.getTargetTriple()).isOSLinux()) {
            // The Linux ELF runtime registers a void(void*) callback and associates
            // it with a DSO. The cleanup itself has a void() signature and resolves
            // its TLS storage in the exiting thread. Adapt that signature explicitly;
            // the DSO handle also keeps a dynamically loaded library alive until its
            // pending TLS destructors have run.
            auto* adapter_type = llvm::FunctionType::get(builder.getVoidTy(), {ptr}, false);
            auto* adapter = module.getFunction("$tls.cleanup");
            if (!adapter) {
                adapter = llvm::Function::Create(adapter_type,
                    llvm::GlobalValue::InternalLinkage, "$tls.cleanup", module);
                auto* entry = llvm::BasicBlock::Create(context, "entry", adapter);
                llvm::IRBuilder<> callback(entry);
                callback.CreateCall(llvm::FunctionType::get(builder.getVoidTy(), false),
                    adapter->getArg(0));
                callback.CreateRetVoid();
            }

            // crtbegin defines this hidden, per-linked-image ELF symbol. Pass its
            // address, not its contents, to the runtime (the Itanium C++ ABI uses
            // the same identity for TLS destructors).
            auto* dso = module.getNamedGlobal("__dso_handle");
            if (!dso) {
                dso = new llvm::GlobalVariable(module, builder.getInt8Ty(), false,
                    llvm::GlobalValue::ExternalLinkage, nullptr, "__dso_handle");
                dso->setVisibility(llvm::GlobalValue::HiddenVisibility);
            }
            auto* signature = llvm::FunctionType::get(builder.getInt32Ty(),
                {ptr, ptr, ptr}, false);
            auto registration = module.getOrInsertFunction("__cxa_thread_atexit_impl", signature);
            auto* status = builder.CreateCall(registration, {adapter, cleanup, dso});
            auto* parent = builder.GetInsertBlock()->getParent();
            auto* failed = llvm::BasicBlock::Create(context, "tls.cleanup.failed", parent);
            auto* ready = llvm::BasicBlock::Create(context, "tls.cleanup.ready", parent);
            builder.CreateCondBr(builder.CreateICmpNE(status, builder.getInt32(0)), failed, ready);
            builder.SetInsertPoint(failed);
            auto abort = module.getOrInsertFunction("abort",
                llvm::FunctionType::get(builder.getVoidTy(), false));
            builder.CreateCall(abort);
            builder.CreateUnreachable();
            builder.SetInsertPoint(ready);
        } else {
            auto* signature = llvm::FunctionType::get(builder.getInt32Ty(), {ptr}, false);
            // The Windows CRT keeps a separate LIFO destructor list for each thread.
            auto registration = module.getOrInsertFunction(instruction.boolean ? "__tlregdtor" : "atexit", signature);
            builder.CreateCall(registration, {cleanup});
        }
        return static_cast<llvm::Value*>(nullptr);
    }
    if (instruction.kind == intermediate::Function::Instruction::Kind::Allocate) {
        llvm::Type* type = lower_type(instruction.operand_type);
        if (type == nullptr) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR allocation has an invalid element type"});
        }

        if (instruction.boolean) {
            // Raised class payloads outlive the raising stack frame.
            const auto& layout = module.getDataLayout();
            auto* size_type = layout.getIntPtrType(context);
            auto* pointer = llvm::PointerType::getUnqual(context);
            auto malloc = module.getOrInsertFunction("malloc",
                llvm::FunctionType::get(pointer, {size_type}, false));
            auto* size = llvm::ConstantInt::get(size_type, std::max<u64>(1, layout.getTypeAllocSize(type).getFixedValue()));
            auto* address = builder.CreateCall(malloc, {size}, "failure.storage");
            auto* parent = builder.GetInsertBlock()->getParent();
            auto* failed = llvm::BasicBlock::Create(context, "failure.oom", parent);
            auto* ready = llvm::BasicBlock::Create(context, "failure.ready", parent);
            builder.CreateCondBr(builder.CreateIsNull(address), failed, ready);
            builder.SetInsertPoint(failed);
            auto abort = module.getOrInsertFunction("abort", llvm::FunctionType::get(builder.getVoidTy(), false));
            builder.CreateCall(abort);
            builder.CreateUnreachable();
            builder.SetInsertPoint(ready);
            return address;
        }
        // Every ordinary allocation has a compile-time size. Reserve its
        // backing storage once per invocation, even inside a loop. The
        // construction, use and destruction instructions stay in their
        // original blocks; distinct allocation sites retain distinct storage.
        auto& entry = builder.GetInsertBlock()->getParent()->getEntryBlock();
        llvm::IRBuilder<> allocation_builder(&entry, entry.getFirstInsertionPt());
        return allocation_builder.CreateAlloca(type, nullptr, "local");
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::FreePayload) {
        auto* pointer = llvm::PointerType::getUnqual(context);
        auto free = module.getOrInsertFunction("free",
            llvm::FunctionType::get(builder.getVoidTy(), {pointer}, false));
        builder.CreateCall(free, {values.at(instruction.arguments.at(0))});
        return static_cast<llvm::Value*>(nullptr);
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::FieldAddress) {
        if (instruction.arguments.size() != 1) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR field address requires one object pointer"});
        }

        const auto object = values.find(instruction.arguments.front());
        llvm::Type* object_type = lower_type(instruction.operand_type);
        if (object != values.end() && object_type && object_type->isArrayTy() && object->second->getType()->isPointerTy()) {
            return builder.CreateGEP(object_type, object->second,
                {builder.getInt32(0), builder.getInt64(instruction.field_index)}, "element.address");
        }
        if (object == values.end() || object_type == nullptr || !object_type->isStructTy() ||
            !object->second->getType()->isPointerTy()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR field address has an invalid object or class type"});
        }
        if (const auto* definition = program.find(instruction.operand_type.class_type); definition && definition->untagged_union)
            return object->second;
        return builder.CreateStructGEP(object_type, object->second,
            static_cast<unsigned>(instruction.field_index), "field.address");
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::PointerOffset) {
        if (instruction.arguments.size() != 2) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR pointer offset requires a pointer and an integer index"});
        }

        const auto pointer = values.find(instruction.arguments[0]);
        const auto index = values.find(instruction.arguments[1]);
        llvm::Type* element_type = lower_type(instruction.operand_type);
        if (pointer == values.end() || index == values.end() || element_type == nullptr ||
            !pointer->second->getType()->isPointerTy() || !index->second->getType()->isIntegerTy()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR pointer offset has an invalid pointer, index, or element type"});
        }
        auto* displacement=index->second;
        if (instruction.operation==frontend::Token::Kind::punc_minus) {
            // Negate at the target pointer index width, not at a narrow
            // source integer width. The proof checks representability and
            // the actual signed mathematical byte displacement first.
            const auto& layout=module.getDataLayout();
            const auto address_space=pointer->second->getType()->getPointerAddressSpace();
            if (layout.getIndexSizeInBits(address_space)!=program.target_layout.pointer_size*8 ||
                layout.getPointerSizeInBits(address_space)!=program.target_layout.pointer_size*8)
                return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature,instruction.span,
                    "pointer retreat target index width differs from its verified pointer displacement width"});
            auto* index_type=llvm::IntegerType::get(context,layout.getIndexSizeInBits(address_space));
            displacement=builder.CreateIntCast(displacement,index_type,instruction.boolean,"retreat.index");
            displacement=builder.CreateNeg(displacement,"retreat.displacement");
        }
        return builder.CreateGEP(element_type, pointer->second, displacement, "element.address");
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::MakeResult) {
        const auto definition = program.find(instruction.type.class_type);
        llvm::Type* result_type = lower_type(instruction.type);
        if (definition == nullptr || !definition->result_type || result_type == nullptr ||
            instruction.result_alternative_index >= definition->result_alternatives.size()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR result construction has an invalid alternative"});
        }

        llvm::Value* result = llvm::UndefValue::get(result_type);
        llvm::Value* tag = llvm::ConstantInt::get(llvm::Type::getInt32Ty(context),
            instruction.result_alternative_index);
        result = builder.CreateInsertValue(result, tag, 0, "result.tag");
        if (!instruction.arguments.empty()) {
            if (instruction.arguments.size() != 1) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                                   "IR result construction requires at most one payload"});
            }

            const auto payload = values.find(instruction.arguments.front());
            if (payload == values.end()) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                                   "IR result construction refers to an undefined payload"});
            }
            result = builder.CreateInsertValue(result, payload->second,
                instruction.result_alternative_index + 1, "result.payload");
        }
        return result;
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::ResultAlternativeCheck) {
        if (instruction.arguments.size() != 1) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR result alternative check requires one result value"});
        }

        const auto value = values.find(instruction.arguments.front());
        const auto definition = program.find(instruction.operand_type.class_type);
        if (value == values.end() || definition == nullptr || !definition->result_type ||
            !value->second->getType()->isStructTy() ||
            instruction.result_alternative_index >= definition->result_alternatives.size()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR result alternative check has invalid operands"});
        }

        llvm::Value* tag = builder.CreateExtractValue(value->second, 0, "result.tag");
        llvm::Value* expected = llvm::ConstantInt::get(tag->getType(), instruction.result_alternative_index);
        return builder.CreateICmpEQ(tag, expected, "result.matches");
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::ResultPayload) {
        if (instruction.arguments.size() != 1) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR result payload extraction requires one result value"});
        }

        const auto value = values.find(instruction.arguments.front());
        const auto definition = program.find(instruction.operand_type.class_type);
        if (value == values.end() || definition == nullptr || !definition->result_type ||
            instruction.result_alternative_index >= definition->result_alternatives.size()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR result payload extraction has invalid operands"});
        }

        return builder.CreateExtractValue(value->second,
            static_cast<unsigned>(instruction.result_alternative_index + 1), "result.payload");
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::Store) {
        if (instruction.arguments.size() != 2) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR store instruction requires an address and a value"});
        }

        const auto address = values.find(instruction.arguments[0]);
        const auto value = values.find(instruction.arguments[1]);
        if (address == values.end() || value == values.end() || !address->second->getType()->isPointerTy()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR store instruction has an invalid address or value"});
        }

        builder.CreateStore(value->second, address->second);
        return static_cast<llvm::Value*>(nullptr);
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::Binary) {
        if (instruction.arguments.size() != 2) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR binary instruction requires two operands"});
        }

        const auto left = values.find(instruction.arguments[0]);
        const auto right = values.find(instruction.arguments[1]);
        if (left == values.end() || right == values.end()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR binary instruction refers to an undefined operand"});
        }

        const bool floating = is_floating(builtin_kind(instruction.operand_type));
        const bool signed_integer = is_signed_integer(builtin_kind(instruction.operand_type));
        const auto operation = instruction.operation;
        if (operation == frontend::Token::Kind::punc_plus) {
            return floating ? builder.CreateFAdd(left->second, right->second, "add") : builder.CreateAdd(left->second, right->second, "add", false, signed_integer);
        }

        if (operation == frontend::Token::Kind::punc_minus && instruction.operand_type.pointer_depth) {
            auto element = instruction.operand_type;
            --element.pointer_depth;
            auto* element_type = lower_type(element);
            auto* result_type = lower_type(instruction.type);
            if (!element_type || !result_type || !element_type->isSized())
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, instruction.span, "invalid pointer difference element type"});
            auto* difference = builder.CreatePtrDiff(element_type, left->second, right->second, "pointer.difference");
            return builder.CreateIntCast(difference, result_type, true);
        }
        if (operation == frontend::Token::Kind::punc_minus) {
            return floating ? builder.CreateFSub(left->second, right->second, "sub") : builder.CreateSub(left->second, right->second, "sub", false, signed_integer);
        }

        if (operation == frontend::Token::Kind::punc_star) {
            return floating ? builder.CreateFMul(left->second, right->second, "mul") : builder.CreateMul(left->second, right->second, "mul", false, signed_integer);
        }

        if (operation == frontend::Token::Kind::punc_slash) {
            if (floating) {
                return builder.CreateFDiv(left->second, right->second, "div");
            }

            return signed_integer ? builder.CreateSDiv(left->second, right->second, "div")
                                  : builder.CreateUDiv(left->second, right->second, "div");
        }

        if (operation == frontend::Token::Kind::punc_percent) {
            return signed_integer ? builder.CreateSRem(left->second, right->second, "rem")
                                  : builder.CreateURem(left->second, right->second, "rem");
        }

        if (operation == frontend::Token::Kind::punc_ampersand) {
            return builder.CreateAnd(left->second, right->second, "and");
        }

        if (operation == frontend::Token::Kind::punc_pipe) {
            return builder.CreateOr(left->second, right->second, "or");
        }

        if (operation == frontend::Token::Kind::punc_caret) {
            return builder.CreateXor(left->second, right->second, "xor");
        }

        if (operation == frontend::Token::Kind::punc_lchevron_lchevron) {
            auto* count = builder.CreateZExtOrTrunc(right->second, left->second->getType());
            return builder.CreateShl(left->second, count, "shl");
        }

        if (operation == frontend::Token::Kind::punc_rchevron_rchevron) {
            auto* count = builder.CreateZExtOrTrunc(right->second, left->second->getType());
            return signed_integer ? builder.CreateAShr(left->second, count, "shr")
                                  : builder.CreateLShr(left->second, count, "shr");
        }

        if (operation == frontend::Token::Kind::punc_ampersandampersand) {
            return builder.CreateAnd(left->second, right->second, "and");
        }

        if (operation == frontend::Token::Kind::punc_pipepipe) {
            return builder.CreateOr(left->second, right->second, "or");
        }

        if (floating) {
            if (operation == frontend::Token::Kind::punc_equalequal) {
                return builder.CreateFCmpOEQ(left->second, right->second, "eq");
            }

            if (operation == frontend::Token::Kind::punc_exclamationequal) {
                return builder.CreateFCmpUNE(left->second, right->second, "ne");
            }

            if (operation == frontend::Token::Kind::punc_lchevron) {
                return builder.CreateFCmpOLT(left->second, right->second, "lt");
            }

            if (operation == frontend::Token::Kind::punc_lchevron_equal) {
                return builder.CreateFCmpOLE(left->second, right->second, "le");
            }

            if (operation == frontend::Token::Kind::punc_rchevron) {
                return builder.CreateFCmpOGT(left->second, right->second, "gt");
            }

            if (operation == frontend::Token::Kind::punc_rchevron_equal) {
                return builder.CreateFCmpOGE(left->second, right->second, "ge");
            }
        } else {
            if (operation == frontend::Token::Kind::punc_equalequal) {
                return builder.CreateICmpEQ(left->second, right->second, "eq");
            }

            if (operation == frontend::Token::Kind::punc_exclamationequal) {
                return builder.CreateICmpNE(left->second, right->second, "ne");
            }

            if (operation == frontend::Token::Kind::punc_lchevron) {
                return signed_integer ? builder.CreateICmpSLT(left->second, right->second, "lt")
                                      : builder.CreateICmpULT(left->second, right->second, "lt");
            }

            if (operation == frontend::Token::Kind::punc_lchevron_equal) {
                return signed_integer ? builder.CreateICmpSLE(left->second, right->second, "le")
                                      : builder.CreateICmpULE(left->second, right->second, "le");
            }

            if (operation == frontend::Token::Kind::punc_rchevron) {
                return signed_integer ? builder.CreateICmpSGT(left->second, right->second, "gt")
                                      : builder.CreateICmpUGT(left->second, right->second, "gt");
            }

            if (operation == frontend::Token::Kind::punc_rchevron_equal) {
                return signed_integer ? builder.CreateICmpSGE(left->second, right->second, "ge")
                                      : builder.CreateICmpUGE(left->second, right->second, "ge");
            }
        }

        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, instruction.span,
                                           "LLVM lowering does not support this binary operator"});
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::Conversion) {
        if (instruction.arguments.size() != 1) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR conversion instruction requires one operand"});
        }

        const auto operand = values.find(instruction.arguments.front());
        if (operand == values.end()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR conversion refers to an undefined operand"});
        }

        llvm::Type* source = lower_type(instruction.operand_type);
        llvm::Type* target = lower_type(instruction.type);
        if (source == nullptr || target == nullptr) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, instruction.span,
                                               "LLVM cannot represent this conversion"});
        }

        if (target->isIntegerTy(1) && (source->isIntegerTy() || source->isPointerTy())) {
            return builder.CreateICmpNE(operand->second, llvm::Constant::getNullValue(source), "truth");
        }

        if (source == target) {
            return operand->second;
        }

        // The native target's pointer width determines the integer address representation.
        // Narrow signed inputs are sign extended; pointer-to-integer casts zero extend or
        // truncate the address bits. No lifetime or object provenance is established here.
        if (source->isIntegerTy() && target->isPointerTy()) {
            auto* address_type = module.getDataLayout().getIntPtrType(context);
            auto* address = builder.CreateIntCast(operand->second, address_type,
                is_signed_integer(builtin_kind(instruction.operand_type)), "address.bits");
            return builder.CreateIntToPtr(address, target, "address.pointer");
        }

        if (source->isPointerTy() && target->isIntegerTy()) {
            return builder.CreatePtrToInt(operand->second, target, "address.integer");
        }

        if (source->isIntegerTy() && target->isIntegerTy()) {
            return builder.CreateIntCast(operand->second, target, is_signed_integer(builtin_kind(instruction.operand_type)), "cast");
        }

        if (source->isIntegerTy() && target->isFloatingPointTy()) {
            return is_signed_integer(builtin_kind(instruction.operand_type))
                ? builder.CreateSIToFP(operand->second, target, "cast") : builder.CreateUIToFP(operand->second, target, "cast");
        }

        if (source->isFloatingPointTy() && target->isIntegerTy()) {
            return is_signed_integer(builtin_kind(instruction.type))
                ? builder.CreateFPToSI(operand->second, target, "cast") : builder.CreateFPToUI(operand->second, target, "cast");
        }

        if (source->isFloatingPointTy() && target->isFloatingPointTy()) {
            return builder.CreateFPCast(operand->second, target, "cast");
        }

        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, instruction.span,
                                           "LLVM cannot lower this conversion category"});
    }

    if (instruction.kind == intermediate::Function::Instruction::Kind::VirtualFunctionAddress) {
        const auto* complete = program.find(instruction.operand_type.class_type);
        const auto callee = functions.find(instruction.callee);
        if (!complete || instruction.field_index >= complete->virtual_slots.size() || callee == functions.end())
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, instruction.span, "invalid virtual function address"});
        const auto& slot = complete->virtual_slots[instruction.field_index];
        const auto* interface_definition = program.find(slot.signature.class_type);
        if (!interface_definition || !interface_definition->function_signature || interface_definition->signature_types.size() < 2 || slot.path.empty())
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, instruction.span, "invalid virtual function interface"});
        const auto& layout = module.getDataLayout();
        const auto offset_of = [&](intermediate::Class::ID root, const std::vector<usize>& path, usize count) -> std::optional<u64> {
            u64 offset = 0;
            for (usize i = 0; i < count; ++i) {
                const auto* definition = program.find(root);
                const auto structure = classes.find(root);
                const auto index = path[i];
                if (!definition || structure == classes.end() || index >= definition->fields.size() ||
                    !definition->fields[index].base || index >= structure->second->getNumElements())
                    return std::nullopt;
                offset += layout.getStructLayout(structure->second)->getElementOffset(static_cast<unsigned>(index));
                root = definition->fields[index].type.class_type;
            }
            return offset;
        };
        // The last component of the slot path locates the function-pointer field,
        // not the static receiver. The other paths describe actual subobjects.
        const auto static_offset = offset_of(complete->id, slot.path, slot.path.size() - 1);
        const auto implementation_offset = offset_of(complete->id, slot.implementation_path, slot.implementation_path.size());
        const auto& implementation = program.functions.at(instruction.callee.index());
        const auto result_offset = offset_of(implementation.return_type.class_type, slot.result_path, slot.result_path.size());
        if (!static_offset || !implementation_offset || !result_offset)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, instruction.span, "invalid virtual subobject adjustment"});
        std::vector<llvm::Type*> parameters;
        for (usize i = 1; i < interface_definition->signature_types.size(); ++i)
            parameters.push_back(lower_type(interface_definition->signature_types[i]));
        auto* signature = llvm::FunctionType::get(lower_type(interface_definition->signature_types.front()), parameters, false);
        if (signature != callee->second->getFunctionType())
            return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, instruction.span,
                "virtual override requires incompatible ABI transport adaptation"});
        const auto convention = calling_convention(module, interface_definition->function_abi);
        if (*static_offset == *implementation_offset && *result_offset == 0 &&
            convention == callee->second->getCallingConv())
            return callee->second;

        // A slot contains a thunk for its static interface. Its adjustment is
        // specific to the complete object and base path, not merely the method.
        const auto name = "$virtual.thunk." + std::to_string(complete->id.index()) + "." + std::to_string(instruction.field_index);
        if (auto* existing = module.getFunction(name)) return existing;
        auto* thunk = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage, name, module);
        thunk->setCallingConv(convention);
        auto* entry = llvm::BasicBlock::Create(context, "entry", thunk);
        llvm::IRBuilder<> adjusted(entry);
        std::vector<llvm::Value*> arguments;
        for (auto& argument : thunk->args()) arguments.push_back(&argument);
        if (*static_offset != *implementation_offset)
            arguments.front() = adjusted.CreateGEP(adjusted.getInt8Ty(), arguments.front(),
                adjusted.getInt64(*implementation_offset - *static_offset), "receiver.adjusted");
        auto* call = adjusted.CreateCall(callee->second, arguments);
        call->setCallingConv(callee->second->getCallingConv());
        if (signature->getReturnType()->isVoidTy()) {
            adjusted.CreateRetVoid();
        } else {
            llvm::Value* result = call;
            if (*result_offset != 0) {
                auto* address = adjusted.CreateGEP(adjusted.getInt8Ty(), result, adjusted.getInt64(*result_offset), "result.adjusted");
                // Covariant pointer returns preserve nullptr; references cannot
                // validly be null, and use the same representation adjustment.
                result = adjusted.CreateSelect(adjusted.CreateIsNull(result), result, address);
            }
            adjusted.CreateRet(result);
        }
        if (llvm::verifyFunction(*thunk, &llvm::errs()))
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, instruction.span, "LLVM rejected a virtual adjustment thunk"});
        return thunk;
    }
    if (instruction.kind == intermediate::Function::Instruction::Kind::FunctionAddress) {
        const auto callee = functions.find(instruction.callee);
        if (callee == functions.end())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span, "unknown function address"});
        return callee->second;
    }
    if (instruction.kind == intermediate::Function::Instruction::Kind::IndirectCall) {
        const auto* definition = program.find(instruction.operand_type.class_type);
        if (!definition || !definition->function_signature || definition->signature_types.empty())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span, "invalid indirect call signature"});
        std::vector<llvm::Type*> parameters;
        for (usize i = 1; i < definition->signature_types.size(); ++i)
            parameters.push_back(lower_type(definition->signature_types[i]));
        auto* signature = llvm::FunctionType::get(lower_type(definition->signature_types.front()), parameters, false);
        std::vector<llvm::Value*> arguments;
        for (usize i = 1; i < instruction.arguments.size(); ++i)
            arguments.push_back(values.at(instruction.arguments[i]));
        auto* call = builder.CreateCall(signature, values.at(instruction.arguments.front()), arguments,
                                        signature->getReturnType()->isVoidTy() ? "" : "indirect.call");
        call->setCallingConv(calling_convention(module, definition->function_abi));
        return call;
    }
    if (instruction.kind != intermediate::Function::Instruction::Kind::Call) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, instruction.span,
                                           "LLVM lowering does not support this IR instruction"});
    }

    if (const auto* target=program.find(instruction.callee);target && target->function_abi==core::intrinsic_binding &&
        core::checked_proof_intrinsic(core::find_intrinsic(identifiers.find(target->name))))
        return static_cast<llvm::Value*>(nullptr); // verified proof operation, no runtime effect
    const auto callee = functions.find(instruction.callee);
    if (callee == functions.end()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                           "IR call refers to an undeclared function instance"});
    }

    std::vector<llvm::Value*> arguments;
    arguments.reserve(instruction.arguments.size());
    for (intermediate::Value::ID argument : instruction.arguments) {
        const auto value = values.find(argument);
        if (value == values.end()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, instruction.span,
                                               "IR call argument refers to an undefined value"});
        }

        arguments.push_back(value->second);
    }
    auto* call = builder.CreateCall(callee->second, arguments, callee->second->getReturnType()->isVoidTy() ? "" : "call");
    call->setCallingConv(callee->second->getCallingConv());
    return call;
}

} // namespace backend
