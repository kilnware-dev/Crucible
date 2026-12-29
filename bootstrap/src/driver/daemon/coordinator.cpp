#include "driver/daemon/detail.hpp"
#include "driver/session/static_test_image.hpp"
#include "core/native_target.hpp"
#include <atomic>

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
};
struct Project {
    explicit Project(ProjectSettings settings, ArtifactEmitter emitter, std::uint64_t revision, backend::ArtifactKind kind)
        :settings(std::move(settings)), session(emitter), revision(revision), kind(kind) { session.open_project(this->settings); }
    ProjectSettings settings;
    CompilationSession session;
    std::shared_ptr<BuildCache> cache = std::make_shared<BuildCache>();
    std::map<std::filesystem::path, Overlay> overlays;
    std::uint64_t revision;
    backend::ArtifactKind kind;
    std::string target_name;
    bool pending{true};
    bool cancelled{};
    bool check_only{};
    bool run_external_tools{};
    // Keep only current validation and last successful executable.
    std::optional<CompilationPhaseTimings> last_timings;
    std::uint64_t timings_revision{};
    std::optional<CompilationResult> checked;
    std::optional<CompilationResult> last_build;
    // Private worker handoff only; accepted prepared ownership lives in Impl.
    std::shared_ptr<const PreparedProgram> prepared;
    std::vector<DocumentSnapshot> watched;
    std::map<std::filesystem::path, FileStamp> disk_stamps;
    Clock::time_point last_full_poll{};
    std::filesystem::path last_good;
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
    std::uint64_t sequence{random_id() & 0x3fffffffffffffffULL};
    bool stopped{};
    bool automatic_builds;
    core::DiagnosticOptions diagnostic_options;
    std::function<void()> wake;
    std::function<void(std::string_view, CompilationStage)> foreground_progress;
    std::unique_ptr<BuildJob> job;
    std::mutex interrupt_mutex;
    std::stop_source active_build_stop{std::nostopstate};
    struct AcceptedPrepared {
        std::uint64_t revision;
        std::shared_ptr<const PreparedProgram> program;
    };
    // One bounded accepted candidate for the entire coordinator, not one
    // retained whole program per opened target.
    std::optional<AcceptedPrepared> prepared;
    std::shared_ptr<const PreparedProgram> take_prepared(const Project& p) {
        if (!prepared || prepared->revision != p.revision) return {};
        auto program = std::move(prepared->program);
        prepared.reset();
        return program;
    }
    void discard_prepared(const Project& p) {
        if (prepared && prepared->revision == p.revision) prepared.reset();
    }
    void accept_prepared(Project& p) {
        // A downgraded promotion can run another check at this same work
        // revision. Its failure or non-admission must drop the old candidate.
        discard_prepared(p);
        if (p.prepared && !stopped && p.checked && p.checked->validated &&
            p.checked->status == CompilationStatus::success && !p.last_build)
            prepared = AcceptedPrepared{p.revision, std::move(p.prepared)};
        else p.prepared.reset();
    }
    std::uint64_t next() { return ++sequence; }
    void stop_job(const Project& p) {
        if (job && job->snapshot->revision == p.revision) job->worker.request_stop();
    }
    void dirty(Project& p) {
        discard_prepared(p);
        p.prepared.reset();
        stop_job(p);
        p.revision = next(); p.pending = true; p.cancelled = false; p.check_only = !automatic_builds; p.run_external_tools = false; p.checked.reset(); p.last_build.reset();
    }
    void poll(Project& p, bool exact = false) {
        if (!p.pending) {
            std::map<std::filesystem::path, FileStamp> stamps;
            for (const auto& input : p.watched)
                if (input.origin != DocumentOrigin::editor && input.origin != DocumentOrigin::deleted)
                    stamps.emplace(input.path, file_stamp(input.path));
            const auto now = Clock::now();
            if (exact || stamps != p.disk_stamps || now - p.last_full_poll >= 500ms) {
                if (!current_inputs(p.watched)) { dirty(p); return; }
                p.disk_stamps = std::move(stamps);
                p.last_full_poll = now;
            }
        }
        else if (p.pending && job && job->snapshot->revision == p.revision) {
            // Metadata only requests early cancellation; exact captured bytes
            // are still checked before publishing the finished pass.
            for (const auto& [path, stamp] : job->disk_stamps) {
                if (file_stamp(path) != stamp) { dirty(p); break; }
            }
        }
    }
    bool check(Project& p, std::stop_token stop = {}, const CompilationProgress& progress = {}) {
        p.pending = true; p.cancelled = false; p.checked.reset(); p.last_build.reset();
        p.prepared.reset();
        ++p.validation_count;
        auto result = p.session.compile(CompileRequest{.diagnostics = diagnostic_options, .cancellation = stop,
            .validate_intermediate = true, .lexical_caches = &p.cache->lexical, .parse_cache = &p.cache->syntax,
            .validation_target = p.kind, .progress = progress, .run_external_tools = p.run_external_tools,
            .prepare_semantics = p.kind == backend::ArtifactKind::executable});
        if (result.timings.lexical_cache_cleared) ++p.lexical_cache_clears;
        if (stop.stop_requested() || result.status == CompilationStatus::cancelled) return false;
        p.watched = result.inputs;
        if (!current_inputs(p.watched)) {
            return false;
        }
        p.last_timings = result.timings; p.timings_revision = p.revision;
        p.prepared = std::move(result.prepared);
        p.checked = std::move(result); p.pending = false; return true;
    }
    bool build(Project& p, std::stop_token stop = {}, const CompilationProgress& progress = {}) {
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
        struct CandidateCleanup {
            std::filesystem::path path;
            ~CandidateCleanup() { if (!path.empty()) { std::error_code ec; std::filesystem::remove_all(path, ec); } }
        } cleanup{candidate_dir};
        ++p.validation_count;
        auto result = p.session.compile(CompileRequest{.diagnostics = diagnostic_options, .artifact = p.kind, .output = candidate,
            .cancellation = stop, .validate_intermediate = true, .lexical_caches = &p.cache->lexical,
            .parse_cache = &p.cache->syntax, .progress = progress, .run_external_tools = p.run_external_tools,
            .prepare_semantics = p.kind == backend::ArtifactKind::executable, .prepared = std::move(p.prepared)});
        // Count requests that passed semantic validation, even if emission failed.
        if (result.validated || result.timings.backend_passes) ++p.artifact_requests;
        if (result.timings.lexical_cache_cleared) ++p.lexical_cache_clears;
        if (stop.stop_requested() || result.status == CompilationStatus::cancelled) return false;
        // A single captured input graph drives validation and emission.
        // Never publish if it changed while the compiler was running.
        p.watched = result.inputs;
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
        p.pending = false;
        p.last_timings = result.timings; p.timings_revision = p.revision;
        p.last_build = std::move(result);
        if (p.last_build->status == CompilationStatus::success && p.last_build->artifact &&
           std::filesystem::is_regular_file(candidate)) {
            if (!p.last_good.empty()) { std::error_code ec; std::filesystem::remove_all(p.last_good.parent_path(), ec); }
            p.last_good = candidate; p.last_good_revision = p.revision; cleanup.path.clear();
        }
        return true;
    }
    void start_job(const std::string& name, const Project& p) {
        auto work = std::make_unique<BuildJob>();
        work->target = name;
        const auto watch_disk = [&](const std::filesystem::path& path) {
            auto overlay = p.overlays.find(path);
            if (overlay == p.overlays.end() || overlay->second.kind == Overlay::Kind::closed)
                work->disk_stamps.emplace(path, file_stamp(path));
        };
        watch_disk(p.settings.entry);
        for (const auto& input : p.watched)
            if (input.origin != DocumentOrigin::directory) watch_disk(input.path);
        work->snapshot = std::make_unique<Project>(p.settings, emitter, p.revision, p.kind);
        auto& snapshot = *work->snapshot;
        snapshot.target_name = p.target_name;
        snapshot.overlays = p.overlays;
        snapshot.cache = p.cache;
        snapshot.check_only = p.check_only;
        snapshot.run_external_tools = p.run_external_tools;
        if (!snapshot.check_only && (emitter || p.kind == backend::ArtifactKind::library_interface))
            snapshot.prepared = take_prepared(p);
        for (const auto& [path, overlay] : snapshot.overlays) {
            if (overlay.kind == Overlay::Kind::editor) snapshot.session.update_document(path, overlay.contents);
            if (overlay.kind == Overlay::Kind::deleted) snapshot.session.remove_document(path);
        }
        auto* task = work.get();
        work->worker = std::jthread([this, task](std::stop_token stop) {
            auto& p = *task->snapshot;
            const auto progress = [&](CompilationStage stage) {
                task->stage.store(stage, std::memory_order_release);
                if (wake) wake();
            };
            try {
                if (!p.check_only && (emitter || p.kind == backend::ArtifactKind::library_interface))
                    task->complete_pass = build(p, stop, progress);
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
        }
        auto found = projects.find(work->target);
        if (found == projects.end()) return;
        auto& p = *found->second;
        auto& snapshot = *work->snapshot;
        p.validation_count += snapshot.validation_count;
        p.artifact_requests += snapshot.artifact_requests;
        p.lexical_cache_clears += snapshot.lexical_cache_clears;
        if (p.revision != snapshot.revision || p.cancelled) return;
        if (work->worker.get_stop_token().stop_requested() || !work->complete_pass || !current_inputs(snapshot.watched) || !overlays_match(p, snapshot)) {
            dirty(p); return;
        }
        p.watched = std::move(snapshot.watched);
        p.last_full_poll = {};
        p.disk_stamps.clear();
        // The worker never writes the accepted slot. Transfer only after
        // revision, exact inputs, overlays and cancellation all passed.
        accept_prepared(snapshot);
        p.checked = std::move(snapshot.checked);
        p.last_build = std::move(snapshot.last_build);
        p.last_timings = std::move(snapshot.last_timings);
        p.timings_revision = snapshot.timings_revision;
        p.pending = false;
        if (!snapshot.last_good.empty()) {
            if (!p.last_good.empty()) { std::error_code ec; std::filesystem::remove_all(p.last_good.parent_path(), ec); }
            p.last_good = std::move(snapshot.last_good);
            snapshot.last_good.clear();
            p.last_good_revision = p.revision;
        }
    }
    // Explicit commands retain their synchronous protocol. Native emission
    // remains serialized (the in-process linker is not reentrant).
    void settle_job() {
        if (!job) return;
        finish_job();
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
        stats << "Current revision: " << p.revision << " (" << state << ")\n";
        if (p.last_timings) {
            stats << "Last completed pass" << (p.timings_revision != p.revision || p.pending || p.cancelled ? " (stale)" : "") << ":\n";
            stats << "  completed revision: " << p.timings_revision << '\n';
            p.last_timings->print(stats);
        } else stats << "No compilation performed\n";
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
        std::function<void(std::string_view, CompilationStage)> foreground_progress)
        : emitter(emitter), root(std::move(root)), installed_provider(std::move(installed)),
          automatic_builds(automatic_builds), diagnostic_options(options), wake(std::move(wake)),
          foreground_progress(std::move(foreground_progress)) {}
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
    std::string build_diagnostics(std::string_view target, std::string_view revision) {
        auto& p = *projects.at(std::string(target));
        poll(p, true);
        if (p.pending || p.cancelled || std::to_string(p.revision) != revision) return {};
        const auto* result = p.last_build ? &*p.last_build : p.checked ? &*p.checked : nullptr;
        return result ? result->structured_diagnostics : std::string{};
    }
    std::shared_ptr<const std::string> read_input(std::string_view target, const std::filesystem::path& path) const {
        const auto& p = *projects.at(std::string(target));
        if (auto at = p.overlays.find(path); at != p.overlays.end()) {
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
        if (command == "stop") { size_is(m, 1); stopped = true; prepared.reset(); if (job) job->worker.request_stop(); return {m.id, {"0", "0", "stopped", "", "", "", "0", ""}}; }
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
            bool library_paths = false, providers = false, debug_setting = false;
            for (std::size_t i = entry_index + 1; i<f.size(); ++i) {
                if (f[i] == "--source" || f[i] == "--include-path") {
                    const bool source = f[i] == "--source";
                    if (++i >= f.size())throw std::runtime_error("missing source or include path");
                    (source ? settings.sources:settings.include_paths).push_back(path_field(f[i])); continue;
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
            if (!settings.interface_generators.empty() && !settings.frontends.contains(".c"))
                throw std::runtime_error("interface generators require a configured .c frontend");
            if (!installed_provider.empty())settings.provider_paths.push_back(installed_provider);
            if (frontend::library::is_library(kind) || kind == backend::ArtifactKind::library_interface) {
                if (!frontend::library::valid_library_name(target_name(id)))throw std::runtime_error("library target name must be a Cinnabar identifier");
                settings.library_name = target_name(id);
            }
            frontend::select_test_build(settings.defines, settings.tests == true);
            auto p = std::make_unique<Project>(std::move(settings), emitter, next(), kind);
            p->check_only = !automatic_builds;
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
        if (!editor) poll(p);
        if (command == "status" || command == "stats") { size_is(m, 2); return describe(m.id, p, p.last_build.has_value()); }
        if (command == "artifact") { size_is(m, 2); poll(p, true); return describe(m.id, p, true); }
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
        if (command == "check-result") { size_is(m, 2); poll(p, true); return describe(m.id, p); }
        if (command == "queue-build" || command == "queue-check") {
            if (f.size() != 2 && f.size() != 3) throw std::runtime_error("expected project and optional exact revision");
            poll(p, true);
            if (f.size() == 3) expect_revision(p, f[2]);
            const bool wants_build = command == "queue-build";
            if (wants_build && !emitter && p.kind != backend::ArtifactKind::library_interface)
                return {m.id, {"2", std::to_string(p.revision), "ready", "", "native artifact emitter is unavailable", "", "0", ""}};
            const bool explicit_link = wants_build && p.kind == backend::ArtifactKind::executable && p.settings.linux_link.has_value();
            if (!p.pending && (explicit_link || p.cancelled || !p.checked || p.checked->external_work_deferred ||
                (wants_build && p.checked->status == CompilationStatus::success &&
                 (p.last_good_revision != p.revision || !std::filesystem::is_regular_file(p.last_good))))) {
                // poll(p, true) already verified the captured bytes. Only
                // promotion of an accepted current check carries the
                // candidate across the existing scheduling revision bump.
                auto promoted = wants_build && !explicit_link && !p.cancelled && p.checked &&
                    p.checked->status == CompilationStatus::success && !p.checked->external_work_deferred
                    ? take_prepared(p) : nullptr;
                dirty(p);
                if (promoted) prepared = AcceptedPrepared{p.revision, std::move(promoted)};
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
            if (p.pending) p.run_external_tools = true;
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
                if (command == "check") {
                    if (p.pending || !p.checked || p.checked->external_work_deferred || p.cancelled) {
                        discard_prepared(p);
                        if (!check(p, {}, progress)) dirty(p);
                        else accept_prepared(p);
                    }
                } else {
                    p.prepared = take_prepared(p);
                    if (!build(p, {}, progress)) dirty(p);
                    p.prepared.reset();
                }
            }
            // run only selects the current published artifact; it never compiles.
            return describe(m.id, p, command != "check", command == "build" && !needs_build);
        }
        if (f.size()<3)throw std::runtime_error("mutation requires the current project revision");
        if (!editor) expect_revision(p, f[2]);
        if (command == "close") { size_is(m, 3); discard_prepared(p); stop_job(p); projects.erase(found); return {m.id, {"0", "0", "closed", "", "", "", "0", ""}}; }
        if (command == "cancel") {
            size_is(m, 3); discard_prepared(p); p.prepared.reset(); stop_job(p); p.pending = false; p.cancelled = true; p.checked.reset(); p.last_build.reset();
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
            p.last_full_poll = {}; p.disk_stamps.clear();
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
            if (command == "update") { overlay.kind = Overlay::Kind::editor; overlay.contents = f[5]; p.session.update_document(path, overlay.contents); }
            else if (command == "delete") { overlay.kind = Overlay::Kind::deleted; p.session.remove_document(path); }
            else { p.session.close_document(path); }
            bool changed = old == p.overlays.end() ? overlay.kind != Overlay::Kind::closed :
                old->second.kind != overlay.kind || old->second.contents != overlay.contents;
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
                        changed = false;
                    }
                    break;
                }
            }
            discard_prepared(p);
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
            p.watched.clear(); p.disk_stamps.clear();
            for (const auto& [path, overlay]:p.overlays) {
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
    bool automatic_builds, std::function<void(std::string_view, CompilationStage)> foreground_progress)
    : impl(std::make_unique<Impl>(emitter, std::move(artifact_directory), std::move(installed_provider),
        options, std::move(wake), automatic_builds, std::move(foreground_progress))) {}
Coordinator::~Coordinator() = default;
bool Coordinator::shutdown()const{return impl->shutdown();}
bool Coordinator::idle() const { return impl->idle(); }
std::optional<Coordinator::ActiveWork> Coordinator::active_work() const { return impl->active_work(); }
void Coordinator::tick(std::string_view target) { impl->tick(target); }
void Coordinator::defer(std::string_view target) { impl->defer(target); }
void Coordinator::collect() { impl->collect(); }
void Coordinator::interrupt_active_build() { impl->interrupt_active_build(); }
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
std::string Coordinator::build_diagnostics(std::string_view target, std::string_view revision) { return impl->build_diagnostics(target, revision); }
std::shared_ptr<const std::string> Coordinator::read_input(std::string_view target, const std::filesystem::path& path) const { return impl->read_input(target, path); }
std::unique_ptr<CompilationSession> Coordinator::editor_session(std::string_view target) const { return impl->editor_session(target); }

} // namespace driver::daemon
