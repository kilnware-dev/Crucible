#include "frontend/wide_string.hpp"
#include "intermediate/native_symbol.hpp"
#include "core/intrinsic.hpp"
#include "backend/llvm/intrinsics.hpp"
#include <set>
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

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace backend {

llvm_lowerer::llvm_lowerer(const intermediate::Program& program, llvm::Module& module, llvm::LLVMContext& context,
                           const IdentifierTable& identifiers, RetainedLoweringState* retained)
    : program(program), module(module), context(context), identifiers(identifiers),
      state(retained ? *retained : local_state), retain_literals(retained != nullptr), storage(state.storage),
      pointer_literals(state.pointer_literals), functions(state.functions), classes(state.classes) {}

frontend::Token::Kind llvm_lowerer::builtin_kind(const intermediate::Type& type) const noexcept {
    const intermediate::ClassDefinition* definition = program.find(type.class_type);
    return definition == nullptr ? frontend::Token::Kind::none : definition->builtin_type;
}

llvm::Type* llvm_lowerer::lower_type(const intermediate::Type& type) const {
    if (const auto* definition = program.find(type.class_type); definition && definition->function_signature) {
        if (type.pointer_depth) return llvm::PointerType::get(context, 0);
        return nullptr; // function signatures are not object types
    }
    if (type.pointer_depth) return llvm::PointerType::get(context, 0);
    if (const auto* definition = program.find(type.class_type); definition && definition->array_element.class_type) {
        auto* element = lower_type(definition->array_element);
        return element ? llvm::ArrayType::get(element, definition->array_count) : nullptr;
    }
    llvm::Type* lowered = nullptr;
    const frontend::Token::Kind builtin = builtin_kind(type);
    if (builtin == frontend::Token::Kind::none) {
        const auto definition = classes.find(type.class_type);
        lowered = definition == classes.end() ? nullptr : definition->second;
    } else {
        switch (builtin) {
    case frontend::Token::Kind::kw_void: lowered = llvm::Type::getVoidTy(context); break;
    case frontend::Token::Kind::kw_bool: lowered = llvm::Type::getInt1Ty(context); break;
    case frontend::Token::Kind::kw_i08:
    case frontend::Token::Kind::kw_u08:
    case frontend::Token::Kind::kw_char: lowered = llvm::Type::getInt8Ty(context); break;
    case frontend::Token::Kind::kw_i16:
    case frontend::Token::Kind::kw_u16:
    case frontend::Token::Kind::kw_wchar: lowered = llvm::Type::getInt16Ty(context); break;
    case frontend::Token::Kind::kw_i32:
    case frontend::Token::Kind::kw_u32:
    case frontend::Token::Kind::kw_dchar: lowered = llvm::Type::getInt32Ty(context); break;
    case frontend::Token::Kind::kw_i64:
    case frontend::Token::Kind::kw_u64: lowered = llvm::Type::getInt64Ty(context); break;
    case frontend::Token::Kind::kw_i128:
    case frontend::Token::Kind::kw_u128: lowered = llvm::IntegerType::get(context, 128); break;
    case frontend::Token::Kind::kw_f32: lowered = llvm::Type::getFloatTy(context); break;
    case frontend::Token::Kind::kw_f64: lowered = llvm::Type::getDoubleTy(context); break;
    case frontend::Token::Kind::kw_ptrdiff:
    case frontend::Token::Kind::kw_usize:
        lowered = llvm::IntegerType::get(context, module.getDataLayout().getPointerSizeInBits());
        break;
    default: return nullptr;
        }
    }
    if (lowered == nullptr) {
        return nullptr;
    }
    for (u32 depth = 0; depth < type.pointer_depth; ++depth) {
        lowered = llvm::PointerType::get(context, 0);
    }
    return lowered;
}

bool llvm_lowerer::is_signed_integer(frontend::Token::Kind type) const noexcept {
    switch (type) {
    case frontend::Token::Kind::kw_i08:
    case frontend::Token::Kind::kw_i16:
    case frontend::Token::Kind::kw_i32:
    case frontend::Token::Kind::kw_i64:
    case frontend::Token::Kind::kw_i128:
    case frontend::Token::Kind::kw_ptrdiff:
        return true;
    default:
        return false;
    }
}

bool llvm_lowerer::is_floating(frontend::Token::Kind type) const noexcept {
    return type == frontend::Token::Kind::kw_f32 || type == frontend::Token::Kind::kw_f64;
}

std::string llvm_lowerer::decode_string_literal(std::string_view spelling) const {
    return frontend::decode_wide_string_bytes(spelling);
}

core::Result<intermediate::ObjectLayouts> llvm_lowerer::object_layouts() {
    if (auto declared=declare_classes();!declared) return std::unexpected(declared.error());
    if (auto lowered=lower_classes();!lowered) return std::unexpected(lowered.error());
    intermediate::ObjectLayouts result(program.classes.size());
    const auto& layout=module.getDataLayout();
    for (const auto& definition:program.classes) {
        auto* type=lower_type({definition.id,0});
        if (!type || !type->isSized() || type->isVoidTy()) continue;
        const auto size=layout.getTypeAllocSize(type);
        if (size.isScalable()) continue;
        intermediate::ObjectLayout object{size.getFixedValue(),layout.getABITypeAlign(type).value(),{}};
        if (auto* record=llvm::dyn_cast<llvm::StructType>(type)) {
            const auto* fields=layout.getStructLayout(record);
            for (unsigned index=0;index<record->getNumElements();++index)
                object.field_offsets.push_back(fields->getElementOffset(index));
        }
        result.at(definition.id.index())=std::move(object);
    }
    return result;
}

core::Result<void> llvm_lowerer::declare_classes() {
    for (const intermediate::ClassDefinition& definition : program.classes) {
        if (definition.builtin_type != frontend::Token::Kind::none || definition.function_signature || definition.array_element.class_type) {
            continue;
        }
        const std::string name = "cinnabar." + std::string{identifiers.find(definition.name)} + "." +
                                 std::to_string(definition.id.index());
        llvm::StructType* generated = llvm::StructType::create(context, name);
        classes.emplace(definition.id, generated);
    }

    return {};
}

core::Result<void> llvm_lowerer::lower_classes() {
    usize remaining = 0;
    for (const auto& definition : program.classes)
        if (classes.contains(definition.id) && !definition.incomplete) ++remaining;
    while (remaining) {
        const auto previous = remaining;
        for (const intermediate::ClassDefinition& definition : program.classes) {
        if (!classes.contains(definition.id) || definition.incomplete || !classes.at(definition.id)->isOpaque()) continue;
        if (definition.result_type) {
            std::vector<llvm::Type*> fields;
            fields.reserve(definition.result_alternatives.size() + 1);
            fields.push_back(llvm::Type::getInt32Ty(context));
            for (usize index = 0; index < definition.result_alternatives.size(); ++index) {
                llvm::Type* type = lower_type(program.result_storage_type({definition.id, 0}, index));
                if (type == nullptr) {
                    return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, definition.span,
                                                       "LLVM cannot represent this result alternative"});
                }
                fields.push_back(type->isVoidTy() ? llvm::Type::getInt8Ty(context) : type);
            }
            if (std::any_of(fields.begin(), fields.end(), [](llvm::Type* field) { return !field->isSized(); })) continue;
            classes.at(definition.id)->setBody(fields, false);
            --remaining;
            continue;
        }

        std::vector<llvm::Type*> fields;
        fields.reserve(definition.fields.size());
        for (const intermediate::ClassDefinition::Field& field : definition.fields) {
            llvm::Type* type = lower_type(field.type);
            if (type == nullptr || type->isVoidTy()) {
                return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, field.span,
                                                   "LLVM cannot represent this class field type"});
            }

            fields.push_back(type);
        }

        if (std::any_of(fields.begin(), fields.end(), [](llvm::Type* field) { return !field->isSized(); })) continue;
        // A union's carrier has the maximum member alignment and sufficient
        // bytes for the largest member. Every member address uses offset zero.
        if (definition.untagged_union && !fields.empty()) {
            const auto& layout = module.getDataLayout();
            llvm::Type* carrier = fields.front();
            uint64_t bytes = 0;
            for (auto* field : fields) {
                bytes = std::max(bytes, layout.getTypeAllocSize(field).getFixedValue());
                if (layout.getABITypeAlign(field) > layout.getABITypeAlign(carrier)) carrier = field;
            }
            const auto carrier_size = layout.getTypeAllocSize(carrier).getFixedValue();
            fields = {carrier};
            if (bytes > carrier_size) fields.push_back(llvm::ArrayType::get(llvm::Type::getInt8Ty(context), bytes - carrier_size));
        }
        // Distinct empty objects must occupy distinct storage.
        if (fields.empty()) fields.push_back(llvm::Type::getInt8Ty(context));
        classes.at(definition.id)->setBody(fields, false);
        --remaining;
        }
        if (remaining == previous)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, {}, "class layouts have cyclic or incomplete by-value storage"});
    }

    return {};
}

llvm::CallingConv::ID calling_convention(const llvm::Module& module, std::string_view abi) {
    if (abi == "\"system\"" && llvm::Triple(module.getTargetTriple()).isOSWindows()) {
        const llvm::Triple triple(module.getTargetTriple());
        if (triple.getArch() == llvm::Triple::x86) return llvm::CallingConv::X86_StdCall;
        if (triple.getArch() == llvm::Triple::x86_64) return llvm::CallingConv::Win64;
    }
    return llvm::CallingConv::C;
}

std::string llvm_lowerer::function_name(const intermediate::Function& function) const {
    const std::string source_name{identifiers.find(function.name)};
    if (!function.native_symbol.empty())return function.native_symbol;
    if (function.source_private_abi_callback && !function.external)
        return intermediate::private_provider_abi_symbol(program,identifiers,function);
    if (function.external || function.native_extern || !function.function_abi.empty()) {
        const usize separator = source_name.rfind("::");
        return separator == std::string::npos ? source_name : source_name.substr(separator + 2);
    }
    return intermediate::NativeMangler(program, identifiers).function(function) + "#" + std::to_string(function.id.index());
}

core::Result<void> llvm_lowerer::declare_functions() {
    std::set<std::string> definitions;
    for (const intermediate::Function& function : program.functions) {
        if (function.abstract_contract && !function.external) continue;
        std::vector<llvm::Type*> parameters;
        parameters.reserve(function.parameters.size());
        for (const intermediate::Function::Parameter& parameter : function.parameters) {
            llvm::Type* type = lower_type(parameter.type);
            if (type == nullptr || type->isVoidTy()) {
                return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, parameter.span,
                                                   "LLVM cannot represent this function parameter type"});
            }

            parameters.push_back(type);
        }
        llvm::Type* result = lower_type(function.return_type);
        if (result == nullptr) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, function.span,
                                               "LLVM cannot represent this function result type"});
        }

        llvm::FunctionType* signature = llvm::FunctionType::get(result, parameters, function.c_variadic);
        if (function.function_abi == core::intrinsic_binding) {
            using I = core::Intrinsic;
            const auto operation = core::find_intrinsic(identifiers.find(function.name));
            const auto symbol = "$intrinsic." + intermediate::NativeMangler(program, identifiers).function(function);
            auto* implementation = module.getFunction(symbol);
            if (core::source_location_intrinsic(operation) || core::abstract_proof_intrinsic(operation) || core::checked_proof_intrinsic(operation)) {
                // A library may retain the compiler-intrinsic declaration in
                // its interface even though every actual call is lowered in
                // the consumer. It has no native implementation or address.
                if (!implementation)
                    implementation = llvm::Function::Create(signature,
                        llvm::GlobalValue::ExternalLinkage,symbol,module);
                functions.emplace(function.id,implementation);
                continue;
            }
            if (!implementation) {
                implementation = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage, symbol, module);
                auto* entry = llvm::BasicBlock::Create(context, "entry", implementation);
                llvm::IRBuilder<> builder(entry);
                if (operation == I::PopulationCount) {
                    auto* intrinsic = intrinsic_declaration(module, llvm::Intrinsic::ctpop, {result});
                    builder.CreateRet(builder.CreateCall(intrinsic, {implementation->getArg(0)}));
                } else {
                    using O = llvm::AtomicOrdering;
                    using R = llvm::AtomicRMWInst;
                    const O orders[] = {O::Monotonic, O::Acquire, O::Release, O::AcquireRelease, O::SequentiallyConsistent};
                    const bool cas = operation == I::AtomicCompareExchange;
                    const bool fence = operation == I::AtomicFence;
                    const bool load = operation == I::AtomicLoad;
                    const bool store = operation == I::AtomicStore;
                    auto* invalid = llvm::BasicBlock::Create(context, "invalid_order", implementation);
                    auto* selector = implementation->getArg(cas ? 3 : parameters.size() - 1);
                    auto* dispatch = builder.CreateSwitch(selector, invalid, 5);
                    llvm::Type* element = fence ? nullptr : store ? parameters[1] : result;
                    auto alignment = fence ? llvm::Align(1) : module.getDataLayout().getABITypeAlign(element);
                    auto emit = [&](O success, O failure) {
                        auto* address = implementation->getArg(0);
                        if (fence) {
                            builder.CreateFence(success);
                            builder.CreateRetVoid();
                        } else if (load) {
                            auto* value = builder.CreateAlignedLoad(element, address, alignment);
                            value->setAtomic(success);
                            builder.CreateRet(value);
                        } else if (store) {
                            auto* value = builder.CreateAlignedStore(implementation->getArg(1), address, alignment);
                            value->setAtomic(success);
                            builder.CreateRetVoid();
                        } else if (cas) {
                            auto* pair = builder.CreateAtomicCmpXchg(address, implementation->getArg(1),
                                implementation->getArg(2), alignment, success, failure);
                            pair->setWeak(false);
                            builder.CreateRet(builder.CreateExtractValue(pair, {0}));
                        } else {
                            auto opcode = R::Xchg;
                            switch (operation) {
                            case I::AtomicFetchAdd: opcode = R::Add; break;
                            case I::AtomicFetchSub: opcode = R::Sub; break;
                            case I::AtomicFetchAnd: opcode = R::And; break;
                            case I::AtomicFetchOr: opcode = R::Or; break;
                            case I::AtomicFetchXor: opcode = R::Xor; break;
                            default: break;
                            }
                            builder.CreateRet(builder.CreateAtomicRMW(opcode, address, implementation->getArg(1),
                                alignment, success));
                        }
                    };
                    for (unsigned i = 0; i < 5; ++i) {
                        if ((load && (i == 2 || i == 3)) || (store && (i == 1 || i == 3)) || (fence && i == 0)) continue;
                        auto* block = llvm::BasicBlock::Create(context, "order", implementation);
                        dispatch->addCase(builder.getInt8(i), block);
                        builder.SetInsertPoint(block);
                        if (!cas) { emit(orders[i], O::Monotonic); continue; }
                        auto* failures = builder.CreateSwitch(implementation->getArg(4), invalid, 3);
                        for (unsigned j : {0u, 1u, 4u}) {
                            if (j == 1 && i != 1 && i != 3 && i != 4) continue;
                            if (j == 4 && i != 4) continue;
                            auto* branch = llvm::BasicBlock::Create(context, "failure_order", implementation);
                            failures->addCase(builder.getInt8(j), branch);
                            builder.SetInsertPoint(branch);
                            emit(orders[i], orders[j]);
                        }
                    }
                    builder.SetInsertPoint(invalid);
                    auto* trap = intrinsic_declaration(module, llvm::Intrinsic::trap);
                    builder.CreateCall(trap);
                    builder.CreateUnreachable();
                }
            }
            functions.emplace(function.id, implementation);
            continue;
        }
        auto linkage = function.inline_imported ? llvm::GlobalValue::AvailableExternallyLinkage :
            (function.program_lifetime_helper || function.anonymous_lambda || (!function.external && function.source_replayed_caller_requirements) ||
                intermediate::is_private_provider_abi_definition(program, identifiers, function)) ? llvm::GlobalValue::InternalLinkage : (!program.library_name.empty() && !function.external && function.native_symbol.empty() && function.function_abi.empty())
            ? llvm::GlobalValue::InternalLinkage:llvm::GlobalValue::ExternalLinkage;
        const auto symbol = function_name(function);
        if (!function.external && !definitions.insert(symbol).second)
            return std::unexpected(core::Error(core::ErrorCode::SemanticError, function.span, "duplicate native function definition: "+symbol));
        if (auto* existing = module.getFunction(symbol)) {
            if ((function.external || function.native_extern || !function.function_abi.empty()) && existing->isDeclaration() && existing->getFunctionType() == signature && existing->getCallingConv() == calling_convention(module, function.function_abi)) {
                if (!function.external) existing->setDLLStorageClass(llvm::GlobalValue::DefaultStorageClass);
                functions.emplace(function.id, existing); continue;
            }
            return std::unexpected(core::Error(core::ErrorCode::SemanticError, function.span, "duplicate native function symbol: "+symbol));
        }
        if (module.getNamedValue(symbol))
            return std::unexpected(core::Error(core::ErrorCode::SemanticError, function.span, "native symbol already names non-function storage: "+symbol));
        llvm::Function* generated = llvm::Function::Create(signature, linkage, symbol, module);
        if (generated == nullptr) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, function.span,
                                               "could not declare the LLVM function"});
        }

        generated->setCallingConv(calling_convention(module, function.function_abi));
        if (function.meta_inline && !function.external)
            generated->addFnAttr(llvm::Attribute::AlwaysInline);
        if (llvm::Triple(module.getTargetTriple()).isOSWindows() && (function.external || function.inline_imported) && function.dynamic_import)
            generated->setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
        functions.emplace(function.id, generated);
    }
    return {};
}

} // namespace backend
