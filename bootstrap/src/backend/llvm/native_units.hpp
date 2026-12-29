#pragma once

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/SHA256.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <array>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace backend {

// Fixed physical buckets avoid invalidating every unit on insertion or removal.
// Sparse buckets are omitted; their identifiers nevertheless remain stable.
inline constexpr unsigned native_unit_bucket_count = 128;

inline unsigned native_unit_bucket(llvm::StringRef name) {
    const auto digest = llvm::SHA256::hash(llvm::ArrayRef(
        reinterpret_cast<const uint8_t*>(name.data()), name.size()));
    return digest[0] % native_unit_bucket_count;
}

inline bool native_unit_appending(llvm::StringRef name) {
    return name == "llvm.global_ctors" || name == "llvm.global_dtors" ||
        name == "llvm.used" || name == "llvm.compiler.used";
}

// Walk direct references (including nested constant expressions), never the
// body/initializer of the referenced definition. Every owner is scanned once.
template<class Reference>
bool native_unit_references(const llvm::GlobalValue& owner, Reference&& reference) {
    llvm::SmallPtrSet<const llvm::Value*, 32> seen;
    const auto visit = [&](auto&& recurse, const llvm::Value* value) -> bool {
        if (!seen.insert(value).second) return true;
        if (llvm::isa<llvm::BlockAddress, llvm::InlineAsm>(value)) return false;
        if (const auto* global = llvm::dyn_cast<llvm::GlobalValue>(value)) {
            reference(global);
            return true;
        }
        if (const auto* constant = llvm::dyn_cast<llvm::Constant>(value))
            for (const auto& operand : constant->operands())
                if (!recurse(recurse, operand.get())) return false;
        return true;
    };
    if (const auto* function = llvm::dyn_cast<llvm::Function>(&owner))
        for (const auto& block : *function) {
            if (block.hasAddressTaken()) return false;
            for (const auto& instruction : block)
                for (const auto& operand : instruction.operands())
                    if (!visit(visit, operand.get())) return false;
        }
    for (const auto& operand : owner.operands())
        if (!visit(visit, operand.get())) return false;
    return true;
}

// Small direct-call leaf bodies can be made visible to the unit optimizer
// without emitting another copy or assuming the identity of interposable code.
inline bool native_unit_leaf(const llvm::Function& function) {
    if (function.isDeclaration() || function.isIntrinsic() ||
        !(function.hasLocalLinkage() || function.isDSOLocal()) ||
        function.isInterposable() || function.hasPersonalityFn() ||
        function.hasPrefixData() || function.hasPrologueData() ||
        function.hasDLLImportStorageClass() || function.hasDLLExportStorageClass() ||
        function.hasSection() || function.hasFnAttribute(llvm::Attribute::NoInline) ||
        function.hasFnAttribute(llvm::Attribute::OptimizeNone)) return false;

    unsigned instructions = 0;
    for (const auto& block : function)
        for (const auto& instruction : block) {
            // No calls, including intrinsics with frame/function semantics.
            // A plain arithmetic/memory leaf is sufficient and bounded.
            if (++instructions > 80 || llvm::isa<llvm::CallBase>(instruction)) return false;
        }
    bool leaf = true;
    if (!native_unit_references(function, [&](const llvm::GlobalValue*) { leaf = false; }))
        return false;
    return leaf;
}

inline std::string native_unit_local_name(llvm::StringRef name) {
    // Injective spelling preserves stable identity without relying on a
    // potentially colliding truncated hash. Reserved spelling is checked.
    constexpr char digits[] = "0123456789abcdef";
    std::string result = "__cinnabar_native_unit_local_";
    for (const unsigned char byte : name) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 15]);
    }
    return result;
}

inline void prune_native_unit_declarations(llvm::Module& unit) {
    // CloneModule creates declarations for all excluded definitions. Remove
    // unrelated prototypes as well as dead nested constant users; otherwise
    // unrelated edits invalidate the exact bitcode of every unit.
    for (auto it = unit.begin(); it != unit.end();) {
        auto& function = *it++;
        if (!function.isDeclaration()) continue;
        function.removeDeadConstantUsers();
        if (function.use_empty() && !function.isUsedByMetadata()) function.eraseFromParent();
    }
    for (auto it = unit.global_begin(); it != unit.global_end();) {
        auto& global = *it++;
        if (!global.isDeclaration()) continue;
        global.removeDeadConstantUsers();
        if (global.use_empty() && !global.isUsedByMetadata()) global.eraseFromParent();
    }
}

inline std::optional<std::vector<std::unique_ptr<llvm::Module>>> partition_native_units(
    llvm::Module& module, std::stop_token stop = {}) {
    // This partitioner is exclusively for the host executable link. Strong
    // definitions in a main ELF or PE executable bind locally; DLL imports,
    // semantic interposition, unusual visibility and other formats are not
    // covered by that policy.
    const llvm::Triple triple(module.getTargetTriple());
    if (!(triple.isOSLinux() && triple.isOSBinFormatELF()) &&
        !(triple.isOSWindows() && triple.isOSBinFormatCOFF())) return std::nullopt;
    // Unsupported module-wide constructs remain on the existing monolithic
    // codegen path. In particular PDB/DWARF unit emission needs its own proof.
    if (stop.stop_requested() || !module.alias_empty() || !module.ifunc_empty() ||
        !module.getModuleInlineAsm().empty() || module.getNamedMetadata("llvm.dbg.cu") ||
        module.getSemanticInterposition())
        return std::nullopt;

    // Perform all rewriting on one canonical clone, never mutate the caller's
    // fallback module. The clone and all shards share the original context.
    auto canonical = llvm::CloneModule(module);
    using Global = const llvm::GlobalValue*;
    std::unordered_map<Global, unsigned> owners;
    std::unordered_map<Global, std::vector<Global>> references;
    std::unordered_set<Global> leaves;
    std::array<std::unordered_set<Global>, native_unit_bucket_count> imports;

    for (auto& global : canonical->global_values()) {
        if (stop.stop_requested()) return std::nullopt;
        if (global.isUsedByMetadata() || global.getName().starts_with("__cinnabar_native_unit_local_"))
            return std::nullopt;
        if (global.isDeclaration()) continue;
        if (!global.hasName() || global.hasComdat() || global.hasPartition() || global.hasSection() ||
            global.hasDLLImportStorageClass() || global.hasDLLExportStorageClass() ||
            global.hasProtectedVisibility()) return std::nullopt;
        if (!(global.hasLocalLinkage() || global.hasExternalLinkage() ||
            (global.hasAppendingLinkage() && native_unit_appending(global.getName()))))
            return std::nullopt;
        // Never apply this assumption to an unresolved declaration. Only
        // actual strong definitions in this executable may be body-imported.
        if (global.hasExternalLinkage()) global.setDSOLocal(true);
        const auto bucket = global.hasAppendingLinkage() ? 0u : native_unit_bucket(global.getName());
        owners.emplace(&global, bucket);
        auto& refs = references[&global];
        if (!native_unit_references(global, [&](Global value) { refs.push_back(value); }))
            return std::nullopt;
        if (const auto* function = llvm::dyn_cast<llvm::Function>(&global);
            function && native_unit_leaf(*function)) leaves.insert(function);
    }

    // Keep appending lists and their direct referenced definitions in one
    // native object, preserving ctor ordering and llvm.used retention.
    for (const auto& [global, refs] : references)
        if (global->hasAppendingLinkage())
            for (const auto* ref : refs)
                if (auto owner = owners.find(ref); owner != owners.end()) owner->second = 0;

    // Cross-unit local references require a single real, named definition.
    std::unordered_set<Global> promote;
    for (const auto& [global, refs] : references)
        for (const auto* ref : refs) {
            const auto target = owners.find(ref);
            if (target == owners.end() || target->second == owners.at(global)) continue;
            if (const auto* storage = llvm::dyn_cast<llvm::GlobalVariable>(ref);
                storage && storage->isThreadLocal()) return std::nullopt;
            if (ref->hasAppendingLinkage()) return std::nullopt;
            if (ref->hasLocalLinkage()) promote.insert(ref);
        }

    // Only actual direct calls cause body import. Taking a function's address
    // continues to reference its single native owner.
    for (const auto& [global, bucket] : owners) {
        const auto* function = llvm::dyn_cast<llvm::Function>(global);
        if (!function) continue;
        for (const auto& block : *function)
            for (const auto& instruction : block)
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                    if (const auto* callee = call->getCalledFunction();
                        callee && leaves.contains(callee) && owners.at(callee) != bucket)
                        imports[bucket].insert(callee);
    }

    for (auto& global : canonical->global_values())
        if (promote.contains(&global)) {
            const auto name = native_unit_local_name(global.getName());
            if (canonical->getNamedValue(name)) return std::nullopt;
            global.setName(name);
            global.setLinkage(llvm::GlobalValue::ExternalLinkage);
            global.setVisibility(llvm::GlobalValue::HiddenVisibility);
            global.setDSOLocal(true);
        }

    std::array<bool, native_unit_bucket_count> populated{};
    for (const auto& [global, bucket] : owners) populated[bucket] = true;
    std::vector<std::unique_ptr<llvm::Module>> parts;
    for (unsigned bucket = 0; bucket < native_unit_bucket_count; ++bucket) {
        if (stop.stop_requested()) return std::nullopt;
        if (!populated[bucket]) continue;
        llvm::ValueToValueMapTy values;
        auto unit = llvm::CloneModule(*canonical, values, [&](Global global) {
            const auto owner = owners.find(global);
            return owner != owners.end() && (owner->second == bucket || imports[bucket].contains(global));
        });
        unit->setModuleIdentifier(module.getModuleIdentifier() + ".unit." + std::to_string(bucket));
        for (const auto* imported : imports[bucket]) {
            auto* function = llvm::cast<llvm::Function>(values.lookup(imported));
            function->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
        }
        prune_native_unit_declarations(*unit);
        // Never allow an apparently successful partition with invalid IR.
        if (llvm::verifyModule(*unit)) return std::nullopt;
        parts.push_back(std::move(unit));
    }
    if (parts.empty()) return std::nullopt;
    return parts;
}

}
