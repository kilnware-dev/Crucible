#pragma once

#include "intermediate/instantiation/instantiator.hpp"
#include <algorithm>
#include <unordered_map>

namespace intermediate {

// Exact stable-coordinate translation between two certified source revisions.
// Only bodies may differ; every gap between them has been compared byte-for-
// byte. Changed interiors of unequal length are not guessed.
struct SourceRebase {
    struct Edit {
        usize old_begin, old_end, new_begin, new_end;
        usize common_prefix{}, common_suffix{};
    };
    std::unordered_map<frontend::SourceFile::ID,std::vector<Edit>,frontend::SourceFile::ID::Hash> edits;

    bool shifts(frontend::SourceFile::ID file) const {
        const auto found=edits.find(file);
        if (found==edits.end()) return false;
        return std::any_of(found->second.begin(),found->second.end(),[](const auto& edit) {
            return edit.old_begin!=edit.new_begin || edit.old_end!=edit.new_end;
        });
    }

    bool point(frontend::SourceFile::ID file, usize& offset) const {
        if (!file) return true;
        const auto found=edits.find(file);
        if (found==edits.end()) return true;
        usize old_anchor=0,new_anchor=0;
        for (const auto& e:found->second) {
            if (offset<e.old_begin) {
                if (offset<old_anchor) return false;
                offset=new_anchor+(offset-old_anchor);return true;
            }
            if (offset<=e.old_end) {
                if (offset==e.old_begin) { offset=e.new_begin;return true; }
                if (offset==e.old_end) { offset=e.new_end;return true; }
                const auto relative=offset-e.old_begin;
                if (e.old_end-e.old_begin==e.new_end-e.new_begin || relative<=e.common_prefix) {
                    offset=e.new_begin+relative;return true;
                }
                if (e.old_end-offset<=e.common_suffix) {
                    offset=e.new_end-(e.old_end-offset);return true;
                }
                return false;
            }
            old_anchor=e.old_end; new_anchor=e.new_end;
        }
        offset=new_anchor+(offset-old_anchor);return true;
    }
    bool span(SourceSpan& value) const {
        auto begin=value.offset, end=value.offset+value.length;
        if (end<begin || !point(value.file,begin) || !point(value.file,end) || end<begin) return false;
        value.offset=begin;value.length=end-begin;return true;
    }
    bool lookup(instantiation::LookupPoint& value) const { return point(value.file,value.offset); }
    bool pointer(PointerConstant& value) const { return point(value.source_file,value.source_offset); }
    bool argument(instantiation::TemplateArgument& value) const {
        if (value.pointer && !pointer(*value.pointer)) return false;
        for (auto& element:value.elements) if (!argument(element)) return false;
        return true;
    }
    bool arguments(std::vector<instantiation::TemplateArgument>& values) const {
        for (auto& value:values) if (!argument(value)) return false;
        return true;
    }
    bool key(instantiation::InstanceKey& value) const {
        return lookup(value.definition_lookup) && lookup(value.usage_lookup) &&
            arguments(value.owner_arguments) && arguments(value.template_arguments);
    }
};

} // namespace intermediate
