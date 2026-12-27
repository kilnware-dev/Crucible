#include "core/integer_literal.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/unary.hpp"
#include <limits>

#include <algorithm>
#include <charconv>

namespace intermediate {

core::Result<Type> ast_lowerer::array_type(Type element, usize count, SourceSpan use_span) {
    if (is_void_type(element) || element.reference_access) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "invalid array element type or bound"});
    }
    auto complete = complete_class(element, use_span);
    if (!complete) return std::unexpected(complete.error());
    for (const auto& definition : program.classes) {
        if (definition.array_count == count && definition.array_element == element) {
            return Type{definition.id, 0};
        }
    }
    ClassDefinition array{};
    array.id = Class::ID{static_cast<u32>(program.classes.size() + 1)};
    array.name = sources.identifier_table().intern("$array." + std::to_string(program.classes.size()));
    array.span = use_span;
    array.array_count = count;
    array.array_element = element;
    array.layout_complete = true;
    // Reuse the aggregate construction and reverse-order lifetime machinery.
    array.fields.resize(count, ClassDefinition::Field{{}, element, use_span});
    const auto id = array.id;
    program.classes.push_back(std::move(array));
    return Type{id, 0};
}

core::Result<Type> ast_lowerer::resolve_indexed_type(frontend::ast::Type::ID type,
    const frontend::ast::TypeSyntax& syntax, TypeSubstitution substitution, SourceSpan use_span) {
    using K = frontend::Token::Kind;
    const auto arguments = substitution.arguments;
    const auto parameters = substitution.parameters;
    auto constant_index = [&](frontend::ast::Expression::ID index) -> core::Result<usize> {
        const auto enclosing = sources.identifier_table().intern(syntax.value_lookup_scope + "$index");
        auto constant = evaluate_constant_expression(index, {}, enclosing, substitution, index.span, use_span);
        if (!constant) return std::unexpected(constant.error());
        if (constant->type != Type{} && !is_integer_type(constant->type))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, index.span, "type index requires an integral constant"});
        if (!constant->integer.empty() && constant->integer.front() == '-')
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, index.span, "array bound must be nonnegative"});
        usize value{};
        const auto* begin = constant->integer.data();
        const auto* end = begin + constant->integer.size();
        auto parsed = std::from_chars(begin, end, value, 10);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, index.span, "array bound is out of range"});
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
            auto array = array_type(base, *count, use_span);
            if (!array) return array;
            base = *array;
        }
        position = end;
    }
    return base;
}

} // namespace intermediate
