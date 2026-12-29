#pragma once

#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Intrinsics.h>

namespace backend {

inline llvm::Function* intrinsic_declaration(llvm::Module& module, llvm::Intrinsic::ID id,
    llvm::ArrayRef<llvm::Type*> types = {}) {
#if LLVM_VERSION_MAJOR < 20
    return llvm::Intrinsic::getDeclaration(&module, id, types);
#else
    return llvm::Intrinsic::getOrInsertDeclaration(&module, id, types);
#endif
}

} // namespace backend
