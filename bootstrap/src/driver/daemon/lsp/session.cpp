#include "driver/daemon/detail.hpp"
#include "driver/daemon/lsp/session.hpp"
#include "driver/daemon/lsp/server.hpp"
#include "driver/daemon/lsp/semantic.hpp"
#include "driver/daemon/lsp/refactoring.hpp"
#include "driver/daemon/lsp/current_build.hpp"
#include "driver/daemon/lsp/build_continuation.hpp"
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
    std::atomic_uint& pending_editor_inputs, EditorInspectionStore* inspection,
    std::optional<std::string>& manifest_snapshot,
    std::map<std::string, std::map<std::filesystem::path, std::uint64_t>>& versions,
    std::function<void(const std::string&)>& target_opened, std::function<void()>& configuration_changed,
    std::function<void()>& build_progress,
    Coordinator& coordinator, std::map<std::string, std::string>& active,
    const std::function<Message(std::vector<std::string>)>& request,
    const std::function<void(const std::string&)>& open,
    const std::function<std::filesystem::path(const std::string&, const Message&)>& publish,
    const std::function<std::filesystem::path(const std::string&)>& artifact_destination,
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
        std::shared_ptr<const std::string> saved_text;
        bool dirty() const { return saved_text && text != *saved_text; }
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
        std::vector<std::unique_ptr<CompilationSession>> other_sessions;
        std::vector<CompilationResult> other_results;
        bool full_workspace{};
    };
    struct EditorRequest { Json id; std::string uri; std::optional<Json> range; std::string method; Json position;
        std::optional<std::string> new_name;
        bool refactor() const { return method == "textDocument/prepareRename" || method == "textDocument/rename"; }
    };
    std::map<std::string, frontend::LexicalCache> lexical_cache;
    frontend::SourceFileTable::LexicalCaches compiler_lexical_cache;
    ParseCache compiler_parse_cache;
    std::mutex analysis_mutex;
    std::condition_variable analysis_ready;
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
    constexpr auto disk_poll_interval = 250ms;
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
        // Full-workspace scanning is on demand only. Snapshot temporarily
        // opened targets under the workspace mutex and close them before
        // allowing the background native build worker to run again.
        open(selected);
        std::vector<std::string> temporary_targets;
        const auto close_temporary = [&] {
            for (const auto& name : temporary_targets) {
                if (!active.contains(name)) continue;
                auto state = request({"status", name});
                request({"close", name, state.fields[1]});
                active.erase(name);
                versions.erase(name);
            }
            temporary_targets.clear();
        };
        struct TemporaryTargets {
            std::function<void()> close;
            ~TemporaryTargets() { try { close(); } catch (...) {} }
        } temporary_guard {close_temporary};
        if (full_workspace) for (const auto& [name, target] : manifest.targets) {
            if (active.contains(name)) continue;
            temporary_targets.push_back(name);
            open(name);
        }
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
        for (const auto& [score, name] : candidates)
            other_sessions.push_back(coordinator.editor_session(name));
        close_temporary();
        std::lock_guard lock(analysis_mutex);
        pending = Analysis {std::move(session), documents, generation, refresh_supported, visual_studio_tokens, selected, profile, platform,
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
                // Poll exact on-disk input contents periodically (including
                // same-size/same-timestamp changes), not once for every hover,
                // completion, or semantic-token request against a valid cache.
                analysis_ready.wait_until(lock, cached ? next_disk_poll : Clock::now() + disk_poll_interval, [&] {
                    return stopping || pending.has_value() || (cached.has_value() && !editor_requests.empty());
                });
                if (stopping || stop.stop_requested()) break;
                if (!pending && current && cached) {
                    bool unchanged = true;
                    if (Clock::now() >= next_disk_poll || std::any_of(editor_requests.begin(), editor_requests.end(),
                        [](const auto& item) { return item.refactor(); })) {
                        auto inputs = cached->inputs;
                        const auto observed = generation;
                        auto token = cancellation.get_token();
                        lock.unlock();
                        unchanged = current_inputs(inputs, token);
                        lock.lock();
                        if (stopping || stop.stop_requested()) break;
                        if (generation != observed || token.stop_requested() || pending_editor_inputs.load(std::memory_order_acquire) != 0) continue;
                        next_disk_poll = Clock::now() + disk_poll_interval;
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
            try {
                if (compiler_lexical_cache.size() > 128) compiler_lexical_cache.clear();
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
            } catch (const std::exception& e) { result.message = e.what(); }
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
            if (inspection) { inspection->publish(inspection_epoch, current->revision, std::move(inspected)); }
            next_disk_poll = Clock::now() + disk_poll_interval;
            if (!current->documents.empty()) {
                log_lsp(std::cout, "[LSP] ", current->target, " editor analysis ",
                    cached->status == CompilationStatus::success ? "succeeded" : "failed",
                    " (revision ", current->revision, ", ", current->documents.size(),
                    " open files, ", std::chrono::duration_cast<std::chrono::milliseconds>(cached->timings.total).count(),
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
        ~WorkerGuard() {
            { std::lock_guard lock(mutex); stopping = true; cancellation.request_stop(); }
            ready.notify_all();
            worker.request_stop();
            worker.join();
        }
    } guard {worker, analysis_mutex, analysis_ready, cancellation, stopping};
    std::string configuration_error;
    std::uint64_t configuration_generation{};
    const auto configurations = [&] {
        Json result = {{"targets", Json::array()}, {"profiles", Json::array()}, {"platforms", Json::array()},
                       {"target", selected}, {"profile", profile}, {"platform", platform}, {"error", configuration_error}};
        for (const auto& [name, target] : manifest.targets) result["targets"].push_back(name);
        for (const auto& [name, value] : manifest.profiles) result["profiles"].push_back(name);
        for (const auto& [name, value] : manifest.platforms) result["platforms"].push_back(name);
        return result;
    };
    const auto reload_configuration = [&](Manifest candidate, std::string next_target, std::string next_profile, std::string next_platform) {
        select_platform(candidate, next_platform);
        // Do not discard overlays or change the current variant until the
        // candidate manifest and selections have been validated.
        if (!candidate.targets.contains(next_target) || !candidate.profiles.contains(next_profile))
            throw std::runtime_error("unknown configuration");
        for (const auto& [name, unused] : active) {
            auto state = request({"status", name}); request({"close", name, state.fields[1]});
        }
        active.clear(); versions.clear(); manifest = std::move(candidate);
        ++configuration_generation;
        selected = std::move(next_target); profile = std::move(next_profile); platform = std::move(next_platform);
        for (const auto& [name, target] : manifest.targets) if (library_target(name)) open(name);
        open(selected);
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
            transport.notify("cinnabar/configurationsChanged", configurations());
            transport.notify("window/logMessage", {{"type", 1}, {"message", configuration_error}});
        }
        return true;
    };
    struct SaveBuild {
        std::string target;
        std::uint64_t configuration{};
        Clock::time_point due;
        unsigned attempt{};
    };
    std::optional<PendingBuild> pending_build;
    std::optional<SaveBuild> pending_save;
    const auto send_build_result = [&](const PendingBuild& build, Json result) {
        result["buildTimings"] = build.timings();
        if (build.save_triggered) {
            transport.notify("cinnabar/saveBuild", std::move(result));
        } else transport.send({{"jsonrpc", "2.0"}, {"id", build.id}, {"result", std::move(result)}});
    };
    const auto save_failure = [&](const std::string& target, std::string message, bool deferred = false) {
        const auto definition = manifest.targets.find(target);
        const auto working = definition == manifest.targets.end()
            ? manifest.file.parent_path() : definition->second.manifest_file.parent_path();
        transport.notify("cinnabar/saveBuild", {{"success", false}, {"runnable", false},
            {"executable", ""}, {"workingDirectory", path_text(working)},
            {"target", target}, {"message", std::move(message)},
            {"diagnostics", Json{{"diagnostics", Json::array()}}.dump()}, {"deferred", deferred}});
    };
    const auto cancel_build = [&](std::string message) {
        if (!pending_build) return;
        const auto& build = *pending_build;
        if (!build.save_triggered) error_reply(build.id, -32801, message);
        else if (message == "Build prerequisites changed" || message == "Build revision changed" ||
            message == "Build prerequisite or manifest changed") {
            // Dependency publication can reveal a new graph in the middle of
            // a saved build. Retry an exact saved revision at most twice;
            // subsequent user edits or configuration changes supersede it.
            if (!pending_save && build.save_attempt < 2 && !shutdown && selected == build.target &&
                configuration_generation == build.configuration)
                pending_save = SaveBuild{build.target, build.configuration, Clock::now() + 50ms, build.save_attempt + 1};
            else if (!pending_save) save_failure(build.target, message);
        }
        pending_build.reset();
    };
    const auto advance_build = [&] {
        if (!pending_build || shutdown || stop.stop_requested() ||
            pending_editor_inputs.load(std::memory_order_acquire) != 0) return;
        try {
            auto& build = *pending_build;
            if (configuration_generation != build.configuration || selected != build.target ||
                dependency_order(build.target, false) != build.order) {
                cancel_build("Build prerequisites changed"); return;
            }
            std::optional<Message> waiting_state;
            const auto waiting = observe_waiting_build(build, request, waiting_state);
            if (waiting == WaitingBuild::changed) {
                cancel_build("Build revision changed"); return;
            }
            if (waiting == WaitingBuild::pending) return;
            // Never send a successful result from a superseded prerequisite.
            const auto prerequisites_current = [&] {
                ++build.prerequisite_checks;
                for (const auto& [name, revision] : build.finished) {
                    auto state = request({strict_build_dependencies ? "artifact" : "status", name});
                    if (state.fields[1] != revision || state.fields[2] != "ready" ||
                        (strict_build_dependencies && (state.fields[0] != "0" || state.fields[5].empty())))
                        return false;
                }
                return true;
            };
            const auto manifest_current = [&] {
                if (!strict_build_dependencies) return true;
                ++build.manifest_checks;
                return manifest_snapshot && capture_manifest(manifest) == manifest_snapshot;
            };
            // A fully current, already published graph performs no work
            // that can invalidate its own dependency snapshots. Verify the
            // entire graph in linear passes instead of repeatedly polling
            // all earlier prerequisites and republishing each binary.
            if (strict_build_dependencies && build.next == 0 && !build.waiting_revision &&
                pending_editor_inputs.load(std::memory_order_acquire) == 0 && manifest_current()) {
                auto ready = current_build_graph(build.order, request, publication_current);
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
                        const auto output = artifact_destination(target);
                        Json result = {{"success", true}, {"executable", path_text(output)},
                            {"runnable", manifest.targets.at(target).kind == backend::ArtifactKind::executable},
                            {"workingDirectory", path_text(manifest.targets.at(target).manifest_file.parent_path())},
                            {"target", target}, {"message", state.fields[4]},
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
                auto state = waiting_state ? std::move(*waiting_state) : request({"queue-build", target});
                waiting_state.reset();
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
                const auto structured = coordinator.build_diagnostics(target, state.fields[1]);
                if (!structured.empty()) {
                    const auto parsed = Json::parse(structured);
                    for (const auto& item : parsed.at("diagnostics")) build.diagnostics.push_back(item);
                }
                const bool success = state.fields[0] == "0" && !state.fields[5].empty();
                if (!success && structured.empty()) build.diagnostics.push_back({{"severity", "error"}, {"code", "CAT"},
                    {"message", state.fields[4].empty() ? "Build failed for " + target : state.fields[4]}});
                if (strict_build_dependencies && (!manifest_current() || !prerequisites_current())) {
                    cancel_build("Build prerequisite or manifest changed"); return;
                }
                if (strict_build_dependencies && pending_editor_inputs.load(std::memory_order_acquire) != 0) {
                    cancel_build("Build superseded by editor change"); return;
                }
                const bool already_published = success && strict_build_dependencies && publication_current(target, state);
                auto output = success ? publish(target, state) : std::filesystem::path{};
                if (state.fields[2] == "ready" && success) active.at(target) = state.fields[1];
                if (!success || target == build.target) {
                    if (success && strict_build_dependencies &&
                        (!manifest_current() || !prerequisites_current() ||
                         dependency_order(build.target, false) != build.order ||
                         !matching_ready_artifact(state, request({"artifact", target})) ||
                         !publication_current(target, state) ||
                         pending_editor_inputs.load(std::memory_order_acquire) != 0)) {
                        cancel_build("Build prerequisite or manifest changed"); return;
                    }
                    Json response = {{"success", success}, {"executable", path_text(output)},
                        {"runnable", success && manifest.targets.at(target).kind == backend::ArtifactKind::executable},
                        {"workingDirectory", path_text(manifest.targets.at(target).manifest_file.parent_path())},
                        {"target", target}, {"message", state.fields[4]},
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
                if (pending_build->save_triggered) save_failure(pending_build->target, e.what());
                else error_reply(pending_build->id, -32603, e.what());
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
            publish_builds();
            // Save All often delivers a burst of didSave notifications.
            // Start one native graph build after the quiet interval; edits
            // alone never queue native output.
            if (!strict_build_dependencies || !initialized || shutdown || pending_build || !pending_save ||
                Clock::now() < pending_save->due ||
                pending_editor_inputs.load(std::memory_order_acquire) != 0) return;
            auto save = std::move(*pending_save);
            pending_save.reset();
            if (save.configuration != configuration_generation || save.target != selected) return;
            if (std::any_of(documents.begin(), documents.end(), [](const auto& item) { return item.second.dirty(); })) {
                // A saved build must not unexpectedly incorporate unrelated
                // unsaved editor buffers. Save All or explicitly Build to
                // select the current editing snapshot.
                save_failure(selected, "Other editor changes remain unsaved. Save all or Build explicitly.", true);
                return;
            }
            try {
                open(selected);
                refresh_order();
                pending_build = PendingBuild{nullptr, selected, dependency_order(selected, true), configuration_generation};
                pending_build->save_triggered = true;
                pending_build->save_attempt = save.attempt;
                advance_build();
            } catch (const std::exception& error) {
                pending_build.reset();
                save_failure(selected, error.what());
            }
        };
        configuration_changed = [&] {
            cancel_build("Build configuration changed");
            pending_save.reset();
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
                    if (message->value("method", "") == "textDocument/didChange") coordinator.interrupt_active_build();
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
            bool text_changed = false;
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
                    std::shared_ptr<const std::string> saved_text;
                    if (method == "textDocument/didOpen") {
                        text = doc.at("text").get<std::string>();
                        saved_text = std::make_shared<const std::string>(text);
                        log_lsp(std::cout, "[LSP] Opened ", lsp::uri_path(uri));
                    } else {
                        if (!documents.contains(uri)) throw std::runtime_error("change for an unopened document");
                        if (version <= documents.at(uri).version) continue;
                        text = documents.at(uri).text;
                        saved_text = documents.at(uri).saved_text;
                        lsp::apply_changes(text, params.at("contentChanges"));
                        text_changed |= text != documents.at(uri).text;
                    }
                    EditorDocument entry{std::move(text), version, std::move(saved_text)};
                    touched.insert_or_assign(uri, entry);
                    documents.insert_or_assign(uri, std::move(entry));
                } catch (const std::exception& e) {
                    transport.notify("window/logMessage", {{"type", 1}, {"message", e.what()}});
                }
            }
            if (!touched.empty()) {
                invalidate_analysis();
                if (text_changed) pending_save.reset();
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
                for (const auto& [name, target] : manifest.targets)
                    if (library_target(name)) open(name);
                open(selected);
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
                pending_save.reset();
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
                if (method == "textDocument/didSave" && strict_build_dependencies && initialized && configuration_error.empty()) {
                    auto uri = lsp::file_uri(path_text(path_field(lsp::uri_path(params.at("textDocument").at("uri").get<std::string>()))));
                    if (auto document = documents.find(uri); document != documents.end())
                        document->second.saved_text = std::make_shared<const std::string>(document->second.text);
                    pending_save = SaveBuild{selected, configuration_generation, Clock::now() + 50ms};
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
                // Launch the last published product, even when current source
                // revisions fail checking. Never queue builds or publish files.
                if (!configuration_error.empty()) throw std::runtime_error(configuration_error);
                const auto& target = manifest.targets.at(selected);
                const bool runnable = target.kind == backend::ArtifactKind::executable;
                auto executable = runnable ? artifact_destination(selected) : std::filesystem::path{};
                const bool exists = runnable && std::filesystem::is_regular_file(executable);
                result = {{"success", exists}, {"runnable", runnable},
                    {"executable", exists ? path_text(executable) : std::string{}},
                    {"workingDirectory", path_text(target.manifest_file.parent_path())},
                    {"target", selected},
                    {"message", !runnable ? "The selected target is not a runnable executable."
                        : exists ? "Launching the existing executable." : "No built executable for the selected target, profile and platform. Build it first."}};
            } else if (method == "cinnabar/build") {
                const auto started = Clock::now();
                reload_if_changed();
                if (!configuration_error.empty()) throw std::runtime_error(configuration_error);
                open(selected);
                refresh_order();
                pending_save.reset();
                if (!message->contains("id")) {
                    cancel_build("Build superseded by a newer request");
                    continue;
                }
                if (pending_build && !pending_build->save_triggered)
                    cancel_build("Build superseded by a newer request");
                std::vector<std::string> order;
                try { order = dependency_order(selected, true); }
                catch (...) { cancel_build("Build superseded by a newer request"); throw; }
                const bool clean = pending_editor_inputs.load(std::memory_order_acquire) == 0 &&
                    std::none_of(documents.begin(), documents.end(), [](const auto& item) { return item.second.dirty(); });
                if (!pending_build || !pending_build->adopt_saved(message->at("id"), selected, order,
                    configuration_generation, clean)) {
                    cancel_build("Build superseded by a newer request");
                    pending_build = PendingBuild{message->at("id"), selected, std::move(order), configuration_generation};
                    pending_build->started = started;
                }
                pending_build->request_started = started;
                advance_build();
                continue; // The background continuation sends the response.
            } else if (method == "$/cancelRequest") {
                std::lock_guard lock(analysis_mutex);
                auto id = params.at("id");
                if (pending_build && !pending_build->save_triggered && pending_build->id == id) {
                    error_reply(id, -32800, "Request cancelled"); pending_build.reset(); continue;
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
