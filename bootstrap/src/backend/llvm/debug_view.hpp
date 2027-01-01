#pragma once

#include "intermediate/debug_view.hpp"
#include "intermediate/native_symbol.hpp"
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/Module.h>
#include <algorithm>
#include <map>
#include <string_view>

namespace backend {

inline std::string natvis_xml_escape(std::string_view text) {
    std::string result;
    for (char ch:text) {
        switch (ch) {
            case '&': result+="&amp;"; break;
            case '<': result+="&lt;"; break;
            case '>': result+="&gt;"; break;
            case '"': result+="&quot;"; break;
            case '\'': result+="&apos;"; break;
            default: result+=ch; break;
        }
    }
    return result;
}

inline core::Result<std::string> native_debug_views(const intermediate::Program& program,
    const IdentifierTable& identifiers,const llvm::Module& module) {
    // Only actual complete debug type records are eligible. A type omitted by
    // the debugger location/type admission must not acquire a fictional view.
    if (std::none_of(program.entity_attributes.begin(),program.entity_attributes.end(),[&](const auto& attribute) {
        return intermediate::is_debug_view(program,attribute);
    })) return std::string{};
    llvm::DebugInfoFinder finder;
    finder.processModule(module);
    std::map<std::string,const llvm::DICompositeType*> named;
    for (const auto* type:finder.types()) {
        const auto* cls=llvm::dyn_cast<llvm::DICompositeType>(type);
        if (!cls || cls->getTag()!=llvm::dwarf::DW_TAG_class_type || cls->isForwardDecl() || !cls->getSizeInBits()) continue;
        const auto name=cls->getName().str();
        const auto [it,inserted]=named.emplace(name,cls);
        if (!inserted && it->second!=cls) it->second=nullptr; // ambiguous display identity
    }
    std::map<std::string,std::string> rules;
    for (const auto& attribute:program.entity_attributes) {
        if (!intermediate::is_debug_view(program,attribute)) continue;
        auto view=intermediate::read_debug_view(program,attribute);
        if (!view) return std::unexpected(view.error());
        for (const auto& cls:program.classes) {
            if (!cls.layout_complete || cls.incomplete || !intermediate::debug_view_matches(attribute,cls)) continue;
            if (auto checked=intermediate::check_debug_view_fields(program,identifiers,attribute,*view,cls);!checked)
                return std::unexpected(checked.error());
            const auto name=intermediate::NativeMangler(program,identifiers).type({cls.id,0});
            // Natvis type patterns can interpret a star as a wildcard. Do not
            // accidentally change this declaration into a broader match.
            if (name.find_first_of("*?")!=std::string::npos) continue;
            const auto found=named.find(name);
            if (found==named.end() || !found->second) continue;
            const auto member=[&](const std::string& field)->const llvm::DIDerivedType* {
                for (const auto* element:found->second->getElements()) {
                    const auto* item=llvm::dyn_cast<llvm::DIDerivedType>(element);
                    if (item && item->getTag()==llvm::dwarf::DW_TAG_member && item->getName()==field) return item;
                }
                return nullptr;
            };
            const auto* data=member(view->data);
            if (!data || !member(view->size) || !member(view->capacity)) continue;
            const auto* pointer=llvm::dyn_cast_or_null<llvm::DIDerivedType>(data->getBaseType());
            if (!pointer || pointer->getTag()!=llvm::dwarf::DW_TAG_pointer_type) continue;
            const llvm::DIType* pointee=pointer->getBaseType();
            if (const auto* qualified=llvm::dyn_cast_or_null<llvm::DIDerivedType>(pointee);
                qualified && qualified->getTag()==llvm::dwarf::DW_TAG_const_type) pointee=qualified->getBaseType();
            // Honest forward declarations do not establish an array stride.
            // Leave them as ordinary raw pointer fields rather than guessing.
            if (!pointee || pointee->isForwardDecl() || !pointee->getSizeInBits()) continue;
            const auto size=natvis_xml_escape(view->size), capacity=natvis_xml_escape(view->capacity), ptr=natvis_xml_escape(view->data);
            const auto valid=size+" &lt;= "+capacity+" &amp;&amp; ("+size+" == 0 || "+ptr+" != 0)";
            std::string rule="  <Type Name=\""+natvis_xml_escape(name)+"\">\n";
            rule+="    <DisplayString Condition=\""+valid+"\">size={"+size+"}</DisplayString>\n";
            rule+="    <Expand>\n      <Item Name=\"[size]\">"+size+"</Item>\n";
            rule+="      <Item Name=\"[capacity]\">"+capacity+"</Item>\n";
            rule+="      <ArrayItems Condition=\""+valid+"\"><Size>"+size+"</Size><ValuePointer>"+ptr+"</ValuePointer></ArrayItems>\n";
            rule+="    </Expand>\n  </Type>\n";
            rules.emplace(name,std::move(rule));
        }
    }
    if (rules.empty()) return std::string{};
    std::string xml="<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<AutoVisualizer xmlns=\"http://schemas.microsoft.com/vstudio/debugger/natvis/2010\">\n";
    for (const auto& [_,rule]:rules) xml+=rule;
    return xml+"</AutoVisualizer>\n";
}

} // namespace backend
