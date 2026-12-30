#pragma once
#include "intermediate/program.hpp"
#include "frontend/token_name.hpp"

namespace intermediate {
class NativeMangler {
    const Program& program;
    const IdentifierTable& identifiers;

    std::string arguments(const std::vector<instantiation::TemplateArgument>& args) const {
        if (args.empty()) return {};
        std::string out = "<";
        for (const auto& arg : args) {
            if (out.size() > 1) out += ";";
            if (arg.kind == instantiation::TemplateArgument::Kind::Pack) {
                out += arg.elements.empty() ? "pack<>" : "pack" + arguments(arg.elements);
            } else {
                out += type({arg.type.class_type, arg.type.pointer_depth, arg.type.reference_access, arg.type.mutable_pointers});
                if (arg.kind == instantiation::TemplateArgument::Kind::Value) {
                    out += ":0x";
                    constexpr char hex[] = "0123456789abcdef";
                    for (auto byte : arg.value) { out += hex[byte >> 4]; out += hex[byte & 15]; }
                    if (arg.pointer) {
                        out += arg.pointer->null ? ":null" : ":string:";
                        for (unsigned char byte : arg.pointer->code_units) { out += hex[byte >> 4]; out += hex[byte & 15]; }
                    }
                }
            }
        }
        return out + ">";
    }
public:
    NativeMangler(const Program& p, const IdentifierTable& i) : program(p), identifiers(i) {}
    std::string type(Type t) const {
        const auto* def = program.find(t.class_type);
        if (!def) return "<unresolved>";
        std::string out;
        if (def->initializer_list_element.class_type) {
            out = "initializer_list<" + type(def->initializer_list_element) + ">";
        } else if (def->array_element.class_type) {
            out = "array<" + std::to_string(def->array_count) + ";" + type(def->array_element) + ">";
        } else if (def->result_type) {
            out = def->failure_transport ? "failure<" : "result<";
            bool first = true;
            for (const auto& alternative : def->result_alternatives) {
                if (!first) out += "|";
                first = false;
                out += type(alternative);
            }
            out += ">";
        } else if (def->function_signature) {
            out = "fn<" + (def->function_abi.empty() ? std::string("native") : def->function_abi.substr(1, def->function_abi.size() - 2));
            for (const auto& part : def->signature_types) out += ";" + type(part);
            out += ">";
        } else if (def->builtin_type != frontend::Token::Kind::none && !def->scoped_enum) {
            out = frontend::token_name(def->builtin_type).substr(3);
        } else {
            out = std::string(identifiers.find(def->name)) + arguments(def->primary_arguments.empty() ? def->template_arguments : def->primary_arguments);
        }
        out.append(t.pointer_depth, '*');
        if (t.mutable_pointers) out += ":pointee-mut:" + std::to_string(t.mutable_pointers);
        if (t.reference_access) out += t.reference_access == 1 ? "&const" : "&mut";
        return out;
    }
    std::string function(const Function& fn) const {
        std::string out(identifiers.find(fn.name));
        if (!fn.owner_arguments.empty()) {
            const auto pos = out.rfind("::");
            if (pos != std::string::npos) out.insert(pos, arguments(fn.owner_arguments));
            else out += arguments(fn.owner_arguments);
        }
        out += arguments(fn.template_arguments) + "(";
        for (usize i = 0; i < fn.parameters.size(); ++i) {
            if (i) out += ";";
            out += type(fn.parameters[i].type);
        }
        out += ")";
        if (fn.readonly_receiver) out += ":const";
        return out + "->" + type(fn.return_type);
    }
};

// Compiler-owned native identity for a private ABI callback compiled into
// a directory-provider consumer. No source identifier or CBI may designate
// this reserved symbol namespace. The exact identity also binds the function
// signature and instance, not just a matching prefix.
inline constexpr std::string_view private_provider_abi_prefix = "$crucible.provider.abi.";
inline bool reserved_private_provider_abi_symbol(std::string_view symbol) {
    return symbol.starts_with(private_provider_abi_prefix);
}
inline std::string private_provider_abi_symbol(const Program& program, const IdentifierTable& identifiers,
    const Function& fn) {
    return std::string(private_provider_abi_prefix) + NativeMangler(program, identifiers).function(fn) +
        "#" + std::to_string(fn.id.index());
}
inline bool is_private_provider_abi_definition(const Program& program, const IdentifierTable& identifiers,
    const Function& fn) {
    return fn.id && fn.span.file && !fn.external && !fn.exported && !fn.native_extern &&
        !fn.function_abi.empty() && !fn.inline_imported && !fn.blocks.empty() &&
        reserved_private_provider_abi_symbol(fn.native_symbol) &&
        fn.native_symbol == private_provider_abi_symbol(program, identifiers, fn);
}
} // namespace intermediate
