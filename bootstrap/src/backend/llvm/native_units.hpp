#pragma once

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/SHA256.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/ValueMapper.h>

#include <algorithm>
#include <array>
#include <memory>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <utility>
#include <unordered_set>
#include <vector>

namespace backend {

// Fixed physical data buckets avoid invalidating every unit on insertion or removal.
// Ordinary non-debug function definitions use their own stable identities;
// global storage and explicit constructor lists retain their grouping rules.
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

// Clone only actual unit definitions and their directly referenced
// declarations. All module-level values are mapped before any initializer or
// function body is copied, preserving cyclic global references and identity.
inline std::unique_ptr<llvm::Module> clone_native_unit(const llvm::Module& canonical,
    std::string identifier, const std::vector<const llvm::GlobalValue*>& ordered,
    const std::unordered_set<const llvm::GlobalValue*>& definitions,
    const std::unordered_set<const llvm::GlobalValue*>& imports) {
    auto unit = std::make_unique<llvm::Module>(identifier, canonical.getContext());
    unit->setSourceFileName(canonical.getSourceFileName());
    unit->setDataLayout(canonical.getDataLayout());
    unit->setTargetTriple(canonical.getTargetTriple());
    llvm::ValueToValueMapTy values;
    for (const auto* global : ordered) {
        const auto linkage = definitions.contains(global) ? global->getLinkage() :
            global->isDeclaration() ? global->getLinkage() : llvm::GlobalValue::ExternalLinkage;
        if (const auto* function = llvm::dyn_cast<llvm::Function>(global)) {
            auto* copy = llvm::Function::Create(function->getFunctionType(), linkage,
                function->getAddressSpace(), function->getName(), unit.get());
            copy->copyAttributesFrom(function);
            copy->setCallingConv(function->getCallingConv());
            copy->setAttributes(function->getAttributes());
            if (!definitions.contains(global)) copy->setSubprogram(nullptr);
            values[function] = copy;
            auto argument = copy->arg_begin();
            for (const auto& source : function->args()) {
                argument->setName(source.getName());
                values[&source] = &*argument++;
            }
        } else if (const auto* storage = llvm::dyn_cast<llvm::GlobalVariable>(global)) {
            auto* copy = new llvm::GlobalVariable(*unit, storage->getValueType(),
                storage->isConstant(), linkage, nullptr, storage->getName(), nullptr,
                storage->getThreadLocalMode(), storage->getAddressSpace(),
                storage->isExternallyInitialized());
            copy->copyAttributesFrom(storage);
            values[storage] = copy;
        } else return nullptr;
    }

    for (const auto* global : ordered) {
        if (!definitions.contains(global)) continue;
        if (const auto* source = llvm::dyn_cast<llvm::Function>(global)) {
            auto* copy = llvm::cast<llvm::Function>(values.lookup(source));
            llvm::SmallVector<llvm::ReturnInst*, 8> returns;
            llvm::CloneFunctionInto(copy, source, values,
                llvm::CloneFunctionChangeType::DifferentModule, returns);
            if (imports.contains(source))
                copy->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
        } else if (const auto* source = llvm::dyn_cast<llvm::GlobalVariable>(global)) {
            auto* copy = llvm::cast<llvm::GlobalVariable>(values.lookup(source));
            auto* initializer = llvm::MapValue(source->getInitializer(), values);
            if (!initializer) return nullptr;
            copy->setInitializer(initializer);
        }
    }

    // CloneFunctionInto(DifferentModule) remaps each function's debug
    // subprogram, local records and compile-unit list. Retain the actual
    // compile units produced for this shard; never duplicate an unrelated
    // canonical module's debug scopes into every shard.
    const bool debug_module = canonical.getNamedMetadata("llvm.dbg.cu") != nullptr;
    if (auto* debug = unit->getNamedMetadata("llvm.dbg.cu"); debug && !debug_module) {
        if (debug->getNumOperands()) return nullptr;
        unit->eraseNamedMetadata(debug);
    }

    for (const auto& metadata : canonical.named_metadata()) {
        if (metadata.getName() == "llvm.dbg.cu") continue;
        auto* destination = unit->getOrInsertNamedMetadata(metadata.getName());
        for (const auto* operand : metadata.operands()) {
            auto* copy = llvm::MapMetadata(operand, values);
            if (!copy) return nullptr;
            destination->addOperand(copy);
        }
    }
    return unit;
}

// A revision carries its native dependency graph separately from the units
// themselves. Materialize only units whose definitions/prototypes changed.
struct NativeUnitDescription {
    using Global = const llvm::GlobalValue*;
    std::string identifier;
    std::vector<Global> ordered;
    std::unordered_set<Global> definitions;
    std::unordered_set<Global> imports;
    std::vector<std::string> required_inline;

    std::unique_ptr<llvm::Module> clone(const llvm::Module& canonical) const {
        return clone_native_unit(canonical, identifier, ordered, definitions, imports);
    }
};

// Keep direct native dependencies for unchanged retained definitions.
// The semantic certificate must match the exact raw LLVM revision before
// these pointer identities may be consulted. Records are immutable and
// shared across revisions; removed/replaced definitions are never reused.
struct NativeDefinitionDependencies {
    std::vector<const llvm::GlobalValue*> references;
    std::vector<const llvm::Function*> direct_calls;
    bool leaf{};
};
using NativeDependencyScan = std::unordered_map<const llvm::GlobalValue*,
    std::shared_ptr<const NativeDefinitionDependencies>>;

// Find recursive direct-call components once, not once per candidate
// meta-inline call. Iterative Kosaraju avoids a C++ stack proportional to the
// source program's call depth. Calls to recursive definitions may retain
// their ordinary callable boundary under the B4 language contract.
inline std::unordered_set<const llvm::Function*> recursive_native_functions(
    const NativeDependencyScan& definitions) {
    using Function = const llvm::Function*;
    std::unordered_map<Function, std::vector<Function>> reverse;
    for (const auto& [value, deps] : definitions)
        if (const auto* function = llvm::dyn_cast<llvm::Function>(value)) {
            reverse.try_emplace(function);
            for (const auto* callee : deps->direct_calls)
                if (definitions.contains(callee)) reverse[callee].push_back(function);
        }
    std::unordered_set<Function> visited;
    std::vector<Function> order;
    using Frame = std::pair<Function, std::size_t>;
    for (const auto& [function, _] : reverse) {
        if (!visited.insert(function).second) continue;
        std::vector<Frame> stack{{function, 0}};
        while (!stack.empty()) {
            auto& [current, index] = stack.back();
            const auto& callees = definitions.at(current)->direct_calls;
            if (index == callees.size()) {
                order.push_back(current); stack.pop_back(); continue;
            }
            const auto* callee = callees[index++];
            if (definitions.contains(callee) && visited.insert(callee).second)
                stack.emplace_back(callee, 0);
        }
    }
    visited.clear();
    std::unordered_set<Function> recursive;
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        if (!visited.insert(*it).second) continue;
        std::vector<Function> component, pending{*it};
        while (!pending.empty()) {
            const auto* current = pending.back(); pending.pop_back();
            component.push_back(current);
            for (const auto* caller : reverse.at(current))
                if (visited.insert(caller).second) pending.push_back(caller);
        }
        const auto* function = component.front();
        const auto& calls = definitions.at(function)->direct_calls;
        if (component.size() > 1 || std::find(calls.begin(), calls.end(), function) != calls.end())
            recursive.insert(component.begin(), component.end());
    }
    return recursive;
}

// A plan is an exclusive, temporary view of the caller's unoptimized IR.
// Executable-local linkage normalization is reversible. Keeping the caller's
// module avoids cloning every function and global solely to partition it.
// Unit materializations own their copied values; no rewrite survives the
// plan, including unsupported-module and cancellation returns.
struct NativeUnitPlan {
    struct Rewrite {
        llvm::GlobalValue* value;
        std::string name;
        llvm::GlobalValue::LinkageTypes linkage;
        llvm::GlobalValue::VisibilityTypes visibility;
        bool dso_local;
    };
    llvm::Module* canonical{};
    std::vector<NativeUnitDescription> units;
    NativeDependencyScan dependencies;
    std::vector<Rewrite> rewrites;

    explicit NativeUnitPlan(llvm::Module& module) : canonical(&module) {}
    NativeUnitPlan(const NativeUnitPlan&) = delete;
    NativeUnitPlan& operator=(const NativeUnitPlan&) = delete;
    NativeUnitPlan(NativeUnitPlan&& other) noexcept :
        canonical(std::exchange(other.canonical, nullptr)), units(std::move(other.units)),
        dependencies(std::move(other.dependencies)), rewrites(std::move(other.rewrites)) {}
    NativeUnitPlan& operator=(NativeUnitPlan&&) = delete;

    ~NativeUnitPlan() {
        if (!canonical) return;
        for (auto it = rewrites.rbegin(); it != rewrites.rend(); ++it) {
            it->value->setName(it->name);
            it->value->setLinkage(it->linkage);
            it->value->setVisibility(it->visibility);
            it->value->setDSOLocal(it->dso_local);
        }
    }

    void record(llvm::GlobalValue& value) {
        rewrites.push_back({&value, value.getName().str(), value.getLinkage(),
            value.getVisibility(), value.isDSOLocal()});
    }
};

inline std::optional<NativeUnitPlan> plan_native_units(
    llvm::Module& module, std::stop_token stop = {}, bool import_small_leaves = true,
    const NativeDependencyScan* previous = nullptr,
    const std::unordered_set<const llvm::GlobalValue*>& dirty = {}, bool expand_meta_inline = false, std::string* fallback = nullptr) {
    const auto unsupported = [&](std::string reason) -> std::optional<NativeUnitPlan> {
        if (fallback) *fallback = std::move(reason);
        return std::nullopt;
    };
    // This partitioner is exclusively for the host executable link. Strong
    // definitions in a main ELF or PE executable bind locally; DLL imports,
    // semantic interposition, unusual visibility and other formats are not
    // covered by that policy.
    const llvm::Triple triple(module.getTargetTriple());
    if (!(triple.isOSLinux() && triple.isOSBinFormatELF()) &&
        !(triple.isOSWindows() && triple.isOSBinFormatCOFF())) return unsupported("unsupported object format");
    // O0 debug metadata is kept in file-local shards, including LLVM's
    // compile-unit, source-location and local-variable records. Optimized
    // debug, unusual metadata, and other unsupported module-wide constructs
    // stay on the established monolithic path.
    const bool debug_module = module.getNamedMetadata("llvm.dbg.cu") != nullptr;
    if (stop.stop_requested() || !module.alias_empty() || !module.ifunc_empty() ||
        !module.getModuleInlineAsm().empty() || (debug_module && (import_small_leaves || expand_meta_inline)) ||
        module.getSemanticInterposition())
        return unsupported("unsupported module-wide state or debug configuration");

    for (const auto& metadata : module.named_metadata())
        if (metadata.getName() != "llvm.module.flags" && metadata.getName() != "llvm.ident" &&
            !(debug_module && metadata.getName() == "llvm.dbg.cu"))
            return unsupported("unsupported named metadata: " + metadata.getName().str());

    // Restore every temporary symbol rewrite on all exits. The plan is
    // exclusively held while querying/printing/materializing this revision.
    NativeUnitPlan plan(module);
    auto* canonical = plan.canonical;
    using Global = const llvm::GlobalValue*;
    using UnitKey=std::string;
    std::unordered_map<Global, UnitKey> owners;
    std::unordered_map<Global, size_t> canonical_order;
    std::unordered_set<Global> leaves;
    std::map<UnitKey,std::unordered_set<Global>> imports;

    for (auto& global : canonical->global_values()) {
        if (stop.stop_requested()) return std::nullopt;
        canonical_order.emplace(&global, canonical_order.size());
        if (global.isUsedByMetadata() || global.getName().starts_with("__cinnabar_native_unit_local_"))
            return unsupported("metadata reference or reserved symbol: " + global.getName().str());
        if (const auto* object = llvm::dyn_cast<llvm::GlobalObject>(&global); object && object->hasMetadata()) {
            if (!debug_module || !llvm::isa<llvm::Function>(object)) return unsupported("unsupported global metadata: " + global.getName().str());
            llvm::SmallVector<std::pair<unsigned, llvm::MDNode*>, 4> metadata;
            object->getAllMetadata(metadata);
            if (std::any_of(metadata.begin(), metadata.end(), [](const auto& item) {
                    return item.first != llvm::LLVMContext::MD_dbg;
                })) return unsupported("unsupported function metadata: " + global.getName().str());
        }
        // The current Cinnabar executable lowering does not attach these
        // special function operands. Their cross-unit semantics need a
        // separate proof rather than an incomplete prototype clone.
        if (const auto* function = llvm::dyn_cast<llvm::Function>(&global);
            function && (function->hasPersonalityFn() || function->hasPrefixData() ||
                function->hasPrologueData() || function->hasGC()))
            return unsupported("unsupported function ABI state: " + global.getName().str());
        if (global.isDeclaration()) continue;
        if (!global.hasName() || global.hasComdat() || global.hasPartition() || global.hasSection() ||
            global.hasDLLImportStorageClass() || global.hasDLLExportStorageClass() ||
            global.hasProtectedVisibility()) return unsupported("unsupported definition attributes: " + global.getName().str());
        // CBI meta-inline definitions are available_externally: their bodies
        // are legal to clone for inlining, but the callable symbol remains
        // owned by the producing archive. Never promote them to a definition.
        const bool imported_body = global.hasAvailableExternallyLinkage() &&
            llvm::isa<llvm::Function>(global);
        if (!(global.hasLocalLinkage() || global.hasExternalLinkage() || imported_body ||
            (global.hasAppendingLinkage() && native_unit_appending(global.getName()))))
            return unsupported("unsupported linkage: " + global.getName().str());
        // Do not change the binding of an unresolved declaration or an
        // available_externally body: its native definition lives elsewhere.
        if (global.hasExternalLinkage() && !global.isDSOLocal()) {
            plan.record(global);
            global.setDSOLocal(true);
        }
        // The native definition is its own cache boundary, not a bucket
        // shared with unrelated source functions. LLVM symbol identity is
        // stable across insertion/removal; the complete name (not a truncated
        // hash) distinguishes overloaded/template instances.
        auto bucket = global.hasAppendingLinkage() ? std::string("startup") :
            llvm::isa<llvm::Function>(global) ? "function:" + global.getName().str() :
            "data:" + std::to_string(native_unit_bucket(global.getName()));
        // Debug function groups are file-local: a source checksum/line edit
        // should not scatter every function from that file over all shards.
        if (debug_module)
            if (const auto* function = llvm::dyn_cast<llvm::Function>(&global))
                if (const auto* subprogram = function->getSubprogram())
                    if (const auto* file = subprogram->getFile())
                        bucket = "debug-file:" + file->getDirectory().str() + "/" + file->getFilename().str();
        owners.emplace(&global, bucket);
        std::shared_ptr<const NativeDefinitionDependencies> dependencies;
        if (previous && !dirty.contains(&global)) {
            const auto old = previous->find(&global);
            if (old != previous->end()) dependencies = old->second;
        }
        if (!dependencies) {
            auto record = std::make_shared<NativeDefinitionDependencies>();
            if (!native_unit_references(global, [&](Global value) { record->references.push_back(value); }))
                return unsupported("unsupported operand in " + global.getName().str());
            if (const auto* function = llvm::dyn_cast<llvm::Function>(&global);
                (import_small_leaves || expand_meta_inline) && function) {
                record->leaf = import_small_leaves && record->references.empty() && native_unit_leaf(*function);
                for (const auto& block : *function)
                    for (const auto& instruction : block)
                        if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                            if (const auto* callee = call->getCalledFunction())
                                record->direct_calls.push_back(callee);
            }
            dependencies = std::move(record);
        }
        if (dependencies->leaf) leaves.insert(&global);
        plan.dependencies.emplace(&global, std::move(dependencies));
    }

    // Keep appending lists and their direct referenced definitions in one
    // native object, preserving ctor ordering and llvm.used retention.
    for (const auto& [global, record] : plan.dependencies)
        if (global->hasAppendingLinkage())
            for (const auto* ref : record->references)
                if (auto owner = owners.find(ref); owner != owners.end()) owner->second = "startup";

    // Cross-unit local references require a single real, named definition.
    std::unordered_set<Global> promote;
    for (const auto& [global, record] : plan.dependencies)
        for (const auto* ref : record->references) {
            const auto target = owners.find(ref);
            if (target == owners.end() || target->second == owners.at(global)) continue;
            if (const auto* storage = llvm::dyn_cast<llvm::GlobalVariable>(ref);
                storage && storage->isThreadLocal()) return unsupported("cross-unit TLS reference: " + ref->getName().str());
            if (ref->hasAppendingLinkage()) return unsupported("cross-unit appending reference: " + ref->getName().str());
            if (ref->hasLocalLinkage()) promote.insert(ref);
        }

    const auto recursive = expand_meta_inline ? recursive_native_functions(plan.dependencies) :
        std::unordered_set<const llvm::Function*>{};
    const auto mandatory = [&](const llvm::Function* function) {
        return expand_meta_inline && owners.contains(function) && !recursive.contains(function) &&
            function->hasFnAttribute(llvm::Attribute::AlwaysInline);
    };

    // The owner retains one callable definition, except for available_externally
    // bodies whose callable definition is in a linked library. Import mandatory nonrecursive
    // meta-inline bodies transitively wherever they are directly called;
    // ordinary calls still use their stable native symbol. Optional small
    // leaves remain independent O2 imports, not a language requirement.
    std::map<UnitKey,std::unordered_set<Global>> owned;
    for (const auto& [global, bucket] : owners) owned[bucket].insert(global);
    for (const auto& [bucket, definitions] : owned) {
        if (stop.stop_requested()) return std::nullopt;
        std::vector<Global> pending(definitions.begin(), definitions.end());
        std::unordered_set<Global> visited;
        while (!pending.empty()) {
            const auto* definition = pending.back(); pending.pop_back();
            if (!visited.insert(definition).second) continue;
            for (const auto* callee : plan.dependencies.at(definition)->direct_calls) {
                if (mandatory(callee)) {
                    if (owners.at(callee) != bucket) imports[bucket].insert(callee);
                    pending.push_back(callee);
                } else if (leaves.contains(callee) && owners.at(callee) != bucket) {
                    imports[bucket].insert(callee);
                }
            }
        }
        // Importing a body introduces new cross-unit references even if the
        // original callee and its private storage/helper were co-located.
        for (const auto* body : imports[bucket])
            for (const auto* ref : plan.dependencies.at(body)->references) {
                const auto target = owners.find(ref);
                if (target == owners.end() || target->second == bucket) continue;
                if (const auto* storage = llvm::dyn_cast<llvm::GlobalVariable>(ref);
                    storage && storage->isThreadLocal()) return unsupported("cross-unit TLS reference: " + ref->getName().str());
                if (ref->hasAppendingLinkage()) return unsupported("cross-unit appending reference: " + ref->getName().str());
                if (ref->hasLocalLinkage()) promote.insert(ref);
            }
    }

    for (auto& global : canonical->global_values())
        if (promote.contains(&global)) {
            // Renaming a debug-bearing local function would also require
            // rebuilding its debugger linkage identity. Fall back instead.
            if (debug_module)
                if (const auto* function = llvm::dyn_cast<llvm::Function>(&global); function && function->getSubprogram())
                    return unsupported("cross-unit debug symbol: " + global.getName().str());
            const auto name = native_unit_local_name(global.getName());
            if (canonical->getNamedValue(name)) return unsupported("promoted native symbol collision: " + name);
            plan.record(global);
            global.setName(name);
            global.setLinkage(llvm::GlobalValue::ExternalLinkage);
            global.setVisibility(llvm::GlobalValue::HiddenVisibility);
            global.setDSOLocal(true);
        }

    std::vector<NativeUnitDescription> parts;
    for (auto& [bucket, owned_definitions] : owned) {
        if (stop.stop_requested()) return std::nullopt;
        auto definitions = std::move(owned_definitions);
        definitions.insert(imports[bucket].begin(), imports[bucket].end());
        auto required = definitions;
        for (const auto* definition : definitions) {
            const auto& refs = plan.dependencies.at(definition)->references;
            required.insert(refs.begin(), refs.end());
        }
        // Only this shard's actual definitions and prototype references are
        // enumerated, in canonical order, rather than scanning the entire
        // module and then discarding thousands of irrelevant declarations.
        std::vector<Global> ordered(required.begin(), required.end());
        std::sort(ordered.begin(), ordered.end(), [&](Global a, Global b) {
            return canonical_order.at(a) < canonical_order.at(b);
        });
        std::vector<std::string> required_inline;
        if (expand_meta_inline) {
            for (const auto* definition : definitions)
                for (const auto* callee : plan.dependencies.at(definition)->direct_calls)
                    if (mandatory(callee)) required_inline.push_back(callee->getName().str());
            std::sort(required_inline.begin(), required_inline.end());
            required_inline.erase(std::unique(required_inline.begin(), required_inline.end()), required_inline.end());
        }
        parts.push_back({module.getModuleIdentifier() + ".unit." + bucket,
            std::move(ordered), std::move(definitions), std::move(imports[bucket]), std::move(required_inline)});
    }
    if (parts.empty()) return unsupported("no native definitions");
    plan.units = std::move(parts);
    return plan;
}

// The complete-materialization interface remains available for baseline
// equivalence proofs and clients that need all canonical units.
inline std::optional<std::vector<std::unique_ptr<llvm::Module>>> partition_native_units(
    llvm::Module& module, std::stop_token stop = {}) {
    auto plan = plan_native_units(module, stop);
    if (!plan) return std::nullopt;
    std::vector<std::unique_ptr<llvm::Module>> parts;
    for (const auto& unit : plan->units) {
        if (stop.stop_requested()) return std::nullopt;
        auto materialized = unit.clone(*plan->canonical);
        if (!materialized || llvm::verifyModule(*materialized)) return std::nullopt;
        parts.push_back(std::move(materialized));
    }
    return parts;
}

}
