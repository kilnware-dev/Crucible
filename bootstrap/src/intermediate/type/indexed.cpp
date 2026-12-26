#include "core/integer_literal.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/unary.hpp"
#include <limits>

#include <algorithm>
#include <charconv>

namespace intermediate {

core::Result<Type> ast_lowerer::resolve_indexed_type(frontend::ast::Type::ID type,
    const frontend::ast::TypeSyntax& syntax, TypeSubstitution substitution, SourceSpan use_span) {
    using K = frontend::Token::Kind;
    const auto arguments = substitution.arguments;
    const auto parameters = substitution.parameters;
    auto constant_index = [&](frontend::ast::Expression::ID index) -> core::Result<usize> {
        if (index.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
            auto name = context.expressions.get<frontend::ast::expr::Reference>(index).name;
            for (usize n = 0; n < parameters.size() && n < arguments.size(); ++n) {
                if (parameters[n].name != name || arguments[n].kind != TemplateArgument::Kind::Value) continue;
                usize value{};
                for (usize b = arguments[n].value.size(); b > 0; --b) {
                    if (value > (std::numeric_limits<usize>::max() >> 8))
                        return std::unexpected(core::Error{core::ErrorCode::SemanticError, index.span, "array bound is out of range"});
                    value = (value << 8) | arguments[n].value[b - 1];
                }
                return value;
            }
        }
        if (index.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
            const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(index);
            if (unary.operation == K::punc_minus && unary.operand.kind == context.expressions.kind<frontend::ast::expr::Integer>())
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, index.span, "array bound must be nonnegative"});
        }
        if (index.kind != context.expressions.kind<frontend::ast::expr::Integer>()) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, index.span,
                "nonliteral constant type indices are not yet lowered"});
        }
        std::string digits(sources.identifier_table().find(context.expressions.get<frontend::ast::expr::Integer>(index).digits));
        const auto radix = core::normalize_integer_digits(digits);
        usize value{};
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value, radix);
        if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, index.span, "invalid type index"});
        }
        return value;
    };
    Type base{};
    usize position = 0;
    if (syntax.kind == frontend::ast::TypeSyntax::Kind::TemplateParameter) {
        for (usize index = 0; index < parameters.size() && index < arguments.size(); ++index) {
            if (parameters[index].name != syntax.name || arguments[index].kind != TemplateArgument::Kind::Pack) {
                continue;
            }
            if (syntax.suffixes.front().kind != K::punc_lbracket) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "type pack requires an index"});
            }
            auto selected = constant_index(syntax.suffixes.front().index);
            if (!selected) return std::unexpected(selected.error());
            const auto& elements = arguments[index].elements;
            if (*selected >= elements.size() || elements[*selected].kind != TemplateArgument::Kind::Type) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "type pack index is out of bounds"});
            }
            auto resolved = materialize_type(elements[*selected].type, use_span);
            if (!resolved) return resolved;
            base = *resolved;
            ++position;
            break;
        }
    }
    if (!base.class_type) {
        // Resolve the unsuffixed element using the existing name/alias lookup.
        auto resolved = resolve_storage_type(type, substitution, use_span, true);
        if (!resolved) return resolved;
        base = *resolved;
        while (position < syntax.suffixes.size() && syntax.suffixes[position].kind != K::punc_lbracket) {
            ++position;
        }
    }
    while (position < syntax.suffixes.size()) {
        if (syntax.suffixes[position].kind != K::punc_lbracket) {
            ++base.pointer_depth;
            ++position;
            continue;
        }
        usize end = position;
        while (end < syntax.suffixes.size() && syntax.suffixes[end].kind == K::punc_lbracket) {
            ++end;
        }
        // T[2][3] is an array of two arrays of three T objects.
        for (usize index = end; index > position; --index) {
            auto count = constant_index(syntax.suffixes[index - 1].index);
            if (!count) return std::unexpected(count.error());
            if (is_void_type(base) || base.reference_access) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "invalid array element type or bound"});
            }
            auto complete = complete_class(base, use_span);
            if (!complete) return std::unexpected(complete.error());
            Class::ID id{};
            for (const auto& definition : program.classes) {
                if (definition.array_count == *count && definition.array_element == base) {
                    id = definition.id;
                    break;
                }
            }
            if (!id) {
                ClassDefinition array{};
                array.id = Class::ID{static_cast<u32>(program.classes.size() + 1)};
                array.name = sources.identifier_table().intern("$array." + std::to_string(program.classes.size()));
                array.span = use_span;
                array.array_count = *count;
                array.array_element = base;
                array.layout_complete = true;
                // Reuse the aggregate construction and reverse-order lifetime machinery.
                array.fields.resize(*count, ClassDefinition::Field{{}, base, use_span});
                id = array.id;
                program.classes.push_back(std::move(array));
            }
            base = Type{id, 0};
        }
        position = end;
    }
    return base;
}

} // namespace intermediate
