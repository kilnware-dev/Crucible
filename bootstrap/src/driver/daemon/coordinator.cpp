#include "driver/daemon/executable_generations.hpp"
#include "driver/daemon/detail.hpp"
#include "driver/daemon/file_notifications.hpp"
#include "backend/llvm/native_cache.hpp"
#include "driver/session/semantic_graph.hpp"
#include "driver/session/static_test_image.hpp"
#include "driver/daemon/workspace_inputs.hpp"
#include "driver/daemon/persistent_builds.hpp"
#include "core/native_target.hpp"
#include <atomic>
#include <nlohmann/json.hpp>

namespace driver::daemon {
namespace {
struct Overlay {
    enum class Kind{closed, editor, deleted};
    Kind kind{Kind::closed};
    std::uint64_t version{};
    std::string contents;
};
struct FileStamp {
    std::filesystem::file_time_type modified;
    std::uintmax_t size{};
    bool operator==(const FileStamp&) const = default;
};
FileStamp file_stamp(const std::filesystem::path& path) {
    std::error_code ec;
    auto modified = std::filesystem::last_write_time(path, ec);
    if (ec) return {};
    auto size = std::filesystem::file_size(path, ec);
    return {modified, ec ? 0 : size};
}
struct BuildCache {
    frontend::SourceFileTable::LexicalCaches lexical;
    ParseCache syntax;
    std::shared_ptr<backend::NativeBuildCache> native;
    SemanticGraph semantic;
    u64 last_used{};
    void evict_resident() {
        semantic.clear();
        if (native) native->clear_resident();
    }
};
// Source checks run on the coordinator thread while the native worker may
// still own the build cache. Never lend mutable lexical, syntax or semantic
// storage across these two lanes. The semantic graph has its own global
// resident-budget admission and is never a native publication receipt.
struct SourceCheckCache {
    frontend::SourceFileTable::LexicalCaches lexical;
    ParseCache syntax;
    SemanticGraph semantic{true};
    u64 last_used{};
};
struct Project {
    explicit Project(ProjectSettings settings, ArtifactEmitter emitter, std::uint64_t revision, backend::ArtifactKind kind)
        :settings(std::move(settings)), session(emitter), revision(revision), kind(kind) { session.open_project(this->settings); }
    ProjectSettings settings;
    CompilationSession session;
    std::shared_ptr<BuildCache> cache = std::make_shared<BuildCache>();
    SourceCheckCache source_check_cache;
    std::map<std::filesystem::path, Overlay> overlays;
    std::uint64_t revision;
    backend::ArtifactKind kind;
    std::string target_name;
    bool pending{true};
    bool cancelled{};
    bool check_only{};
    bool run_external_tools{};
    bool editing_snapshot{};
    bool saved_request{};
    bool blocked{};
    std::string blocked_message;
    // Keep only current validation and last successful executable.
    std::optional<CompilationPhaseTimings> last_timings;
    std::uint64_t timings_revision{};
    std::optional<CompilationResult> checked;
    std::optional<CompilationResult> source_check;
    std::uint64_t source_check_revision{}, source_check_workspace_revision{}, source_check_overlay_revision{};
    std::uint64_t source_check_passes{}, source_check_cache_hits{};
    std::optional<CompilationResult> last_build;
    std::vector<DocumentSnapshot> watched;
    std::map<std::filesystem::path, FileStamp> disk_stamps;
    Clock::time_point last_full_poll{};
    std::shared_ptr<FileNotifications::Subscription> disk_watch;
    std::uint64_t watch_notifications{}, watch_reconciliations{}, watch_recovery_scans{};
    std::filesystem::path last_good;
    std::optional<std::string> test_artifact_digest;
    std::uint64_t last_good_revision{};
    std::uint64_t validation_count{};
    std::uint64_t artifact_requests{};
    std::uint64_t artifact_cache_hits{};
    std::uint64_t lexical_cache_clears{};
    ~Project() { std::error_code error; if (!last_good.empty())std::filesystem::remove_all(last_good.parent_path(), error); }
};

struct BuildJob {
    std::string target;
    std::map<std::filesystem::path, FileStamp> disk_stamps;
    std::unique_ptr<Project> snapshot;
    bool complete_pass{};
    std::atomic<bool> done{};
    std::atomic<CompilationStage> stage{CompilationStage::reading_inputs};
    // Destroy the thread before the snapshot it uses.
    std::jthread worker;
};

} // namespace

class Coordinator::Impl {
    ArtifactEmitter emitter;
    std::filesystem::path root;
    std::filesystem::path installed_provider;
    std::map<std::string, std::unique_ptr<Project>> projects;
    u64 cache_clock{};
    std::uint64_t sequence{random_id() & 0x3fffffffffffffffULL};
    std::uint64_t overlay_sequence{};
    bool stopped{};
    bool automatic_builds;
    bool workspace_builds;
    bool incremental_native;
    core::DiagnosticOptions diagnostic_options;
    std::function<void()> wake;
    FileNotifications notifications;
    std::function<void(std::string_view, CompilationStage)> foreground_progress;
    // Only accepted, newly completed passes. Cached requests/receipts and
    // superseded or cancelled worker snapshots must not replay old timings.
    std::function<void(std::string_view, const CompilationResult&)> completed_compilation;
    void report_completed(std::string_view target, const CompilationResult* result) const {
        if (completed_compilation && result && result->timings.checking && result->status != CompilationStatus::cancelled)
            completed_compilation(target, *result);
    }
    std::unique_ptr<BuildJob> job;
    std::mutex interrupt_mutex;
    std::stop_source active_build_stop{std::nostopstate};
    bool active_editing_snapshot{};
    std::uint64_t next() { return ++sequence; }
    void stop_job(const Project& p) {
        if (job && job->snapshot->revision == p.revision) job->worker.request_stop();
    }
    void dirty(Project& p, bool saved_request = false) {
        const bool preserve_saved = p.pending && p.saved_request && !p.editing_snapshot;
        stop_job(p);
        p.revision = next(); p.pending = true; p.cancelled = false;
        p.check_only = !workspace_builds && !automatic_builds;
        p.run_external_tools = workspace_builds && (emitter || p.kind == backend::ArtifactKind::library_interface);
        p.editing_snapshot = false;
        p.saved_request = workspace_builds && (saved_request || preserve_saved);
        p.blocked = false; p.blocked_message.clear();
        p.checked.reset(); p.last_build.reset();
    }
    void cancel_editor_revision(Project& p) {
        stop_job(p);
        p.revision = next(); p.pending = false; p.cancelled = true;
        p.checked.reset(); p.last_build.reset();
    }
    bool wants_editing_snapshot(const Project& p) const {
        if (!workspace_builds) return false;
        bool any_unsaved = false;
        for (const auto& [path, overlay] : p.overlays) {
            if (overlay.kind == Overlay::Kind::closed) continue;
            const auto disk = read_disk(path);
            if (!(overlay.kind == Overlay::Kind::deleted ? disk.has_value() :
                !disk || overlay.contents != *disk)) continue;
            any_unsaved = true;
            if (p.watched.empty() || workspace_inputs::observes(p.settings, p.watched, path)) return true;
        }
        // Explicit dependency graphs can consume an editing-snapshot CBI
        // even when the consumer's own text has no overlay.
        return any_unsaved && (p.editing_snapshot || p.pending || p.blocked);
    }
    bool any_unsaved(const Project& p) const {
        for (const auto& [path, overlay] : p.overlays) {
            if (overlay.kind == Overlay::Kind::closed) continue;
            const auto disk = read_disk(path);
            if (overlay.kind == Overlay::Kind::deleted ? disk.has_value() :
                !disk || overlay.contents != *disk) return true;
        }
        return false;
    }
    bool editing_inputs_current(const Project& p) const {
        for (const auto& input : p.watched) {
            if (input.origin == DocumentOrigin::directory) continue;
            auto at = p.overlays.find(input.path);
            if (at == p.overlays.end() || at->second.kind == Overlay::Kind::closed) {
                if (input.origin == DocumentOrigin::editor || input.origin == DocumentOrigin::deleted)
                    if (!workspace_inputs::equal_bytes(read_disk(input.path), input.contents)) return false;
                continue;
            }
            if (at->second.kind == Overlay::Kind::deleted) {
                if (input.contents) return false;
            } else if (!input.contents || at->second.contents != *input.contents) return false;
        }
        return true;
    }
    void select_explicit_snapshot(Project& p, bool build_requested) {
        if (!workspace_builds) return;
        const bool editing = wants_editing_snapshot(p);
        if (!p.pending && p.editing_snapshot && !editing && !any_unsaved(p)) {
            // Saving the exact bytes that were explicitly built makes that
            // artifact a saved-disk product without recompilation.
            if (auto inputs = workspace_inputs::disk_equivalent(p.watched)) {
                p.watched = std::move(*inputs); p.disk_watch.reset(); p.editing_snapshot = false;
            }
        }
        if (p.blocked || editing != p.editing_snapshot ||
            (!p.pending && editing && !editing_inputs_current(p))) {
            dirty(p); p.check_only = !build_requested;
        }
        if (p.pending) {
            p.editing_snapshot = editing;
            if (editing) p.saved_request = false;
            p.run_external_tools = true;
        }
    }
    void prepare_session(Project& p) {
        if (!workspace_builds) return;
        p.session.open_project(p.settings);
        if (!p.editing_snapshot) return;
        for (const auto& [path, overlay] : p.overlays) {
            if (overlay.kind == Overlay::Kind::editor) p.session.update_document(path, overlay.contents);
            if (overlay.kind == Overlay::Kind::deleted) p.session.remove_document(path);
        }
    }
    void subscribe_disk(Project& p) {
        std::vector<FileNotifications::Input> inputs;
        inputs.reserve(p.watched.size() + 1);
        inputs.push_back({p.settings.entry, false});
        for (const auto& input : p.watched)
            if (input.origin != DocumentOrigin::editor && input.origin != DocumentOrigin::deleted)
                inputs.push_back({input.path, input.origin == DocumentOrigin::directory});
        // Install before checking bytes. Events during reconciliation stay
        // pending on the replacement subscription.
        p.disk_watch = notifications.subscribe(inputs);
        notifications.prune();
    }
    void poll(Project& p, bool exact = false) {
        if (!p.pending) {
            const auto now = Clock::now();
            if (!p.disk_watch) { subscribe_disk(p); exact = true; }
            const bool changed = p.disk_watch->consume();
            if (changed) {
                ++p.watch_notifications;
                if (p.disk_watch->refresh_required()) subscribe_disk(p);
                exact = true;
            }
            // Normal idle state performs no disk I/O. Only a failed native
            // watch falls back to the original metadata/content reconciliation.
            if (!p.disk_watch->reliable.load(std::memory_order_acquire)) {
                ++p.watch_recovery_scans;
                std::map<std::filesystem::path, FileStamp> stamps;
                for (const auto& input : p.watched)
                    if (input.origin != DocumentOrigin::editor && input.origin != DocumentOrigin::deleted)
                        stamps.emplace(input.path, file_stamp(input.path));
                if (stamps != p.disk_stamps || now - p.last_full_poll >= 500ms) exact = true;
                p.disk_stamps = std::move(stamps);
                if (exact && wake && now - p.last_full_poll >= 500ms) subscribe_disk(p);
            }
            if (!exact) return;
            p.last_full_poll = now;
            ++p.watch_reconciliations;
            if (!current_inputs(p.watched)) {
                const bool source_edit = workspace_builds && std::any_of(p.watched.begin(), p.watched.end(), [&](const auto& input) {
                    if (input.origin == DocumentOrigin::editor || input.origin == DocumentOrigin::deleted) return false;
                    return !workspace_inputs::project_product(p.settings, input.path) && !current_inputs({input});
                });
                dirty(p, source_edit);
            }
        } else if (job && job->snapshot->revision == p.revision) {
            if (!p.disk_watch) subscribe_disk(p);
            const bool changed = p.disk_watch->consume();
            if (changed) ++p.watch_notifications;
            if (changed && p.disk_watch->refresh_required()) subscribe_disk(p);
            if (!changed && p.disk_watch->reliable.load(std::memory_order_acquire) && !exact) return;
            // A notification only requests early cancellation; the exact
            // captured bytes are checked again before publication.
            for (const auto& [path, stamp] : job->disk_stamps) {
                if (file_stamp(path) != stamp) { dirty(p); break; }
            }
        }
    }
    bool check(Project& p, std::stop_token stop = {}, const CompilationProgress& progress = {}) {
        p.pending = true; p.cancelled = false; p.checked.reset(); p.last_build.reset();
        ++p.validation_count;
        auto result = p.session.compile(CompileRequest{.diagnostics = diagnostic_options, .cancellation = stop,
            .validate_intermediate = true, .lexical_caches = &p.cache->lexical, .parse_cache = &p.cache->syntax,
            .validation_target = p.kind, .progress = progress, .run_external_tools = p.run_external_tools});
        if (result.timings.lexical_cache_cleared) ++p.lexical_cache_clears;
        if (stop.stop_requested() || result.status == CompilationStatus::cancelled) return false;
        p.watched = result.inputs; p.disk_watch.reset();
        if (!current_inputs(p.watched)) {
            return false;
        }
        p.last_timings = result.timings; p.timings_revision = p.revision;
        p.checked = std::move(result); p.pending = false; p.saved_request = false; return true;
    }
    bool build(Project& p, std::stop_token stop = {}, const CompilationProgress& progress = {},
        const core::ReclaimResident& reclaim = {}) {
        // A no-change build can use the exact last successful revision.
        const bool explicit_link = p.kind == backend::ArtifactKind::executable && p.settings.linux_link.has_value();
        if (!explicit_link && !p.pending && p.checked && p.checked->status == CompilationStatus::success &&
           p.last_good_revision == p.revision && std::filesystem::is_regular_file(p.last_good)) return true;
        if (!emitter && p.kind != backend::ArtifactKind::library_interface)throw std::runtime_error("native artifact emitter is unavailable");
        if (!explicit_link && !p.pending && p.checked && p.checked->status != CompilationStatus::success && !p.checked->external_work_deferred && !p.cancelled) return true;
        p.pending = true; p.cancelled = false; p.checked.reset(); p.last_build.reset();
        auto candidate_dir = root / ("artifact-"+std::to_string(random_id()) + "-"+std::to_string(p.revision));
        if (!std::filesystem::create_directory(candidate_dir))throw std::runtime_error("cannot allocate build directory");
        // Preserve the actual filename: Windows import libraries encode DLL names.
        auto candidate = candidate_dir / ((p.settings.target.debug && !p.target_name.empty() ? p.target_name : "artifact")+artifact_extension(p.kind, p.settings.target.triple));
        if (frontend::library::is_library(p.kind) || p.kind == backend::ArtifactKind::library_interface)candidate = candidate_dir / (p.settings.library_name + artifact_extension(p.kind, p.settings.target.triple));
        if (workspace_builds && p.kind == backend::ArtifactKind::executable)
            candidate = candidate_dir / executable_generation_name(random_id(), artifact_extension(p.kind, p.settings.target.triple));
        struct CandidateCleanup {
            std::filesystem::path path;
            ~CandidateCleanup() { if (!path.empty()) { std::error_code ec; std::filesystem::remove_all(path, ec); } }
        } cleanup{candidate_dir};
        ++p.validation_count;
        auto result = p.session.compile(CompileRequest{.diagnostics = diagnostic_options, .artifact = p.kind, .output = candidate,
            .cancellation = stop, .validate_intermediate = true, .lexical_caches = &p.cache->lexical,
            .parse_cache = &p.cache->syntax, .progress = progress, .run_external_tools = p.run_external_tools,
            .native_cache = p.cache->native.get(), .semantic_cache = p.cache->native ? &p.cache->semantic : nullptr,
            .reclaim_resident = reclaim});
        // Count requests that passed semantic validation, even if emission failed.
        if (result.validated || result.timings.backend_passes) ++p.artifact_requests;
        if (result.timings.lexical_cache_cleared) ++p.lexical_cache_clears;
        if (stop.stop_requested() || result.status == CompilationStatus::cancelled) return false;
        // A single captured input graph drives validation and emission.
        // Never publish if it changed while the compiler was running.
        p.watched = result.inputs; p.disk_watch.reset();
        if (!current_inputs(p.watched)) return false;
        if (result.status == CompilationStatus::success &&
            (!result.artifact || !std::filesystem::is_regular_file(candidate))) {
            result.status = CompilationStatus::input_error;
            result.message = "artifact emitter did not produce the requested file";
        }
        p.checked = result;
        if (result.validated) {
            p.checked->status = CompilationStatus::success;
            p.checked->diagnostics = result.validation_diagnostics;
            p.checked->structured_diagnostics = result.validation_structured_diagnostics;
            p.checked->message.clear();
        }
        p.checked->artifact.reset();
        p.checked->companions.clear();
        p.pending = false; p.saved_request = false;
        p.last_timings = result.timings; p.timings_revision = p.revision;
        p.last_build = std::move(result);
        p.test_artifact_digest.reset();
        if (p.last_build->status == CompilationStatus::success && p.last_build->artifact &&
           std::filesystem::is_regular_file(candidate)) {
            // Seal the exact private emitter output before publication. A
            // later equal pair of modified files cannot supply this digest.
            if (p.last_build->test_selective_runner)
                p.test_artifact_digest = PersistentBuilds::product_fingerprint(candidate);
            if (!p.last_good.empty()) { std::error_code ec; std::filesystem::remove_all(p.last_good.parent_path(), ec); }
            p.last_good = candidate; p.last_good_revision = p.revision; cleanup.path.clear();
        }
        return true;
    }
    core::ReclaimResident cache_reclaimer(const Project& active) {
        active.cache->last_used = ++cache_clock;
        std::vector<std::shared_ptr<BuildCache>> inactive;
        for (const auto& [name, project] : projects)
            if (project->cache != active.cache) inactive.push_back(project->cache);
        std::sort(inactive.begin(), inactive.end(), [](const auto& a, const auto& b) {
            return a->last_used < b->last_used;
        });
        // The coordinator has only one native worker. The immutable list
        // owns inactive caches even if their projects are later closed.
        return [inactive = std::move(inactive)](usize requested) {
            for (const auto& cache : inactive) {
                if (core::ResidentBudget::available() >= requested) break;
                cache->evict_resident();
            }
        };
    }
    void start_job(const std::string& name, Project& p) {
        auto work = std::make_unique<BuildJob>();
        work->target = name;
        if (!p.disk_watch) subscribe_disk(p);
        const auto watch_disk = [&](const std::filesystem::path& path) {
            auto overlay = p.overlays.find(path);
            if ((workspace_builds && !p.editing_snapshot) || overlay == p.overlays.end() || overlay->second.kind == Overlay::Kind::closed)
                work->disk_stamps.emplace(path, file_stamp(path));
        };
        watch_disk(p.settings.entry);
        for (const auto& input : p.watched)
            if (input.origin != DocumentOrigin::directory) watch_disk(input.path);
        work->snapshot = std::make_unique<Project>(p.settings, emitter, p.revision, p.kind);
        auto& snapshot = *work->snapshot;
        snapshot.target_name = p.target_name;
        snapshot.editing_snapshot = p.editing_snapshot;
        snapshot.saved_request = p.saved_request;
        if (!workspace_builds || p.editing_snapshot) snapshot.overlays = p.overlays;
        snapshot.cache = p.cache;
        snapshot.check_only = p.check_only;
        snapshot.run_external_tools = p.run_external_tools;
        for (const auto& [path, overlay] : snapshot.overlays) {
            if (overlay.kind == Overlay::Kind::editor) snapshot.session.update_document(path, overlay.contents);
            if (overlay.kind == Overlay::Kind::deleted) snapshot.session.remove_document(path);
        }
        auto* task = work.get();
        work->worker = std::jthread([this, task, reclaim = cache_reclaimer(p)](std::stop_token stop) {
            auto& p = *task->snapshot;
            const auto progress = [&](CompilationStage stage) {
                task->stage.store(stage, std::memory_order_release);
                if (wake) wake();
            };
            try {
                if (!p.check_only && (emitter || p.kind == backend::ArtifactKind::library_interface))
                    task->complete_pass = build(p, stop, progress, reclaim);
                else task->complete_pass = check(p, stop, progress);
            } catch (const std::exception& e) {
                CompilationResult error; error.message = e.what();
                p.checked = std::move(error); p.last_build.reset();
                if (p.watched.empty()) {
                    auto bytes = read_disk(p.settings.entry);
                    p.watched.push_back({p.settings.entry, bytes ? DocumentOrigin::disk : DocumentOrigin::missing,
                        bytes ? std::make_shared<const std::string>(std::move(*bytes)) : nullptr});
                }
                task->complete_pass = !stop.stop_requested();
            }
            task->done.store(true, std::memory_order_release);
            if (wake) wake();
        });
        {
            std::lock_guard lock(interrupt_mutex);
            active_build_stop = work->worker.get_stop_source();
            active_editing_snapshot = !workspace_builds || snapshot.editing_snapshot;
        }
        job = std::move(work);
    }
    static bool overlays_match(const Project& p, const Project& snapshot) {
        // A newly discovered include may not have been in the previous watch set.
        // Changes to such a document must also invalidate the worker result.
        for (const auto& input : snapshot.watched) {
            auto a = p.overlays.find(input.path), b = snapshot.overlays.find(input.path);
            const auto kind = [](const auto& overlays, auto it) {
                return it == overlays.end() ? Overlay::Kind::closed : it->second.kind;
            };
            auto current = kind(p.overlays, a);
            if (current != kind(snapshot.overlays, b)) return false;
            if (current == Overlay::Kind::editor && a->second.contents != b->second.contents) return false;
        }
        return true;
    }
    void finish_job() {
        auto work = std::move(job);
        work->worker.join();
        {
            std::lock_guard lock(interrupt_mutex);
            active_build_stop = std::stop_source{std::nostopstate};
            active_editing_snapshot = false;
        }
        auto found = projects.find(work->target);
        if (found == projects.end()) return;
        auto& p = *found->second;
        auto& snapshot = *work->snapshot;
        p.validation_count += snapshot.validation_count;
        p.artifact_requests += snapshot.artifact_requests;
        p.lexical_cache_clears += snapshot.lexical_cache_clears;
        if (p.revision != snapshot.revision || p.cancelled) return;
        if (work->worker.get_stop_token().stop_requested() || !work->complete_pass || !current_inputs(snapshot.watched) ||
            ((!workspace_builds || snapshot.editing_snapshot) && !overlays_match(p, snapshot))) {
            if (workspace_builds && snapshot.editing_snapshot) cancel_editor_revision(p);
            else dirty(p);
            return;
        }
        p.watched = std::move(snapshot.watched);
        p.disk_watch.reset();
        p.last_full_poll = {};
        p.disk_stamps.clear();
        p.checked = std::move(snapshot.checked);
        p.last_build = std::move(snapshot.last_build);
        p.test_artifact_digest = std::move(snapshot.test_artifact_digest);
        p.last_timings = std::move(snapshot.last_timings);
        p.timings_revision = snapshot.timings_revision;
        p.pending = false; p.saved_request = false;
        if (!snapshot.last_good.empty()) {
            if (!p.last_good.empty()) { std::error_code ec; std::filesystem::remove_all(p.last_good.parent_path(), ec); }
            p.last_good = std::move(snapshot.last_good);
            snapshot.last_good.clear();
            p.last_good_revision = p.revision;
        }
        report_completed(work->target, p.last_build ? &*p.last_build : p.checked ? &*p.checked : nullptr);
    }
    // Explicit commands retain their synchronous protocol. Native emission
    // remains serialized (the in-process linker is not reentrant).
    void settle_job() {
        if (!job) return;
        finish_job();
    }
    void source_check_statistics(std::ostream& out, const Project& p) const {
        out << "source_check_passes=" << p.source_check_passes
            << " source_check_cache_hits=" << p.source_check_cache_hits << '\n';
        if (p.source_check) {
            // Deliberately separate from the most recent build's phase timings.
            out << "Last explicit source check"
                << (p.source_check_revision != p.revision || p.source_check_workspace_revision != sequence ||
                    p.source_check_overlay_revision != overlay_sequence ? " (stale)" : "") << ":\n";
            p.source_check->timings.print(out);
        }
    }
    Message describe(std::uint64_t id, Project& p, bool artifact = false, bool cached_request = false) {
        // Poll again before any publication. A dirty state never returns old
        // diagnostics or a runnable artifact, even if a last-good file exists.
        poll(p);
        std::string state = p.cancelled ? "cancelled":p.pending ? "pending":"ready";
        const CompilationResult* selected = artifact && p.last_build ? &*p.last_build:p.checked ? &*p.checked:nullptr;
        int code = p.cancelled ? 3:p.pending ? 3:selected ? selected->exit_code():2;
        std::string diagnostics, message, output;
        if (!p.pending && !p.cancelled && selected) {
            diagnostics = selected->diagnostics; message = selected->message;
            if (diagnostics.size()>max_frame - 65536) {
                diagnostics.clear(); message = "diagnostics exceed daemon response limit";
            }
            if (artifact && code == 0 && p.last_good_revision == p.revision)output = path_text(p.last_good);
            if (artifact && code == 0 && output.empty()) { code = 2; message = "no artifact published for this revision"; }
        }
        // Count only an explicit build request that reused a ready exact artifact.
        if (cached_request && code == 0 && !output.empty()) ++p.artifact_cache_hits;
        std::ostringstream stats;
        stats << "validation_count=" << p.validation_count
              << " artifact_requests=" << p.artifact_requests
              << " artifact_cache_hits=" << p.artifact_cache_hits
              << " lexical_cache_clears=" << p.lexical_cache_clears << '\n';
        stats << "file_watch=" << (p.disk_watch && p.disk_watch->reliable.load(std::memory_order_acquire) ? "native" : "recovery")
              << " watch_notifications=" << p.watch_notifications
              << " watch_reconciliations=" << p.watch_reconciliations
              << " watch_recovery_scans=" << p.watch_recovery_scans << '\n';
        stats << "Current revision: " << p.revision << " (" << state << ")\n";
        if (p.last_timings) {
            stats << "Last completed pass" << (p.timings_revision != p.revision || p.pending || p.cancelled ? " (stale)" : "") << ":\n";
            stats << "  completed revision: " << p.timings_revision << '\n';
            p.last_timings->print(stats);
        } else stats << "No compilation performed\n";
        if (p.source_check) source_check_statistics(stats, p);
        return {id, {std::to_string(code), std::to_string(p.revision), state,
                    std::move(diagnostics), std::move(message), std::move(output),
                    std::to_string(p.last_good_revision), stats.str()}};
    }
    static void size_is(const Message& m, std::size_t n) {
        if (m.fields.size() != n)throw std::runtime_error("wrong number of daemon request fields");
    }
    static void expect_revision(Project& p, const std::string& value) {
        if (number(value) != p.revision)throw std::runtime_error("stale project revision; query status and resynchronize");
    }
public:
    Impl(ArtifactEmitter emitter, std::filesystem::path root, std::filesystem::path installed,
        core::DiagnosticOptions options, std::function<void()> wake, bool automatic_builds,
        std::function<void(std::string_view, CompilationStage)> foreground_progress, bool workspace_builds, bool incremental_native,
        std::function<void(std::string_view, const CompilationResult&)> completed_compilation)
        : emitter(emitter), root(std::move(root)), installed_provider(std::move(installed)),
          automatic_builds(automatic_builds), workspace_builds(workspace_builds),
          incremental_native(workspace_builds && incremental_native && emitter == &backend::compile),
          diagnostic_options(options), wake(std::move(wake)), notifications(this->wake),
          foreground_progress(std::move(foreground_progress)), completed_compilation(std::move(completed_compilation)) {}
    bool shutdown()const{return stopped;}
    bool idle() const { return !job; }
    std::optional<ActiveWork> active_work() const {
        if (!job) return {};
        return ActiveWork{job->target, job->snapshot->revision,
            job->snapshot->check_only || (!emitter && job->snapshot->kind != backend::ArtifactKind::library_interface),
            job->stage.load(std::memory_order_acquire)};
    }
    void interrupt_active_build() {
        std::lock_guard lock(interrupt_mutex);
        active_build_stop.request_stop();
    }
    void interrupt_editor_build() {
        std::lock_guard lock(interrupt_mutex);
        if (active_editing_snapshot) active_build_stop.request_stop();
    }
    LaunchState launch_state(std::string_view target) const {
        const auto found = projects.find(std::string(target));
        if (found == projects.end()) return {};
        const auto& p = *found->second;
        LaunchState result;
        result.revision = std::to_string(p.revision);
        if (!workspace_builds || p.check_only) return result;
        if (p.cancelled) result.phase = LaunchState::Phase::cancelled;
        else if (p.pending) result.phase = LaunchState::Phase::pending;
        else if (p.last_build) {
            result.message = p.last_build->message;
            if (p.last_build->status == CompilationStatus::success && p.last_good_revision == p.revision) {
                result.phase = LaunchState::Phase::succeeded;
                result.artifact = p.last_good;
            } else result.phase = LaunchState::Phase::failed;
        }
        return result;
    }
    bool disk_build_revision(std::string_view target, std::string_view revision) const {
        const auto found = projects.find(std::string(target));
        return found != projects.end() && !found->second->editing_snapshot &&
            std::to_string(found->second->revision) == revision;
    }
    bool editing_build_pending(std::string_view target) const {
        const auto found = projects.find(std::string(target));
        return found != projects.end() && found->second->pending && found->second->editing_snapshot;
    }
    bool saved_build_requested(std::string_view target) const {
        const auto found = projects.find(std::string(target));
        return found != projects.end() && found->second->saved_request;
    }
    bool build_blocked(std::string_view target) const {
        const auto found = projects.find(std::string(target));
        return found != projects.end() && found->second->blocked;
    }
    bool explicit_build_current(std::string_view target, std::string_view revision) const {
        const auto found = projects.find(std::string(target));
        if (found == projects.end()) return false;
        const auto& p = *found->second;
        if (p.pending || p.cancelled || std::to_string(p.revision) != revision) return false;
        if (!workspace_builds) return true;
        const auto editing = wants_editing_snapshot(p);
        return editing == p.editing_snapshot && (!editing || editing_inputs_current(p));
    }
    void request_disk_dependency(std::string_view target) {
        auto found = projects.find(std::string(target));
        if (found == projects.end()) return;
        auto& p = *found->second;
        if (p.pending) return;
        if (p.editing_snapshot || (p.checked && p.checked->status == CompilationStatus::success &&
            (!p.last_build || p.last_good_revision != p.revision || !std::filesystem::is_regular_file(p.last_good)))) {
            dirty(p, true);
            if (wake) wake();
        }
    }
    std::vector<std::string> notify_saved_document(const std::filesystem::path& file) {
        std::vector<std::string> owners;
        const auto path = frontend::SourceFileTable::canonicalize(file);
        for (auto& [name, project] : projects) {
            auto& p = *project;
            if (!workspace_inputs::observes(p.settings, p.watched, path)) continue;
            // Published dependencies are not saved source edits: their watchers
            // must not replace an explicitly built editing snapshot.
            if (workspace_inputs::project_product(p.settings, path)) { poll(p, true); continue; }
            owners.push_back(name);
            if (p.editing_snapshot) {
                if (!p.pending && p.last_build && p.last_build->status == CompilationStatus::success && !any_unsaved(p)) {
                    if (auto inputs = workspace_inputs::disk_equivalent(p.watched)) {
                        p.watched = std::move(*inputs); p.disk_watch.reset(); p.editing_snapshot = false;
                        continue;
                    }
                }
                dirty(p, true); continue;
            }
            poll(p, true);
            if (p.pending) p.saved_request = true;
            // Re-saving a failed/unbuilt target is an explicit new saved
            // build request, even if its file contents did not change.
            if (!p.pending && (!p.last_build || p.last_build->status != CompilationStatus::success ||
                p.last_good_revision != p.revision || !std::filesystem::is_regular_file(p.last_good))) dirty(p, true);
        }
        if (wake) wake();
        return owners;
    }
    void block_build(std::string_view target, std::string message, std::vector<DocumentSnapshot> inputs) {
        auto found = projects.find(std::string(target));
        if (found == projects.end()) return;
        auto& p = *found->second;
        if (p.pending && p.editing_snapshot) return;
        if (p.blocked && p.blocked_message == message) return;
        stop_job(p);
        p.revision = next(); p.pending = false; p.cancelled = false; p.editing_snapshot = false;
        p.blocked = true; p.blocked_message = message;
        CompilationResult failed;
        failed.status = CompilationStatus::diagnostics_error;
        failed.message = std::move(message);
        p.last_build = failed; p.checked = std::move(failed);
        // Keep disk evidence for recovering a blocked target when a missing
        // prerequisite or source changes. The scheduler supplies discovery
        // inputs even when the target never reached compilation.
        if (inputs.empty()) inputs = p.watched;
        if (std::none_of(inputs.begin(), inputs.end(), [&](const auto& i) { return i.path == p.settings.entry; }))
            inputs.push_back({p.settings.entry, DocumentOrigin::missing, {}});
        try {
            for (auto& input : inputs) input = workspace_inputs::disk_snapshot(std::move(input));
            p.watched = std::move(inputs);
        } catch (const std::exception&) {
            p.watched.clear();
            p.watched.push_back(workspace_inputs::disk_snapshot({p.settings.entry, DocumentOrigin::missing, {}}));
        }
        p.disk_stamps.clear(); p.last_full_poll = {}; p.disk_watch.reset();
    }
    void unblock_build(std::string_view target) {
        auto found = projects.find(std::string(target));
        if (found != projects.end() && found->second->blocked) dirty(*found->second, found->second->saved_request);
    }
    void publication_failed(std::string_view target, std::string message) {
        block_build(target, std::move(message), {});
        auto& p = *projects.at(std::string(target));
        p.blocked = false;
        if (p.checked) p.checked->external_work_deferred = true;
    }
    std::optional<BuildReceipt> capture_build_receipt(std::string_view target, std::string_view revision) {
        const auto found = projects.find(std::string(target));
        if (found == projects.end()) return {};
        auto& p = *found->second;
        poll(p, true);
        if (p.pending || p.cancelled || p.editing_snapshot || !p.last_build || p.last_build->status != CompilationStatus::success ||
            p.last_good_revision != p.revision || std::to_string(p.revision) != revision) return {};
        auto inputs = workspace_inputs::disk_equivalent(p.watched);
        if (!inputs || inputs->empty()) return {};
        const auto& result = *p.last_build;
        return BuildReceipt{std::move(*inputs), result.static_test_plan, result.diagnostics,
            result.structured_diagnostics, result.validation_diagnostics, result.validation_structured_diagnostics};
    }
    bool restore_build(std::string_view target, BuildReceipt receipt,
        const std::filesystem::path& artifact, const std::vector<std::filesystem::path>& companions,
        const std::vector<std::string>& output_hashes) {
        auto found = projects.find(std::string(target));
        if (!workspace_builds || found == projects.end()) return false;
        auto& p = *found->second;
        if (!p.pending || (job && job->target == target) || receipt.inputs.empty() ||
            output_hashes.size() != companions.size() + 1 ||
            std::none_of(receipt.inputs.begin(), receipt.inputs.end(), [&](const auto& i) {
                return i.path == p.settings.entry && i.origin == DocumentOrigin::disk;
            }) || !current_inputs(receipt.inputs)) return false;
        const auto candidate_dir = root / ("restored-" + std::to_string(random_id()));
        if (!std::filesystem::create_directory(candidate_dir)) return false;
        struct Cleanup {
            std::filesystem::path path;
            ~Cleanup() { if (!path.empty()) { std::error_code ec; std::filesystem::remove_all(path, ec); } }
        } cleanup{candidate_dir};
        try {
            auto candidate = candidate_dir / artifact.filename();
            std::filesystem::copy_file(artifact, candidate);
            if (!PersistentBuilds::matches_product(candidate, output_hashes.front())) return false;
            std::vector<std::filesystem::path> copied;
            for (const auto& companion : companions) {
                if (companion.parent_path() != artifact.parent_path() || companion.filename() == artifact.filename()) return false;
                auto output = candidate_dir / companion.filename();
                std::filesystem::copy_file(companion, output);
                if (!PersistentBuilds::matches_product(output, output_hashes.at(copied.size() + 1))) return false;
                copied.push_back(std::move(output));
            }
            if (!current_inputs(receipt.inputs)) return false;
            CompilationResult result;
            result.status = CompilationStatus::success; result.validated = true;
            result.inputs = receipt.inputs; result.settings = p.settings;
            result.artifact = candidate; result.companions = std::move(copied);
            result.static_test_plan = std::move(receipt.static_test_plan);
            result.diagnostics = std::move(receipt.diagnostics);
            result.structured_diagnostics = std::move(receipt.structured_diagnostics);
            result.validation_diagnostics = std::move(receipt.validation_diagnostics);
            result.validation_structured_diagnostics = std::move(receipt.validation_structured_diagnostics);
            p.watched = std::move(receipt.inputs);
            p.checked = result;
            p.checked->artifact.reset(); p.checked->companions.clear();
            p.checked->diagnostics = result.validation_diagnostics;
            p.checked->structured_diagnostics = result.validation_structured_diagnostics;
            p.last_build = std::move(result);
            p.test_artifact_digest.reset();
            p.last_good = candidate; p.last_good_revision = p.revision;
            p.pending = false; p.cancelled = false; p.check_only = false; p.editing_snapshot = false; p.saved_request = false;
            p.disk_stamps.clear(); p.last_full_poll = {}; p.disk_watch.reset();
            ++p.artifact_cache_hits;
            cleanup.path.clear();
            return true;
        } catch (const std::exception&) { return false; }
    }
    std::map<std::string, std::string> ready_build_revisions() const {
        std::map<std::string, std::string> result;
        for (const auto& [name, project] : projects)
            if (!project->pending && !project->cancelled)
                result.emplace(name, std::to_string(project->revision));
        return result;
    }
    bool external_work_pending(std::string_view target, std::string_view revision) const {
        const auto found = projects.find(std::string(target));
        if (found == projects.end()) return false;
        const auto& p = *found->second;
        const auto* result = p.last_build ? &*p.last_build : p.checked ? &*p.checked : nullptr;
        return !p.pending && !p.cancelled && !p.run_external_tools && std::to_string(p.revision) == revision &&
            result && result->external_work_deferred;
    }
    std::string state_proofs(std::string_view target, std::string_view revision) {
        auto& p = *projects.at(std::string(target));
        poll(p, true);
        if (p.pending || p.cancelled || std::to_string(p.revision) != revision) return {};
        const auto* result = p.last_build ? &*p.last_build : p.checked ? &*p.checked : nullptr;
        return result ? result->state_proofs : std::string{};
    }
    std::string build_diagnostics(std::string_view target, std::string_view revision) {
        auto& p = *projects.at(std::string(target));
        poll(p, true);
        if (p.pending || p.cancelled || std::to_string(p.revision) != revision) return {};
        const auto* result = p.last_build ? &*p.last_build : p.checked ? &*p.checked : nullptr;
        return result ? result->structured_diagnostics : std::string{};
    }
    std::shared_ptr<const std::string> read_input(std::string_view target, const std::filesystem::path& path, bool disk_only) const {
        const auto& p = *projects.at(std::string(target));
        if (auto at = p.overlays.find(path); !disk_only && at != p.overlays.end()) {
            if (at->second.kind == Overlay::Kind::deleted) return {};
            if (at->second.kind == Overlay::Kind::editor) return std::make_shared<const std::string>(at->second.contents);
        }
        auto bytes = read_disk(path);
        return bytes ? std::make_shared<const std::string>(std::move(*bytes)) : nullptr;
    }
    std::unique_ptr<CompilationSession> editor_session(std::string_view target) const {
        const auto& project = *projects.at(std::string(target));
        // Snapshot the coordinator configuration and overlays on its owner thread.
        // The worker never touches the mutable build session or artifact emitter.
        auto session = std::make_unique<CompilationSession>();
        auto settings = project.settings;
        settings.editor_only = true;
        settings.editor_target = project.kind;
        for (const auto& [name, dependency] : projects) {
            if (name == target || (!frontend::library::is_library(dependency->kind) &&
                dependency->kind != backend::ArtifactKind::library_interface)) continue;
            const auto& input = dependency->settings;
            settings.editor_projects.emplace(name, frontend::library::ProjectSource {
                input.entry, input.source_paths, input.sources, input.library_paths, input.provider_paths,
                input.providers, input.frontends, input.defines,
                input.interface_generators});
        }
        session->open_project(std::move(settings));
        for (const auto& [path, overlay] : project.overlays) {
            if (overlay.kind == Overlay::Kind::editor) session->update_document(path, overlay.contents);
            if (overlay.kind == Overlay::Kind::deleted) session->remove_document(path);
        }
        return session;
    }
    void collect() {
        if (!job || !job->done.load(std::memory_order_acquire)) return;
        auto found = projects.find(job->target);
        if (found == projects.end() || found->second->cancelled || found->second->revision != job->snapshot->revision)
            finish_job();
    }
    void defer(std::string_view target) {
        auto found = projects.find(std::string(target));
        if (found != projects.end() && job && job->target == target &&
            job->snapshot->revision == found->second->revision) dirty(*found->second);
    }
    // The owner accepts edits while a private snapshot compiles. There is
    // no queue of revisions; pending state always refers to the latest one.
    void tick(std::string_view only = {}) {
        if (job) {
            auto found = projects.find(job->target);
            if (found != projects.end()) poll(*found->second);
        }
        if (job && job->done.load(std::memory_order_acquire)) {
            auto found = projects.find(job->target);
            const bool superseded = found == projects.end() || found->second->cancelled ||
                found->second->revision != job->snapshot->revision;
            if (superseded || only.empty() || job->target == only) {
                finish_job();
                // The shell must be able to publish a completed library before a consumer starts.
                if (!superseded && !only.empty() && !found->second->pending) return;
            }
        }
        if (job) return;
        for (auto& [name, p] : projects) {
            if (!only.empty() && name != only) continue;
            poll(*p);
            if (p->pending) { start_job(name, *p); break; }
        }
    }
    Message handle(const Message& m, bool editor = false) {
        if (m.fields.empty())throw std::runtime_error("empty daemon request");
        const auto& f = m.fields; const auto& command = f[0];
        if (command == "stop") { size_is(m, 1); stopped = true; if (job) job->worker.request_stop(); return {m.id, {"0", "0", "stopped", "", "", "", "0", ""}}; }
        if (command == "status"&&f.size() == 1) {
            std::string list; for (const auto& [name, p]:projects)list += name + " "+std::to_string(p->revision) + "\n";
            return {m.id, {"0", "0", "running", "", list, "", "0", ""}};
        }
        if (f.size()<2 || f[1].empty() || f[1].size()>128 || f[1].find_first_of("\r\n\0", 0, 3) != std::string::npos)
            throw std::runtime_error("invalid project identifier");
        const auto& id = f[1];
        if (command == "open" || command == "open-target") {
            const std::size_t entry_index = command == "open-target" ? 3:2;
            if (f.size() <= entry_index || projects.size() >= max_projects || projects.contains(id))
                throw std::runtime_error("open requires a new project id, entry path, and available project slot");
            const auto kind = command == "open-target" ? parse_artifact_kind(f[2]):backend::ArtifactKind::executable;
            ProjectSettings settings{.entry = path_field(f[entry_index])};
            settings.generated_interface_cache = root / ".crucible-generated";
            bool library_paths = false, providers = false, debug_setting = false, proof_setting = false;
            for (std::size_t i = entry_index + 1; i<f.size(); ++i) {
                if (f[i] == "--source" || f[i] == "--include-path") {
                    const bool source = f[i] == "--source";
                    if (++i >= f.size())throw std::runtime_error("missing source or include path");
                    (source ? settings.sources:settings.include_paths).push_back(path_field(f[i])); continue;
                }
                if (f[i] == "--generated-interface-cache") {
                    if (++i >= f.size())throw std::runtime_error("missing generated interface cache path");
                    settings.generated_interface_cache = path_field(f[i]); continue;
                }
                if (f[i] == "--frontend") {
                    if (i + 2 >= f.size())throw std::runtime_error("missing frontend settings");
                    auto extension = f[++i]; if (!frontend::valid_foreign_extension(extension) || !settings.frontends.emplace(extension, f[++i]).second)throw std::runtime_error("invalid frontend mapping"); continue;
                }
                if (f[i] == "--interface-generator") {
                    if (i + 2 >= f.size())throw std::runtime_error("missing interface generator settings");
                    auto extension = f[++i];
                    auto executable = f[++i];
                    if (!frontend::valid_foreign_extension(extension) || executable.empty() ||
                        executable.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
                        !settings.interface_generators.emplace(extension, std::move(executable)).second)
                        throw std::runtime_error("invalid interface generator mapping");
                    continue;
                }
                if (f[i] == "--provider") {
                    if (i + 2 >= f.size())throw std::runtime_error("missing provider type/path");
                    auto type = f[++i]; if (type != "directory")throw std::runtime_error("invalid provider type");
                    settings.providers.push_back({frontend::library::Provider::Kind::directory, path_field(f[++i])}); continue;
                }
                if (f[i] == "--project-contract") {
                    if (i + 2 >= f.size())throw std::runtime_error("missing project contract name/path");
                    auto library = f[++i]; if (!settings.project_contracts.emplace(library, path_field(f[++i])).second)throw std::runtime_error("duplicate project contract"); continue;
                }
                if (f[i] == "--project-library") {
                    if (i + 2 >= f.size())throw std::runtime_error("missing project library name/path");
                    auto library = f[++i]; if (!settings.project_libraries.emplace(library, path_field(f[++i])).second)throw std::runtime_error("duplicate project library"); continue;
                }
                if (f[i] == "--target-type") {
                    if (++i >= f.size())throw std::runtime_error("missing target type");
                    settings.defines.insert(f[i]); continue;
                }
                if (f[i] == "--define") {
                    if (++i >= f.size() || !frontend::valid_define(f[i]))throw std::runtime_error("invalid global define");
                    settings.defines.insert(f[i]); continue;
                }
                if (f[i] == "--debug-info") {
                    if (++i >= f.size() || (f[i] != "true" && f[i] != "false") || debug_setting)
                        throw std::runtime_error("expected one Boolean debug setting");
                    debug_setting = true;
                    settings.target.debug = f[i] == "true"; continue;
                }
                if (f[i] == "--state-proofs" || f[i] == "--no-state-proofs") {
                    if (proof_setting) throw std::runtime_error("expected one state proofs setting");
                    proof_setting = true;
                    settings.state_proofs = f[i] == "--state-proofs";
                    continue;
                }
                if (f[i] == "--tests") {
                    if (++i >= f.size() || (f[i] != "true" && f[i] != "false") || settings.tests.has_value())
                        throw std::runtime_error("expected one Boolean tests setting");
                    settings.tests = f[i] == "true"; continue;
                }
                if (f[i] == "--target-triple") {
                    if (++i >= f.size())throw std::runtime_error("missing target triple");
                    settings.target.triple = f[i]; continue;
                }
                if (f[i] == "--linux-link") {
                    if (i + 4 >= f.size() || settings.linux_link)throw std::runtime_error("expected one Linux linker configuration");
                    intermediate::LinuxLinkSettings link;
                    link.linker = from_utf8(f[++i]);
                    if (!link.linker.is_absolute())throw std::runtime_error("daemon linker path must be absolute");
                    link.sysroot = path_field(f[++i]);
                    link.crt_directory = f[++i]; link.dynamic_linker = f[++i];
                    settings.linux_link = std::move(link); continue;
                }
                if (f[i] == "--profile") {
                    if (i + 2 >= f.size())throw std::runtime_error("missing profile settings");
                    settings.build_variant = f[++i]; settings.target.optimization = f[++i]; continue;
                }
                if (f[i] == "--native-link") { if (++i >= f.size())throw std::runtime_error("missing native link path"); settings.native_links.push_back(path_field(f[i])); continue; }
                if (f[i] == "--foreign-link" || f[i] == "--foreign-runtime") {
                    const bool link = f[i] == "--foreign-link";
                    if (++i >= f.size())throw std::runtime_error("missing foreign artifact path");
                    (link ? settings.foreign_link:settings.foreign_runtime) = path_field(f[i]); continue;
                }
                if (f[i] == "--library-paths") { library_paths = true; providers = false; continue; }
                if (f[i] == "--providers") { providers = true; library_paths = false; continue; }
                if (providers)settings.provider_paths.push_back(path_field(f[i]));
                else if (library_paths)settings.library_paths.push_back(path_field(f[i]));
                else settings.source_paths.push_back(path_field(f[i]));
            }
            for (const auto& [extension, generator] : settings.interface_generators)
                if (settings.frontends.contains(extension))throw std::runtime_error("ambiguous external tool extension: " + extension);
            if (!installed_provider.empty())settings.provider_paths.push_back(installed_provider);
            if (frontend::library::is_library(kind) || kind == backend::ArtifactKind::library_interface) {
                if (!frontend::library::valid_library_name(target_name(id)))throw std::runtime_error("library target name must be a Cinnabar identifier");
                settings.library_name = target_name(id);
            }
            frontend::select_test_build(settings.defines, settings.tests == true);
            auto p = std::make_unique<Project>(std::move(settings), emitter, next(), kind);
            if (incremental_native) p->cache->native = std::make_shared<backend::NativeBuildCache>();
            p->check_only = !workspace_builds && !automatic_builds;
            p->saved_request = workspace_builds;
            p->run_external_tools = workspace_builds && (emitter || kind == backend::ArtifactKind::library_interface);
            if (p->settings.target.debug) {
                (void)target_directory(id); // Validate the name before using it as a filename.
                p->target_name = target_name(id);
            }
            auto& inserted = *projects.emplace(id, std::move(p)).first->second;
            auto reply = describe(m.id, inserted); reply.fields[0] = "0"; return reply;
        }
        auto found = projects.find(id);
        if (found == projects.end())throw std::runtime_error("unknown project");
        auto& p = *found->second;
        if (!editor) poll(p, !workspace_builds && (command == "status" || command == "stats"));
        if (command == "status" || command == "stats") { size_is(m, 2); return describe(m.id, p, p.last_build.has_value()); }
        if (command == "artifact") { size_is(m, 2); poll(p, true); return describe(m.id, p, true); }
        if (command == "test-evidence") {
            size_is(m,3);poll(p,true);expect_revision(p,f[2]);
            using Json=nlohmann::json;
            Json entries=Json::array();
            const auto* result = p.last_build && p.last_good_revision==p.revision ? &*p.last_build : nullptr;
            if (p.pending || p.cancelled || !result || result->status!=CompilationStatus::success)
                return {m.id,{"1",std::to_string(p.revision),"unavailable","no current compiled test evidence","","","0",""}};
            for (const auto& test:result->test_evidence) entries.push_back(Json{{"identity",test.identity},{"name",test.name},
                {"dependencyDigest",test.dependency_digest},{"dependencies",test.dependencies},
                {"reusable",test.reusable},{"unavailableReason",test.unavailable_reason}});
            return {m.id,{"0",std::to_string(p.revision),"ready","",Json{{"revision",p.revision},
                {"evidenceAvailable",!entries.empty()},{"selectiveRunner",result->test_selective_runner && p.test_artifact_digest.has_value()},
                {"artifactDigest",p.test_artifact_digest.value_or("")},{"tests",std::move(entries)}}.dump(),"","0",""}};
        }
        if (command == "static-test-image" && !editor) {
            size_is(m, 3);
            if (job && job->target != id) job->worker.request_stop();
            settle_job();
            poll(p, true);
            expect_revision(p, f[2]);
            if (p.kind != backend::ArtifactKind::static_library || p.settings.tests != true ||
                !p.last_build || !p.last_build->static_test_plan || p.pending || p.cancelled ||
                p.last_good_revision != p.revision || !std::filesystem::is_regular_file(p.last_good))
                throw std::runtime_error("static test artifact is not ready; build the target first");
            auto directory = root / ("check-" + std::to_string(random_id()));
            if (!std::filesystem::create_directory(directory))
                throw std::runtime_error("cannot allocate private static test image directory");
            struct Cleanup {
                std::filesystem::path path;
                ~Cleanup() { if (!path.empty()) { std::error_code ec; std::filesystem::remove_all(path, ec); } }
            } cleanup{directory};
            auto image = directory / ("tests" + artifact_extension(backend::ArtifactKind::shared_library, p.settings.target.triple));
            auto linked = link_static_test_image(emitter, *p.last_build->static_test_plan, p.last_good, image);
            if (!linked) throw std::runtime_error(linked.error().message());
            poll(p, true);
            expect_revision(p, f[2]);
            if (p.pending || p.cancelled) throw std::runtime_error("target inputs changed during static test linking");
            auto response = describe(m.id, p, true);
            if (response.fields[0] != "0" || response.fields[2] != "ready")
                return response;
            response.fields[5] = path_text(image);
            cleanup.path.clear();
            return response;
        }
        // A static CLI check is independent of native artifact publication.
        // Never substitute its result for a native build receipt.
        if (command == "source-check" || command == "source-check-result") {
            size_is(m, 2);
            poll(p, true);
            const auto valid = [&] {
                return p.source_check && p.source_check_revision == p.revision && p.source_check_workspace_revision == sequence &&
                    p.source_check_overlay_revision == overlay_sequence && current_inputs(p.source_check->inputs);
            };
            const bool fresh_check = command == "source-check" && (!valid() || p.source_check->external_work_deferred);
            if (fresh_check) {
                // Do not cancel or join an unrelated (or same-revision)
                // save/build. Native emission cannot be interrupted in every
                // LLVM/LLD call; a source check must neither emit nor wait.
                // The worker has a private project snapshot and separate
                // mutable caches. All owner-thread source reads remain fenced.
                auto settings = p.settings;
                for (const auto& [name, dependency] : projects) {
                    const auto& input = dependency->settings;
                    if (dependency.get() == &p || input.library_name.empty() ||
                        !settings.project_libraries.contains(input.library_name) ||
                        !input.foreign_link.empty() || !input.foreign_runtime.empty() ||
                        dependency->kind == backend::ArtifactKind::library_interface) continue;
                    settings.editor_projects.emplace(input.library_name, frontend::library::ProjectSource{
                        input.entry, input.source_paths, input.sources, input.library_paths, input.provider_paths,
                        input.providers, input.frontends, input.defines, input.interface_generators});
                }
                CompilationSession session(emitter);
                session.open_project(std::move(settings));
                // The explicit workspace operation owns the coordinator lock.
                // All source overlays are copied before compilation.
                for (const auto& [name, dependency] : projects) {
                    if (workspace_builds && !wants_editing_snapshot(*dependency)) continue;
                    for (const auto& [path, overlay] : dependency->overlays) {
                        if (overlay.kind == Overlay::Kind::editor) session.update_document(path, overlay.contents);
                        if (overlay.kind == Overlay::Kind::deleted) session.remove_document(path);
                    }
                }
                const auto progress = [&](CompilationStage stage) {
                    if (foreground_progress) foreground_progress(id, stage);
                };
                auto& check_cache = p.source_check_cache;
                check_cache.last_used = ++cache_clock;
                ++p.source_check_passes;
                // Only owner-thread check caches may be reclaimed by this
                // lane; the native worker owns its own budget and cache.
                const auto reclaim = [&](usize requested) {
                    std::vector<SourceCheckCache*> inactive;
                    for (const auto& [name, project] : projects)
                        if (project.get() != &p) inactive.push_back(&project->source_check_cache);
                    std::sort(inactive.begin(), inactive.end(), [](const auto* a, const auto* b) {
                        return a->last_used < b->last_used;
                    });
                    for (auto* cache : inactive) {
                        if (core::ResidentBudget::available() >= requested) break;
                        cache->semantic.clear();
                    }
                };
                p.source_check = session.compile(CompileRequest{
                    .diagnostics = diagnostic_options, .validate_intermediate = true,
                    .lexical_caches = &check_cache.lexical, .parse_cache = &check_cache.syntax,
                    .validation_target = p.kind, .progress = progress, .run_external_tools = false,
                    .semantic_cache = &check_cache.semantic, .reclaim_resident = reclaim});
                p.source_check_revision = p.revision;
                p.source_check_workspace_revision = sequence;
                p.source_check_overlay_revision = overlay_sequence;
            } else if (command == "source-check") ++p.source_check_cache_hits;
            if (!valid()) return {m.id, {"3", std::to_string(p.revision), "pending", "",
                "source inputs changed during static validation", "", "0", ""}};
            const auto& result = *p.source_check;
            if (fresh_check) report_completed(id, &result);
            std::ostringstream stats;
            source_check_statistics(stats, p);
            return {m.id, {std::to_string(result.exit_code()), std::to_string(p.revision), "ready",
                result.diagnostics, result.message, "", "0", stats.str()}};
        }
        if (command == "check-result") { size_is(m, 2); poll(p, true); return describe(m.id, p); }
        if (command == "queue-build" || command == "queue-check") {
            if (f.size() != 2 && f.size() != 3) throw std::runtime_error("expected project and optional exact revision");
            poll(p, true);
            if (f.size() == 3) expect_revision(p, f[2]);
            const bool wants_build = command == "queue-build";
            select_explicit_snapshot(p, wants_build);
            const bool editing = p.editing_snapshot;
            if (wants_build && !emitter && p.kind != backend::ArtifactKind::library_interface)
                return {m.id, {"2", std::to_string(p.revision), "ready", "", "native artifact emitter is unavailable", "", "0", ""}};
            const bool explicit_link = wants_build && p.kind == backend::ArtifactKind::executable && p.settings.linux_link.has_value();
            if (!p.pending && (explicit_link || p.cancelled || !p.checked || p.checked->external_work_deferred ||
                (wants_build && p.checked->status == CompilationStatus::success &&
                 (p.last_good_revision != p.revision || !std::filesystem::is_regular_file(p.last_good))))) {
                dirty(p);
                p.check_only = !wants_build;
            } else if (p.pending && !wants_build && (!job || job->snapshot->revision != p.revision)) {
                p.check_only = true;
            } else if (p.pending && wants_build && p.check_only) {
                // Upgrade an in-flight check without publishing it as a build.
                dirty(p); p.check_only = false;
            }
            // An explicit command may arrive during a background pass. Replace
            // that snapshot so the same revision can use configured tools.
            if (p.pending && !p.run_external_tools &&
                (!p.settings.frontends.empty() || !p.settings.interface_generators.empty()) &&
                job && job->snapshot->revision == p.revision) {
                dirty(p); p.check_only = !wants_build;
            }
            if (p.pending) {
                p.run_external_tools = true;
                p.editing_snapshot = editing;
            }
            if (wake) wake();
            return describe(m.id, p, wants_build, wants_build && !p.pending);
        }
        if (command == "check" || command == "build" || command == "run") {
            if (f.size() != 2 && f.size() != 3)throw std::runtime_error("expected project and optional exact revision");
            poll(p, true);
            if (f.size() == 3)expect_revision(p, f[2]);
            if (command == "run"&&p.kind != backend::ArtifactKind::executable)
                throw std::runtime_error("run requires an executable target");
            if (command == "run" && !core::native_target_matches(core::resolve_target_triple(p.settings.target.triple)))
                throw std::runtime_error("cross-target execution is not supported");
            if (command != "run") select_explicit_snapshot(p, command == "build");
            const bool needs_check = p.pending || !p.checked || p.checked->external_work_deferred || p.cancelled;
            const bool explicit_link = p.kind == backend::ArtifactKind::executable && p.settings.linux_link.has_value();
            const bool needs_build = explicit_link || needs_check || (p.checked->status == CompilationStatus::success &&
                (p.last_good_revision != p.revision || !std::filesystem::is_regular_file(p.last_good)));
            if ((command == "check" && needs_check) || (command == "build" && needs_build)) {
                if (job && job->target != id) job->worker.request_stop();
                settle_job();
                if (f.size() == 3) expect_revision(p, f[2]);
                const auto progress = [&](CompilationStage stage) {
                    if (foreground_progress) foreground_progress(id, stage);
                };
                p.run_external_tools = true;
                prepare_session(p);
                const auto before = p.validation_count;
                if (command == "check") {
                    if (p.pending || !p.checked || p.checked->external_work_deferred || p.cancelled) if (!check(p, {}, progress)) dirty(p);
                } else if (!build(p, {}, progress, cache_reclaimer(p))) dirty(p);
                if (!p.pending && p.validation_count != before)
                    report_completed(id, p.last_build ? &*p.last_build : p.checked ? &*p.checked : nullptr);
            }
            // run only selects the current published artifact; it never compiles.
            return describe(m.id, p, command != "check", command == "build" && !needs_build);
        }
        if (f.size()<3)throw std::runtime_error("mutation requires the current project revision");
        if (!editor) expect_revision(p, f[2]);
        if (command == "close") { size_is(m, 3); stop_job(p); projects.erase(found); ++overlay_sequence; notifications.prune(); return {m.id, {"0", "0", "closed", "", "", "", "0", ""}}; }
        if (command == "cancel") {
            size_is(m, 3); stop_job(p); p.pending = false; p.cancelled = true; p.checked.reset(); p.last_build.reset();
            // Cancel this queued revision, not future changes. Keep a fresh
            // disk baseline for the next polling observation.
            if (p.watched.empty())p.watched.push_back(DocumentSnapshot{p.settings.entry, DocumentOrigin::missing, {}});
            for (auto& input:p.watched) {
                if (input.origin == DocumentOrigin::editor || input.origin == DocumentOrigin::deleted)continue;
                if (input.origin == DocumentOrigin::directory) {
                    try { input.contents = std::make_shared<const std::string>(DocumentStore::directory_listing(input.path, input.directory_extensions)); continue; }
                    catch (...) { input.contents.reset(); continue; }
                }
                auto bytes = read_disk(input.path);
                input.origin = bytes ? DocumentOrigin::disk:DocumentOrigin::missing;
                input.contents = bytes ? std::make_shared<const std::string>(std::move(*bytes)):nullptr;
            }
            p.last_full_poll = {}; p.disk_stamps.clear(); p.disk_watch.reset();
            auto reply = describe(m.id, p); reply.fields[0] = "0"; return reply;
        }
        if (command == "update" || command == "delete" || command == "close-document") {
            size_is(m, command == "update" ? 6:5);
            auto path = path_field(f[3]);
            auto version = number(f[4]);
            auto old = p.overlays.find(path);
            auto previous = old == p.overlays.end() ? 0:old->second.version;
            if (previous == std::numeric_limits<std::uint64_t>::max() || version != previous + 1)
                throw std::runtime_error("stale or out-of-order document version");
            // Closed buffers retain their version to reject delayed wire edits,
            // but must not consume the active-document budget forever.
            if (old == p.overlays.end() && p.overlays.size() >= max_documents * 128)
                throw std::runtime_error("too many document identities");
            if (command != "close-document" && (old == p.overlays.end() || old->second.kind == Overlay::Kind::closed)) {
                const auto active_documents = std::count_if(p.overlays.begin(), p.overlays.end(),
                    [](const auto& entry) { return entry.second.kind != Overlay::Kind::closed; });
                if (active_documents >= max_documents) throw std::runtime_error("too many active documents");
            }
            std::size_t bytes = command == "update" ? f[5].size():0;
            for (const auto& [key, overlay]:p.overlays)if (key != path)bytes += overlay.contents.size();
            if (bytes>max_editor_bytes)throw std::runtime_error("project editor buffer limit reached");
            Overlay overlay; overlay.version = version;
            if (command == "update") { overlay.kind = Overlay::Kind::editor; overlay.contents = f[5]; if (!workspace_builds) p.session.update_document(path, overlay.contents); }
            else if (command == "delete") { overlay.kind = Overlay::Kind::deleted; if (!workspace_builds) p.session.remove_document(path); }
            else { if (!workspace_builds) p.session.close_document(path); }
            bool changed = old == p.overlays.end() ? overlay.kind != Overlay::Kind::closed :
                old->second.kind != overlay.kind || old->second.contents != overlay.contents;
            // A source check may observe a different source-only projection
            // than the native watched set. Overlay edits must invalidate
            // that receipt even when no native build revision was dirtied.
            if (changed) ++overlay_sequence;
            if (workspace_builds) {
                p.overlays.insert_or_assign(path, std::move(overlay));
                if (changed && p.pending && p.editing_snapshot &&
                    (p.watched.empty() || workspace_inputs::observes(p.settings, p.watched, path)))
                    cancel_editor_revision(p);
                if (wake) wake();
                return {m.id, {"0", std::to_string(p.revision), p.pending ? "pending" : "ready", "", "", "", "", ""}};
            }
            if (changed && !p.pending && !p.cancelled) {
                for (auto& input : p.watched) {
                    if (input.path != path || input.origin == DocumentOrigin::directory) continue;
                    auto bytes = overlay.kind == Overlay::Kind::editor
                        ? std::optional<std::string>{overlay.contents}
                        : overlay.kind == Overlay::Kind::deleted ? std::nullopt : read_disk(path);
                    if (static_cast<bool>(bytes) == static_cast<bool>(input.contents) &&
                        (!bytes || *bytes == *input.contents)) {
                        input.origin = overlay.kind == Overlay::Kind::editor ? DocumentOrigin::editor :
                            overlay.kind == Overlay::Kind::deleted ? DocumentOrigin::deleted :
                            bytes ? DocumentOrigin::disk : DocumentOrigin::missing;
                        p.disk_watch.reset();
                        changed = false;
                    }
                    break;
                }
            }
            p.overlays.insert_or_assign(path, std::move(overlay));
            // The editor sends overlays to every open target. Only a target
            // that actually observed this input needs a new build revision.
            if (changed && (p.watched.empty() || std::any_of(p.watched.begin(), p.watched.end(),
                [&](const auto& input) { return input.path == path; }))) dirty(p);
            if (editor) {
                if (wake) wake();
                return {m.id, {"0", std::to_string(p.revision), p.pending ? "pending" : "ready", "", "", "", "", ""}};
            }
            auto reply = describe(m.id, p); reply.fields[0] = "0"; return reply;
        }
        if (command == "config") {
            if (f.size()<4)throw std::runtime_error("config requires entry path");
            auto settings = p.settings; settings.entry = path_field(f[3]); settings.source_paths.clear();
            for (std::size_t i = 4; i<f.size(); ++i)settings.source_paths.push_back(path_field(f[i]));
            p.session.open_project(settings); p.settings = std::move(settings);
            p.cache = std::make_shared<BuildCache>();
            p.source_check_cache = {};
            if (incremental_native) p.cache->native = std::make_shared<backend::NativeBuildCache>();
            p.watched.clear(); p.disk_stamps.clear(); p.disk_watch.reset();
            if (!workspace_builds) for (const auto& [path, overlay]:p.overlays) {
                if (overlay.kind == Overlay::Kind::editor)p.session.update_document(path, overlay.contents);
                if (overlay.kind == Overlay::Kind::deleted)p.session.remove_document(path);
            }
            dirty(p); auto reply = describe(m.id, p); reply.fields[0] = "0"; return reply;
        }
        throw std::runtime_error("unknown daemon command");
    }
};

Coordinator::Coordinator(ArtifactEmitter emitter, std::filesystem::path artifact_directory,
    std::filesystem::path installed_provider, core::DiagnosticOptions options, std::function<void()> wake,
    bool automatic_builds, std::function<void(std::string_view, CompilationStage)> foreground_progress,
    bool workspace_builds, bool incremental_native,
    std::function<void(std::string_view, const CompilationResult&)> completed_compilation)
    : impl(std::make_unique<Impl>(emitter, std::move(artifact_directory), std::move(installed_provider),
        options, std::move(wake), automatic_builds, std::move(foreground_progress), workspace_builds, incremental_native,
        std::move(completed_compilation))) {}
Coordinator::~Coordinator() = default;
bool Coordinator::shutdown()const{return impl->shutdown();}
bool Coordinator::idle() const { return impl->idle(); }
std::optional<Coordinator::ActiveWork> Coordinator::active_work() const { return impl->active_work(); }
void Coordinator::tick(std::string_view target) { impl->tick(target); }
void Coordinator::defer(std::string_view target) { impl->defer(target); }
void Coordinator::collect() { impl->collect(); }
void Coordinator::interrupt_active_build() { impl->interrupt_active_build(); }
void Coordinator::interrupt_editor_build() { impl->interrupt_editor_build(); }
std::vector<std::string> Coordinator::notify_saved_document(const std::filesystem::path& path) { return impl->notify_saved_document(path); }
Coordinator::LaunchState Coordinator::launch_state(std::string_view target) const { return impl->launch_state(target); }
bool Coordinator::disk_build_revision(std::string_view target, std::string_view revision) const { return impl->disk_build_revision(target, revision); }
bool Coordinator::editing_build_pending(std::string_view target) const { return impl->editing_build_pending(target); }
bool Coordinator::saved_build_requested(std::string_view target) const { return impl->saved_build_requested(target); }
bool Coordinator::build_blocked(std::string_view target) const { return impl->build_blocked(target); }
bool Coordinator::explicit_build_current(std::string_view target, std::string_view revision) const { return impl->explicit_build_current(target, revision); }
void Coordinator::request_disk_dependency(std::string_view target) { impl->request_disk_dependency(target); }
void Coordinator::block_build(std::string_view target, std::string message, std::vector<DocumentSnapshot> inputs) { impl->block_build(target, std::move(message), std::move(inputs)); }
void Coordinator::unblock_build(std::string_view target) { impl->unblock_build(target); }
void Coordinator::publication_failed(std::string_view target, std::string message) { impl->publication_failed(target, std::move(message)); }
std::optional<BuildReceipt> Coordinator::capture_build_receipt(std::string_view target, std::string_view revision) { return impl->capture_build_receipt(target, revision); }
bool Coordinator::restore_build(std::string_view target, BuildReceipt receipt, const std::filesystem::path& artifact,
    const std::vector<std::filesystem::path>& companions, const std::vector<std::string>& output_hashes) {
    return impl->restore_build(target, std::move(receipt), artifact, companions, output_hashes);
}
Message Coordinator::handle(const Message& request) { return impl->handle(request); }
void Coordinator::update_editor_document(std::string_view target, const std::filesystem::path& path,
    std::uint64_t version, const std::optional<std::string>& contents) {
    std::vector<std::string> fields {contents ? "update" : "close-document", std::string(target), "",
        path_text(path), std::to_string(version)};
    if (contents) fields.push_back(*contents);
    impl->handle({0, std::move(fields)}, true);
}
std::map<std::string, std::string> Coordinator::ready_build_revisions() const { return impl->ready_build_revisions(); }
bool Coordinator::external_work_pending(std::string_view target, std::string_view revision) const { return impl->external_work_pending(target, revision); }
std::string Coordinator::state_proofs(std::string_view target, std::string_view revision) { return impl->state_proofs(target, revision); }
std::string Coordinator::build_diagnostics(std::string_view target, std::string_view revision) { return impl->build_diagnostics(target, revision); }
std::shared_ptr<const std::string> Coordinator::read_input(std::string_view target, const std::filesystem::path& path, bool disk_only) const { return impl->read_input(target, path, disk_only); }
std::unique_ptr<CompilationSession> Coordinator::editor_session(std::string_view target) const { return impl->editor_session(target); }

} // namespace driver::daemon
