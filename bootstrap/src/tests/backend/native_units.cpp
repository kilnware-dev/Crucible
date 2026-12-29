#include "backend/llvm/native_units.hpp"
#include "backend/llvm/native_projection.hpp"
#include "backend/llvm/native_cache.hpp"

#include <catch2/catch_test_macros.hpp>
#include <llvm/AsmParser/Parser.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Support/SourceMgr.h>

static std::unique_ptr<llvm::Module> unit_fixture(llvm::LLVMContext& context) {
    llvm::SMDiagnostic diagnostic;
    auto module = llvm::parseAssemblyString(R"(
target triple = "x86_64-pc-linux-gnu"
@cell = internal global i32 8
@llvm.global_ctors = appending global [1 x {i32, ptr, ptr}] [{i32, ptr, ptr} {i32 65535, ptr @boot, ptr null}]
define internal void @boot() { store i32 10, ptr @cell
 ret void }
define i32 @leaf(i32 %x) { %z = add i32 %x, 7
 ret i32 %z }
define i32 @caller() { %n = load i32, ptr @cell
 %x = call i32 @leaf(i32 %n)
 ret i32 %x }
define ptr @address() { ret ptr @cell }
define i32 @other() { ret i32 4 }
define i32 @main() { %x = call i32 @caller()
 %p = call ptr @address()
 %n = load i32, ptr %p
 %r = add i32 %x, %n
 ret i32 %r }
)", diagnostic, context);
    REQUIRE(module);
    module->setModuleIdentifier("proof");
    return module;
}

static std::unordered_map<std::string, std::string> unit_bitcode(
    const std::vector<std::unique_ptr<llvm::Module>>& units) {
    std::unordered_map<std::string, std::string> output;
    for (const auto& unit : units) {
        std::string bytes;
        llvm::raw_string_ostream stream(bytes);
        llvm::WriteBitcodeToFile(*unit, stream);
        output.emplace(unit->getModuleIdentifier(), std::move(bytes));
    }
    return output;
}

TEST_CASE("Resident native units retain one definition and import executable leaves", "[backend][native_units]") {
    llvm::LLVMContext context;
    auto canonical = unit_fixture(context);
    REQUIRE_FALSE(canonical->getFunction("leaf")->isDSOLocal());
    REQUIRE(backend::native_unit_bucket("leaf") != backend::native_unit_bucket("caller"));
    auto units = backend::partition_native_units(*canonical);
    REQUIRE(units);
    REQUIRE_FALSE(canonical->getFunction("leaf")->isDSOLocal());
    REQUIRE(canonical->getNamedGlobal("cell")->hasLocalLinkage());
    unsigned storage = 0, emitted_leaf = 0, imported_leaf = 0, ctors = 0;
    for (const auto& unit : *units) {
        REQUIRE_FALSE(llvm::verifyModule(*unit));
        if (const auto* global = unit->getNamedGlobal(backend::native_unit_local_name("cell"));
            global && !global->isDeclaration()) {
            REQUIRE(global->hasHiddenVisibility());
            REQUIRE(global->isDSOLocal());
            ++storage;
        }
        if (const auto* global = unit->getNamedGlobal("llvm.global_ctors");
            global && !global->isDeclaration()) ++ctors;
        if (const auto* leaf = unit->getFunction("leaf"); leaf && !leaf->isDeclaration()) {
            REQUIRE(leaf->isDSOLocal());
            if (leaf->hasAvailableExternallyLinkage()) ++imported_leaf;
            else ++emitted_leaf;
        }
    }
    REQUIRE(storage == 1);
    REQUIRE(ctors == 1);
    REQUIRE(emitted_leaf == 1);
    REQUIRE(imported_leaf == 1);
}

TEST_CASE("Resident native units invalidate exactly changed and leaf-consuming bitcode", "[backend][native_units]") {
    llvm::LLVMContext context;
    auto canonical = unit_fixture(context);
    auto units = backend::partition_native_units(*canonical);
    REQUIRE(units);
    auto before = unit_bitcode(*units);

    auto* unrelated = llvm::cast<llvm::ReturnInst>(canonical->getFunction("other")->getEntryBlock().getTerminator());
    unrelated->setOperand(0, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 9));
    units = backend::partition_native_units(*canonical);
    REQUIRE(units);
    auto after = unit_bitcode(*units);
    REQUIRE(after.size() == before.size());
    unsigned misses = 0;
    for (const auto& [key, bytes] : before) if (after.at(key) != bytes) ++misses;
    REQUIRE(misses == 1);

    before = std::move(after);
    auto& add = canonical->getFunction("leaf")->getEntryBlock().front();
    add.setOperand(1, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 8));
    units = backend::partition_native_units(*canonical);
    REQUIRE(units);
    after = unit_bitcode(*units);
    REQUIRE(after.size() == before.size());
    misses = 0;
    for (const auto& [key, bytes] : before) if (after.at(key) != bytes) ++misses;
    REQUIRE(misses == 2);
}

TEST_CASE("Resident native units fall back without mutating unsupported executable IR", "[backend][native_units]") {
    llvm::LLVMContext context;
    auto canonical = unit_fixture(context);
    canonical->setSemanticInterposition(true);
    REQUIRE_FALSE(backend::partition_native_units(*canonical));
    REQUIRE(canonical->getSemanticInterposition());
    REQUIRE_FALSE(canonical->getFunction("leaf")->isDSOLocal());
    canonical = unit_fixture(context);
    canonical->getFunction("leaf")->setLinkage(llvm::GlobalValue::WeakAnyLinkage);
    REQUIRE_FALSE(backend::partition_native_units(*canonical));
    REQUIRE(canonical->getFunction("leaf")->hasWeakAnyLinkage());

    canonical = unit_fixture(context);
    canonical->getNamedGlobal("cell")->setThreadLocalMode(llvm::GlobalVariable::GeneralDynamicTLSModel);
    REQUIRE_FALSE(backend::partition_native_units(*canonical));
    REQUIRE(canonical->getNamedGlobal("cell")->hasLocalLinkage());
}

TEST_CASE("Direct native unit extraction retains executable ABI attributes and flags", "[backend][native_units]") {
    llvm::LLVMContext context;
    llvm::SMDiagnostic diagnostic;
    auto canonical = llvm::parseAssemblyString(R"(
target triple = "x86_64-pc-windows-msvc"
target datalayout = "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-n8:16:32:64-S128"
source_filename = "unit-fixture.cb"
@foreign = external dllimport global i32
@storage = internal addrspace(1) global i32 9, align 16
define fastcc noundef i32 @leaf(i32 noundef %x) nounwind {
  %value = add i32 %x, 7
  ret i32 %value
}
define i32 @caller() {
  %n = load i32, ptr @foreign
  %x = call fastcc noundef i32 @leaf(i32 noundef %n)
  ret i32 %x
}
define ptr addrspace(1) @address() { ret ptr addrspace(1) @storage }
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"wchar_size", i32 2}
)", diagnostic, context);
    REQUIRE(canonical);
    auto units = backend::partition_native_units(*canonical);
    REQUIRE(units);
    unsigned foreign = 0, storage = 0, leaf = 0;
    for (const auto& unit : *units) {
        REQUIRE(unit->getTargetTriple() == canonical->getTargetTriple());
        REQUIRE(unit->getDataLayout() == canonical->getDataLayout());
        REQUIRE(unit->getSourceFileName() == "unit-fixture.cb");
        REQUIRE(unit->getModuleFlag("wchar_size"));
        REQUIRE_FALSE(unit->getNamedMetadata("llvm.dbg.cu"));
        if (const auto* global = unit->getNamedGlobal("foreign")) {
            REQUIRE(global->isDeclaration());
            REQUIRE(global->hasDLLImportStorageClass());
            ++foreign;
        }
        for (const auto& global : unit->globals()) {
            if (global.getName() != "storage" &&
                global.getName() != backend::native_unit_local_name("storage")) continue;
            REQUIRE(global.getAddressSpace() == 1);
            REQUIRE(global.getAlign() == llvm::Align(16));
            if (!global.isDeclaration()) ++storage;
        }
        if (const auto* function = unit->getFunction("leaf")) {
            REQUIRE(function->getCallingConv() == llvm::CallingConv::Fast);
            REQUIRE(function->hasRetAttribute(llvm::Attribute::NoUndef));
            REQUIRE(function->hasParamAttribute(0, llvm::Attribute::NoUndef));
            REQUIRE(function->doesNotThrow());
            ++leaf;
        }
    }
    REQUIRE(foreign == 1);
    REQUIRE(storage == 1);
    REQUIRE(leaf == 2);
}

TEST_CASE("Direct native unit extraction falls back on unhandled metadata and function operands", "[backend][native_units]") {
    llvm::LLVMContext context;
    auto canonical = unit_fixture(context);
    canonical->getOrInsertNamedMetadata("llvm.linker.options");
    REQUIRE_FALSE(backend::partition_native_units(*canonical));
    canonical = unit_fixture(context);
    canonical->getFunction("leaf")->setPrefixData(llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0));
    REQUIRE_FALSE(backend::partition_native_units(*canonical));
    REQUIRE(canonical->getFunction("leaf")->hasPrefixData());
}

TEST_CASE("Projected native records retain actual imports, prototype changes, and deletion",
    "[backend][native_units]") {
    llvm::LLVMContext context;
    auto module = unit_fixture(context);
    auto before = backend::plan_native_units(*module);
    REQUIRE(before);
    auto projection = backend::project_native_records(*before->canonical, nullptr);
    REQUIRE(projection);
    const auto original = projection->symbols;
    before.reset();
    REQUIRE_FALSE(module->getFunction("leaf")->isDSOLocal());
    REQUIRE(module->getNamedGlobal("cell")->hasLocalLinkage());

    auto* unrelated = llvm::cast<llvm::ReturnInst>(module->getFunction("other")->getEntryBlock().getTerminator());
    unrelated->setOperand(0, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 9));
    auto after = backend::plan_native_units(*module);
    REQUIRE(after);
    auto changed = backend::project_native_records(*after->canonical, &*projection);
    REQUIRE(changed);
    REQUIRE(changed->context == projection->context);
    REQUIRE(changed->symbols.at("other").definition != original.at("other").definition);
    REQUIRE(changed->symbols.at("other").prototype == original.at("other").prototype);
    REQUIRE(changed->symbols.at("leaf").definition == original.at("leaf").definition);
    REQUIRE(changed->symbols.at("caller").definition == original.at("caller").definition);
    after.reset();

    auto& add = module->getFunction("leaf")->getEntryBlock().front();
    add.setOperand(1, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 8));
    auto leaf_plan = backend::plan_native_units(*module);
    REQUIRE(leaf_plan);
    auto leaf_changed = backend::project_native_records(*leaf_plan->canonical, &*changed);
    REQUIRE(leaf_changed);
    REQUIRE(leaf_changed->symbols.at("leaf").definition != changed->symbols.at("leaf").definition);
    REQUIRE(leaf_changed->symbols.at("leaf").prototype == changed->symbols.at("leaf").prototype);
    REQUIRE(leaf_changed->symbols.at("caller").definition == changed->symbols.at("caller").definition);
    REQUIRE(std::any_of(leaf_plan->units.begin(), leaf_plan->units.end(), [&](const auto& unit) {
        return unit.imports.contains(leaf_plan->canonical->getFunction("leaf"));
    }));

    leaf_plan.reset();

    // A changed calling convention cannot be treated as an unchanged prototype.
    module->getFunction("other")->setCallingConv(llvm::CallingConv::Fast);
    auto signature_plan = backend::plan_native_units(*module);
    REQUIRE(signature_plan);
    auto signature = backend::project_native_records(*signature_plan->canonical, &*leaf_changed);
    REQUIRE(signature);
    REQUIRE(signature->symbols.at("other").prototype != leaf_changed->symbols.at("other").prototype);
    signature_plan.reset();

    module->getFunction("other")->eraseFromParent();
    auto deletion_plan = backend::plan_native_units(*module);
    REQUIRE(deletion_plan);
    auto deletion = backend::project_native_records(*deletion_plan->canonical, &*signature);
    REQUIRE(deletion);
    REQUIRE_FALSE(deletion->symbols.contains("other"));

    std::stop_source cancelled;
    cancelled.request_stop();
    REQUIRE_FALSE(backend::project_native_records(*deletion_plan->canonical, &*deletion, cancelled.get_token()));
    deletion_plan.reset();
    REQUIRE_FALSE(backend::plan_native_units(*module, cancelled.get_token()));
}
