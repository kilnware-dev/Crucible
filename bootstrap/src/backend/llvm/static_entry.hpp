#pragma once

#include "core/diagnostic.hpp"
#include "core/native_entry.hpp"
#include "intermediate/native_symbol.hpp"
#include "intermediate/program.hpp"

#include <llvm/ADT/SmallVector.h>

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <filesystem>
#include <memory>
#include <stop_token>
#include <unordered_set>
#include <vector>

namespace backend {

// A module partition follows native function and constant/global references,
// including captured-lambda function addresses and global initializers.
struct NativeDefinitionClosure {
    std::unordered_set<const llvm::GlobalValue*> definitions;
    std::unordered_set<const llvm::Value*> visited;
    const llvm::GlobalValue* boundary{};

    void visit(const llvm::Value* value) {
        if (!visited.insert(value).second) return;
        if (const auto* global = llvm::dyn_cast<llvm::GlobalValue>(value)) {
            if (global == boundary || global->isDeclaration()) return;
            definitions.insert(global);
            if (const auto* function = llvm::dyn_cast<llvm::Function>(global))
                for (const auto& block : *function)
                    for (const auto& instruction : block)
                        for (const auto& operand : instruction.operands()) visit(operand.get());
            for (const auto& operand : global->operands()) visit(operand.get());
        } else if (const auto* constant = llvm::dyn_cast<llvm::Constant>(value)) {
            for (const auto& operand : constant->operands()) visit(operand.get());
        }
    }
};

inline std::unordered_set<std::string> public_static_symbols(const intermediate::Program& program,
    const IdentifierTable& identifiers) {
    std::unordered_set<usize> public_methods;
    for (const auto& type : program.classes)
        if (type.exported)
            for (const auto method : type.methods) public_methods.insert(method.index());
    std::unordered_set<std::string> symbols;
    for (const auto& function : program.functions) {
        if (function.external || function.inline_imported) continue;
        const bool public_method = function.declaration.index &&
            public_methods.contains(function.declaration.index.index());
        if (!function.exported && !public_method && !function.native_extern && function.function_abi.empty()) continue;
        auto name = std::string(identifiers.find(function.name));
        if (!function.native_symbol.empty()) name = function.native_symbol;
        else if (function.native_extern || !function.function_abi.empty()) {
            const auto separator = name.rfind("::");
            if (separator != std::string::npos) name.erase(0, separator + 2);
        } else {
            name = intermediate::NativeMangler(program, identifiers).function(function) + "#" +
                std::to_string(function.id.index());
        }
        symbols.insert(std::move(name));
    }
    return symbols;
}

// A static provider's CRT entry, implementation and rest of the library
// occupy separate archive members. An ordinary consumer pulls the CRT entry;
// a test-enabled consumer can call the implementation through its own witness
// wrapper. A static-library check pulls neither entry member.
inline core::Result<std::vector<std::unique_ptr<llvm::Module>>> separate_static_entry(
    std::unique_ptr<llvm::Module>& module, const intermediate::Program& program,
    const IdentifierTable& identifiers) {
    std::vector<std::unique_ptr<llvm::Module>> parts;
    auto& library = *module;
    auto* entry = library.getFunction("main");
    if (!entry || entry->isDeclaration()) return parts;

    const auto fail = [](std::string message) -> core::Result<std::vector<std::unique_ptr<llvm::Module>>> {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    const auto provider_name = core::archive_entry_symbol(program.library_name);
    const auto anchor_name = provider_name + "_anchor";
    if (library.getNamedValue(provider_name) || library.getNamedValue(anchor_name))
        return fail("reserved static provider entry symbol is already defined");

    // Retain the former single-object archive's global initialization even
    // when an entry calls only an application-supplied callback.
    auto* anchor = llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(library.getContext()), false),
        llvm::GlobalValue::ExternalLinkage, anchor_name, library);
    llvm::IRBuilder<> anchor_builder(llvm::BasicBlock::Create(library.getContext(), "entry", anchor));
    anchor_builder.CreateRetVoid();
    llvm::IRBuilder<> prologue(&*entry->getEntryBlock().getFirstInsertionPt());
    prologue.CreateCall(anchor);

    // Exclusively startup-reachable implementation and closure definitions
    // belong to the provider member. Public API, named storage, global
    // initializers, tests, and definitions reachable by any of them stay core.
    // In particular, a private worker calling an application callback several
    // calls after main must not introduce that unresolved reference into core.
    NativeDefinitionClosure startup;
    startup.visit(entry);
    NativeDefinitionClosure core{.boundary = entry};
    const auto public_symbols = public_static_symbols(program, identifiers);
    core.visit(anchor);
    for (const auto& definition : library.global_values()) {
        if (definition.isDeclaration() || &definition == entry) continue;
        const bool named_storage = llvm::isa<llvm::GlobalVariable>(definition) && !definition.hasLocalLinkage();
        if (!startup.definitions.contains(&definition) || named_storage ||
            public_symbols.contains(definition.getName().str())) core.visit(&definition);
    }
    std::unordered_set<const llvm::GlobalValue*> provider;
    for (const auto* definition : startup.definitions)
        if (!core.definitions.contains(definition)) provider.insert(definition);

    // Promote exactly the local definitions directly referenced across this
    // partition. They retain a single native storage/function identity.
    std::unordered_set<const llvm::Value*> visited;
    usize index = 0;
    const auto promote = [&](auto&& recurse, llvm::Value* value) -> void {
        if (!visited.insert(value).second) return;
        if (auto* global = llvm::dyn_cast<llvm::GlobalValue>(value)) {
            if (!provider.contains(global) && global->hasLocalLinkage() && !global->isDeclaration()) {
                std::string symbol;
                do {
                    symbol = provider_name + "_local_" + std::to_string(++index);
                } while (library.getNamedValue(symbol));
                global->setName(symbol);
                global->setLinkage(llvm::GlobalValue::ExternalLinkage);
                global->setVisibility(llvm::GlobalValue::HiddenVisibility);
            }
            return;
        }
        if (auto* constant = llvm::dyn_cast<llvm::Constant>(value))
            for (auto& operand : constant->operands()) recurse(recurse, operand.get());
    };
    for (auto& definition : library.global_values()) {
        if (!provider.contains(&definition)) continue;
        if (auto* function = llvm::dyn_cast<llvm::Function>(&definition))
            for (auto& block : *function)
                for (auto& instruction : block)
                    for (auto& operand : instruction.operands()) promote(promote, operand.get());
        for (auto& operand : definition.operands()) promote(promote, operand.get());
    }

    entry->setName(provider_name);
    auto* crt = llvm::Function::Create(entry->getFunctionType(), llvm::GlobalValue::ExternalLinkage, "main", library);
    llvm::IRBuilder<> builder(llvm::BasicBlock::Create(library.getContext(), "entry", crt));
    std::vector<llvm::Value*> arguments;
    for (auto& argument : crt->args()) arguments.push_back(&argument);
    builder.CreateRet(builder.CreateCall(entry, arguments));

    const auto clone = [&](const auto& selected) {
        llvm::ValueToValueMapTy values;
        auto part = llvm::CloneModule(library, values, selected);
        // LLVM's appending constructor lists belong only to the core object.
        // CloneModule may materialize their unused external declarations.
        for (const auto* symbol : {"llvm.global_ctors", "llvm.global_dtors", "llvm.used", "llvm.compiler.used"})
            if (auto* declaration = part->getNamedGlobal(symbol);
                declaration && declaration->isDeclaration() && declaration->use_empty())
                declaration->eraseFromParent();
        return part;
    };
    parts.push_back(clone([&](const llvm::GlobalValue* global) { return provider.contains(global); }));
    parts.push_back(clone([&](const llvm::GlobalValue* global) { return global == crt; }));
    auto core_module = clone([&](const llvm::GlobalValue* global) {
        return !provider.contains(global) && global != crt;
    });
    for (const auto& part : parts)
        if (llvm::verifyModule(*part, &llvm::errs())) return fail("LLVM rejected static entry member");
    if (llvm::verifyModule(*core_module, &llvm::errs())) return fail("LLVM rejected static core member");
    module = std::move(core_module);
    return parts;
}

inline core::Result<void> emit_static_entry_objects(std::unique_ptr<llvm::Module>& module, const intermediate::Program& program,
    const IdentifierTable& identifiers, llvm::TargetMachine& target_machine, std::vector<std::filesystem::path>& cleanup,
    std::vector<std::filesystem::path>& objects, std::stop_token stop) {
    const auto failure = [](std::string message) -> core::Result<void> {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, std::move(message)});
    };
    auto parts = separate_static_entry(module, program, identifiers);
    if (!parts) return std::unexpected(parts.error());
    for (auto& part : *parts) {
        llvm::SmallVector<char, 128> path;
        if (auto error = llvm::sys::fs::createTemporaryFile("crucible-entry", "obj", path))
            return failure("could not create static entry object: " + error.message());
        auto member = std::filesystem::path(std::string(path.begin(), path.end()));
        cleanup.push_back(member);
        std::error_code error;
        llvm::raw_fd_ostream stream(member.string(), error, llvm::sys::fs::OF_None);
        if (error) return failure("could not open static entry object");
        llvm::legacy::PassManager pipeline;
        if (target_machine.addPassesToEmitFile(pipeline, stream, nullptr, llvm::CodeGenFileType::ObjectFile))
            return failure("LLVM cannot emit static entry member");
        if (stop.stop_requested()) return failure("compilation cancelled");
        pipeline.run(*part);
        stream.close();
        if (stream.has_error()) return failure("could not write static entry object");
        objects.push_back(member);
    }
    return {};
}

} // namespace backend
