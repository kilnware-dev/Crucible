#include "driver/daemon/file_notifications.hpp"
#include "driver/daemon/detail.hpp"
#include "driver/daemon/lsp/session.hpp"
#include "driver/daemon/lsp/server.hpp"
#include "driver/daemon/lsp/semantic.hpp"
#include "driver/daemon/lsp/refactoring.hpp"
#include "driver/daemon/lsp/current_build.hpp"
#include "driver/daemon/shell_graph.hpp"
#include "driver/daemon/shell_publication.hpp"
#include <sstream>
#include <mutex>
#include <utility>
#include <deque>
#include <exception>

namespace driver::daemon {

namespace {
std::mutex lsp_log_mutex;
template<typename... Parts>
void log_lsp(std::ostream& output, Parts&&... parts) {
    std::ostringstream message;
    (message << ... << std::forward<Parts>(parts));
    std::lock_guard lock(lsp_log_mutex);
    output << message.str() << '\n' << std::flush;
}
} // namespace

int run_language_server(const std::filesystem::path& file, Manifest& manifest,
    std::string& selected, std::string& profile, std::string& platform, const core::DiagnosticOptions& options,
    Connection& connection, std::stop_token stop, std::mutex& workspace_mutex,
    std::atomic_uint& pending_editor_inputs, EditorInspectionStore* inspection, EditorResidentCache& resident_cache,
    std::optional<std::string>& manifest_snapshot,
    std::map<std::string, std::map<std::filesystem::path, std::uint64_t>>& versions,
    std::function<void(const std::string&)>& target_opened, std::function<void()>& configuration_changed,
    std::function<void()>& build_progress,
    Coordinator& coordinator, std::map<std::string, std::string>& active,
    const std::function<Message(std::vector<std::string>)>& request,
    const std::function<void(const std::string&)>& open,
    const std::function<std::filesystem::path(const std::string&, const Message&)>& publish,
    const std::function<std::filesystem::path(const std::string&)>& artifact_destination,
    const std::function<std::filesystem::path(const std::string&, const Message&)>& published_output,
    const std::function<LaunchObservation(const std::string&)>& observe_launch,
    const std::function<LaunchImage(const std::string&, const std::string&, const std::filesystem::path&)>& acquire_launch,
    const std::function<bool(const std::string&)>& release_launch,
    const std::function<bool(const std::string&, const Message&)>& publication_current,
    const std::function<bool(const std::string&)>& library_target,
    const std::function<void()>& refresh_order, const std::function<std::vector<std::string>(const std::string&, bool)>& dependency_order,
    bool strict_build_dependencies) {
    using lsp::Json;
    const auto inspection_epoch = inspection ? inspection->begin() : 0;
    struct InspectionGuard {
        EditorInspectionStore* store;
        std::uint64_t epoch;
        ~InspectionGuard() { if (store) { store->disconnect(epoch); } }
    } inspection_guard{inspection, inspection_epoch};
    struct EditorDocument {
        std::string text;
        int version;
    };
    using Documents = std::map<std::string, EditorDocument>;
    Documents documents;
    std::set<std::string> published;
    lsp::Transport transport(connection, stop);
    bool shutdown = false;
    bool workspace_only = false;
    bool initialized = false;
    bool refresh_supported = false;
    bool visual_studio_tokens = false;
    bool document_changes_supported = false;
    const auto workspace_root = frontend::SourceFileTable::canonicalize(manifest.file.parent_path());
    // Use the same selected-first, compatibility-filtered target order as
    // the shell's auto build scheduler.
    const auto open_workspace = [&] {
        const auto desired = workspace_targets(manifest, selected, profile, platform, max_projects);
        if (!active.contains(selected) && active.size() >= max_projects) {
            // A selection outside a capped workspace needs a slot. Preserve
            // the selected target's preferred workspace order and release
            // only a target excluded from the new desired set.
            const auto victim = std::find_if(active.begin(), active.end(), [&](const auto& entry) {
                return std::find(desired.begin(), desired.end(), entry.first) == desired.end();
            });
            if (victim != active.end()) {
                const auto name = victim->first;
                const auto state = request({"status", name});
                const auto closed = request({"close", name, state.fields[1]});
                if (closed.fields[0] != "0") throw std::runtime_error("could not release target slot: " + name);
                active.erase(name);
                versions.erase(name);
            }
        }
        open(selected);
        for (const auto& name : desired) {
            if (active.size() >= max_projects) return;
            if (active.contains(name)) continue;
            try { open(name); }
            catch (const std::exception& e) {
                transport.notify("window/logMessage", {{"type", 2},
                    {"message", "Could not open target " + name + ": " + e.what()}});
            }
        }
    };
    const auto editor_matches_disk = [&] {
        return std::all_of(documents.begin(), documents.end(), [](const auto& item) {
            const auto bytes = read_disk(path_field(lsp::uri_path(item.first)));
            return bytes && *bytes == item.second.text;
        });
    };
    const auto update_target = [&](const std::string& name, const std::string& uri, const EditorDocument& doc, bool close) {
        const auto path = path_field(lsp::uri_path(uri));
        auto& version = versions[name][path];
        coordinator.update_editor_document(name, path, version + 1,
            close ? std::nullopt : std::optional<std::string>{doc.text});
        ++version;
    };
    const auto update = [&](const std::string& uri, const EditorDocument& doc, bool close) {
        for (const auto& [name, unused] : active) update_target(name, uri, doc, close);
    };
    struct Analysis {
        std::unique_ptr<CompilationSession> session;
        Documents documents;
        std::uint64_t revision{};
        bool refresh{};
        bool push_tokens{};
        std::string target, profile, platform;
        std::optional<std::string> manifest;
        std::vector<std::string> supplemental_targets;
        std::vector<std::unique_ptr<CompilationSession>> other_sessions;
        std::vector<CompilationResult> other_results;
        bool full_workspace{};
    };
    struct EditorRequest { Json id; std::string uri; std::optional<Json> range; std::string method; Json position;
        std::optional<std::string> new_name;
        bool refactor() const { return method == "textDocument/prepareRename" || method == "textDocument/rename"; }
    };
    std::map<std::string, frontend::LexicalCache> lexical_cache;
    auto& compiler_lexical_cache = resident_cache.lexical;
    auto& compiler_parse_cache = resident_cache.parsing;
    std::mutex analysis_mutex;
    std::condition_variable analysis_ready;
    FileNotifications file_notifications([&] {
        // Pair with the worker's condition-variable wait so a filesystem
        // signal cannot be lost between the predicate and sleeping.
        std::lock_guard lock(analysis_mutex);
        analysis_ready.notify_one();
    });
    std::shared_ptr<FileNotifications::Subscription> disk_watch;
    const auto watch_inputs = [&](const std::vector<DocumentSnapshot>& inputs) {
        std::vector<FileNotifications::Input> paths;
        paths.reserve(inputs.size());
        for (const auto& input : inputs)
            if (input.origin != DocumentOrigin::editor && input.origin != DocumentOrigin::deleted)
                paths.push_back({input.path, input.origin == DocumentOrigin::directory});
        return file_notifications.subscribe(paths);
    };
    std::optional<Analysis> pending;
    std::optional<CompilationResult> cached;
    std::optional<Analysis> current;
    std::vector<EditorRequest> editor_requests;
    std::stop_source cancellation;
    std::uint64_t generation = 0;
    bool stopping = false;
    bool scheduled_full = false;
    // Edits supersede work immediately, but background semantic analysis
    // starts after a short quiet interval. Explicit editor requests bypass it.
    constexpr auto edit_debounce = 75ms;
    constexpr auto disk_recovery_interval = 500ms;
    Clock::time_point analysis_not_before{};
    Clock::time_point next_disk_poll{};
    const auto error_reply = [&](const Json& id, int code, const std::string& message) {
        transport.send({ {"jsonrpc", "2.0"}, {"id", id}, {"error", { {"code", code}, {"message", message} }} });
    };
    const auto editor_result = [](const Analysis& analysis, const CompilationResult& primary,
                                 const std::filesystem::path& path) -> const CompilationResult& {
        if (primary.direct_semantic.contains(path)) return primary;
        for (const auto& result : analysis.other_results)
            if (result.direct_semantic.contains(path)) return result;
        if (primary.semantic.contains(path)) return primary;
        for (const auto& result : analysis.other_results)
            if (result.semantic.contains(path)) return result;
        return primary;
    };
    const auto respond_editor_request = [&](const EditorRequest& token, const Analysis& analysis, const CompilationResult& primary) {
        const auto path = path_field(lsp::uri_path(token.uri));
        const auto& result = editor_result(analysis, primary, path);
        std::string text;
        if (auto doc = analysis.documents.find(token.uri); doc != analysis.documents.end()) text = doc->second.text;
        else {
            for (const auto& input : result.inputs)
                if (input.path == path && input.contents) { text = *input.contents; break; }
        }
        if (token.refactor()) {
            Json response = nullptr;
            try {
                std::vector<const CompilationResult*> results{&primary};
                for (const auto& other : analysis.other_results) results.push_back(&other);
                const auto plan = lsp::plan_rename(results, result, workspace_root, path,
                    lsp::byte_offset(text, token.position), token.new_name);
                std::map<std::filesystem::path, std::string_view> overlays;
                for (const auto& [uri, doc] : analysis.documents)
                    overlays.emplace(path_field(lsp::uri_path(uri)), doc.text);
                lsp::verify_uncompiled_rename_sources(plan, workspace_root, overlays, token.new_name,
                    [&] { return pending_editor_inputs.load(std::memory_order_acquire) != 0; });
                if (token.method == "textDocument/prepareRename") {
                    response = {{"range", {{"start", lsp::position(text, plan.selection.offset)},
                                            {"end", lsp::position(text, plan.selection.offset + plan.selection.length)}}},
                                {"placeholder", plan.spelling}};
                } else {
                    std::map<std::string, Json> grouped;
                    for (const auto& edit : plan.edits) {
                        auto uri = lsp::file_uri(path_text(edit.path));
                        const auto& contents = *plan.inputs.at(edit.path);
                        if (auto doc = analysis.documents.find(uri); doc != analysis.documents.end() && doc->second.text != contents)
                            throw std::runtime_error("Editor buffer changed during rename");
                        if (!grouped.contains(uri)) grouped[uri] = Json::array();
                        grouped[uri].push_back({{"range", {{"start", lsp::position(contents, edit.offset)},
                                                           {"end", lsp::position(contents, edit.offset + edit.length)}}},
                                                {"newText", *token.new_name}});
                    }
                    if (document_changes_supported) {
                        Json changes = Json::array();
                        for (auto& [uri, edits] : grouped) {
                            Json version = nullptr;
                            if (auto doc = analysis.documents.find(uri); doc != analysis.documents.end()) version = doc->second.version;
                            changes.push_back({{"textDocument", {{"uri", uri}, {"version", version}}}, {"edits", std::move(edits)}});
                        }
                        response = {{"documentChanges", std::move(changes)}};
                    } else response = {{"changes", std::move(grouped)}};
                }
                // Refactors require exact disk contents immediately before
                // publication, not just the normal periodic editor cache.
                if (pending_editor_inputs.load(std::memory_order_acquire) != 0 ||
                    !current_inputs(primary.inputs) || pending_editor_inputs.load(std::memory_order_acquire) != 0) {
                    error_reply(token.id, -32801, "Document content changed"); return;
                }
            } catch (const std::exception& e) {
                if (pending_editor_inputs.load(std::memory_order_acquire) != 0) {
                    error_reply(token.id, -32801, "Document content changed"); return;
                }
                if (token.method == "textDocument/rename") { error_reply(token.id, -32602, e.what()); return; }
            }
            transport.send({{"jsonrpc", "2.0"}, {"id", token.id}, {"result", std::move(response)}});
            return;
        }
        if (token.method == "textDocument/foldingRange") {
            transport.send({{"jsonrpc", "2.0"}, {"id", token.id},
                {"result", lsp::folding_ranges(text, lexical_cache[token.uri], result.completion.get(), path)}});
            return;
        }
        if (token.method == "textDocument/completion" || token.method == "textDocument/hover") {
            Json response = nullptr;
            const auto offset = lsp::byte_offset(text, token.position);
            const auto range = [&](usize begin, usize end) {
                return Json{{"start", lsp::position(text, begin)}, {"end", lsp::position(text, end)}};
            };
            if (token.method == "textDocument/completion") {
                Json items = Json::array();
                if (result.completion) for (const auto& item : result.completion->complete(path, offset))
                    items.push_back({{"label", item.label}, {"detail", item.detail}, {"kind", item.kind},
                        {"sortText", item.sort}, {"filterText", item.label},
                        {"textEdit", {{"range", range(item.begin, item.end)}, {"newText", item.replacement}}}});
                response = {{"isIncomplete", false}, {"items", std::move(items)}};
            } else if (result.completion) {
                if (auto hover = result.completion->hover(path, offset))
                    response = {{"contents", {{"kind", "plaintext"}, {"value", hover->text}}}, {"range", range(hover->begin, hover->end)}};
            }
            transport.send({{"jsonrpc", "2.0"}, {"id", token.id}, {"result", std::move(response)}});
            return;
        }
        if (token.method == "textDocument/definition" || token.method == "textDocument/typeDefinition") {
            Json location = nullptr;
            if (auto it = result.navigation.find(path); it != result.navigation.end()) {
                const auto offset = lsp::byte_offset(text, token.position);
                const CompilationResult::Navigation* entry = nullptr;
                for (const auto& candidate : it->second) {
                    if (offset >= candidate.offset && offset < candidate.offset + candidate.length) {
                        entry = &candidate;
                        break;
                    }
                    // Editors may send the caret at the end of a word.
                    // A token actually under the caret always takes precedence.
                    if (candidate.length && offset == candidate.offset + candidate.length) entry = &candidate;
                }
                if (entry) {
                    const auto& target = token.method == "textDocument/typeDefinition" ||
                        (!entry->definition && entry->allow_type_fallback) ? entry->type_definition : entry->definition;
                    if (target) for (const auto& input : result.inputs) {
                        if (input.path != target->path || !input.contents || input.origin == DocumentOrigin::directory) continue;
                        const auto& contents = *input.contents;
                        if (target->offset > contents.size() || target->length > contents.size() - target->offset) break;
                        location = {{"uri", lsp::file_uri(path_text(target->path))},
                            {"range", {{"start", lsp::position(contents, target->offset)},
                                       {"end", lsp::position(contents, target->offset + target->length)}}}};
                        break;
                    }
                }
            }
            transport.send({{"jsonrpc", "2.0"}, {"id", token.id}, {"result", std::move(location)}});
            return;
        }
        std::span<const core::SemanticHighlight> marks;
        if (auto it = result.semantic.find(path); it != result.semantic.end()) marks = it->second;
        transport.send({ {"jsonrpc", "2.0"}, {"id", token.id}, {"result", lsp::semantic_tokens(text, marks, token.range, &lexical_cache[token.uri])} });
    };
    const auto push_semantic = [&](const Analysis& analysis, const CompilationResult& primary) {
        for (auto it = lexical_cache.begin(); it != lexical_cache.end();) {
            if (!analysis.documents.contains(it->first)) it = lexical_cache.erase(it);
            else ++it;
        }
        if (!analysis.push_tokens) return;
        const auto legend = lsp::semantic_legend().at("tokenTypes");
        for (const auto& [uri, doc] : analysis.documents) {
            const auto path = path_field(lsp::uri_path(uri));
            const auto& result = editor_result(analysis, primary, path);
            std::span<const core::SemanticHighlight> marks;
            if (auto it = result.semantic.find(path); it != result.semantic.end()) marks = it->second;
            transport.notify("cinnabar/semanticTokens", {
                {"uri", uri}, {"version", doc.version}, {"revision", analysis.revision}, {"fingerprint", lsp::semantic_fingerprint(doc.text)},
                {"legend", legend}, {"complete", result.status == CompilationStatus::success && result.semantic.contains(path)},
                {"data", lsp::semantic_tokens(doc.text, marks, {}, &lexical_cache[uri]).at("data")},
                {"foldingRanges", lsp::folding_ranges(doc.text, lexical_cache[uri], result.completion.get(), path)} });
        }
    };
    // Lexical highlighting must not wait for a complete dependency build or
    // semantic pass. Use the same compiler lexer as the finished response.
    const auto push_lexical = [&](const std::string& uri, const EditorDocument& doc) {
        if (!visual_studio_tokens || workspace_only || shutdown) return;
        std::lock_guard lock(analysis_mutex);
        transport.notify("cinnabar/semanticTokens", {
            {"uri", uri}, {"version", doc.version}, {"revision", generation},
            {"fingerprint", lsp::semantic_fingerprint(doc.text)},
            {"legend", lsp::semantic_legend().at("tokenTypes")}, {"complete", false},
            {"data", lsp::semantic_tokens(doc.text, {}, {}, &lexical_cache[uri]).at("data")},
            {"foldingRanges", lsp::folding_ranges(doc.text, lexical_cache[uri])} });
    };
    std::string last_analysis_log, last_unlocated_log;
    const auto inspection_documents = [](const Analysis& analysis) {
        EditorInspectionDocuments result;
        for (const auto& [uri, doc] : analysis.documents) {
            result.emplace(path_field(lsp::uri_path(uri)), std::pair{doc.version, std::string_view(doc.text)});
        }
        return result;
    };
    const auto publish_diagnostics = [&](const Analysis& analysis, const std::vector<EditorDiagnostic>& reports) {
        std::map<std::string, Json> grouped;
        std::string unlocated;
        for (const auto& report : reports) {
            const auto& diagnostic = report.item;
            if (!diagnostic.contains("location")) {
                const auto message = diagnostic.value("code", "CAT") + ": " + diagnostic.value("message", "");
                if (unlocated.find(message + "\n") == std::string::npos) unlocated += message + "\n";
                continue;
            }
            const auto& location = diagnostic.at("location");
            auto uri = lsp::file_uri(path_text(report.path));
            Json start = {{"line", location.value("line", 0)}, {"character", location.value("column", 0)}};
            Json end = start;
            if (report.input) {
                start = lsp::position(*report.input, location.at("start_byte").get<std::size_t>());
                end = lsp::position(*report.input, location.at("end_byte").get<std::size_t>());
            }
            auto severity = diagnostic.value("severity", "error");
            if (!grouped.contains(uri)) { grouped[uri] = Json::array(); }
            Json item = {{"range", {{"start", start}, {"end", end}}},
                {"severity", severity == "error" ? 1 : severity == "warning" ? 2 : 3},
                {"source", "Crucible"}, {"code", diagnostic.at("code")}, {"message", diagnostic.at("message")}};
            auto& items = grouped[uri];
            if (std::find(items.begin(), items.end(), item) == items.end()) { items.push_back(std::move(item)); }
        }
        if (!unlocated.empty() && unlocated != last_unlocated_log)
            transport.notify("window/logMessage", {{"type", 2}, {"message", unlocated}});
        last_unlocated_log = std::move(unlocated);
        for (const auto& uri : published) if (!grouped.contains(uri)) grouped[uri] = Json::array();
        published.clear();
        for (const auto& [uri, items] : grouped) {
            Json params = { {"uri", uri}, {"diagnostics", items} };
            if (analysis.documents.contains(uri)) params["version"] = analysis.documents.at(uri).version;
            transport.notify("textDocument/publishDiagnostics", params);
            if (!items.empty()) published.insert(uri);
        }
    };
    const auto invalidate_analysis = [&] {
        std::lock_guard lock(analysis_mutex);
        cancellation.request_stop();
        ++generation;
        if (inspection) { inspection->pending(inspection_epoch, generation); }
        pending.reset();
        cached.reset();
        scheduled_full = false;
        for (const auto& token : editor_requests) error_reply(token.id, -32801, "Document content changed");
        editor_requests.clear();
        // A report describes a particular source graph, not merely a file.
        // Another document's edit can invalidate a previously reported error.
        for (const auto& uri : published) {
            Json params = {{"uri", uri}, {"diagnostics", Json::array()}};
            if (auto doc = documents.find(uri); doc != documents.end()) params["version"] = doc->second.version;
            transport.notify("textDocument/publishDiagnostics", std::move(params));
        }
        published.clear();
    };
    const auto schedule = [&](bool invalidate = true, bool full_workspace = false) {
        if (!initialized || workspace_only || shutdown) return;
        if (invalidate) invalidate_analysis();
        // Workspace initialization now opens all usable targets. A full
        // editor scan snapshots those sessions without creating temporary
        // native projects beyond the same compatibility and capacity limits.
        open(selected);
        auto session = coordinator.editor_session(selected);
        // The run target is not necessarily the owner of every open source
        // file (e.g. a dynamically loaded backend). Snapshot other active
        // targets on the coordinator thread without selecting/building them.
        std::vector<std::pair<usize, std::string>> candidates;
        const auto depth = [](const std::filesystem::path& parent, const std::filesystem::path& path) -> usize {
            auto a = parent.begin(), b = path.begin();
            usize count = 0;
            for (; a != parent.end(); ++a, ++b, ++count)
                if (b == path.end() || *a != *b) return 0;
            return count;
        };
        for (const auto& [name, unused] : active) {
            if (name == selected || !manifest.targets.contains(name)) continue;
            const auto& target = manifest.targets.at(name);
            usize score = 0;
            for (const auto& [uri, doc] : documents) {
                const auto path = path_field(lsp::uri_path(uri));
                score = std::max(score, depth(target.entry.parent_path(), path));
                for (const auto& root : target.sources) score = std::max(score, depth(root, path));
                for (const auto& root : target.source_paths) score = std::max(score, depth(root, path));
            }
            if (score || full_workspace) candidates.emplace_back(score, name);
        }
        // Try the closest source roots first, but accept only actual compiler
        // source membership, never a guess based on a filename.
        std::sort(candidates.begin(), candidates.end(), std::greater<>());
        std::vector<std::unique_ptr<CompilationSession>> other_sessions;
        std::vector<std::string> supplemental_targets;
        for (const auto& [score, name] : candidates) {
            supplemental_targets.push_back(name);
            other_sessions.push_back(coordinator.editor_session(name));
        }
        std::lock_guard lock(analysis_mutex);
        pending = Analysis {std::move(session), documents, generation, refresh_supported, visual_studio_tokens,
                            selected, profile, platform, manifest_snapshot, std::move(supplemental_targets),
                            std::move(other_sessions), {}, full_workspace};
        if (inspection) { inspection->pending(inspection_epoch, generation); }
        scheduled_full = full_workspace;
        analysis_not_before = Clock::now() + (invalidate || full_workspace ? 0ms : edit_debounce);
        analysis_ready.notify_one();
    };
    // One compiler worker per LSP host. Parse/semantic storage belongs to its
    // snapshot session; the protocol reader remains responsive during a pass.
    std::jthread worker([&](std::stop_token stop) {
        std::unique_lock lock(analysis_mutex);
        while (!stop.stop_requested() && !stopping) {
            if (pending_editor_inputs.load(std::memory_order_acquire) != 0) {
                analysis_ready.wait(lock, [&] { return stopping || stop.stop_requested() ||
                    pending_editor_inputs.load(std::memory_order_acquire) == 0; });
                continue;
            }
            if (!pending) {
                const auto ready = [&] {
                    return stopping || stop.stop_requested() || pending.has_value() ||
                        (cached.has_value() && (!editor_requests.empty() || (disk_watch && disk_watch->changed())));
                };
                if (cached && (!disk_watch || !disk_watch->reliable.load(std::memory_order_acquire)))
                    analysis_ready.wait_until(lock, next_disk_poll, ready);
                else analysis_ready.wait(lock, ready);
                if (stopping || stop.stop_requested()) break;
                if (!pending && current && cached) {
                    bool unchanged = true;
                    const bool disk_changed = disk_watch && disk_watch->consume();
                    const bool recovery = !disk_watch || (!disk_watch->reliable.load(std::memory_order_acquire) &&
                        Clock::now() >= next_disk_poll);
                    if (disk_changed || recovery || std::any_of(editor_requests.begin(), editor_requests.end(),
                        [](const auto& item) { return item.refactor(); })) {
                        auto inputs = cached->inputs;
                        const auto observed = generation;
                        auto token = cancellation.get_token();
                        lock.unlock();
                        auto next_watch = (recovery || (disk_changed && disk_watch->refresh_required()))
                            ? watch_inputs(inputs) : disk_watch;
                        unchanged = current_inputs(inputs, token);
                        lock.lock();
                        if (stopping || stop.stop_requested()) break;
                        if (generation != observed || token.stop_requested() || pending_editor_inputs.load(std::memory_order_acquire) != 0) continue;
                        disk_watch = std::move(next_watch);
                        file_notifications.prune();
                        next_disk_poll = Clock::now() + disk_recovery_interval;
                    }
                    if (pending_editor_inputs.load(std::memory_order_acquire) != 0) continue;
                    if (!unchanged) {
                        pending = std::move(current);
                        pending->revision = ++generation;
                        if (inspection) { inspection->pending(inspection_epoch, generation); }
                        cached.reset();
                        analysis_not_before = Clock::now();
                    } else {
                        for (auto it = editor_requests.begin(); it != editor_requests.end();) {
                            if (it->refactor() && !current->full_workspace) { ++it; continue; }
                            try { respond_editor_request(*it, *current, *cached); }
                            catch (const std::exception& e) { error_reply(it->id, -32603, e.what()); }
                            it = editor_requests.erase(it);
                        }
                    }
                }
            }
            if (!pending || pending_editor_inputs.load(std::memory_order_acquire) != 0) continue;
            if (editor_requests.empty() && Clock::now() < analysis_not_before) {
                analysis_ready.wait_until(lock, analysis_not_before);
                continue;
            }
            Analysis job = std::move(*pending);
            pending.reset();
            cancellation = std::stop_source {};
            auto token = cancellation.get_token();
            lock.unlock();
            CompilationResult result;
            bool reused_editor_snapshot = false;
            const auto analysis_start = Clock::now();
            try {
                if (auto& saved = resident_cache.retained; saved && saved->target == job.target &&
                    saved->profile == job.profile && saved->platform == job.platform &&
                    saved->manifest && saved->manifest == job.manifest && saved->full_workspace == job.full_workspace &&
                    saved->supplemental_targets == job.supplemental_targets &&
                    saved->documents.size() == job.documents.size() &&
                    std::all_of(job.documents.begin(), job.documents.end(), [&](const auto& item) {
                        auto found = saved->documents.find(item.first);
                        return found != saved->documents.end() && found->second == item.second.text;
                    }) && current_inputs(saved->primary.inputs, token)) {
                    // Exact editor content and exact on-disk input snapshots
                    // are required. Reuse semantic/navigation ownership, but
                    // publish against the new connection's document versions.
                    result = std::move(saved->primary);
                    job.other_results = std::move(saved->supplemental);
                    saved.reset();
                    reused_editor_snapshot = true;
                } else {
                    const CompileRequest compile_request {.diagnostics = options, .cancellation = token,
                        .validate_intermediate = true, .semantic_highlighting = true,
                        .lexical_caches = &compiler_lexical_cache, .parse_cache = &compiler_parse_cache};
                    job.other_results.clear();
                    result = job.session->compile(compile_request);
                    std::set<std::filesystem::path> missing;
                    for (const auto& [uri, doc] : job.documents) {
                        auto path = path_field(lsp::uri_path(uri));
                        if (!result.direct_semantic.contains(path)) missing.insert(std::move(path));
                    }
                    for (auto& session : job.other_sessions) {
                        if ((!job.full_workspace && missing.empty()) || token.stop_requested()) break;
                        CompilationResult other;
                        try { other = session->compile(compile_request); }
                        catch (const std::exception& e) {
                            log_lsp(std::cerr, "[LSP] Supplemental target analysis failed: ", e.what());
                            if (job.full_workspace) job.other_results.push_back(CompilationResult{});
                            continue;
                        }
                        // Cache validity also depends on the supplemental target's
                        // sources, including when an include is added on disk.
                        result.inputs.insert(result.inputs.end(), other.inputs.begin(), other.inputs.end());
                        bool useful = false;
                        for (const auto& path : other.direct_semantic)
                            if (missing.erase(path)) useful = true;
                        if (useful || job.full_workspace) job.other_results.push_back(std::move(other));
                    }
                }
            } catch (const std::exception& e) { result.message = e.what(); }
            auto next_watch = watch_inputs(result.inputs);
            const bool inputs_current = !token.stop_requested() && current_inputs(result.inputs, token);
            std::vector<EditorDiagnostic> reports;
            std::shared_ptr<const EditorInspection> inspected;
            std::string report_error;
            if (inputs_current) {
                try {
                    const auto open_documents = inspection_documents(job);
                    reports = collect_editor_diagnostics(result, job.other_results, open_documents, job.full_workspace);
                    if (inspection) {
                        try {
                            inspected = make_editor_inspection(workspace_root, job.target, job.profile, job.platform,
                                open_documents, result, job.other_results, reports);
                        } catch (const std::exception&) {
                            // Optional inspection must not suppress ordinary LSP diagnostics.
                        }
                    }
                } catch (const std::exception& e) { report_error = e.what(); }
            }
            lock.lock();
            if (stopping || stop.stop_requested()) break;
            if (job.revision != generation || token.stop_requested() ||
                pending_editor_inputs.load(std::memory_order_acquire) != 0) continue;
            if (!inputs_current) { pending = std::move(job); continue; }
            current = std::move(job);
            cached = std::move(result);
            disk_watch = std::move(next_watch);
            file_notifications.prune();
            if (inspection) { inspection->publish(inspection_epoch, current->revision, std::move(inspected)); }
            next_disk_poll = Clock::now() + disk_recovery_interval;
            if (!current->documents.empty()) {
                log_lsp(std::cout, "[LSP] ", current->target, " editor analysis ",
                    reused_editor_snapshot ? "reused exact resident snapshot" :
                        (cached->status == CompilationStatus::success ? "succeeded" : "failed"),
                    " (revision ", current->revision, ", ", current->documents.size(),
                    " open files, ", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - analysis_start).count(),
                    " ms)");
            }
            try {
                const auto log = cached->message + (cached->diagnostics.empty() ? "" : "\n" + cached->diagnostics);
                if (current->push_tokens && log != last_analysis_log) {
                    transport.notify("cinnabar/log", {{"message", log.empty() ? "Analysis completed without diagnostics." : cached->message}, {"diagnostics", cached->structured_diagnostics}, {"failed", cached->status != CompilationStatus::success}});
                    last_analysis_log = log;
                }
                push_semantic(*current, *cached);
                if (!report_error.empty()) { throw std::runtime_error(report_error); }
                publish_diagnostics(*current, reports);
                if (!cached->message.empty())
                    transport.notify("window/logMessage", { {"type", 2}, {"message", cached->message} });
            } catch (const std::exception& e) {
                transport.notify("window/logMessage", { {"type", 1}, {"message", e.what()} });
            }
            for (auto it = editor_requests.begin(); it != editor_requests.end();) {
                if (it->refactor() && !current->full_workspace) { ++it; continue; }
                try { respond_editor_request(*it, *current, *cached); }
                catch (const std::exception& e) { error_reply(it->id, -32603, e.what()); }
                it = editor_requests.erase(it);
            }
            if (current->refresh)
                transport.send({ {"jsonrpc", "2.0"}, {"id", "semantic-refresh-" + std::to_string(generation)},
                            {"method", "workspace/semanticTokens/refresh"} });
        }
    });
    // Join before captured state is destroyed, including exceptional exits.
    struct WorkerGuard {
        std::jthread& worker;
        std::mutex& mutex;
        std::condition_variable& ready;
        std::stop_source& cancellation;
        bool& stopping;
        std::function<void()> retain;
        ~WorkerGuard() {
            { std::lock_guard lock(mutex); stopping = true; cancellation.request_stop(); }
            ready.notify_all();
            worker.request_stop();
            worker.join();
            try { retain(); } catch (...) { /* A reuse cache is optional. */ }
        }
    } guard {worker, analysis_mutex, analysis_ready, cancellation, stopping, [&] {
        if (!current || !cached || current->documents.empty() ||
            cached->status != CompilationStatus::success || cached->external_work_deferred || cached->inputs.empty() ||
            std::any_of(current->other_results.begin(), current->other_results.end(), [](const auto& other) {
                return other.status != CompilationStatus::success || other.external_work_deferred || other.inputs.empty();
            })) return;
        for (const auto& [uri, doc] : current->documents) {
            const auto path = path_field(lsp::uri_path(uri));
            if (!cached->direct_semantic.contains(path) &&
                std::none_of(current->other_results.begin(), current->other_results.end(), [&](const auto& other) {
                    return other.direct_semantic.contains(path);
                })) return;
        }
        EditorResidentCache::Snapshot snapshot;
        snapshot.target = current->target; snapshot.profile = current->profile; snapshot.platform = current->platform;
        snapshot.manifest = current->manifest; snapshot.supplemental_targets = std::move(current->supplemental_targets);
        snapshot.full_workspace = current->full_workspace;
        for (auto& [uri, doc] : current->documents) snapshot.documents.emplace(uri, std::move(doc.text));
        snapshot.primary = std::move(*cached); snapshot.supplemental = std::move(current->other_results);
        resident_cache.retained = std::move(snapshot);
    }};
    std::string configuration_error;
    std::uint64_t configuration_generation{};
    std::uint64_t configuration_snapshot_revision{};
    auto observed_profile = profile, observed_platform = platform;
    std::function<void(std::string)> cancel_saves;
    std::function<void(std::string)> cancel_launches;
    const auto configurations = [&] {
        Json result = {{"targets", Json::array()}, {"profiles", Json::array()}, {"platforms", Json::array()},
                       {"target", selected}, {"profile", profile}, {"platform", platform}, {"error", configuration_error},
                       {"configurationRevision", ++configuration_snapshot_revision}};
        for (const auto& [name, target] : manifest.targets) result["targets"].push_back(name);
        for (const auto& [name, value] : manifest.profiles) result["profiles"].push_back(name);
        for (const auto& [name, value] : manifest.platforms) result["platforms"].push_back(name);
        // A configuration snapshot is not a launch authorization. Only an
        // exact build-revision lease can be passed to a delayed launcher.
        result["launchRequiresLease"] = true;
        result["launchCurrentSource"] = true;
        result["launchArtifact"] = "";
        result["launchOutputDirectory"] = "";
        result["launchWorkingDirectory"] = "";
        result["launchRunnable"] = false;
        if (configuration_error.empty() && manifest.targets.contains(selected)) {
            const auto& target = manifest.targets.at(selected);
            if (target.kind == backend::ArtifactKind::executable) {
                try {
                    result["launchArtifact"] = path_text(std::filesystem::absolute(artifact_destination(selected)).lexically_normal());
                    result["launchOutputDirectory"] = path_text(std::filesystem::absolute(artifact_destination(selected).parent_path()).lexically_normal());
                    result["launchWorkingDirectory"] = path_text(std::filesystem::absolute(target.manifest_file.parent_path()).lexically_normal());
                    result["launchRunnable"] = true;
                } catch (const std::exception& e) {
                    result["launchArtifact"] = "";
                    result["launchWorkingDirectory"] = "";
                    result["error"] = e.what();
                }
            }
        }
        return result;
    };
    const auto reload_configuration = [&](Manifest candidate, std::string next_target, std::string next_profile, std::string next_platform) {
        select_platform(candidate, next_platform);
        // Do not discard overlays or change the current variant until the
        // candidate manifest and selections have been validated.
        if (!candidate.targets.contains(next_target) || !candidate.profiles.contains(next_profile))
            throw std::runtime_error("unknown configuration");
        // Selecting another already-open target does not change the build
        // variant, discard its publications, or supersede unrelated saves.
        if (next_profile == profile && next_platform == platform && configuration_error.empty() &&
            manifest_snapshot && capture_manifest(candidate) == manifest_snapshot) {
            if (next_target != selected && cancel_launches) cancel_launches("Run configuration changed");
            selected = std::move(next_target);
            open_workspace();
            schedule();
            transport.notify("cinnabar/configurationsChanged", configurations());
            return;
        }
        if (cancel_launches) cancel_launches("Run configuration changed");
        if (cancel_saves) cancel_saves("Build configuration changed");
        for (const auto& [name, unused] : active) {
            auto state = request({"status", name}); request({"close", name, state.fields[1]});
        }
        active.clear(); versions.clear(); manifest = std::move(candidate);
        ++configuration_generation;
        selected = std::move(next_target); profile = std::move(next_profile); platform = std::move(next_platform);
        observed_profile = profile;
        observed_platform = platform;
        open_workspace();
        configuration_error.clear();
        schedule();
        transport.notify("cinnabar/configurationsChanged", configurations());
    };
    const auto reload_if_changed = [&] {
        try {
            auto bytes = capture_manifest(manifest);
            if (bytes == manifest_snapshot && configuration_error.empty()) return false;
            auto candidate = read_manifest(file);
            auto target = candidate.targets.contains(selected) ? selected : candidate.default_target;
            auto next_profile = candidate.profiles.contains(profile) ? profile : candidate.default_profile;
            auto next_platform = candidate.platforms.contains(platform) ? platform : candidate.default_platform;
            reload_configuration(std::move(candidate), target, next_profile, next_platform);
            manifest_snapshot = capture_manifest(manifest);
        } catch (const std::exception& e) {
            configuration_error = e.what();
            if (cancel_launches) cancel_launches(configuration_error);
            if (cancel_saves) cancel_saves(configuration_error);
            transport.notify("cinnabar/configurationsChanged", configurations());
            transport.notify("window/logMessage", {{"type", 1}, {"message", configuration_error}});
        }
        return true;
    };
    struct PendingLaunch {
        Json id;
        std::string target, profile, platform, revision;
        std::uint64_t configuration{}, input_epoch{};
        std::map<std::string, std::string> prerequisites;
        bool waiting_prerequisites{};
    };
    struct PendingBuild {
        Json id;
        std::string target;
        std::vector<std::string> order;
        std::uint64_t configuration{};
        std::size_t next{};
        std::optional<std::string> waiting_revision;
        std::map<std::string, std::string> finished;
        Json diagnostics = Json::array();
        std::vector<PendingLaunch> fresh_launches;
    };
    struct SaveWatch {
        std::uint64_t configuration{};
        Clock::time_point due;
        Clock::time_point deadline;
    };
    std::optional<PendingBuild> pending_build;
    std::map<std::string, std::uint64_t> launch_input_epochs;
    const auto notify_launch_save = [&](const std::filesystem::path& path) {
        std::map<std::string, std::string> before;
        for (const auto& [target, unused] : active)
            before.emplace(target, coordinator.launch_state(target).revision);
        auto owners = coordinator.notify_saved_document(path);
        for (const auto& target : owners)
            if (before[target] != coordinator.launch_state(target).revision)
                ++launch_input_epochs[target];
        return owners;
    };
    std::vector<PendingLaunch> pending_launches;
    using LaunchPhase = Coordinator::LaunchState::Phase;
    const auto launch_result = [&](const PendingLaunch& launch, bool awaited, LaunchImage image = {}, std::string message = {}) {
        const auto definition = manifest.targets.find(launch.target);
        const bool runnable = definition != manifest.targets.end() &&
            definition->second.kind == backend::ArtifactKind::executable;
        const bool exists = runnable && !image.executable.empty() && !image.lease.empty();
        if (message.empty()) message = !runnable ? "The selected target is not a runnable executable."
            : exists ? "Launching the exact published executable." : "No ready executable for the selected target, profile and platform. Build it first.";
        return Json{{"success", exists}, {"runnable", runnable},
            {"executable", exists ? path_text(image.executable) : std::string{}},
            {"launchLease", exists ? std::move(image.lease) : std::string{}},
            {"workingDirectory", definition == manifest.targets.end() ? std::string{} : path_text(definition->second.manifest_file.parent_path())},
            {"target", launch.target}, {"profile", launch.profile}, {"platform", launch.platform},
            {"awaitedBuild", awaited}, {"buildRevision", launch.revision}, {"message", std::move(message)}};
    };
    const auto reply_launch = [&](const PendingLaunch& launch, LaunchImage image = {}, std::string message = {}) {
        transport.send({{"jsonrpc", "2.0"}, {"id", launch.id},
            {"result", launch_result(launch, true, std::move(image), std::move(message))}});
    };
    cancel_launches = [&](std::string message) {
        for (const auto& launch : pending_launches) reply_launch(launch, {}, message);
        pending_launches.clear();
    };
    const auto advance_launches = [&] {
        if (shutdown || pending_launches.empty()) return;
        for (auto it = pending_launches.begin(); it != pending_launches.end();) {
            auto& launch = *it;
            try {
                if (launch.configuration != configuration_generation || launch.target != selected ||
                    launch.profile != profile || launch.platform != platform ||
                    launch.input_epoch != launch_input_epochs[launch.target] || !configuration_error.empty()) {
                    reply_launch(launch, {}, "Run configuration changed");
                } else {
                    const auto observed = observe_launch(launch.target);
                    const auto& state = observed.state;
                    if (observed.prerequisites != launch.prerequisites) {
                        reply_launch(launch, {}, "Required build superseded or cancelled.");
                    } else if (!observed.failure.empty()) {
                        reply_launch(launch, {}, observed.failure);
                    } else if (observed.waiting_prerequisites) {
                        ++it; continue;
                    } else {
                        if (launch.waiting_prerequisites) {
                            launch.revision = state.revision;
                            launch.waiting_prerequisites = false;
                        }
                        if (state.revision != launch.revision || state.phase == LaunchPhase::cancelled ||
                            state.phase == LaunchPhase::idle) {
                            reply_launch(launch, {}, "Build superseded or cancelled.");
                        } else if (state.phase == LaunchPhase::failed) {
                            reply_launch(launch, {}, state.message.empty() ? "Build failed." : state.message);
                        } else if (state.phase == LaunchPhase::pending) {
                            ++it; continue;
                        } else {
                            auto image = acquire_launch(launch.target, launch.revision, state.artifact);
                            if (image.executable.empty()) { ++it; continue; }
                            reply_launch(launch, std::move(image));
                        }
                    }
                }
            } catch (const std::exception& e) { error_reply(launch.id, -32603, e.what()); }
            it = pending_launches.erase(it);
        }
    };

    // Multiple saved files can affect different targets. This map observes
    // the shared disk scheduler; it never compiles or publishes anything.
    std::map<std::string, SaveWatch> pending_save;
    const auto send_build_result = [&](const PendingBuild& build, Json result) {
        if (!build.id.is_null()) transport.send({{"jsonrpc", "2.0"}, {"id", build.id}, {"result", result}});
        for (auto launch : build.fresh_launches) {
            LaunchImage image;
            auto reason = result.value("message", std::string{});
            if (result.value("success", false)) try {
                const auto disk_current = [&](const std::string& target, const Message& state) {
                    return coordinator.disk_build_revision(target, state.fields[1]) && publication_current(target, state);
                };
                if (launch.configuration != configuration_generation || launch.input_epoch != launch_input_epochs[launch.target] ||
                    pending_editor_inputs.load(std::memory_order_acquire) != 0 || !editor_matches_disk() ||
                    !manifest_snapshot || capture_manifest(manifest) != manifest_snapshot ||
                    dependency_order(build.target, false) != build.order)
                    throw std::runtime_error("Saved sources or build configuration changed; retry Run.");
                const auto ready = current_build_graph(build.order, request, disk_current);
                const auto expected = result.value("buildRevision", std::string{});
                if (!ready || ready->empty() || ready->back().first != build.target ||
                    ready->back().second.fields[1] != expected || !current_build_graph_matches(*ready, request) ||
                    pending_editor_inputs.load(std::memory_order_acquire) != 0)
                    throw std::runtime_error("Build superseded or cancelled; retry Run.");
                const auto& state = ready->back().second;
                launch.revision = state.fields[1];
                image = acquire_launch(launch.target, launch.revision, from_utf8(state.fields[5]));
                if (image.executable.empty()) throw std::runtime_error("No current verified executable; retry Run.");
                // A received editor update may be queued while files are
                // checked. Do not hand out the lease for that obsolete view.
                if (pending_editor_inputs.load(std::memory_order_acquire) != 0) {
                    release_launch(image.lease); image = {};
                    throw std::runtime_error("Saved sources changed; retry Run.");
                }
                reason.clear();
            } catch (const std::exception& e) { reason = e.what(); }
            auto response = launch_result(launch, true, std::move(image), reason.empty() && !result.value("success", false) ? "Build failed." : reason);
            response["currentSource"] = response.at("success");
            response["diagnostics"] = result.value("diagnostics", std::string{});
            transport.send({{"jsonrpc", "2.0"}, {"id", launch.id}, {"result", std::move(response)}});
        }
    };
    const auto save_result = [&](const std::string& target, bool success, std::string message,
                                 std::string diagnostics, std::filesystem::path output = {}, bool superseded = false) {
        const auto definition = manifest.targets.find(target);
        const auto working = definition == manifest.targets.end()
            ? manifest.file.parent_path() : definition->second.manifest_file.parent_path();
        const auto elapsed = pending_save.contains(target) ?
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() -
                (pending_save.at(target).due - 50ms)).count() / 1000.0 : 0.0;
        transport.notify("cinnabar/saveBuild", {{"success", success}, {"serverElapsedMs", elapsed},
            {"runnable", success && definition != manifest.targets.end() &&
                definition->second.kind == backend::ArtifactKind::executable},
            {"executable", path_text(output)}, {"workingDirectory", path_text(working)},
            {"target", target}, {"message", std::move(message)},
            {"diagnostics", diagnostics.empty() ? Json{{"diagnostics", Json::array()}}.dump() : std::move(diagnostics)},
            {"deferred", superseded}});
    };
    cancel_saves = [&](std::string message) {
        for (const auto& [target, watch] : pending_save)
            save_result(target, false, message, {});
        pending_save.clear();
    };
    const auto advance_saves = [&] {
        if (!initialized || shutdown || pending_editor_inputs.load(std::memory_order_acquire) != 0) return;
        const auto now = Clock::now();
        for (auto it = pending_save.begin(); it != pending_save.end();) {
            const auto& target = it->first;
            const auto& watch = it->second;
            if (now < watch.due) { ++it; continue; }
            try {
                if (watch.configuration != configuration_generation || !active.contains(target)) {
                    save_result(target, false, "Build configuration changed", {});
                } else {
                    auto state = request({"artifact", target});
                    if (!coordinator.disk_build_revision(target, state.fields[1])) {
                        save_result(target, false, "Saved build superseded by an explicit editor build", {}, {}, true);
                    } else if (state.fields[2] == "ready" && state.fields[0] != "0") {
                        // The scheduler also settles dependency-blocked
                        // targets and publication errors as ready failures.
                        auto diagnostics = coordinator.build_diagnostics(target, state.fields[1]);
                        save_result(target, false, state.fields[4].empty() ? "Saved build failed" : state.fields[4],
                            std::move(diagnostics));
                    } else if (state.fields[2] == "ready" && !state.fields[5].empty() &&
                               publication_current(target, state)) {
                        auto diagnostics = coordinator.build_diagnostics(target, state.fields[1]);
                        save_result(target, true, state.fields[4], std::move(diagnostics), published_output(target, state));
                    } else if (state.fields[2] == "cancelled") {
                        save_result(target, false, "Saved build cancelled", {});
                    } else if (now >= watch.deadline && !(state.fields[2] == "ready" &&
                               state.fields[0] == "0" && !state.fields[5].empty())) {
                        // A ready private artifact can wait for an arbitrarily
                        // long debug session. This is not a failed save/build;
                        // notification resolves only when the exact pair is public.
                        save_result(target, false, "Saved build did not settle before the deadline", {});
                    } else { ++it; continue; }
                }
            } catch (const std::exception& e) {
                save_result(target, false, e.what(), {});
            }
            it = pending_save.erase(it);
        }
    };
    const auto cancel_build = [&](std::string message) {
        if (!pending_build) return;
        if (!pending_build->id.is_null()) error_reply(pending_build->id, -32801, message);
        for (const auto& launch : pending_build->fresh_launches) reply_launch(launch, {}, message);
        pending_build.reset();
    };
    const auto advance_build = [&] {
        if (!pending_build || shutdown) return;
        try {
            auto& build = *pending_build;
            if (configuration_generation != build.configuration || selected != build.target ||
                dependency_order(build.target, false) != build.order) {
                cancel_build("Build prerequisites changed"); return;
            }
            // Never send a successful result from a superseded prerequisite.
            const auto prerequisites_current = [&] {
                for (const auto& [name, revision] : build.finished) {
                    auto state = request({strict_build_dependencies ? "artifact" : "status", name});
                    if (state.fields[1] != revision || state.fields[2] != "ready" ||
                        (strict_build_dependencies && (state.fields[0] != "0" || state.fields[5].empty())))
                        return false;
                }
                return true;
            };
            const auto manifest_current = [&] {
                return !strict_build_dependencies ||
                    (manifest_snapshot && capture_manifest(manifest) == manifest_snapshot);
            };
            // A fully current, already published graph performs no work
            // that can invalidate its own dependency snapshots. Verify the
            // entire graph in linear passes instead of repeatedly polling
            // all earlier prerequisites and republishing each binary.
            if (strict_build_dependencies && build.next == 0 && !build.waiting_revision &&
                pending_editor_inputs.load(std::memory_order_acquire) == 0 && manifest_current() && editor_matches_disk()) {
                const auto current_disk_publication = [&](const std::string& target, const Message& state) {
                    return coordinator.disk_build_revision(target, state.fields[1]) && publication_current(target, state);
                };
                auto ready = current_build_graph(build.order, request, current_disk_publication);
                if (ready && ready->back().first == build.target) {
                    Json diagnostics = Json::array();
                    for (const auto& [name, state] : *ready) {
                        auto structured = coordinator.build_diagnostics(name, state.fields[1]);
                        if (!structured.empty()) {
                            const auto parsed = Json::parse(structured);
                            for (const auto& item : parsed.at("diagnostics")) diagnostics.push_back(item);
                        }
                    }
                    const auto& [target, state] = ready->back();
                    if (current_build_graph_matches(*ready, request) && manifest_current() &&
                        dependency_order(build.target, false) == build.order &&
                        publication_current(target, state) &&
                        pending_editor_inputs.load(std::memory_order_acquire) == 0) {
                        const auto output = published_output(target, state);
                        Json result = {{"success", true}, {"executable", path_text(output)},
                            {"runnable", manifest.targets.at(target).kind == backend::ArtifactKind::executable},
                            {"workingDirectory", path_text(manifest.targets.at(target).manifest_file.parent_path())},
                            {"target", target}, {"message", state.fields[4]}, {"buildRevision", state.fields[1]},
                            {"diagnostics", Json{{"diagnostics", diagnostics}}.dump()}};
                        send_build_result(build, std::move(result));
                        pending_build.reset();
                        return;
                    }
                }
            }
            if (!manifest_current() || !prerequisites_current()) {
                cancel_build("Build prerequisite or manifest changed"); return;
            }
            while (build.next < build.order.size()) {
                const auto& target = build.order[build.next];
                auto state = build.waiting_revision ? request({"status", target}) : request({"queue-build", target});
                if (build.waiting_revision && state.fields[1] != *build.waiting_revision) {
                    cancel_build("Build revision changed"); return;
                }
                if (state.fields[2] == "pending") {
                    build.waiting_revision = state.fields[1]; return;
                }
                // A previously ready check-only result is not a native artifact.
                // Request artifact emission once, without retrying a failed build.
                if (state.fields[2] == "ready" && state.fields[0] == "0" && state.fields[5].empty()) {
                    state = request({"queue-build", target});
                    if (state.fields[2] == "pending") { build.waiting_revision = state.fields[1]; return; }
                }
                if (!state.fields[5].empty()) {
                    auto verified = request({"artifact", target});
                    if (verified.fields[2] != "ready" || verified.fields[1] != state.fields[1]) {
                        cancel_build("Build revision changed"); return;
                    }
                    state = std::move(verified);
                }
                const bool success = state.fields[0] == "0" && !state.fields[5].empty();
                if (strict_build_dependencies && (!manifest_current() || !prerequisites_current())) {
                    cancel_build("Build prerequisite or manifest changed"); return;
                }
                const bool already_published = success && strict_build_dependencies && publication_current(target, state);
                std::filesystem::path output;
                if (success) try { output = publish(target, state); }
                catch (const PublicationBusy&) {
                    // Keep waiting on the already compiled exact revision.
                    // No second queue-build and no duplicate diagnostics.
                    build.waiting_revision = state.fields[1];
                    return;
                }
                const auto structured = coordinator.build_diagnostics(target, state.fields[1]);
                if (!structured.empty()) {
                    const auto parsed = Json::parse(structured);
                    for (const auto& item : parsed.at("diagnostics")) build.diagnostics.push_back(item);
                }
                if (!success && structured.empty()) build.diagnostics.push_back({{"severity", "error"}, {"code", "CAT"},
                    {"message", state.fields[4].empty() ? "Build failed for " + target : state.fields[4]}});
                if (state.fields[2] == "ready" && success) active.at(target) = state.fields[1];
                if (!success || target == build.target) {
                    Json response = {{"success", success}, {"executable", path_text(output)},
                        {"runnable", success && manifest.targets.at(target).kind == backend::ArtifactKind::executable},
                        {"workingDirectory", path_text(manifest.targets.at(target).manifest_file.parent_path())},
                        {"target", target}, {"message", state.fields[4]}, {"buildRevision", state.fields[1]},
                        {"diagnostics", Json{{"diagnostics", build.diagnostics}}.dump()}};
                    send_build_result(build, std::move(response));
                    pending_build.reset();
                    return;
                }
                build.finished.emplace(target, state.fields[1]);
                if (strict_build_dependencies && !already_published && dependency_order(build.target, true) != build.order) {
                    // A published CBI can reveal additional prerequisites.
                    // Cancel instead of continuing with an incomplete closure.
                    cancel_build("Build prerequisites changed"); return;
                }
                build.waiting_revision.reset();
                ++build.next;
            }
        } catch (const std::exception& e) {
            if (pending_build) {
                if (!pending_build->id.is_null()) error_reply(pending_build->id, -32603, e.what());
                for (const auto& launch : pending_build->fresh_launches) reply_launch(launch, {}, e.what());
            }
            pending_build.reset();
        }
    };
    // Publish a complete snapshot of the current native build diagnostics.
    // The compact revision map avoids rescanning files on every idle tick and
    // clears diagnostics as soon as the corresponding build is superseded.
    std::optional<std::map<std::string, std::string>> reported_builds;
    std::uint64_t build_report_sequence{};
    const auto publish_builds = [&] {
        if (!initialized || shutdown || pending_editor_inputs.load(std::memory_order_acquire) != 0) return;
        const auto ready = coordinator.ready_build_revisions();
        if (reported_builds && *reported_builds == ready) return;
        Json reports = Json::array();
        std::map<std::string, std::string> sent;
        for (const auto& [target, revision] : ready) {
            const auto state = request({"status", target});
            if (state.fields[2] != "ready" || state.fields[1] != revision) continue;
            const auto diagnostics = coordinator.build_diagnostics(target, revision);
            const auto verified = coordinator.ready_build_revisions();
            if (!verified.contains(target) || verified.at(target) != revision) continue;
            sent.emplace(target, revision);
            reports.push_back({{"target", target}, {"revision", revision},
                {"success", state.fields[0] == "0"}, {"message", state.fields[4]}, {"diagnostics", diagnostics}});
        }
        if (pending_editor_inputs.load(std::memory_order_acquire) != 0) return;
        transport.notify("cinnabar/buildDiagnostics", {{"sequence", ++build_report_sequence}, {"targets", std::move(reports)}});
        reported_builds = std::move(sent);
    };
    // These callbacks are only invoked while workspace_mutex is held.
    // Reopened targets need the editor's unsaved overlays before any build.
    struct ConnectionGuard {
        std::mutex& mutex;
        std::function<void(const std::string&)>& opened;
        std::function<void()>& changed;
        std::function<void()>& progress;
        std::function<void()> cleanup;
        ~ConnectionGuard() {
            std::lock_guard lock(mutex);
            opened = {}; changed = {}; progress = {};
            try { cleanup(); } catch (const std::exception& e) { std::cerr << "LSP cleanup: " << e.what() << '\n'; }
        }
    } connection_guard {workspace_mutex, target_opened, configuration_changed, build_progress, [&] {
        log_lsp(std::cout, "[LSP] ", workspace_only ? "Toolbar" : "Editor", " disconnected");
        if (inspection) { inspection->disconnect(inspection_epoch); }
        pending_editor_inputs.store(0, std::memory_order_release);
        for (const auto& [uri, doc] : documents) update(uri, doc, true);
    }};
    {
        std::lock_guard lock(workspace_mutex);
        target_opened = [&](const std::string& name) {
            for (const auto& [uri, doc] : documents) update_target(name, uri, doc, false);
        };
        build_progress = [&] {
            advance_build();
            advance_launches();
            publish_builds();
            advance_saves();
        };
        // The console can change profile/platform without an LSP request.
        // Selection changes alone leave the disk build variant intact.
        configuration_changed = [&] {
            cancel_build("Build configuration changed");
            cancel_launches("Run configuration changed");
            if (profile != observed_profile || platform != observed_platform) {
                cancel_saves("Build configuration changed");
                ++configuration_generation;
                observed_profile = profile;
                observed_platform = platform;
            }
            open_workspace();
            schedule();
            if (initialized && !shutdown) transport.notify("cinnabar/configurationsChanged", configurations());
        };
    }
    const auto is_editor_input = [](const Json& message) {
        const auto method = message.value("method", "");
        return method == "textDocument/didOpen" || method == "textDocument/didChange" || method == "textDocument/didClose";
    };
    std::mutex input_mutex;
    std::condition_variable_any input_ready;
    std::deque<Json> inbox;
    bool input_closed = false;
    std::exception_ptr input_error;
    std::jthread reader([&](std::stop_token reader_stop) {
        try {
            while (auto message = transport.receive(reader_stop)) {
                if (!message->contains("method")) continue;
                const bool editor_input = is_editor_input(*message);
                if (editor_input) {
                    pending_editor_inputs.fetch_add(1, std::memory_order_acq_rel);
                    if (message->value("method", "") == "textDocument/didChange") coordinator.interrupt_editor_build();
                    std::lock_guard lock(analysis_mutex);
                    cancellation.request_stop();
                }
                std::unique_lock lock(input_mutex);
                if (!input_ready.wait(lock, reader_stop, [&] { return inbox.size() < 64; })) break;
                inbox.push_back(std::move(*message));
                input_ready.notify_all();
            }
        } catch (...) {
            std::lock_guard lock(input_mutex);
            input_error = std::current_exception();
        }
        std::lock_guard lock(input_mutex);
        input_closed = true;
        input_ready.notify_all();
    });
    const auto next_message = [&]() -> std::optional<Json> {
        std::unique_lock lock(input_mutex);
        input_ready.wait(lock, [&] { return input_closed || !inbox.empty(); });
        if (inbox.empty()) {
            if (input_error) std::rethrow_exception(input_error);
            return std::nullopt;
        }
        auto message = std::move(inbox.front());
        inbox.pop_front();
        input_ready.notify_all();
        return message;
    };
    while (auto message = next_message()) {
        std::lock_guard lock(workspace_mutex);
        if (is_editor_input(*message)) {
            // Incremental edits are applied in wire order, but only the final
            // text per document reaches the coordinator and semantic worker.
            std::vector<Json> batch;
            batch.push_back(std::move(*message));
            {
                std::lock_guard input_lock(input_mutex);
                while (!inbox.empty() && is_editor_input(inbox.front())) {
                    batch.push_back(std::move(inbox.front()));
                    inbox.pop_front();
                }
                input_ready.notify_all();
            }
            std::map<std::string, EditorDocument> touched;
            for (const auto& edit : batch) {
                try {
                    if (shutdown) continue;
                    const auto method = edit.value("method", "");
                    const auto params = edit.value("params", Json::object());
                    const auto& doc = params.at("textDocument");
                    auto uri = lsp::file_uri(path_text(path_field(lsp::uri_path(doc.at("uri").get<std::string>()))));
                    if (method == "textDocument/didClose") {
                        if (documents.contains(uri)) {
                            touched.insert_or_assign(uri, documents.at(uri));
                            documents.erase(uri);
                        }
                        continue;
                    }
                    const auto version = doc.at("version").get<int>();
                    std::string text;
                    if (method == "textDocument/didOpen") {
                        text = doc.at("text").get<std::string>();
                        log_lsp(std::cout, "[LSP] Opened ", lsp::uri_path(uri));
                    } else {
                        if (!documents.contains(uri)) throw std::runtime_error("change for an unopened document");
                        if (version <= documents.at(uri).version) continue;
                        text = documents.at(uri).text;
                        lsp::apply_changes(text, params.at("contentChanges"));
                    }
                    EditorDocument entry{std::move(text), version};
                    touched.insert_or_assign(uri, entry);
                    documents.insert_or_assign(uri, std::move(entry));
                } catch (const std::exception& e) {
                    transport.notify("window/logMessage", {{"type", 1}, {"message", e.what()}});
                }
            }
            if (!touched.empty()) {
                invalidate_analysis();
                cancel_build("Build superseded by editor change");
            }
            for (const auto& [uri, doc] : touched) {
                try {
                    const bool closed = !documents.contains(uri);
                    update(uri, doc, closed);
                    if (closed) {
                        if (visual_studio_tokens) transport.notify("cinnabar/semanticTokens", {{"uri", uri}, {"closed", true}});
                    } else push_lexical(uri, doc);
                } catch (const std::exception& e) {
                    transport.notify("window/logMessage", {{"type", 1}, {"message", e.what()}});
                }
            }
            try {
                if (pending_editor_inputs.load(std::memory_order_acquire) == batch.size()) {
                    bool needs_analysis = !touched.empty();
                    bool resume_full = false;
                    if (!needs_analysis) {
                        std::lock_guard lock(analysis_mutex);
                        // A duplicate/out-of-order notification may have
                        // interrupted a running job on the reader thread.
                        // Retain a completed snapshot, but restart unfinished
                        // work (including an earlier edit in the same burst).
                        resume_full = scheduled_full;
                        needs_analysis = !cached.has_value() || (resume_full && (!current || !current->full_workspace));
                        if (!needs_analysis) cancellation = std::stop_source{};
                    }
                    if (needs_analysis) schedule(false, resume_full);
                }
            }
            catch (const std::exception& e) { transport.notify("window/logMessage", {{"type", 1}, {"message", e.what()}}); }
            pending_editor_inputs.fetch_sub(static_cast<unsigned>(batch.size()), std::memory_order_acq_rel);
            // The pending-count predicate is changed under the same mutex used
            // by the semantic worker's condition-variable wait.
            { std::lock_guard lock(analysis_mutex); analysis_ready.notify_all(); }
            continue;
        }
        const auto method = message->value("method", "");
        const auto params = message->value("params", Json::object());
        Json result = nullptr;
        try {
            if (method == "exit") return shutdown ? 0 : 1;
            if (method == "initialize") {
                open_workspace();
                const auto initialization = params.value("initializationOptions", Json{});
                visual_studio_tokens = initialization.is_object() && initialization.value("cinnabarVisualStudio", false);
                workspace_only = initialization.is_object() && initialization.value("cinnabarWorkspaceOnly", false);
                auto capabilities = params.value("capabilities", Json::object());
                document_changes_supported = capabilities.value("workspace", Json::object())
                    .value("workspaceEdit", Json::object()).value("documentChanges", false);
                refresh_supported = capabilities.value("workspace", Json::object())
                    .value("semanticTokens", Json::object()).value("refreshSupport", false);
                result = {{"capabilities", {{"textDocumentSync", {{"openClose", true}, {"change", 2}, {"save", true}}}, {"positionEncoding", "utf-16"}, {"definitionProvider", true}, {"typeDefinitionProvider", true}, {"semanticTokensProvider", {{"legend", lsp::semantic_legend()}, {"full", true}, {"range", true}}}, {"experimental", {{"cinnabarBuild", true}, {"cinnabarConfigurations", true}}}}}, {"serverInfo", {{"name", "Crucible"}}}};
                result["capabilities"]["completionProvider"] = {{"triggerCharacters", Json::array({".", ":", "<"})}, {"resolveProvider", false}};
                result["capabilities"]["hoverProvider"] = true;
                result["capabilities"]["renameProvider"] = {{"prepareProvider", true}};
                result["capabilities"]["foldingRangeProvider"] = true;
                if (visual_studio_tokens) {
                    result["capabilities"].erase("semanticTokensProvider");
                    refresh_supported = false;
                }
            } else if (method == "shutdown") {
                shutdown = true;
                if (inspection) { inspection->disconnect(inspection_epoch); }
                pending_save.clear();
                cancel_launches("Server shutting down");
                cancel_build("Server shutting down");
                { std::lock_guard lock(analysis_mutex);
                  stopping = true; cancellation.request_stop();
                  for (const auto& item : editor_requests) error_reply(item.id, -32800, "Server shutting down");
                  editor_requests.clear(); }
                analysis_ready.notify_all();
            }
            else if (shutdown) { if (message->contains("id")) error_reply(message->at("id"), -32600, "Server has shut down"); continue; }
            else if (method == "initialized") {
                initialized = true;
                log_lsp(std::cout, "[LSP] ", workspace_only ? "Toolbar" : "Editor",
                    " connected: ", selected, " (", profile, ", ", platform, ")");
                publish_builds();
                if (!reload_if_changed()) schedule();
            }
            else if (method == "textDocument/foldingRange") {
                const auto uri = lsp::file_uri(path_text(path_field(lsp::uri_path(params.at("textDocument").at("uri").get<std::string>()))));
                if (auto doc = documents.find(uri); doc != documents.end()) {
                    frontend::LexicalCache local;
                    result = lsp::folding_ranges(doc->second.text, local);
                } else {
                    std::lock_guard lock(analysis_mutex);
                    if (editor_requests.size() >= 256) error_reply(message->at("id"), -32603, "Too many pending editor requests");
                    else { editor_requests.push_back({message->at("id"), uri, {}, method, {}}); analysis_ready.notify_one(); }
                    continue;
                }
            } else if (method == "textDocument/prepareRename" || method == "textDocument/rename") {
                if (workspace_only || !initialized) { error_reply(message->at("id"), -32600, "Editor session not initialized"); continue; }
                auto uri = lsp::file_uri(path_text(path_field(lsp::uri_path(params.at("textDocument").at("uri").get<std::string>()))));
                EditorRequest item{message->at("id"), std::move(uri), {}, method, params.at("position")};
                if (method == "textDocument/rename") item.new_name = params.at("newName").get<std::string>();
                bool needs_full;
                {
                    std::lock_guard lock(analysis_mutex);
                    needs_full = !scheduled_full;
                }
                if (needs_full) schedule(false, true);
                {
                    std::lock_guard lock(analysis_mutex);
                    if (editor_requests.size() >= 256) error_reply(item.id, -32603, "Too many pending editor requests");
                    else { editor_requests.push_back(std::move(item)); analysis_ready.notify_one(); }
                }
                continue;
            }
            else if (method == "textDocument/semanticTokens/full" || method == "textDocument/semanticTokens/range" || method == "textDocument/definition" || method == "textDocument/typeDefinition" || method == "textDocument/completion" || method == "textDocument/hover") {
                auto uri = lsp::file_uri(path_text(path_field(lsp::uri_path(params.at("textDocument").at("uri").get<std::string>()))));
                EditorRequest item {message->at("id"), std::move(uri), {}, method, params.value("position", Json{})};
                if (method == "textDocument/semanticTokens/range") item.range = params.at("range");
                std::lock_guard lock(analysis_mutex);
                if (editor_requests.size() >= 256)
                    error_reply(item.id, -32603, "Too many pending editor requests");
                else {
                    editor_requests.push_back(std::move(item));
                    analysis_ready.notify_one();
                }
                continue;
            } else if (method == "workspace/didChangeWatchedFiles" || method == "textDocument/didSave") {
                if (!reload_if_changed() && configuration_error.empty()) schedule();
                if (initialized && configuration_error.empty()) {
                    if (method == "textDocument/didSave") {
                        const auto path = path_field(lsp::uri_path(params.at("textDocument").at("uri").get<std::string>()));
                        const auto now = Clock::now();
                        for (const auto& target : notify_launch_save(path)) {
                            pending_save.insert_or_assign(target, SaveWatch{configuration_generation, now + 50ms, now + 180s});
                        }
                    } else for (const auto& change : params.value("changes", Json::array())) {
                        const auto path = path_field(lsp::uri_path(change.at("uri").get<std::string>()));
                        // Filesystem changes affect disk scheduling, not save
                        // notifications addressed to explicit editor saves.
                        (void)notify_launch_save(path);
                    }
                }
            } else if (method == "cinnabar/configurations") {
                reload_if_changed();
                result = configurations();
            } else if (method == "cinnabar/configure") {
                reload_if_changed();
                if (!configuration_error.empty()) throw std::runtime_error(configuration_error);
                auto next_target = params.value("target", selected), next_profile = params.value("profile", profile), next_platform = params.value("platform", platform);
                cancel_build("Build configuration changed");
                reload_configuration(read_manifest(file), next_target, next_profile, next_platform);
                result = configurations();
            } else if (method == "cinnabar/launchArtifact") {
                // Existing clients may observe a ready revision passively.
                // Fresh Run owns the build continuation and returns a lease
                // only for its verified current saved source graph.
                if (!message->contains("id")) continue;
                const bool fresh = params.value("currentSource", false);
                if (fresh) reload_if_changed();
                if (!configuration_error.empty()) throw std::runtime_error(configuration_error);
                PendingLaunch launch{message->at("id"), selected, profile, platform, {}, configuration_generation,
                    launch_input_epochs[selected], {}, false};
                if (params.value("target", selected) != selected ||
                    params.value("profile", profile) != profile || params.value("platform", platform) != platform) {
                    result = launch_result(launch, false, {}, "Run configuration changed");
                } else if (manifest.targets.at(selected).kind != backend::ArtifactKind::executable) {
                    result = launch_result(launch, false);
                } else if (fresh) {
                    if (!editor_matches_disk()) {
                        result = launch_result(launch, false, {}, "Save the workspace before Run.");
                    } else {
                        open(selected); refresh_order();
                        auto order = dependency_order(selected, true);
                        if (pending_build && (pending_build->target != selected || pending_build->configuration != configuration_generation || pending_build->order != order))
                            cancel_build("Build prerequisites changed");
                        if (!pending_build)
                            pending_build = PendingBuild{Json(nullptr), selected, std::move(order), configuration_generation};
                        if (pending_build->fresh_launches.size() >= 64) throw std::runtime_error("Too many pending Run requests");
                        pending_build->fresh_launches.push_back(std::move(launch));
                        advance_build();
                        continue;
                    }
                } else {
                    const auto observed = observe_launch(selected);
                    const auto& state = observed.state;
                    launch.revision = state.revision;
                    launch.prerequisites = observed.prerequisites;
                    launch.waiting_prerequisites = observed.waiting_prerequisites;
                    if (!observed.failure.empty()) {
                        result = launch_result(launch, false, {}, observed.failure);
                        if (message->contains("id")) transport.send({{"jsonrpc", "2.0"}, {"id", message->at("id")}, {"result", result}});
                        continue;
                    }
                    LaunchImage image;
                    if (!observed.waiting_prerequisites && state.phase == LaunchPhase::succeeded)
                        image = acquire_launch(selected, state.revision, state.artifact);
                    if (observed.waiting_prerequisites || state.phase == LaunchPhase::pending ||
                        (state.phase == LaunchPhase::succeeded && image.executable.empty())) {
                        if (pending_launches.size() >= 64) throw std::runtime_error("Too many pending Run requests");
                        pending_launches.push_back(std::move(launch));
                        continue;
                    }
                    if (state.phase == LaunchPhase::failed)
                        result = launch_result(launch, false, {}, state.message.empty() ? "Build failed." : state.message);
                    else if (state.phase == LaunchPhase::cancelled)
                        result = launch_result(launch, false, {}, "Build cancelled.");
                    else
                        result = launch_result(launch, false, std::move(image));
                }
            } else if (method == "cinnabar/releaseLaunch") {
                const auto lease = params.value("lease", std::string{});
                result = {{"released", !lease.empty() && release_launch(lease)}};
            } else if (method == "cinnabar/build") {
                reload_if_changed();
                if (!configuration_error.empty()) throw std::runtime_error(configuration_error);
                open(selected);
                refresh_order();
                cancel_build("Build superseded by a newer request");
                if (!message->contains("id")) continue;
                pending_build = PendingBuild{message->at("id"), selected, dependency_order(selected, true), configuration_generation};
                advance_build();
                continue; // The background continuation sends the response.
            } else if (method == "$/cancelRequest") {
                std::lock_guard lock(analysis_mutex);
                auto id = params.at("id");
                auto launch = std::find_if(pending_launches.begin(), pending_launches.end(),
                    [&](const auto& item) { return item.id == id; });
                if (launch != pending_launches.end()) {
                    error_reply(id, -32800, "Request cancelled"); pending_launches.erase(launch); continue;
                }
                if (pending_build) {
                    auto& fresh = pending_build->fresh_launches;
                    auto launch = std::find_if(fresh.begin(), fresh.end(), [&](const auto& item) { return item.id == id; });
                    if (launch != fresh.end()) {
                        error_reply(id, -32800, "Request cancelled"); fresh.erase(launch);
                        if (fresh.empty() && pending_build->id.is_null()) pending_build.reset();
                        continue;
                    }
                    if (!pending_build->id.is_null() && pending_build->id == id) {
                        error_reply(id, -32800, "Request cancelled");
                        if (fresh.empty()) pending_build.reset(); else pending_build->id = nullptr;
                        continue;
                    }
                }
                for (auto it = editor_requests.begin(); it != editor_requests.end(); ++it) {
                    if (it->id == id) { error_reply(id, -32800, "Request cancelled"); editor_requests.erase(it); break; }
                }
                continue;
            }
            else {
                if (message->contains("id")) transport.send({{"jsonrpc", "2.0"}, {"id", message->at("id")}, {"error", {{"code", -32601}, {"message", "Method not supported"}}}});
                continue;
            }
            if (message->contains("id")) transport.send({{"jsonrpc", "2.0"}, {"id", message->at("id")}, {"result", result}});
        } catch (const std::exception& e) {
            if (message->contains("id")) transport.send({{"jsonrpc", "2.0"}, {"id", message->at("id")}, {"error", {{"code", -32603}, {"message", e.what()}}}});
            else transport.notify("window/logMessage", {{"type", 1}, {"message", e.what()}});
        }
    }
    return shutdown ? 0 : 1;
}

} // namespace driver::daemon
