#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>
#include <lld/Common/Driver.h>

#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
LLD_HAS_DRIVER(coff)

int main() {
    llvm::LLVMContext context;
    std::string name = "cross-abi-smoke";
    llvm::Module module(name, context);
    if (module.getName() != name) { return 1; }

    std::vector<std::string> values{ "first", module.getName().str() };
    std::thread worker([&] { values.emplace_back("thread"); });
    worker.join();
    if (values.size() != 3 || values[1] != name || values[2] != "thread") { return 2; }

    try {
        throw std::runtime_error(name);
    } catch (const std::runtime_error& error) {
        if (error.what() != name) { return 3; }
    }

    const char* args[] = { "lld-link", "/?" };
    if (!lld::coff::link(args, llvm::nulls(), llvm::nulls(), false, true)) { return 4; }

    std::cout << "abi-smoke: passed\n";
    return 0;
}
