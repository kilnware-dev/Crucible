#include "backend/llvm/native_cache.hpp"
#include "backend/llvm/native_units.hpp"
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

// Optimize only a disposable copy. The resident canonical unit is never
// destructively optimized or fed into the target's mutable machine pipeline.
core::Result<UnitBytes> emit_owned_unit(std::unique_ptr<llvm::Module> module, llvm::TargetMachine& machine,
    CompilationTimings& timings, std::stop_token stop) {
    auto optimized = optimize_native_module(*module, machine, timings, stop);
    if (!optimized) return std::unexpected(optimized.error());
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
};

// Each parallel worker has a private LLVM context, target machine and pass
// managers. No worker touches a shared module or mutates the resident cache.
core::Result<std::vector<UnitBytes>> emit_dirty_units(const std::vector<DirtyUnit>& work,
    llvm::TargetMachine& machine, CompilationTimings& timings, std::stop_token stop) {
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
            auto object = emit_owned_unit(llvm::CloneModule(*work[i].canonical), machine, timings, stop);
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
                    auto result = emit_owned_unit(std::move(*parsed), *native, per_unit[i], stop);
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

std::string target_key(const llvm::Module& module, const llvm::TargetMachine& machine) {
    return llvm::Triple(module.getTargetTriple()).str() + '\n' + module.getDataLayout().getStringRepresentation() + '\n' +
        machine.getTargetCPU().str() + '\n' + machine.getTargetFeatureString().str() + '\n' +
        std::to_string(static_cast<unsigned>(machine.getRelocationModel())) + '\n' +
        std::to_string(static_cast<unsigned>(machine.getCodeModel()));
}
} // namespace

struct NativeBuildCache::Impl {
    struct Unit {
        std::string bitcode;
        UnitBytes object;
        // Module must be destroyed before its context (reverse member order).
        std::shared_ptr<llvm::LLVMContext> context;
        std::shared_ptr<llvm::Module> canonical;
    };
    std::map<std::string, Unit> units;
    std::string target;
    std::size_t bytes{};
    static constexpr std::size_t byte_limit = 192 * 1024 * 1024;
    static constexpr std::size_t context_limit = 4;
};

NativeBuildCache::NativeBuildCache() : impl(std::make_unique<Impl>()) {}
NativeBuildCache::~NativeBuildCache() = default;

core::Result<bool> emit_native_units(NativeBuildCache& cache, llvm::Module& canonical,
    std::shared_ptr<llvm::LLVMContext> context, llvm::TargetMachine& machine,
    const std::filesystem::path& archive, CompilationTimings& timings, std::stop_token stop) {
    const auto partition_start = Clock::now();
    auto parts = partition_native_units(canonical, stop);
    timings.native_partition = Clock::now() - partition_start;
    if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
    if (!parts || parts->empty()) return false;

    auto& state = *cache.impl;
    auto target = target_key(canonical, machine);
    if (state.target != target) {
        state.units.clear(); state.bytes = 0; state.target = std::move(target);
    }
    using Unit = NativeBuildCache::Impl::Unit;
    struct Planned { std::string key; Unit unit; };
    std::vector<Planned> planned;
    planned.reserve(parts->size());
    std::vector<std::size_t> dirty_indices;
    std::set<std::string> identities;
    std::set<const llvm::LLVMContext*> contexts{context.get()};
    // Each unit key covers exact canonical IR, all transitive selected leaf
    // imports and declarations, layout, linkage, calling conventions/attrs.
    // We compare bytes, rather than relying on a hash with collision risk.
    for (auto& part : *parts) {
        if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
        auto key = part->getModuleIdentifier();
        if (!identities.insert(key).second) return std::unexpected(failure("duplicate native unit identity"));
        if (llvm::verifyModule(*part, &llvm::errs())) return std::unexpected(failure("invalid canonical native unit"));
        auto bytes = canonical_bytes(*part);
        ++timings.native_units_total;
        Unit unit;
        auto old = state.units.find(key);
        if (old != state.units.end() && old->second.bitcode == bytes && old->second.object) {
            unit.bitcode = std::move(bytes);
            unit.object = old->second.object;
            ++timings.native_units_reused;
            // Do not grow LLVMContext generations without bound: a hit can
            // adopt the new equivalent verified canonical IR when needed.
            if (old->second.canonical && (contexts.contains(old->second.context.get()) ||
                contexts.size() < NativeBuildCache::Impl::context_limit)) {
                contexts.insert(old->second.context.get());
                unit.context = old->second.context;
                unit.canonical = old->second.canonical;
            }
        } else {
            unit.bitcode = std::move(bytes);
            dirty_indices.push_back(planned.size());
        }
        if (!unit.canonical) {
            unit.context = context;
            unit.canonical = std::move(part);
        }
        planned.push_back({std::move(key), std::move(unit)});
    }
    std::vector<DirtyUnit> dirty;
    dirty.reserve(dirty_indices.size());
    for (const auto index : dirty_indices) {
        const auto& plan = planned[index];
        dirty.push_back({plan.unit.canonical.get(), plan.unit.bitcode, plan.key});
    }
    auto generated = emit_dirty_units(dirty, machine, timings, stop);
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
        const auto size = unit.bitcode.size() + unit.object->size();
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
    state.units = std::move(next);
    state.bytes = next_bytes;
    return true;
}

} // namespace backend
