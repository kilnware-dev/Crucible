#include "backend/llvm/native_cache.hpp"
#include "backend/llvm/native_units.hpp"
#include "backend/llvm/native_emit.hpp"

#include <llvm/ADT/SmallVector.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Object/ArchiveWriter.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <chrono>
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
core::Result<UnitBytes> emit_unit(const llvm::Module& canonical, llvm::TargetMachine& machine,
    CompilationTimings& timings, std::stop_token stop) {
    auto module = llvm::CloneModule(canonical);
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
        std::unique_ptr<llvm::Module> canonical;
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
    std::map<std::string, Unit> next;
    std::size_t next_bytes = 0;
    std::vector<llvm::NewArchiveMember> members;
    std::vector<UnitBytes> owners;
    members.reserve(parts->size()); owners.reserve(parts->size());
    const bool windows = llvm::Triple(canonical.getTargetTriple()).isOSWindows();
    std::set<const llvm::LLVMContext*> contexts{context.get()};
    // Each unit key covers exact canonical IR, all transitive selected leaf
    // imports and declarations, layout, linkage, calling conventions/attrs.
    // We compare bytes, rather than relying on a hash with collision risk.
    for (auto& part : *parts) {
        if (stop.stop_requested()) return std::unexpected(failure("compilation cancelled"));
        auto key = part->getModuleIdentifier();
        if (next.contains(key)) return std::unexpected(failure("duplicate native unit identity"));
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
                unit.canonical = std::move(old->second.canonical);
            }
        } else {
            auto object = emit_unit(*part, machine, timings, stop);
            if (!object) return std::unexpected(object.error());
            unit.bitcode = std::move(bytes);
            unit.object = std::move(*object);
            ++timings.native_units_compiled;
        }
        if (!unit.canonical) {
            unit.context = context;
            unit.canonical = std::move(part);
        }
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
            next.emplace(std::move(key), std::move(unit));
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
