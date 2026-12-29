#include "backend/llvm/native_units.hpp"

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
