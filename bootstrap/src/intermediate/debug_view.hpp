#pragma once

#include "intermediate/program.hpp"
#include "core/diagnostic.hpp"

namespace intermediate {

// A debugger view describes only named fields of the object. Its metadata is
// deliberately not an expression evaluator, pointer authority, or runtime hook.
struct DebugView {
    std::string size, data, capacity;
};

inline bool is_debug_view(const Program& program,const EntityAttribute& attribute) {
    const auto& key=program.attribute_values.at(attribute.key.index());
    return key.kind==AttributeValue::Kind::String && key.content=="debug_view";
}

inline core::Result<DebugView> read_debug_view(const Program& program,const EntityAttribute& attribute) {
    const auto fail=[&](std::string message)->core::Result<DebugView> {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError,attribute.span,std::move(message)});
    };
    if (attribute.entity.kind!=frontend::ast::EntitySite::Kind::Class || !attribute.entity.declaration.index)
        return fail("debug_view must annotate a class declaration");
    if (!attribute.value || program.attribute_values.at(attribute.value.index()).kind!=AttributeValue::Kind::Table)
        return fail("debug_view must be a table of size, data and capacity field names");
    DebugView result;
    const auto identifier=[](std::string_view text) {
        const auto first=[](char ch) {return (ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||ch=='_';};
        if (text.empty() || !first(text.front())) return false;
        for (char ch:text) if (!first(ch) && !(ch>='0'&&ch<='9')) return false;
        return true;
    };
    for (const auto& [key_id,value_id]:program.attribute_values.at(attribute.value.index()).entries) {
        const auto& key=program.attribute_values.at(key_id.index());
        const auto& value=program.attribute_values.at(value_id.index());
        if (key.kind!=AttributeValue::Kind::String || value.kind!=AttributeValue::Kind::String || !identifier(value.content))
            return fail("debug_view selectors must be ordinary field names, not expressions");
        auto* member=key.content=="size"?&result.size:key.content=="data"?&result.data:key.content=="capacity"?&result.capacity:nullptr;
        if (!member) return fail("unknown debug_view field selector: "+key.content);
        *member=value.content;
    }
    if (result.size.empty() || result.data.empty() || result.capacity.empty())
        return fail("debug_view requires size, data and capacity selectors");
    if (result.size==result.data || result.size==result.capacity || result.data==result.capacity)
        return fail("debug_view selectors must refer to distinct fields");
    return result;
}

inline bool debug_view_matches(const EntityAttribute& attribute,const ClassDefinition& cls) {
    return cls.declaration.kind==attribute.entity.declaration.kind && cls.declaration.index==attribute.entity.declaration.index;
}

inline core::Result<void> check_debug_view_fields(const Program& program,const IdentifierTable& identifiers,
    const EntityAttribute& attribute,const DebugView& view,const ClassDefinition& cls) {
    using K=frontend::Token::Kind;
    const auto fail=[&](std::string message)->core::Result<void> {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError,attribute.span,std::move(message)});
    };
    const auto field=[&](const std::string& name)->const ClassDefinition::Field* {
        for (const auto& item:cls.fields) if (!item.base && identifiers.find(item.name)==name) return &item;
        return nullptr;
    };
    const auto unsigned_count=[&](const ClassDefinition::Field* item) {
        if (!item || item->type.pointer_depth || item->type.reference_access) return false;
        const auto* definition=program.find(item->type.class_type);
        if (!definition || definition->scoped_enum || definition->unscoped_enum) return false;
        const auto kind=definition->builtin_type;
        return kind==K::kw_u08 || kind==K::kw_u16 || kind==K::kw_u32 || kind==K::kw_u64 || kind==K::kw_usize;
    };
    const auto* size=field(view.size),*capacity=field(view.capacity),*data=field(view.data);
    if (!unsigned_count(size) || !unsigned_count(capacity) || size->type!=capacity->type)
        return fail("debug_view size and capacity must name fields of the same unsigned integer type");
    if (!data || data->type.pointer_depth!=1 || data->type.reference_access)
        return fail("debug_view data must name a typed element pointer field");
    const auto* element=program.find(data->type.class_type);
    if (!element || element->function_signature || element->builtin_type==K::kw_void)
        return fail("debug_view data must point to an object type");
    return {};
}

} // namespace intermediate
