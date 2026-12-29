#include "backend/llvm/native_cache.hpp"
#include "backend/llvm/native_units.hpp"
#include "backend/llvm/native_projection.hpp"
#include "backend/llvm/native_ir.hpp"
#include "backend/llvm/native_emit.hpp"

#include <llvm/ADT/SmallVector.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Object/ArchiveWriter.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/IPO/AlwaysInliner.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <map>
#include <set>

namespace backend {
namespace {
using Clock = std::chrono::steady_clock;
using UnitBytes = std::shared_ptr<const std::string>;

core::Error failure(std::string message) {
    return core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)};
}

std::string canonical_bytes(const llvm::Module& module) {
    llvm::SmallVector<char, 0> bytes;
    llvm::raw_svector_ostream stream(bytes);
    llvm::WriteBitcodeToFile(module, stream);
    return {bytes.data(), bytes.size()};
}

// Mandatory direct calls are expanded in the disposable unit, at O0 as
// well as O2. Required names are certified by the complete native call graph
// before slicing; even a surviving prototype-only call is a failure.
core::Result<void> expand_required_inline(llvm::Module& module, llvm::TargetMachine& machine,
    const std::vector<std::string>& required, CompilationTimings& timings, std::stop_token stop) {
    if (required.empty()) return {};
    if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
    const auto start = Clock::now();
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager cgscc;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder passes(&machine);
    passes.registerModuleAnalyses(modules); passes.registerCGSCCAnalyses(cgscc);
    passes.registerFunctionAnalyses(functions); passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops, functions, cgscc, modules);
    llvm::ModulePassManager forced;
    forced.addPass(llvm::AlwaysInlinerPass());
    (void)forced.run(module, modules);
    timings.optimization += Clock::now() - start;
    if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
    const auto verification = Clock::now();
    for (const auto& caller : module)
        for (const auto& block : caller)
            for (const auto& instruction : block)
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                    if (const auto* callee = call->getCalledFunction();
                        callee && std::binary_search(required.begin(), required.end(), callee->getName().str()))
                        return std::unexpected(failure("could not expand non-recursive meta inline function: " +
                            callee->getName().str()));
    if (llvm::verifyModule(module, &llvm::errs()))
        return std::unexpected(failure("LLVM rejected explicit inline native unit"));
    timings.optimized_verification += Clock::now() - verification;
    return {};
}

// Optimize only a disposable copy. The resident canonical unit is never
// destructively optimized or fed into the target's mutable machine pipeline.
core::Result<UnitBytes> emit_owned_unit(std::unique_ptr<llvm::Module> module, llvm::TargetMachine& machine,
    CompilationTimings& timings, std::stop_token stop, bool optimize,
    const std::vector<std::string>& required_inline) {
    auto forced = expand_required_inline(*module, machine, required_inline, timings, stop);
    if (!forced) return std::unexpected(forced.error());
    if (optimize) {
        auto optimized = optimize_native_module(*module, machine, timings, stop);
        if (!optimized) return std::unexpected(optimized.error());
    }
    llvm::SmallVector<char, 0> bytes;
    llvm::raw_svector_ostream stream(bytes);
    const auto start = Clock::now();
    llvm::legacy::PassManager codegen;
    if (machine.addPassesToEmitFile(codegen, stream, nullptr, llvm::CodeGenFileType::ObjectFile))
        return std::unexpected(failure("LLVM cannot emit a native unit object"));
    codegen.run(*module);
    timings.native_codegen += Clock::now() - start;
    if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
    if (bytes.empty()) return std::unexpected(failure("LLVM emitted an empty native unit object"));
    return std::make_shared<const std::string>(bytes.data(), bytes.size());
}

struct DirtyUnit {
    const llvm::Module* canonical;
    std::string_view bitcode;
    std::string identifier;
    const std::vector<std::string>* required_inline;
};

// Each parallel worker has a private LLVM context, target machine and pass
// managers. No worker touches a shared module or mutates the resident cache.
core::Result<std::vector<UnitBytes>> emit_dirty_units(const std::vector<DirtyUnit>& work,
    llvm::TargetMachine& machine, CompilationTimings& timings, std::stop_token stop, bool optimize) {
    std::vector<UnitBytes> objects(work.size());
    if (work.empty()) return objects;
    const auto start = Clock::now();
    // Limit expensive LLVM contexts, independently of the number of source
    // files or physical units. A single dirty unit avoids bitcode roundtrip.
    constexpr unsigned max_parallel_contexts = 8;
    const auto count = std::min<std::size_t>({work.size(), max_parallel_contexts,
        std::max(1u, std::thread::hardware_concurrency())});
    timings.native_workers = count;
    if (count == 1) {
        for (std::size_t i = 0; i < work.size(); ++i) {
            if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
            auto object = emit_owned_unit(llvm::CloneModule(*work[i].canonical), machine, timings, stop, optimize, *work[i].required_inline);
            if (!object) return std::unexpected(object.error());
            objects[i] = std::move(*object);
        }
        timings.native_worker_wall = Clock::now() - start;
        return objects;
    }

    const auto triple = machine.getTargetTriple();
    const auto cpu = machine.getTargetCPU().str(), features = machine.getTargetFeatureString().str();
    const auto options = machine.Options;
    const auto relocation = machine.getRelocationModel();
    const auto code_model = machine.getCodeModel();
    const auto opt_level = machine.getOptLevel();
    const auto& target = machine.getTarget();
    std::atomic_size_t cursor{0};
    std::atomic_bool failed{false};
    std::vector<CompilationTimings> per_unit(work.size());
    std::vector<std::optional<core::Error>> errors(work.size());
    std::vector<std::optional<core::Error>> worker_errors(count);
    std::vector<std::jthread> workers;
    workers.reserve(count);
    for (std::size_t worker = 0; worker < count; ++worker) {
        workers.emplace_back([&, worker] {
            try {
#if LLVM_VERSION_MAJOR < 21
                const auto spelling = triple.str();
#else
                const auto& spelling = triple;
#endif
                std::unique_ptr<llvm::TargetMachine> native(target.createTargetMachine(spelling, cpu, features,
                    options, relocation, code_model, opt_level));
                if (!native) {
                    worker_errors[worker] = failure("could not create native unit worker target machine");
                    failed.store(true, std::memory_order_release); return;
                }
                while (!stop.stop_requested() && !failed.load(std::memory_order_acquire)) {
                    const auto i = cursor.fetch_add(1, std::memory_order_relaxed);
                    if (i >= work.size()) break;
                    llvm::LLVMContext private_context;
                    auto parsed = llvm::parseBitcodeFile(llvm::MemoryBufferRef(
                        llvm::StringRef(work[i].bitcode.data(), work[i].bitcode.size()), work[i].identifier), private_context);
                    if (!parsed) {
                        errors[i] = failure("could not deserialize native unit: " + llvm::toString(parsed.takeError()));
                        failed.store(true, std::memory_order_release); break;
                    }
                    (*parsed)->setModuleIdentifier(work[i].identifier);
                    if (!native->isCompatibleDataLayout((*parsed)->getDataLayout())) {
                        errors[i] = failure("native unit worker data layout mismatch");
                        failed.store(true, std::memory_order_release); break;
                    }
                    auto result = emit_owned_unit(std::move(*parsed), *native, per_unit[i], stop, optimize, *work[i].required_inline);
                    if (!result) {
                        errors[i] = std::move(result.error());
                        failed.store(true, std::memory_order_release); break;
                    }
                    objects[i] = std::move(*result);
                }
            } catch (const std::exception& e) {
                worker_errors[worker] = failure(std::string("native unit worker failed: ") + e.what());
                failed.store(true, std::memory_order_release);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    timings.native_worker_wall = Clock::now() - start;
    for (const auto& unit : per_unit) {
        timings.optimization += unit.optimization;
        timings.optimized_verification += unit.optimized_verification;
        timings.native_codegen += unit.native_codegen;
    }
    if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
    for (auto& error : errors) if (error) return std::unexpected(std::move(*error));
    for (auto& error : worker_errors) if (error) return std::unexpected(std::move(*error));
    for (const auto& object : objects) if (!object) return std::unexpected(failure("missing native unit result"));
    return objects;
}

std::string target_key(const llvm::Module& module, const llvm::TargetMachine& machine, bool optimize, bool expand_meta_inline) {
    return llvm::Triple(module.getTargetTriple()).str() + '\n' + module.getDataLayout().getStringRepresentation() + '\n' +
        machine.getTargetCPU().str() + '\n' + machine.getTargetFeatureString().str() + '\n' +
        std::to_string(static_cast<unsigned>(machine.getRelocationModel())) + '\n' +
        std::to_string(static_cast<unsigned>(machine.getCodeModel())) + '\n' + (optimize ? "O2" : "O0") +
        (module.getNamedMetadata("llvm.dbg.cu") ? ":debug" : ":plain") +
        (expand_meta_inline ? ":meta-inline" : ":ordinary");
}
} // namespace

struct NativeBuildCache::Impl {
    struct Symbol {
        std::string name;
        NativeRecordRole role{};
        llvm::GlobalValue::LinkageTypes linkage{};
        llvm::GlobalValue::VisibilityTypes visibility{};
        bool dso_local{};
        bool operator==(const Symbol&) const = default;
    };
    struct Unit {
        UnitBytes bitcode;
        UnitBytes object;
        std::vector<NativeUnitRecord> records;
        std::vector<Symbol> symbols;
        std::vector<std::string> required_inline;
    };
    std::map<std::string, Unit> units;
    std::string target;
    std::optional<NativeProjection> projection;
    std::unique_ptr<NativeIRState> lowered_ir;
    NativeDependencyScan dependencies;
    u64 native_generation{};
    std::size_t bytes{}, last_materialized{}, charge{};
    ~Impl() { core::ResidentBudget::release(charge); }
    static constexpr std::size_t byte_limit = 192 * 1024 * 1024;
};

NativeBuildCache::NativeBuildCache() : impl(std::make_unique<Impl>()) {}
NativeBuildCache::~NativeBuildCache() = default;
std::size_t NativeBuildCache::last_materialized_units() const { return impl->last_materialized; }
std::unique_ptr<NativeIRState> NativeBuildCache::take_lowered_ir() { return std::move(impl->lowered_ir); }
void NativeBuildCache::store_lowered_ir(std::unique_ptr<NativeIRState> ir) { impl->lowered_ir = std::move(ir); }
void NativeBuildCache::clear_resident() { impl = std::make_unique<Impl>(); }

core::Result<bool> emit_native_units(NativeBuildCache& cache, llvm::Module& canonical,
    std::shared_ptr<llvm::LLVMContext> context, llvm::TargetMachine& machine,
    const std::filesystem::path& archive, CompilationTimings& timings, std::stop_token stop,
    bool optimize, const NativeFragmentRevision* revision, bool expand_meta_inline, const core::ReclaimResident& reclaim) {
    (void)context;
    const auto partition_start = Clock::now();
    auto& state = *cache.impl;
    auto target = target_key(canonical, machine, optimize, expand_meta_inline);
    if (state.target != target) {
        state.units.clear(); state.projection.reset(); state.dependencies.clear(); state.bytes = 0;
        core::ResidentBudget::release(state.charge);
        state.charge = 0;
        state.native_generation = 0; state.target = std::move(target);
    }
    const bool direct = revision && revision->exact_dirty_inputs && revision->base &&
        revision->base == state.native_generation;
    std::unordered_set<const llvm::GlobalValue*> dirty_values;
    if (direct) dirty_values.insert(revision->dirty.begin(), revision->dirty.end());
    auto plan = plan_native_units(canonical, stop, optimize,
        direct ? &state.dependencies : nullptr, dirty_values, expand_meta_inline, &timings.native_fallback);
    if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
    if (!plan || plan->units.empty()) {
        if (timings.native_fallback.empty()) timings.native_fallback = "empty native unit plan";
        return false;
    }
    std::optional<NativeProjection> projection;
    if (!direct) projection = project_native_records(*plan->canonical,
        state.projection ? &*state.projection : nullptr, stop);
    timings.native_projection_used = static_cast<bool>(projection);
    if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
    const bool comparable = projection && state.projection &&
        projection->context == state.projection->context;

    using Unit = NativeBuildCache::Impl::Unit;
    struct Planned {
        std::string key;
        Unit unit;
        std::unique_ptr<llvm::Module> dirty;
    };
    std::vector<Planned> planned;
    planned.reserve(plan->units.size());
    std::vector<std::size_t> dirty_indices;
    std::set<std::string> identities;
    std::size_t materialized = 0;
    for (const auto& description : plan->units) {
        if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
        auto key = description.identifier;
        if (!identities.insert(key).second) return std::unexpected(failure("duplicate native unit identity"));
        Unit unit;
        unit.required_inline = description.required_inline;
        bool dirty_definition = false;
        for (const auto* global : description.ordered) {
            const auto role = description.imports.contains(global) ? NativeRecordRole::imported :
                description.definitions.contains(global) ? NativeRecordRole::definition :
                NativeRecordRole::declaration;
            unit.symbols.push_back({global->getName().str(), role, global->getLinkage(),
                global->getVisibility(), global->isDSOLocal()});
            if (dirty_values.contains(global) && (role != NativeRecordRole::declaration ||
                llvm::isa<llvm::GlobalVariable>(global)))
                dirty_definition = true;
            if (projection) {
                auto record = projection->symbols.find(global->getName().str());
                if (record == projection->symbols.end()) {
                    timings.native_fallback = "missing projected symbol: " + global->getName().str();
                    return false;
                }
                unit.records.push_back({role, role == NativeRecordRole::declaration ?
                    record->second.prototype : record->second.definition});
            }
        }
        ++timings.native_units_total;
        auto old = state.units.find(key);
        const bool unchanged_graph = direct && !dirty_definition && old != state.units.end() &&
            unit.symbols == old->second.symbols && unit.required_inline == old->second.required_inline;
        const bool unchanged_projection = comparable && old != state.units.end() && !unit.records.empty() &&
            unit.records == old->second.records && unit.required_inline == old->second.required_inline;
        if (old != state.units.end() && old->second.object && (unchanged_graph || unchanged_projection)) {
            // Certified unchanged semantic declarations/bodies plus exact
            // native dependency membership are sufficient on the retained
            // path. Otherwise use complete projected IR equality. No LLVM
            // shard, verifier, or bitcode encoder is touched on either hit.
            unit.bitcode = old->second.bitcode;
            unit.object = old->second.object;
            ++timings.native_units_reused;
            planned.push_back({std::move(key), std::move(unit), nullptr});
            continue;
        }

        ++materialized;
        auto part = description.clone(*plan->canonical);
        if (!part || llvm::verifyModule(*part)) {
            timings.native_fallback = "invalid native unit: " + key;
            return false;
        }
        unit.bitcode = std::make_shared<const std::string>(canonical_bytes(*part));
        // Keep exact bitcode equality as an additional conservative hit path
        // when a context/record change affected more units than necessary or
        // the projection encountered an unsupported IR form.
        if (old != state.units.end() && old->second.bitcode && *old->second.bitcode == *unit.bitcode && old->second.object &&
            unit.required_inline == old->second.required_inline) {
            unit.object = old->second.object;
            ++timings.native_units_reused;
            part.reset();
        } else {
            dirty_indices.push_back(planned.size());
        }
        planned.push_back({std::move(key), std::move(unit), std::move(part)});
    }
    timings.native_partition = Clock::now() - partition_start;
    timings.native_units_materialized = materialized;
    std::vector<DirtyUnit> dirty;
    dirty.reserve(dirty_indices.size());
    for (const auto index : dirty_indices) {
        const auto& item = planned[index];
        dirty.push_back({item.dirty.get(), *item.unit.bitcode, item.key, &item.unit.required_inline});
    }
    auto generated = emit_dirty_units(dirty, machine, timings, stop, optimize);
    if (!generated) return std::unexpected(generated.error());
    timings.native_units_compiled = generated->size();
    for (std::size_t i = 0; i < dirty_indices.size(); ++i)
        planned[dirty_indices[i]].unit.object = std::move((*generated)[i]);

    // Collect immutable objects in canonical partition order, regardless of
    // the order in which optimization workers finished.
    std::map<std::string, Unit> next;
    std::size_t next_bytes = 0;
    std::vector<llvm::NewArchiveMember> members;
    std::vector<UnitBytes> owners;
    members.reserve(planned.size()); owners.reserve(planned.size());
    const bool windows = llvm::Triple(canonical.getTargetTriple()).isOSWindows();
    for (auto& plan : planned) {
        auto& unit = plan.unit;
        const auto member_name = "unit-" + std::to_string(members.size()) + (windows ? ".obj" : ".o");
        owners.push_back(unit.object);
        llvm::NewArchiveMember member;
        // MemoryBuffer wraps the immutable object without copying; owners
        // keeps every buffer alive through deterministic archive emission.
        member.Buf = llvm::MemoryBuffer::getMemBuffer(*unit.object, member_name, false);
        member.MemberName = member.Buf->getBufferIdentifier();
        members.push_back(std::move(member));
        const auto size = unit.bitcode->size() + unit.object->size();
        if (size <= NativeBuildCache::Impl::byte_limit - next_bytes) {
            next_bytes += size;
            next.emplace(std::move(plan.key), std::move(unit));
        }
    }
    if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
    const auto archiving = Clock::now();
    auto error = llvm::writeArchive(archive.string(), members, llvm::SymtabWritingMode::NormalSymtab,
        windows ? llvm::object::Archive::K_COFF : llvm::object::Archive::K_GNU, true, false);
    timings.native_archive = Clock::now() - archiving;
    if (error) return std::unexpected(failure("could not package native units: " + llvm::toString(std::move(error))));
    if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
    // Account for immutable bitcode, objects, projected IR records, and
    // graph metadata in the same resident budget as the semantic/LLVM states.
    std::size_t charge = next_bytes;
    if (projection) {
        charge += projection->context.size();
        for (const auto& [name, records] : projection->symbols) {
            charge += sizeof(records) + name.size() + records.definition->size();
            if (records.prototype != records.definition) charge += records.prototype->size();
        }
    }
    for (const auto& [key, unit] : next) {
        charge += sizeof(unit) + key.size() + unit.records.size() * sizeof(NativeUnitRecord);
        for (const auto& symbol : unit.symbols) charge += sizeof(symbol) + symbol.name.size();
        for (const auto& name : unit.required_inline) charge += sizeof(name) + name.size();
    }
    if (revision && revision->retained_module) {
        for (const auto& [value, dependencies] : plan->dependencies)
            charge += sizeof(value) + sizeof(*dependencies) +
                dependencies->references.size() * sizeof(const llvm::GlobalValue*) +
                dependencies->direct_calls.size() * sizeof(const llvm::Function*);
    }
    state.units.clear();
    state.projection.reset();
    state.dependencies.clear();
    core::ResidentBudget::release(state.charge);
    state.charge = 0;
    state.bytes = 0;
    state.native_generation = 0;
    state.last_materialized = materialized;
    if (core::ResidentBudget::acquire(charge, reclaim)) {
        state.units = std::move(next);
        state.projection = std::move(projection);
        state.bytes = next_bytes;
        state.charge = charge;
        timings.native_retained_fragment_bytes = charge;
        state.native_generation = revision ? revision->generation : 0;
        if (revision && revision->retained_module) state.dependencies = std::move(plan->dependencies);
    }
    return true;
}

} // namespace backend
