#include "intermediate/native_symbol.hpp"
#include <set>
#include "backend/llvm/lowering.hpp"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/Support/ConvertUTF.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include "backend/llvm/intrinsics.hpp"
#include <llvm/IR/Verifier.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/Support/MD5.h>
#include <algorithm>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace backend {

void llvm_lowerer::initialize_debug() {
    if (!program.debug || program.debug_sources.empty()) return;
    debug_builder = std::make_unique<llvm::DIBuilder>(module);
    module.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
    if (llvm::Triple(module.getTargetTriple()).isWindowsMSVCEnvironment())
        module.addModuleFlag(llvm::Module::Warning, "CodeView", 1);
    else module.addModuleFlag(llvm::Module::Warning, "Dwarf Version", 4);
    for (const auto& [id, source] : program.debug_sources) {
        const auto name = source.path.filename().u8string(), directory = source.path.parent_path().u8string();
        llvm::MD5 md5;
        md5.update(llvm::StringRef(*source.raw));
        llvm::MD5::MD5Result hash;
        md5.final(hash);
        llvm::SmallString<32> checksum;
        llvm::MD5::stringifyResult(hash, checksum);
        auto* file = debug_builder->createFile(
            llvm::StringRef(reinterpret_cast<const char*>(name.data()), name.size()),
            llvm::StringRef(reinterpret_cast<const char*>(directory.data()), directory.size()),
            llvm::DIFile::ChecksumInfo<llvm::StringRef>(llvm::DIFile::CSK_MD5, checksum));
        debug_files.emplace(id, file);
        auto& lines = debug_lines[id];
        lines.push_back(0);
        const auto& bytes = *source.raw;
        for (usize i = 0; i < bytes.size(); ++i) {
            if (bytes[i] == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n') ++i;
            if (bytes[i] == '\r' || bytes[i] == '\n') lines.push_back(i + 1);
        }
    }
    auto first = std::min_element(debug_files.begin(), debug_files.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });
    debug_unit = debug_builder->createCompileUnit(llvm::dwarf::DW_LANG_C, first->second, "Crucible",
        program.optimization == "O2", "", 0, "",
        program.optimization == "O0" ? llvm::DICompileUnit::FullDebug : llvm::DICompileUnit::LineTablesOnly);
}

// Type-only debug metadata uses the exact semantic specialization and native
// layout. Imported source is deliberately not added to instruction line tables.
static std::optional<unsigned> debug_scalar_encoding(frontend::Token::Kind kind) {
    using K=frontend::Token::Kind;
    switch (kind) {
        case K::kw_bool: return llvm::dwarf::DW_ATE_boolean;
        case K::kw_f32: case K::kw_f64: return llvm::dwarf::DW_ATE_float;
        case K::kw_i08: case K::kw_i16: case K::kw_i32: case K::kw_i64: case K::kw_ptrdiff:
            return llvm::dwarf::DW_ATE_signed;
        case K::kw_u08: case K::kw_u16: case K::kw_u32: case K::kw_u64: case K::kw_usize:
        case K::kw_char: case K::kw_wchar: case K::kw_dchar: return llvm::dwarf::DW_ATE_unsigned;
        default: return std::nullopt;
    }
}

static bool debug_named_record(const intermediate::ClassDefinition& cls) {
    return cls.declaration.index && cls.builtin_type==frontend::Token::Kind::none &&
        !cls.result_type && !cls.untagged_union && !cls.lambda_closure && !cls.function_signature &&
        !cls.array_element.class_type && !cls.initializer_list_element.class_type && cls.virtual_slots.empty();
}

bool llvm_lowerer::debug_record_shape(intermediate::Class::ID id) {
    using K=frontend::Token::Kind;
    if (const auto found=debug_record_shapes.find(id);found!=debug_record_shapes.end()) return found->second;
    // Reject a by-value cycle; a pointer edge does not recurse into the
    // pointee. It may honestly name an incomplete/unsupported ordinary record.
    debug_record_shapes.emplace(id,false);
    const auto* cls=program.find(id);
    if (!cls || !debug_named_record(*cls) || cls->incomplete || !cls->layout_complete || cls->fields.empty()) return false;
    auto* native=llvm::dyn_cast_or_null<llvm::StructType>(lower_type({id,0}));
    if (!native || native->isOpaque() || !native->isSized() || native->getNumElements()!=cls->fields.size()) return false;
    for (usize index=0;index<cls->fields.size();++index) {
        const auto& field=cls->fields[index];
        const auto name=identifiers.find(field.name);
        if (field.base || field.type.reference_access || field.type.pointer_depth>64 || name.empty() || name.front()=='$' ||
            lower_type(field.type)!=native->getElementType(index)) return false;
        const auto* def=program.find(field.type.class_type);
        if (!def || def->scoped_enum || def->unscoped_enum) return false;
        if (field.type.pointer_depth) {
            if (!debug_scalar_encoding(def->builtin_type) && def->builtin_type!=K::kw_void && !debug_named_record(*def)) return false;
        } else if (!debug_scalar_encoding(def->builtin_type) && !debug_record_shape(field.type.class_type)) return false;
    }
    debug_record_shapes[id]=true;
    return true;
}

llvm::DIType* llvm_lowerer::debug_object_type(intermediate::Type type,bool allow_forward) {
    using K=frontend::Token::Kind;
    const auto* definition=program.find(type.class_type);
    if (!definition || type.pointer_depth>64 || definition->scoped_enum || definition->unscoped_enum) return nullptr;
    const auto& layout=module.getDataLayout();
    if (type.reference_access) {
        if (!type.pointer_depth || (type.reference_access!=1 && type.reference_access!=2)) return nullptr;
        auto referent=type;
        referent.reference_access=0;
        referent.remove_pointers();
        auto* base=debug_object_type(referent);
        if (!base) return nullptr;
        if (type.reference_access==1) base=debug_builder->createQualifiedType(llvm::dwarf::DW_TAG_const_type,base);
        auto* native=lower_type(type);
        if (!native || !native->isPointerTy()) return nullptr;
        return debug_builder->createReferenceType(llvm::dwarf::DW_TAG_reference_type,base,
            layout.getTypeAllocSizeInBits(native).getFixedValue(),
            static_cast<uint32_t>(layout.getABITypeAlign(native).value()*8));
    }
    if (type.pointer_depth) {
        auto pointee=type;
        pointee.remove_pointers();
        const bool void_pointee=!pointee.pointer_depth && definition->builtin_type==K::kw_void;
        auto* base=void_pointee?nullptr:debug_object_type(pointee,true);
        if (!base && !void_pointee) return nullptr;
        if (base && !type.mutable_pointee()) base=debug_builder->createQualifiedType(llvm::dwarf::DW_TAG_const_type,base);
        auto* native=lower_type(type);
        if (!native || !native->isPointerTy()) return nullptr;
        return debug_builder->createPointerType(base,layout.getTypeAllocSizeInBits(native).getFixedValue(),
            static_cast<uint32_t>(layout.getABITypeAlign(native).value()*8));
    }
    if (const auto encoding=debug_scalar_encoding(definition->builtin_type)) {
        const auto name=identifiers.find(definition->name);
        return debug_builder->createBasicType(llvm::StringRef(name.data(),name.size()),
            layout.getTypeAllocSizeInBits(lower_type(type)).getFixedValue(),*encoding);
    }
    if (auto* record=debug_record_type(type)) return record;
    if (!allow_forward || !debug_named_record(*definition)) return nullptr;
    if (const auto found=debug_forward_classes.find(type.class_type);found!=debug_forward_classes.end()) return found->second;
    const auto name=intermediate::NativeMangler(program,identifiers).type(type);
    auto* forward=debug_builder->createForwardDecl(llvm::dwarf::DW_TAG_class_type,name,debug_unit,nullptr,0);
    debug_forward_classes.emplace(type.class_type,forward);
    return forward;
}

llvm::DIType* llvm_lowerer::debug_record_type(intermediate::Type type) {
    if (type.pointer_depth || type.reference_access) return nullptr;
    if (const auto cached=debug_classes.find(type.class_type);cached!=debug_classes.end()) return cached->second;
    if (!debug_record_shape(type.class_type)) return nullptr;
    const auto* definition=program.find(type.class_type);
    auto* native=llvm::cast<llvm::StructType>(lower_type(type));
    const auto& layout=module.getDataLayout();
    const auto* record=layout.getStructLayout(native);
    const auto source_file=[&](SourceSpan span)->llvm::DIFile* {
        if (!span.file) return nullptr;
        const auto found=debug_files.find(span.file.index());
        return found==debug_files.end()?nullptr:found->second;
    };
    const auto line=[&](SourceSpan span) {
        if (!source_file(span)) return 0u;
        const auto& lines=debug_lines.at(span.file.index());
        return static_cast<unsigned>(std::upper_bound(lines.begin(),lines.end(),span.offset)-lines.begin());
    };
    auto* file=source_file(definition->span);
    llvm::DIScope* scope=file?static_cast<llvm::DIScope*>(file):debug_unit;
    const auto name=intermediate::NativeMangler(program,identifiers).type(type);
    auto* composite=debug_builder->createClassType(scope,name,file,line(definition->span),
        layout.getTypeAllocSizeInBits(native).getFixedValue(),static_cast<uint32_t>(layout.getABITypeAlign(native).value()*8),
        0,llvm::DINode::FlagZero,nullptr,debug_builder->getOrCreateArray({}));
    // Preflight has established every by-value member is representable. Cache
    // the real composite before following pointer edges so recursive records
    // can refer to their actual class metadata rather than a fake scalar.
    debug_classes.emplace(type.class_type,composite);
    std::vector<llvm::Metadata*> members;
    for (usize index=0;index<definition->fields.size();++index) {
        const auto& field=definition->fields[index];
        const auto member_name=identifiers.find(field.name);
        auto* member_type=native->getElementType(index);
        auto* debug_type=debug_object_type(field.type);
        if (!debug_type) return nullptr; // preflight rejects unsupported field shapes
        members.push_back(debug_builder->createMemberType(composite,llvm::StringRef(member_name.data(),member_name.size()),
            source_file(field.span),line(field.span),layout.getTypeAllocSizeInBits(member_type).getFixedValue(),
            static_cast<uint32_t>(layout.getABITypeAlign(member_type).value()*8),record->getElementOffsetInBits(index),
            field.private_member?llvm::DINode::FlagPrivate:llvm::DINode::FlagPublic,debug_type));
    }
    debug_builder->replaceArrays(composite,debug_builder->getOrCreateArray(members));
    debug_classes[type.class_type]=composite;
    return composite;
}

void llvm_lowerer::begin_debug_function(const intermediate::Function& function, llvm::Function& generated) {
    debug_function = nullptr;
    if (!debug_builder || function.program_lifetime_helper || !function.span.file || !function.span.length) return;
    const auto id = function.span.file.index();
    const auto found = debug_files.find(id);
    if (found == debug_files.end() || function.span.offset >= program.debug_sources.at(id).raw->size()) return;
    const auto& lines = debug_lines.at(id);
    const auto line = static_cast<unsigned>(std::upper_bound(lines.begin(), lines.end(), function.span.offset) - lines.begin());
    auto* type = debug_builder->createSubroutineType(debug_builder->getOrCreateTypeArray({}));
    auto flags = llvm::DISubprogram::SPFlagDefinition;
    if (program.optimization == "O2") flags |= llvm::DISubprogram::SPFlagOptimized;
    const auto name = identifiers.find(function.name);
    debug_function = debug_builder->createFunction(found->second, llvm::StringRef(name.data(), name.size()),
        generated.getName(), found->second, line, type, line, llvm::DINode::FlagZero, flags);
    generated.setSubprogram(debug_function);
}

void llvm_lowerer::debug_location(llvm::IRBuilder<>& builder, SourceSpan span, SourceSpan owner) {
    builder.SetCurrentDebugLocation({});
    if (!debug_function) return;
    // Generated cleanup and other synthetic operations may lack a representable
    // source span. LLVM nevertheless requires a location on inlinable calls
    // inside a debug subprogram. Line zero denotes compiler-generated code;
    // do not attribute such operations to an unrelated user source line.
    builder.SetCurrentDebugLocation(llvm::DILocation::get(context, 0, 0, debug_function));
    if (!span.file || span.file != owner.file || !span.length) return;
    const auto id = span.file.index();
    const auto& raw = *program.debug_sources.at(id).raw;
    if (span.offset >= raw.size()) return;
    const auto& lines = debug_lines.at(id);
    auto next = std::upper_bound(lines.begin(), lines.end(), span.offset);
    const auto line = static_cast<unsigned>(next - lines.begin());
    // LLVM columns are source byte locations. Zero avoids false character precision.
    builder.SetCurrentDebugLocation(llvm::DILocation::get(context, line, 0, debug_function));
}

core::Result<void> llvm_lowerer::lower_function(const intermediate::Function& function) {
    llvm::Function* generated = functions.at(function.id);
    if (!generated->empty()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, function.span,
                                           "duplicate definition for a generated function"});
    }

    begin_debug_function(function, *generated);
    current_function = function.id;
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
    // Only single-block source functions have verified identity lifetimes in this milestone.
    using DebugBinding = intermediate::Function::DebugBinding;
    using Instruction = intermediate::Function::Instruction;
    struct VariableLocation {
        const DebugBinding* binding;
        llvm::DILocalVariable* variable;
        llvm::DILocation* location;
    };
    std::vector<llvm::DILocalScope*> lexical_scopes;
    std::vector<VariableLocation> variable_locations;
    struct CFGVariableLocation {
        VariableLocation variable;
        std::vector<unsigned> incoming;
        std::vector<std::vector<usize>> ends;
    };
    std::vector<CFGVariableLocation> cfg_locations;
    if (debug_function && program.optimization == "O0" && function.blocks.size() == 1 &&
        !function.debug_scopes.empty() && !function.debug_bindings.empty()) {
        const auto& instructions = function.blocks.front().instructions;
        const auto id = function.span.file.index();
        const auto& raw = *program.debug_sources.at(id).raw;
        auto line = [&](usize offset) {
            const auto& lines = debug_lines.at(id);
            return static_cast<unsigned>(std::upper_bound(lines.begin(), lines.end(), offset) - lines.begin());
        };
        auto valid_span = [&](SourceSpan span) {
            return span.file == function.span.file && span.length && span.offset < raw.size() &&
                span.length <= raw.size() - span.offset;
        };
        // AST spans include trailing whitespace after their last token.
        // Verify actual compound statements, not synthetic blocks.
        auto explicit_scope = [&](SourceSpan span) {
            if (!valid_span(span) || raw[span.offset] != '{') return false;
            auto last = span.offset + span.length;
            while (last > span.offset && (raw[last - 1] == ' ' || raw[last - 1] == '\t' ||
                raw[last - 1] == '\r' || raw[last - 1] == '\n')) --last;
            return last > span.offset && raw[last - 1] == '}';
        };
        lexical_scopes.push_back(explicit_scope(function.debug_scopes.front().span) ? debug_function : nullptr);
        for (usize index = 1; index < function.debug_scopes.size(); ++index) {
            const auto& scope = function.debug_scopes[index];
            if (scope.parent >= lexical_scopes.size() || !lexical_scopes[scope.parent] ||
                !explicit_scope(scope.span) || scope.begin >= scope.end ||
                scope.end > instructions.size()) {
                lexical_scopes.push_back(nullptr);
                continue;
            }
            lexical_scopes.push_back(debug_builder->createLexicalBlock(lexical_scopes[scope.parent],
                debug_files.at(id), line(scope.span.offset), 0));
        }
        for (const auto& binding : function.debug_bindings) {
            if (binding.direct_constructor || binding.generated_construction || binding.type.reference_access || binding.excluded || !binding.end || binding.begin >= *binding.end ||
                *binding.end > instructions.size() || binding.parameter >= 65536 || !valid_span(binding.declaration) ||
                binding.scope >= lexical_scopes.size() || !lexical_scopes[binding.scope]) continue;
            const auto& scope = function.debug_scopes[binding.scope];
            if (binding.begin < scope.begin || *binding.end > scope.end) continue;
            const auto name = identifiers.find(binding.name);
            if (raw.substr(binding.declaration.offset, binding.declaration.length) != name) continue;
            if (!binding.parameter && !(scope.span.offset < binding.declaration.offset &&
                binding.declaration.offset < scope.span.offset + scope.span.length)) continue;
            // Direct allocation and loads/stores only. Any use of an address as a
            // value, including identity conversions or references, excludes it.
            bool eligible = true, allocated = false;
            intermediate::Value::ID initial{};
            for (usize i = 0; i < instructions.size(); ++i) {
                const auto& instruction = instructions[i];
                if (instruction.result == binding.address) {
                    if (allocated || instruction.kind != Instruction::Kind::Allocate || instruction.boolean) {
                        eligible = false; break;
                    }
                    allocated = true;
                }
                for (usize argument = 0; argument < instruction.arguments.size(); ++argument) {
                    if (instruction.arguments[argument] != binding.address) continue;
                    if (argument != 0 || (instruction.kind != Instruction::Kind::Store &&
                        instruction.kind != Instruction::Kind::Load) || i >= *binding.end) {
                        eligible = false; break;
                    }
                    if (i < binding.begin) {
                        if (instruction.kind != Instruction::Kind::Store || initial ||
                            instruction.arguments.size() != 2 || i + 1 != binding.begin) {
                            eligible = false; break;
                        }
                        initial = instruction.arguments[1];
                    }
                }
                if (!eligible) break;
            }
            if (!eligible || !allocated || !initial ||
                function.blocks.front().terminator.value == binding.address ||
                function.blocks.front().terminator.condition == binding.address) continue;
            using K = frontend::Token::Kind;
            const auto kind = builtin_kind(binding.type);
            const auto* definition = program.find(binding.type.class_type);
            const auto type_name = identifiers.find(definition->name);
            unsigned encoding = llvm::dwarf::DW_ATE_unsigned;
            if (kind == K::kw_bool) encoding = llvm::dwarf::DW_ATE_boolean;
            else if (kind == K::kw_f32 || kind == K::kw_f64) encoding = llvm::dwarf::DW_ATE_float;
            else if (kind == K::kw_i08 || kind == K::kw_i16 || kind == K::kw_i32 ||
                kind == K::kw_i64 || kind == K::kw_ptrdiff) encoding = llvm::dwarf::DW_ATE_signed;
            const auto bits = module.getDataLayout().getTypeAllocSizeInBits(lower_type(binding.type)).getFixedValue();
            auto* type = binding.type.pointer_depth?debug_object_type(binding.type):
                debug_builder->createBasicType(llvm::StringRef(type_name.data(), type_name.size()), bits, encoding);
            if (!type) continue;
            auto* lexical = lexical_scopes[binding.scope];
            // The instance, declaration span and binding ordinal identify this
            // object; distinct nodes must not merge same-line declarations.
            auto* variable = llvm::DILocalVariable::getDistinct(context, lexical,
                llvm::StringRef(name.data(), name.size()), debug_files.at(id), line(binding.declaration.offset),
                type, static_cast<unsigned>(binding.parameter), llvm::DINode::FlagZero, 0, nullptr);
            variable_locations.push_back({&binding, variable,
                llvm::DILocation::get(context, line(binding.declaration.offset), 0, lexical)});
        }
    }

    // Root-scope class and multi-block scalar bindings use the concrete CFG
    // lifetime boundaries recorded by the frontend. A two-point must-live analysis
    // rejects ambiguous joins and checks every use before emitting locations.
    // Nested/disconnected identities retain conservative omission until their
    // full lexical lifetime is described; class aliases do not change storage.
    if (debug_function && program.optimization == "O0" && !function.blocks.empty() &&
        !function.debug_scopes.empty() && !function.debug_bindings.empty()) {
        using Term = Block::Terminator;
        constexpr unsigned dead = 1, live = 2;
        const auto count = function.blocks.size();
        const auto source_id = function.span.file.index();
        const auto& raw = *program.debug_sources.at(source_id).raw;
        const auto& scope = function.debug_scopes.front().span;
        const auto valid_span = [&](SourceSpan span) {
            return span.file == function.span.file && span.length && span.offset < raw.size() &&
                span.length <= raw.size() - span.offset;
        };
        if (valid_span(scope) && raw[scope.offset] == '{') {
            for (const auto& binding : function.debug_bindings) {
                const bool record=bool(binding.direct_constructor) || binding.generated_construction;
                const bool reference=binding.type.reference_access==1 || binding.type.reference_access==2;
                if ((!record && !reference && count==1) || binding.excluded || binding.scope != 0 || !binding.begin_block ||
                    binding.begin_block.index() >= count || !binding.begin || binding.ends.empty() ||
                    binding.parameter >= 65536 || !valid_span(binding.declaration)) continue;
                const auto name = identifiers.find(binding.name);
                if (raw.substr(binding.declaration.offset, binding.declaration.length) != name ||
                    (!binding.parameter && !(scope.offset < binding.declaration.offset &&
                    binding.declaration.offset < scope.offset + scope.length))) continue;
                const auto begin = binding.begin_block.index();
                const auto& begin_instructions = function.blocks.at(begin).instructions;
                if (binding.begin > begin_instructions.size()) continue;
                const auto& initial = begin_instructions[binding.begin - 1];
                const auto* cls=record?program.find(binding.type.class_type):nullptr;
                const auto* constructor=binding.direct_constructor?program.find(binding.direct_constructor):nullptr;
                if (!record && !reference && (initial.kind != Instruction::Kind::Store || initial.arguments.size() != 2 ||
                    initial.arguments.front() != binding.address)) continue;
                if (record && (!cls || !debug_record_shape(binding.type.class_type))) continue;
                if (binding.direct_constructor && (!constructor || constructor->external || constructor->native_extern ||
                    constructor->blocks.empty() || constructor->parameters.empty() ||
                    constructor->parameters.front().type!=intermediate::Type{binding.type.class_type,1} ||
                    builtin_kind(constructor->return_type)!=frontend::Token::Kind::kw_void)) continue;
                // Follow exact same-type pointer snapshots, including readonly qualification,
                // and ordinary named member addresses.
                // No numerical-address inference or arbitrary pointer conversion.
                struct Designation { intermediate::Type object; bool root; };
                using Addresses=std::unordered_map<intermediate::Value::ID,Designation,intermediate::Value::ID::Hash>;
                Addresses aliases;
                aliases.emplace(binding.address,Designation{binding.type,true});
                if (record) {
                    bool changed=true;
                    while(changed) {
                        changed=false;
                        for (const auto& block:function.blocks) for (const auto& ins:block.instructions) {
                            if (!ins.result || ins.arguments.size()!=1) continue;
                            const auto base=aliases.find(ins.arguments.front());
                            if (base==aliases.end()) continue;
                            const auto object=base->second.object;
                            if (ins.kind==Instruction::Kind::Conversion &&
                                ins.type.pointer_depth==object.pointer_depth+1 && ins.operand_type.pointer_depth==ins.type.pointer_depth &&
                                ins.type.class_type==object.class_type && ins.operand_type.class_type==object.class_type &&
                                ins.type.reference_access!=3 && ins.operand_type.reference_access!=3)
                                changed|=aliases.emplace(ins.result,base->second).second;
                            else if (ins.kind==Instruction::Kind::FieldAddress && !object.pointer_depth && ins.operand_type==object) {
                                const auto* owner=program.find(object.class_type);
                                if (!owner || ins.field_index>=owner->fields.size()) continue;
                                const auto field=owner->fields[ins.field_index].type;
                                if (ins.type.pointer_depth==field.pointer_depth+1 && ins.type.class_type==field.class_type)
                                    changed|=aliases.emplace(ins.result,Designation{field,false}).second;
                            }
                        }
                    }
                }
                std::vector<std::vector<usize>> ends(count), changed_lifetimes(count);
                bool distinct = true;
                if (record) {
                    const auto changed_lifetime=[&](Block::ID block,usize position,intermediate::Value::ID address) {
                        if (!aliases.contains(address)) return;
                        if (!block || block.index()>=count || position>function.blocks.at(block.index()).instructions.size()) {
                            distinct=false; return;
                        }
                        changed_lifetimes[block.index()].push_back(position);
                    };
                    for (const auto& endpoint:function.lifetime_ends) {
                        changed_lifetime(endpoint.block,endpoint.before_instruction,endpoint.address);
                        changed_lifetime(endpoint.block,endpoint.before_instruction,endpoint.relocation_destination);
                    }
                    for (const auto& transition:function.lifetime_transitions) changed_lifetime(transition.block,transition.before_instruction,transition.address);
                    for (auto& positions:changed_lifetimes) std::sort(positions.begin(),positions.end());
                }
                for (const auto& end : binding.ends) {
                    if (!end.block || end.block.index() >= count ||
                        end.instruction > function.blocks.at(end.block.index()).instructions.size()) {
                        distinct = false; break;
                    }
                    ends[end.block.index()].push_back(end.instruction);
                }
                if (!distinct) continue;
                for (auto& positions : ends) {
                    std::sort(positions.begin(), positions.end());
                    if (record || reference) positions.erase(std::unique(positions.begin(),positions.end()),positions.end());
                    else if (std::adjacent_find(positions.begin(),positions.end())!=positions.end()) distinct=false;
                }
                if (!distinct) continue;
                const auto changes = [&](usize block, unsigned status) {
                    const auto end = ends[block];
                    if (block != begin) return end.empty() ? status : dead;
                    return end.empty() || end.back() < binding.begin ? live : dead;
                };
                std::vector<unsigned> incoming(count);
                incoming.front() = dead;
                std::vector<usize> pending{0};
                for (usize index = 0; index < pending.size(); ++index) {
                    const auto block = pending[index];
                    const auto out = changes(block,incoming[block]);
                    const auto& term = function.blocks.at(block).terminator;
                    const auto forward = [&](Block::ID target) {
                        if (!target || target.index() >= count) { distinct=false; return; }
                        auto& next = incoming[target.index()];
                        if ((next | out) != next) { next |= out; pending.push_back(target.index()); }
                    };
                    if (term.kind == Term::Kind::Branch || term.kind == Term::Kind::ConditionalBranch) forward(term.target);
                    if (term.kind == Term::Kind::ConditionalBranch) forward(term.alternate_target);
                }
                if (!distinct || !incoming[begin]) continue;
                bool allocated=false, constructed=binding.generated_construction;
                for (usize block=0; block<count && distinct; ++block) {
                    const auto& item=function.blocks.at(block);
                    const auto& instructions=item.instructions;
                    auto status=incoming[block];
                    if (status==(dead|live)) { distinct=false; break; }
                    for (usize i=0; i<=instructions.size(); ++i) {
                        if (status && block==begin && i==binding.begin) {
                            if (status!=dead) { distinct=false; break; }
                            status=live;
                        }
                        if (status && std::binary_search(ends[block].begin(),ends[block].end(),i)) {
                            if ((!record && !reference && status!=live) || (block==begin && i<=binding.begin)) { distinct=false; break; }
                            status=dead;
                        }
                        if (record && status==live && std::binary_search(changed_lifetimes[block].begin(),changed_lifetimes[block].end(),i)) {
                            distinct=false; break;
                        }
                        if (i==instructions.size()) break;
                        const auto& instruction=instructions[i];
                        if (reference) {
                            // The debug value is the actual typed pointer SSA result
                            // established in the successful declaration block. The
                            // reference itself is not a storage allocation.
                            if (instruction.result==binding.address) {
                                const auto* native=lower_type(instruction.type);
                                if (allocated || block!=begin || i>=binding.begin ||
                                    instruction.type!=binding.type || !native || !native->isPointerTy()) {
                                    distinct=false; break;
                                }
                                allocated=true;
                            }
                            continue;
                        }
                        if (instruction.result==binding.address) {
                            if (allocated || block!=begin || i>=binding.begin-1 ||
                                instruction.kind!=Instruction::Kind::Allocate || instruction.boolean ||
                                (record && instruction.operand_type!=binding.type)) { distinct=false; break; }
                            allocated=true;
                        }
                        for (usize argument=0; argument<instruction.arguments.size(); ++argument) {
                            const auto alias=aliases.find(instruction.arguments[argument]);
                            if (alias==aliases.end()) continue;
                            const bool init=block==begin && i+1==binding.begin;
                            if (!record) {
                                if (!status || argument || (instruction.kind!=Instruction::Kind::Load &&
                                    instruction.kind!=Instruction::Kind::Store) || (!init && status!=live)) {
                                    distinct=false; break;
                                }
                                continue;
                            }
                            if (!status) { distinct=false; break; }
                            if (block==begin && i<binding.begin) {
                                // Generated default construction already completed
                                // all members before the frontend receipt. Only
                                // the exact local allocation is needed here; there
                                // is no location during partial initialization.
                                if (binding.generated_construction && allocated) continue;
                                if (argument || !allocated || constructed || instruction.kind!=Instruction::Kind::Call ||
                                    instruction.callee!=binding.direct_constructor || instruction.arguments.front()!=binding.address) {
                                    distinct=false; break;
                                }
                                constructed=true;
                                continue;
                            }
                            // Once the location has ended, generated cleanup may
                            // use the actual storage; no location is emitted there.
                            if (status==dead) continue;
                            if (!argument && (instruction.kind==Instruction::Kind::FieldAddress || instruction.kind==Instruction::Kind::Conversion) &&
                                aliases.contains(instruction.result)) continue;
                            // Loads and ordinary stores do not move the lexical stack
                            // allocation. A pointer copied into another slot likewise
                            // does not by itself end the object lifetime.
                            if (instruction.kind==Instruction::Kind::Load ||
                                instruction.kind==Instruction::Kind::Store) continue;
                            // The verified source body may borrow or retain a pointer
                            // without changing the address of the caller's stack
                            // object. Explicit consuming qualifications and actual
                            // lifetime endpoints remain separate exclusions.
                            if (instruction.kind==Instruction::Kind::Call) {
                                const auto* callee=program.find(instruction.callee);
                                if (callee && !callee->external && !callee->native_extern && !callee->blocks.empty() &&
                                    argument<callee->parameters.size() &&
                                    callee->parameters[argument].type.reference_access!=3 &&
                                    callee->parameters[argument].type.pointer_depth) continue;
                            }
                            distinct=false; break;
                        }
                        if (!distinct) break;
                    }
                    if ((incoming[block] && item.terminator.kind==Term::Kind::Return && status!=dead) ||
                        (!reference && (aliases.contains(item.terminator.value) || aliases.contains(item.terminator.condition)))) distinct=false;
                }
                if (!distinct || !allocated || (record && !constructed)) continue;
                using K=frontend::Token::Kind;
                const auto kind=builtin_kind(binding.type);
                const auto* definition=program.find(binding.type.class_type);
                const auto type_name=identifiers.find(definition->name);
                unsigned encoding=llvm::dwarf::DW_ATE_unsigned;
                if (kind==K::kw_bool) encoding=llvm::dwarf::DW_ATE_boolean;
                else if (kind==K::kw_f32 || kind==K::kw_f64) encoding=llvm::dwarf::DW_ATE_float;
                else if (kind==K::kw_i08 || kind==K::kw_i16 || kind==K::kw_i32 ||
                         kind==K::kw_i64 || kind==K::kw_ptrdiff) encoding=llvm::dwarf::DW_ATE_signed;
                const auto bits=module.getDataLayout().getTypeAllocSizeInBits(lower_type(binding.type)).getFixedValue();
                auto* type=record?debug_record_type(binding.type):binding.type.pointer_depth?debug_object_type(binding.type):debug_builder->createBasicType(
                    llvm::StringRef(type_name.data(),type_name.size()),bits,encoding);
                if (!type) continue;
                const auto& lines=debug_lines.at(source_id);
                const auto line=static_cast<unsigned>(std::upper_bound(lines.begin(),lines.end(),binding.declaration.offset)-lines.begin());
                auto* variable=llvm::DILocalVariable::getDistinct(context,debug_function,
                    llvm::StringRef(name.data(),name.size()),debug_files.at(source_id),line,type,
                    static_cast<unsigned>(binding.parameter),llvm::DINode::FlagZero,0,nullptr);
                cfg_locations.push_back({{&binding,variable,llvm::DILocation::get(context,line,0,debug_function)},
                    std::move(incoming),std::move(ends)});
            }
        }
    }

    // O0 native debuggers can locate a real reference value in a register or
    // spill, but not an address that is only a constant frame-index expression.
    // Materialize the actual pointer (never the referenced object) only for
    // direct alloca-derived references with a static member/element path.
    std::unordered_map<const DebugBinding*,llvm::Value*> reference_slots;
    const auto static_stack_address=[](llvm::Value* value) {
        for (usize depth=0;depth<64;++depth) {
            value=value->stripPointerCasts();
            if (llvm::isa<llvm::AllocaInst>(value)) return true;
            auto* gep=llvm::dyn_cast<llvm::GetElementPtrInst>(value);
            if (!gep || !gep->hasAllConstantIndices()) return false;
            value=gep->getPointerOperand();
        }
        return false;
    };
    for (const auto* block_pointer : order) {
        const auto& block = *block_pointer;
        llvm::IRBuilder<> builder {blocks.at(block.id)};
        auto emit_location = [&](const VariableLocation& variable, llvm::Value* address) {
            debug_builder->insertDbgValueIntrinsic(address, variable.variable,
                variable.binding->type.reference_access && !reference_slots.contains(variable.binding)?debug_builder->createExpression():
                    debug_builder->createExpression({llvm::dwarf::DW_OP_deref}),
                variable.location, builder.GetInsertBlock());
        };
        auto boundary = [&](usize index) {
            for (const auto& variable : variable_locations) {
                if (variable.binding->begin == index) emit_location(variable, values.at(variable.binding->address));
                if (*variable.binding->end == index)
                    emit_location(variable, llvm::UndefValue::get(builder.getPtrTy()));
            }
            for (const auto& cfg : cfg_locations) {
                const auto block_index=block.id.index();
                if (!cfg.incoming[block_index]) continue;
                const auto& variable=cfg.variable;
                const bool starts=variable.binding->begin_block==block.id && variable.binding->begin==index;
                if ((index==0 && cfg.incoming[block_index]==2) || starts) {
                    auto* address=values.at(variable.binding->address);
                    if (starts && variable.binding->type.reference_access && static_stack_address(address)) {
                        auto& entry=generated->getEntryBlock();
                        llvm::IRBuilder<> allocation_builder(&entry,entry.getFirstInsertionPt());
                        auto* slot=allocation_builder.CreateAlloca(address->getType(),nullptr,"debug.reference");
                        // A private pointer slot is a real native debugger location.
                        // Preserve the actual store even if the program itself
                        // never reads the debug slot. This does not copy, extend
                        // or otherwise modify the referent's lifetime.
                        auto* store=builder.CreateStore(address,slot,true);
                        store->setDebugLoc(llvm::DILocation::get(context,0,0,debug_function));
                        reference_slots.emplace(variable.binding,slot);
                    }
                    if (const auto slot=reference_slots.find(variable.binding);slot!=reference_slots.end()) address=slot->second;
                    emit_location(variable,address);
                }
                if (std::binary_search(cfg.ends[block_index].begin(),cfg.ends[block_index].end(),index))
                    emit_location(variable,llvm::UndefValue::get(builder.getPtrTy()));
            }
        };
        usize instruction_index = 0;
        for (const intermediate::Function::Instruction& instruction : block.instructions) {
            boundary(instruction_index);
            debug_location(builder, instruction.span, function.span);
            // Instruction positions, not name lookup, determine the active lexical scope.
            if (builder.getCurrentDebugLocation() && !lexical_scopes.empty()) {
                for (usize i = lexical_scopes.size(); i-- > 1;) {
                    const auto& scope = function.debug_scopes[i];
                    if (lexical_scopes[i] && scope.begin <= instruction_index && instruction_index < scope.end) {
                        builder.SetCurrentDebugLocation(llvm::DILocation::get(context,
                            builder.getCurrentDebugLocation().getLine(), 0, lexical_scopes[i]));
                        break;
                    }
                }
            }
            auto result = lower_instruction(instruction, builder);
            if (!result) {
                return std::unexpected(result.error());
            }

            if (*result != nullptr && !(*result)->getType()->isVoidTy()) {
                values.emplace(instruction.result, *result);
            }
            ++instruction_index;
        }
        boundary(instruction_index);

        const auto& terminator = block.terminator;
        debug_location(builder, terminator.span, function.span);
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
            auto* trap = intrinsic_declaration(module, llvm::Intrinsic::trap);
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
        if (program.omitted_source_global_slots.contains(index)) {storage.push_back(nullptr);continue;}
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
        if (program.materialized_source_global_slots.contains(index)) {
            imported=false;exported=false;dynamic=false;
            symbol="cinnabar.source.storage."+std::to_string(index);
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
    initialize_debug();
    auto declarations = declare_functions();
    if (!declarations) {
        return declarations;
    }

    for (auto id : program.startup_functions)
        llvm::appendToGlobalCtors(module, functions.at(id), 65535);
    for (const intermediate::Function& function : program.functions) {
        if (stop.stop_requested()) return cancelled();
        if (function.external || function.abstract_contract) continue;
        auto lowered = lower_function(function);
        if (!lowered) {
            return lowered;
        }
    }
    if (debug_builder) debug_builder->finalize();
    return {};
}

core::Result<LoweredBodyReplay> llvm_lowerer::replay(
    std::span<const intermediate::Function::ID> dirty, std::stop_token stop) {
    const auto fail = [](std::string message) -> core::Result<LoweredBodyReplay> {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    if (program.debug || debug_builder || stop.stop_requested() || !state.complete_literal_slots)
        return fail("retained LLVM body replay unavailable");

    struct Body { const intermediate::Function* source; llvm::Function* native; };
    std::vector<Body> bodies;
    std::unordered_set<const llvm::Function*> seen;
    std::unordered_set<intermediate::Function::ID, intermediate::Function::ID::Hash> changed_ids;
    for (auto id : dirty) {
        const auto* source = program.find(id);
        const auto at = functions.find(id);
        if (!source || source->external || source->blocks.empty() || at == functions.end() ||
            at->second->getParent() != &module || at->second->isDeclaration() ||
            !seen.insert(at->second).second || source->inline_imported ||
            source->program_lifetime_helper || source->anonymous_lambda)
            return fail("retained LLVM body identity changed");
        for (const auto& block : *at->second)
            if (block.hasAddressTaken()) return fail("retained LLVM block address");
        changed_ids.insert(id);
        bodies.push_back({source, at->second});
    }

    // Reconstruct the exact current symbolic-pointer equivalence classes
    // using existing LLVM storage for unaffected bodies. A source-coordinate
    // translation alone may change keys; no unaffected body is relowered.
    pointer_literals.clear();
    replaying = true;
    for (auto it = state.literal_slots.begin(); it != state.literal_slots.end();) {
        if (changed_ids.contains(it->first)) {
            previous_literals.emplace(it->first, std::move(it->second));
            it = state.literal_slots.erase(it);
            continue;
        }
        const auto id = it->first;
        const auto& slots = it++->second;
        if (std::none_of(slots.begin(), slots.end(), [](const auto& item) { return item.second.symbolic; })) continue;
        const auto* source = program.find(id);
        if (!source) return fail("retained symbolic literal owner changed");
        usize matched = 0;
        for (const auto& block : source->blocks)
            for (const auto& op : block.instructions) {
                if (op.kind != intermediate::Function::Instruction::Kind::String || !op.pointer_constant) continue;
                auto slot = slots.find(op.result);
                if (slot == slots.end() || !slot->second.symbolic ||
                    !state.literal_globals.contains(slot->second.global) ||
                    slot->second.global->getInitializer() != llvm::ConstantDataArray::getString(
                        context, op.pointer_constant->code_units, true) ||
                    !bind_symbolic(*op.pointer_constant, slot->second.global))
                    return fail("retained symbolic literal equivalence changed");
                ++matched;
            }
        if (matched != static_cast<usize>(std::count_if(slots.begin(), slots.end(),
                [](const auto& item) { return item.second.symbolic; })))
            return fail("retained symbolic literal occurrence changed");
    }
    // Reserve identical symbolic literal storage used by dirty bodies where
    // doing so does not merge or split any other current literal identity.
    for (const auto& body : bodies) {
        const auto previous = previous_literals.find(body.source->id);
        if (previous == previous_literals.end()) continue;
        for (const auto& block : body.source->blocks)
            for (const auto& op : block.instructions) {
                if (op.kind != intermediate::Function::Instruction::Kind::String || !op.pointer_constant ||
                    pointer_literals.contains(*op.pointer_constant)) continue;
                const auto slot = previous->second.find(op.result);
                if (slot == previous->second.end() || !slot->second.symbolic) continue;
                auto* global = slot->second.global;
                if (state.literal_globals.contains(global) &&
                    global->getInitializer() == llvm::ConstantDataArray::getString(
                        context, op.pointer_constant->code_units, true))
                    (void)bind_symbolic(*op.pointer_constant, global);
            }
    }

    const auto original_functions = module.size();
    // The caller owns an unpublished exclusive retained revision. Any error
    // discards this whole LLVM state, never exposes partially replayed code.
    for (const auto& body : bodies) {
        const auto linkage = body.native->getLinkage();
        const auto visibility = body.native->getVisibility();
        const auto local = body.native->isDSOLocal();
        body.native->deleteBody();
        body.native->setLinkage(linkage);
        body.native->setVisibility(visibility);
        body.native->setDSOLocal(local);
    }

    LoweredBodyReplay result;
    result.bodies = bodies.size();
    for (const auto& body : bodies) {
        if (stop.stop_requested()) return fail("compilation cancelled");
        auto lowered = lower_function(*body.source);
        if (!lowered) return std::unexpected(lowered.error());
        result.dirty.push_back(body.native);
    }
    // Only storage associated with a current literal occurrence remains.
    // Retaining slots even for a folded-away use preserves future identity
    // and avoids leaving a stale pointer in the reusable occurrence map.
    std::unordered_set<llvm::GlobalVariable*> current_literals;
    for (const auto& [id, slots] : state.literal_slots)
        for (const auto& [value, slot] : slots) current_literals.insert(slot.global);
    std::unordered_set<llvm::GlobalVariable*> dead;
    for (auto* global : state.literal_globals) {
        if (current_literals.contains(global)) continue;
        global->removeDeadConstantUsers();
        if (global->use_empty()) dead.insert(global);
    }
    std::erase_if(pointer_literals, [&](const auto& item) { return dead.contains(item.second); });
    for (auto* global : dead) {
        state.literal_globals.erase(global);
        literal_changes.erase(global);
        global->eraseFromParent();
    }
    result.dirty.insert(result.dirty.end(), literal_changes.begin(), literal_changes.end());
    // String insertions, removals and changed data are exact tracked changes,
    // not grounds for projecting the whole LLVM module. New native helper
    // definitions (for example a virtual adjustment thunk) stay conservative.
    result.stable_fragment_inputs = state.complete_literal_slots && module.size() == original_functions;
    // Each dirty function has passed verifyFunction in lower_function.
    // On the exact unchanged module frontier there are no new/deleted
    // LLVM globals, altered literal initializers, or helper signatures to
    // verify again. Shape/data changes retain the full module verifier.
    result.verify_whole_module = !result.stable_fragment_inputs || !literal_changes.empty() || !dead.empty();
    return result;
}

core::Result<void> lower_to_llvm(const intermediate::Program& program, llvm::Module& module,
                                 llvm::LLVMContext& context, const IdentifierTable& identifiers, std::stop_token stop, RetainedLoweringState* retained) {
    return llvm_lowerer{program, module, context, identifiers, retained}.lower(stop);
}

} // namespace backend
