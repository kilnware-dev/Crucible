#include "driver/session/semantic_graph.hpp"

namespace driver {

std::optional<SemanticGraph::ASTResult> SemanticGraph::replay_frontend(frontend::SourceFileTable& sources,
        const DocumentStore::Capture& inputs,std::stop_token stop) const {
        frontend_failure.clear();
        const auto reject = [&](std::string reason) -> std::optional<ASTResult> {
            frontend_failure = std::move(reason);
            return {};
        };
        if(!last||!last->ast||last->ast->revisions>=RetainedAST::max_revisions-1||
            stop.stop_requested()||&sources.identifier_table()!=last->names.get())return reject("no reusable AST snapshot");
        const auto& old=*last;
        if(old.sources.size()!=sources.all().size())return reject("source set changed");
        if(old.inputs.inputs.size()!=inputs.inputs.size())return reject("captured input count changed: " + std::to_string(old.inputs.inputs.size()) + " -> " + std::to_string(inputs.inputs.size()));
        ASTResult result;
        auto current_bodies=old.editable;
        std::set<usize> dirty;
        intermediate::SourceRebase translation;
        struct ChangedFile {frontend::SourceFile::ID id;frontend::parse_result parsed;
            std::map<usize,frontend::syntax_node::ID> blocks;};
        std::vector<ChangedFile> changed_files;
        std::map<std::filesystem::path,frontend::SourceFile::ID> paths;
        for(usize i=0;i<old.sources.size();++i) {
            auto& current=*sources.all()[i];const auto& previous=old.sources[i];
            if(previous.path!=current.canonical_path)return reject("source identity changed: " + current.canonical_path.string());
            if(previous.contents==current.contents) {
                if(!current.interface_only&&!current.foreign_source)++result.files_reused;
                continue;
            }
            if(!previous.editable||stop.stop_requested())return reject("non-editable source changed: " + current.canonical_path.string());
            const auto start=std::chrono::steady_clock::now();
            auto parsed=frontend::parse_source(current.tokens);
            result.parsing+=std::chrono::steady_clock::now()-start;
            if(parsed.roots.empty())return reject("edited source could not be parsed");
            ++result.files_parsed;
            result.statistics.tokens+=parsed.statistics.tokens;
            result.statistics.descent_files+=parsed.statistics.descent_files;
            result.statistics.descent_nodes+=parsed.statistics.descent_nodes;
            auto blocks=ordinary_blocks(parsed.tree,current);
            std::vector<usize> ordered;
            for(usize body=0;body<old.editable.size();++body)
                if(old.editable[body].body_span.file==current.id)ordered.push_back(body);
            std::sort(ordered.begin(),ordered.end(),[&](usize a,usize b){return old.editable[a].body_span.offset<old.editable[b].body_span.offset;});
            usize old_anchor=0,new_anchor=0;
            for(usize index:ordered) {
                const auto before=old.editable[index].body_span;
                if(before.offset<old_anchor||before.offset+before.length>previous.contents.size())return reject("invalid retained body anchor");
                const auto gap=before.offset-old_anchor;
                if(new_anchor>current.contents.size()||gap>current.contents.size()-new_anchor||
                    std::string_view(previous.contents).substr(old_anchor,gap)!=std::string_view(current.contents).substr(new_anchor,gap))return reject("edit outside ordinary body anchors: " + current.canonical_path.string());
                const auto found=blocks.find(new_anchor+gap);
                if(found==blocks.end())return reject("ordinary body syntax anchor changed");
                const auto after=syntax_span(parsed.tree,current,found->second);
                if(!after.length||after.offset+after.length>current.contents.size())return reject("invalid edited body anchor");
                current_bodies[index].body_span=after;
                old_anchor=before.offset+before.length;new_anchor=after.offset+after.length;
            }
            if(!differences_in_bodies(previous.contents,current.contents,current.id,old.editable,current_bodies,dirty,&translation))return reject("body edit could not be certified");
            paths.emplace(current.canonical_path,current.id);
            changed_files.push_back({current.id,std::move(parsed),std::move(blocks)});
        }
        if(dirty.empty()||changed_files.empty())return reject("no changed body in AST replay lane");
        for(const auto& [path,input]:inputs.inputs) {
            const auto before=old.inputs.inputs.find(path);
            if(before==old.inputs.inputs.end())return reject("new captured input: " + path.string());
            if(unchanged(before->second,input))continue;
            const auto changed=paths.find(path);
            if(changed==paths.end()||input.origin!=DocumentOrigin::disk||before->second.origin!=DocumentOrigin::disk||
                !input.contents||!before->second.contents||
                !differences_in_bodies(*before->second.contents,*input.contents,changed->second,old.editable,current_bodies,dirty))return reject("captured dependency changed: " + path.string());
        }
        const auto start=std::chrono::steady_clock::now();
        result.context=old.ast->context;
        result.environment=old.ast->environment;
        result.revisions=old.ast->revisions+1;result.roots=old.ast->roots;
        for(auto& entry:result.environment)if(!translation.span(entry.span))return reject("cannot rebase AST environment");
        const std::function<bool(SourceSpan&)> map_span=[&](SourceSpan& span){return translation.span(span);};
        frontend::ast::RevisionRebaser rebaser(result.context,map_span,dirty);
        for(const auto& changed:changed_files) {
            const auto roots=old.ast->roots->files.find(changed.id);
            if(roots==old.ast->roots->files.end()||!rebaser.rebase(roots->second))return reject("cannot rebase AST source roots");
        }
        core::Diagnostics replay_diagnostics;
        frontend::ast::ast_builder builder(result.context,sources,replay_diagnostics);
        builder.restore_environment(result.environment);
        auto& functions=result.context.declarations.pool<Decl>();
        for(usize i=0;i<current_bodies.size();++i) {
            const auto& body=current_bodies[i];
            if(!dirty.contains(body.declaration))continue;
            if(body.declaration>=functions.size()||stop.stop_requested())return reject("invalid retained declaration");
            auto& fn=functions.at(body.declaration);
            fn.body.span=body.body_span;
            if(!eligible_body(result.context,sources,fn,check_receivers))return reject("edited body contains unsupported semantic constructs");
            const auto file=std::find_if(changed_files.begin(),changed_files.end(),[&](const auto& item){return item.id==body.body_span.file;});
            if(file==changed_files.end())return reject("missing edited source");
            const auto block=file->blocks.find(body.body_span.offset);
            if(block==file->blocks.end())return reject("missing edited body syntax");
            auto rebuilt=builder.rebuild_ordinary_body(file->parsed.tree,block->second,file->id,fn);
            if(!rebuilt||!span_equal(rebuilt->span,body.body_span))return reject("edited body rebuild disagreed");
            fn.body=*rebuilt;
        }
        if(replay_diagnostics.has_errors()||replay_diagnostics.has_warnings()||replay_diagnostics.has_information())return reject("edited body produced diagnostics");
        // Metadata for diagnostics is rebuilt from the actual changed syntax.
        for(usize i=0;i<old.sources.size();++i)sources.all()[i]->warning_suppressions=old.sources[i].warnings;
        for(const auto& changed:changed_files)if(!restore_warnings(sources.get(changed.id),changed.parsed.tree,sources.identifier_table()))return reject("cannot restore diagnostic metadata");
        result.construction=std::chrono::steady_clock::now()-start;
        return result;
    }


} // namespace driver
