#pragma once

#include "intermediate/native_symbol.hpp"
#include "intermediate/program.hpp"

namespace driver {

inline core::Result<void> validate_native_symbols(intermediate::Program& program, const IdentifierTable& identifiers) {
    // Distinct ordinary definitions must not acquire different identities merely
    // because the backend assigns each instance a unique suffix.
    std::unordered_map<std::string, const intermediate::Function*> ordinary_definitions;
    const intermediate::NativeMangler ordinary_mangler(program, identifiers);
    for (const auto& fn : program.functions) {
        if (fn.external || fn.native_extern || !fn.function_abi.empty() ||
            !fn.template_arguments.empty() || !fn.owner_arguments.empty()) continue;
        auto [it, inserted] = ordinary_definitions.emplace(ordinary_mangler.function(fn), &fn);
        if (!inserted && it->second->declaration.index != fn.declaration.index) {
            core::Error error{core::ErrorCode::SemanticError, fn.span, "multiple definitions of function"};
            error.add_label(it->second->span, "previous definition");
            return std::unexpected(std::move(error));
        }
    }

    // Check native extern signatures semantically, not just by LLVM layout.
    std::unordered_map<std::string, const intermediate::Function*> native_externs;
    const intermediate::NativeMangler mangler(program, identifiers);
    for (auto& fn : program.functions) {
        if (!fn.native_extern) continue;
        const auto symbol = mangler.function(fn);
        if (!fn.native_symbol.empty() && fn.native_symbol != symbol) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, fn.span, "CBI native symbol does not match declaration"});
        }
        fn.native_symbol = symbol;
        auto [it, inserted] = native_externs.emplace(fn.native_symbol, &fn);
        if (inserted) continue;
        const auto& prior = *it->second;
        bool compatible = prior.return_type == fn.return_type && prior.parameters.size() == fn.parameters.size();
        if (compatible) for (usize i = 0; i < fn.parameters.size(); ++i)
            compatible &= prior.parameters[i].type == fn.parameters[i].type;
        if (!compatible || (!prior.external && !fn.external)) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, fn.span,
                "incompatible or duplicate native extern: " + fn.native_symbol});
        }
        if (!fn.external) it->second = &fn;
    }

    return {};
}

} // namespace driver
