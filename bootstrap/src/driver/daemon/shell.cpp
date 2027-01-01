#include "driver/daemon/detail.hpp"
#include "core/native_target.hpp"
#include "driver/daemon/runtime.hpp"
#include "driver/daemon/lsp/session.hpp"
#include "driver/daemon/shell_batch.hpp"
#include "driver/daemon/shell_graph.hpp"
#include "driver/daemon/shell_help.hpp"
#include "driver/daemon/shell_progress.hpp"
#include "driver/daemon/test_progress.hpp"
#include "driver/daemon/terminal/view.hpp"
#include "driver/daemon/shell_publication.hpp"
#include "driver/daemon/workspace_publication.hpp"
#include "driver/daemon/workspace_scheduler.hpp"
#include "driver/daemon/mcp/workspace.hpp"
#include "driver/daemon/editor_inspection.hpp"
#include "driver/daemon/private_check_image.hpp"
#include "driver/test_runner.hpp"
#include <nlohmann/json.hpp>

namespace driver::daemon {
namespace {
struct ShellDirectory {
    std::filesystem::path path;
    ShellDirectory() {
        for (int i = 0; i<20; ++i) {
            path = std::filesystem::temp_directory_path() / ("crucible-shell-"+std::to_string(random_id()));
            if (std::filesystem::create_directory(path)) {
#ifndef _WIN32
                std::filesystem::permissions(path, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
#endif
                return;
            }
        }
        throw std::runtime_error("cannot create private shell scratch directory");
    }
    ~ShellDirectory() { std::error_code ec; std::filesystem::remove_all(path, ec); }
};

void publish_artifact(const std::filesystem::path& source, const std::filesystem::path& destination,
    const std::function<void()>& final_fence = {}) {
    std::filesystem::create_directories(destination.parent_path());
    // Publishing an unchanged interface must not invalidate its consumers.
    if (same_artifact(source, destination)) { if (final_fence) final_fence(); return; }
    auto temp = destination;
    temp += ".tmp-"+std::to_string(random_id());
    try {
        std::filesystem::copy_file(source, temp);
        // A staged copy can take time. Revalidate the actual source revision
        // immediately before replacing the canonical path, not before copying.
        if (final_fence) final_fence();
#ifdef _WIN32
        if (!MoveFileExW(temp.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                "could not publish build output (it may be in use)");
#else
        std::filesystem::rename(temp, destination);
#endif
    } catch (...) { std::error_code ec; std::filesystem::remove(temp, ec); throw; }
}
#ifdef _WIN32
bool native_publication_busy(const std::system_error& error) {
    if (error.code().category() != std::system_category()) return false;
    switch (error.code().value()) {
    case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION:
    case ERROR_USER_MAPPED_FILE: case ERROR_ACCESS_DENIED: return true;
    default: return false;
    }
}
void require_replaceable(const std::filesystem::path& path) {
    if (!std::filesystem::exists(path)) return;
    // Detect ordinary no-delete sharing before replacing either member of
    // the EXE/PDB pair. The final MoveFileEx still checks the real lock.
    const HANDLE handle = CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        std::system_error error(static_cast<int>(GetLastError()), std::system_category(), "could not reserve build output");
        if (native_publication_busy(error)) throw PublicationBusy("Canonical output is in use or not replaceable: " + path_text(path));
        throw error;
    }
    CloseHandle(handle);
}
#endif
} // namespace

int shell(const std::filesystem::path& file, ArtifactEmitter emitter, const std::filesystem::path& installed_provider,
          std::string_view batch_operation, std::string_view batch_target, bool enable_mcp, bool automatic_builds, bool* interactive_started, bool plain, bool enable_lsp, bool incremental_native) {
    auto manifest = read_manifest(file);
    auto manifest_snapshot = capture_manifest(manifest);
    std::string selected = manifest.default_target, profile = manifest.default_profile, platform = manifest.default_platform;
    const auto proofs_enabled = [&] {
        const auto setting = manifest.profile_proofs.find(profile);
        return setting == manifest.profile_proofs.end() || setting->second;
    };
    const auto build_root = [&]{
        auto root = manifest.output_directory / profile;
        return platform == "host" ? root : root / platform;
    };
    const auto safe_output = [&](const std::filesystem::path& path) {
        const auto candidate = std::filesystem::weakly_canonical(path);
        const auto root = std::filesystem::weakly_canonical(manifest.output_directory);
        auto it = candidate.begin();
        for (auto part = root.begin(); part != root.end(); ++part, ++it)
            if (it == candidate.end() || *it != *part)throw std::runtime_error("build output escapes output directory");
        if (it == candidate.end())throw std::runtime_error("build output equals output directory");
        return path;
    };
    ShellDirectory scratch;
    TerminalView terminal(!plain && batch_operation.empty());
    core::DiagnosticOptions options;
#ifdef _WIN32
    DWORD mode{};
    auto output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (GetConsoleMode(output, &mode) && SetConsoleMode(output, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING))
        options.color_depth = core::DiagnosticColorDepth::ansi16;
#else
    if (isatty(STDOUT_FILENO))options.color_depth = core::DiagnosticColorDepth::ansi16;
#endif
    if (terminal.enabled()) options.color_depth = core::DiagnosticColorDepth::none;
    const ProgressReporter report_progress = [&](std::string_view operation, std::size_t complete,
        std::size_t total, std::string_view stage, std::string_view target) {
        if (terminal.enabled()) terminal.status(operation, complete, total, stage, target);
        else write_progress(std::cout, operation, complete, total, stage, target);
    };
    const auto configure_terminal = [&] {
        if (!terminal.enabled()) return;
        std::vector<std::string> targets, runnable, profiles, platforms;
        for (const auto& [name, definition] : manifest.targets) {
            targets.push_back(name);
            if (definition.kind == backend::ArtifactKind::executable) runnable.push_back(name);
        }
        for (const auto& [name, settings] : manifest.profiles) profiles.push_back(name);
        for (const auto& [name, settings] : manifest.platforms) platforms.push_back(name);
        terminal.configure(manifest.name, selected, profile, platform, automatic_builds,
            targets, runnable, profiles, platforms);
    };
    configure_terminal();
    std::mutex wake_mutex;
    std::condition_variable background_wake;
    std::uint64_t wake_generation{};
    const auto wake_background = [&] {
        { std::lock_guard lock(wake_mutex); ++wake_generation; }
        background_wake.notify_one();
    };
    const bool workspace_builds = batch_operation.empty();
    bool inline_running = false;
    std::ostringstream deferred;
    const auto elapsed_text = [](std::chrono::nanoseconds elapsed) {
        const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        return milliseconds ? std::to_string(milliseconds) + " ms" : std::string("<1 ms");
    };
    Coordinator coordinator(emitter, scratch.path, installed_provider, options, wake_background, automatic_builds,
        [&](std::string_view name, CompilationStage stage) {
            if (terminal.enabled()) terminal.phase(compilation_stage_name(stage), name);
            else write_progress(std::cout, "compile", 0, 0, compilation_stage_name(stage), name);
        }, workspace_builds, incremental_native,
        [&](std::string_view name, const CompilationResult& result) {
            // A whole check includes frontend input, parsing/lowering,
            // validation and enabled state proofs, not just the verifier.
            // Generation begins only at that shared validation boundary.
            const auto& times = result.timings;
            auto& out = inline_running ? static_cast<std::ostream&>(deferred) : std::cout;
            out << "[compile] " << name << " check " << (result.validated ? "took " : "failed after ")
                << elapsed_text(*times.checking);
            if (!times.proofs_enabled) out << " (proofs disabled)";
            if (times.generation) out << "; generation "
                << (result.status == CompilationStatus::success ? "took " : "failed after ") << elapsed_text(*times.generation);
            out << '\n' << std::flush;
        });
    std::mutex mutex;
    std::atomic_uint pending_editor_inputs{};
    EditorInspectionStore inspection;
    EditorResidentCache editor_cache;
    std::map<std::string, std::string> active; // last announced ready revision
    // Runtime reports are revision-owned, while reusable proof evidence
    // remains separately keyed by semantic dependency digests.
    struct RuntimeVerdict {
        std::string revision, profile, platform;
        std::filesystem::path compiler_artifact;
        std::string artifact_digest;
        bool passed{};
        std::optional<usize> executed;
        usize reused{};
    };
    std::map<std::string, RuntimeVerdict> runtime_verdicts;
    std::map<std::string, TestVerdictCache> test_verdict_caches;
    std::set<std::string> explicit_waits; // automated commands own their terminal report
    std::map<std::string, std::map<std::filesystem::path, std::uint64_t>> versions;
    std::function<void(const std::string&)> target_opened;
    std::function<void()> configuration_changed;
    std::function<void()> build_progress;
    const auto announce_configuration = [&] {
        configure_terminal();
        if (configuration_changed) configuration_changed();
    };
    PublishedBuilds publications;
    struct PendingPublication {
        std::string revision, profile, platform, reason;
        Clock::time_point retry;
    };
    // Only metadata is queued here. The coordinator keeps at most one
    // successful private output directory per active target and replaces
    // that directory when a newer native revision finishes.
    std::map<std::string, PendingPublication> pending_publications;
#ifdef _WIN32
    struct ConsoleLeases {
        std::map<std::string, HANDLE> processes;
        ~ConsoleLeases() { for (const auto& [lease, process] : processes) CloseHandle(process); }
    } console_leases;
#endif
    WorkspacePublicationCache persistent(workspace_builds, installed_provider, incremental_native);
    const auto request = [&](std::vector<std::string> fields) {
        const auto command = fields.front();
        const auto name = fields.size() > 1 ? fields[1] : std::string{};
        const auto closing = command == "close" ? name : std::string{};
        auto reply = coordinator.handle({random_id(), std::move(fields)});
        if (terminal.enabled() && manifest.targets.contains(name) && reply.fields.size() >= 6) {
            const auto& state = reply.fields[2];
            if (state == "ready") terminal.diagnostics(name, reply.fields[3] + (reply.fields[4].empty() ? "" : "\n" + reply.fields[4]));
            if (command == "open-target") terminal.target_state(name, "queued");
            else if (command == "close" && reply.fields[0] == "0") terminal.target_state(name, "not built");
            else if (command == "cancel" && state == "cancelled") terminal.target_state(name, "cancelled");
            else if (state == "pending" && (command == "queue-build" || command == "queue-check"))
                terminal.target_state(name, "queued");
            else if (state == "ready" && (command == "status" || command == "build" || command == "queue-build")) {
                if (coordinator.external_work_pending(name, reply.fields[1])) terminal.target_state(name, "not built");
                else if (reply.fields[0] != "0")
                    terminal.target_state(name, command == "status" && reply.fields[5].empty() &&
                        !automatic_builds ? "errors" : "failed");
                else if (auto waiting = pending_publications.find(name); waiting != pending_publications.end() &&
                    waiting->second.revision == reply.fields[1] && waiting->second.profile == profile && waiting->second.platform == platform)
                    terminal.target_state(name, "publication pending");
                else if (reply.fields[5].empty() || !publications.publication_present(name, reply.fields[1],
                    profile, platform, from_utf8(reply.fields[5]))) terminal.target_state(name, "not built");
                else terminal.target_state(name, "ready");
                // A private artifact is not a published build. Verify the
                // receipt and public output files before indicating readiness.
            }
        }
        if (!closing.empty() && reply.fields[0] == "0") {
            publications.forget(closing);
            pending_publications.erase(closing);
            persistent.forget(closing);
            test_verdict_caches.erase(closing);
            runtime_verdicts.erase(closing);
        }
        if (command == "update" || command == "delete" || command == "close-document" ||
            command == "open" || command == "open-target" || command == "config" || command == "cancel")
            wake_background();
        return reply;
    };
    const auto open = [&](const std::string& name) {
        if (!manifest.targets.contains(name))throw std::runtime_error("unknown target: "+name);
        if (active.contains(name))return;
        if (active.size() >= max_projects)throw std::runtime_error("too many active targets; close one first");
        const auto& target = manifest.targets.at(name);
        std::vector<std::string> fields{"open-target", name, artifact_kind_name(target.kind), path_text(target.entry)};
        for (const auto& path:target.source_paths)fields.push_back(path_text(path));
        for (const auto& path:target.sources) { fields.push_back("--source"); fields.push_back(path_text(path)); }
        for (const auto& path:manifest.platforms.at(platform).sources) { fields.push_back("--source"); fields.push_back(path_text(path)); }
        for (const auto& path:target.include_paths) { fields.push_back("--include-path"); fields.push_back(path_text(path)); }
        fields.push_back("--library-paths");
        // Current project outputs are discovered automatically.
        for (const auto& [library, definition]:manifest.targets)if (frontend::library::is_library(definition.kind) || definition.kind == backend::ArtifactKind::library_interface) { fields.push_back("--project-library"); fields.push_back(target_name(library)); fields.push_back(path_text(build_root())); }
        for (const auto& [library, definition]:manifest.targets)if (definition.kind == backend::ArtifactKind::library_interface && definition.foreign_link.empty()) { fields.push_back("--project-contract"); fields.push_back(target_name(library)); fields.push_back(path_text(definition.entry)); }
        for (const auto& path:target.library_paths)fields.push_back(path_text(path));
        fields.push_back("--providers");
        const auto add_provider = [&](const auto& provider) { fields.push_back("--provider"); fields.push_back("directory"); fields.push_back(path_text(provider.path)); };
        for (const auto& provider:manifest.platforms.at(platform).providers)add_provider(provider);
        for (const auto& provider:manifest.providers)add_provider(provider);
        fields.push_back("--generated-interface-cache");
        fields.push_back(path_text(safe_output(manifest.output_directory / ".crucible-generated")));
        for (const auto& [extension, compiler]:manifest.frontends) { fields.push_back("--frontend"); fields.push_back(extension); fields.push_back(compiler); }
        for (const auto& [extension, generator]:manifest.interface_generators) {
            fields.push_back("--interface-generator"); fields.push_back(extension); fields.push_back(generator);
        }
        for (const auto& type:manifest.platforms.at(platform).types) { fields.push_back("--target-type"); fields.push_back(type); }
        for (const auto& define:manifest.platforms.at(platform).defines) { fields.push_back("--define"); fields.push_back(define); }
        fields.push_back("--target-triple"); fields.push_back(manifest.platforms.at(platform).triple);
        const auto& linux_link = manifest.platforms.at(platform).linux_link;
        if (linux_link != intermediate::LinuxLinkSettings{}) {
            fields.push_back("--linux-link"); fields.push_back(path_text(linux_link.linker));
            fields.push_back(path_text(linux_link.sysroot)); fields.push_back(linux_link.crt_directory);
            fields.push_back(linux_link.dynamic_linker);
        }
        fields.push_back("--profile"); fields.push_back(profile + "/"+platform); fields.push_back(manifest.profiles.at(profile));
        fields.push_back(proofs_enabled() ? "--state-proofs" : "--no-state-proofs");
        if (manifest.profile_debug.contains(profile)) {
            fields.push_back("--debug-info"); fields.push_back(manifest.profile_debug.at(profile) ? "true" : "false");
        }
        if ((target.kind == backend::ArtifactKind::executable || frontend::library::is_library(target.kind)) && manifest.profile_tests.contains(profile)) {
            fields.push_back("--tests");
            fields.push_back(manifest.profile_tests.at(profile) ? "true" : "false");
        }
        for (const auto& link:target.link_targets) { fields.push_back("--native-link"); fields.push_back(path_text(build_root() / (target_name(link) + artifact_extension(manifest.targets.at(link).kind, manifest.platforms.at(platform).triple)))); }
        if (!target.foreign_link.empty()) { fields.push_back("--foreign-link"); fields.push_back(path_text(target.foreign_link)); }
        if (!target.foreign_runtime.empty()) { fields.push_back("--foreign-runtime"); fields.push_back(path_text(target.foreign_runtime)); }
        auto opened = request(std::move(fields));
        if (opened.fields[0] != "0") throw std::runtime_error("could not open target: " + name);
        active.emplace(name, "");
        versions.erase(name); // A newly opened coordinator target starts at version zero.
        if (target_opened) target_opened(name);
    };
    const auto list = [&](bool executable_only, bool test_only = false) {
        for (const auto& [name, target]:manifest.targets) {
            if (executable_only && target.kind != backend::ArtifactKind::executable)continue;
            if (test_only && !tests_enabled(manifest, profile, target.kind)) continue;
            std::cout<<name<<"  "<<artifact_kind_name(target.kind) << "  "<<path_text(target.entry)
                << (name == manifest.default_target ? "  [default]":"") << '\n';
        }
    };
    const auto artifact_destination = [&](const std::string& target) -> std::filesystem::path {
        auto root = build_root();
        const auto kind = manifest.targets.at(target).kind;
        // Qualified executable targets may share a basename. Keep only those
        // exceptional products in their scoped directory rather than overwrite.
        if (!frontend::library::is_library(kind) && kind != backend::ArtifactKind::library_interface) {
            const auto basename = target_name(target) + artifact_extension(kind, manifest.platforms.at(platform).triple);
            for (const auto& [other, definition] : manifest.targets)
                if (other != target && target_name(other) + artifact_extension(definition.kind, manifest.platforms.at(platform).triple) == basename) {
                    root /= target_directory(target);
                    break;
                }
        }
        auto destination = root / (target_name(target) + artifact_extension(kind, manifest.platforms.at(platform).triple));
        if (std::filesystem::weakly_canonical(destination) == manifest.targets.at(target).entry)
            throw std::runtime_error("build output would overwrite the target entry");
        return safe_output(destination);
    };
    const auto receipt_key = [&](const std::string& target) {
        if (!workspace_builds || proofs_enabled() ||
            !manifest_snapshot || capture_manifest(manifest) != manifest_snapshot)
            return std::optional<std::string>{};
        return persistent.key(manifest_snapshot, manifest.file, profile, platform, target);
    };
    std::function<LaunchObservation(const std::string&)> observe_dependencies;
    std::map<std::string, std::map<std::string, std::string>> published_dependency_fences;
    const auto publish_now = [&](const std::string& target, const Message& result,
            const std::function<void()>& final_fence)->std::filesystem::path{
        if (result.fields[0] != "0" || result.fields[5].empty())return {};
        auto source = from_utf8(result.fields[5]);
        auto destination = artifact_destination(target);
        if (publications.publication_current(target, result.fields[1],
            profile, platform, source)) {
            terminal.target_state(target, "ready");
            return publications.find(target, result.fields[1], profile, platform)->output;
        }
        PublishedBuilds::Publication receipt {result.fields[1], profile, platform, {}, {}, destination};
        const auto publish_file = [&](const std::filesystem::path& input, const std::filesystem::path& output) {
            publish_artifact(input, output);
            receipt.files.emplace_back(input, output);
        };
        const auto kind = manifest.targets.at(target).kind;
        const auto triple = core::resolve_target_triple(manifest.platforms.at(platform).triple);
        const bool debug_pdb = manifest.profile_debug.contains(profile) && manifest.profile_debug.at(profile) &&
            triple.isWindowsMSVCEnvironment() &&
            (kind == backend::ArtifactKind::executable || kind == backend::ArtifactKind::shared_library);
        const bool generation = workspace_builds && kind == backend::ArtifactKind::executable;
        std::filesystem::path private_pdb;
        if (debug_pdb) {
            private_pdb = source;
            if (kind == backend::ArtifactKind::executable) private_pdb.replace_extension(".pdb");
            else private_pdb += ".pdb";
            if (!std::filesystem::is_regular_file(private_pdb))
                throw std::runtime_error("missing debug PDB for artifact");
        }
        // Batch and workspace builds cooperate on the canonical reservation.
        std::optional<PublishedBuilds::Reservation> reservation;
        if (kind == backend::ArtifactKind::executable) reservation.emplace(destination);
        if (kind == backend::ArtifactKind::executable) {
            auto published_pdb = destination; published_pdb.replace_extension(".pdb");
            if (debug_pdb && private_pdb.filename() != published_pdb.filename())
                throw std::runtime_error("mismatched debug PDB for artifact");
#ifdef _WIN32
            if (!same_artifact(source, destination)) require_replaceable(destination);
            if (debug_pdb && !same_artifact(private_pdb, published_pdb)) require_replaceable(safe_output(published_pdb));
#endif
            const auto replace_file = [&](const std::filesystem::path& input, const std::filesystem::path& output) {
                try {
                    publish_artifact(input, output, final_fence);
                    receipt.files.emplace_back(input, output);
                }
                catch (const std::system_error& error) {
#ifdef _WIN32
                    if (native_publication_busy(error)) throw PublicationBusy("Canonical output is in use or not replaceable: " + path_text(output));
#endif
                    throw;
                }
            };
            // Replace the executable first: a Windows image mapped by an
            // unmanaged process must not cause us to change its PDB. Keep
            // the prior image privately until the matching PDB is published.
            struct PriorCleanup {
                std::filesystem::path path;
                ~PriorCleanup() { if (!path.empty()) { std::error_code ec; std::filesystem::remove(path, ec); } }
            } prior_cleanup;
            std::filesystem::path prior;
            const bool changed = !same_artifact(source, destination);
            if (debug_pdb && changed && std::filesystem::exists(destination)) {
                prior = scratch.path / ("publication-rollback-" + std::to_string(random_id()));
                prior_cleanup.path = prior;
                try { std::filesystem::copy_file(destination, prior); }
                catch (const std::system_error& error) {
#ifdef _WIN32
                    if (native_publication_busy(error)) throw PublicationBusy("Canonical executable is in use or not readable: " + path_text(destination));
#endif
                    throw;
                }
            }
            replace_file(source, destination);
            if (debug_pdb) {
                try {
                    replace_file(private_pdb, safe_output(published_pdb));
                } catch (...) {
                    if (changed) try {
                        if (!prior.empty()) publish_artifact(prior, destination);
                        else std::filesystem::remove(destination);
                    } catch (const std::exception& error) {
                        // A failed rollback is not an ordinary deferred
                        // publication; never hand out a lease for this pair.
                        prior_cleanup.path.clear();
                        throw std::runtime_error("Could not restore prior executable after symbol publication failed: " + std::string(error.what()));
                    }
                    throw;
                }
            }
            if (generation) receipt.generation = destination;
        } else {
            if (debug_pdb) {
                auto published_pdb = destination; published_pdb += ".pdb";
                if (private_pdb.filename() != published_pdb.filename())
                    throw std::runtime_error("mismatched debug PDB for artifact");
                publish_file(private_pdb, safe_output(published_pdb));
            }
            publish_file(source, destination);
        }
        std::vector<std::filesystem::path> companions;
        for (const auto& entry:std::filesystem::directory_iterator(source.parent_path()))
            if (entry.is_regular_file() && entry.path() != source && entry.path() != private_pdb)
                companions.push_back(entry.path());
        std::stable_sort(companions.begin(), companions.end(), [](const auto& a, const auto& b) {
            return (a.extension() == ".cbi")<(b.extension() == ".cbi");
        });
        for (const auto& companion:companions)publish_file(companion, safe_output(destination.parent_path() / companion.filename()));
        try {
            if (receipt.output == destination) {
                if (auto key = receipt_key(target))
                    persistent.store(target, result, *key, safe_output(WorkspacePublicationCache::receipt_path(destination)),
                        destination, receipt, coordinator);
            }
        } catch (const std::exception&) {
            // Receipt persistence is optional; the artifact is already public.
        }
        const auto outcome = receipt.output;
        publications.record(target, std::move(receipt));
        if (generation && observe_dependencies) {
            const auto observed = observe_dependencies(target);
            if (!observed.waiting_prerequisites && observed.failure.empty())
                published_dependency_fences.insert_or_assign(target, observed.prerequisites);
            else published_dependency_fences.erase(target);
        }
        terminal.target_state(target, "ready");
        return outcome;
    };
    const auto publish = [&](const std::string& target, const Message& result)->std::filesystem::path {
        const bool can_defer = workspace_builds && manifest.targets.at(target).kind == backend::ArtifactKind::executable;
        auto waiting = pending_publications.find(target);
        if (waiting != pending_publications.end() && (waiting->second.revision != result.fields[1] ||
            waiting->second.profile != profile || waiting->second.platform != platform)) {
            pending_publications.erase(waiting); waiting = pending_publications.end();
        }
        if (can_defer && waiting != pending_publications.end() && Clock::now() < waiting->second.retry)
            throw PublicationBusy(waiting->second.reason);
        const auto final_fence = [&] {
            if (can_defer) {
                if (pending_editor_inputs.load(std::memory_order_acquire) != 0)
                    throw PublicationBusy("Editor input changed; waiting for the current compiled revision");
                if (!manifest_snapshot || capture_manifest(manifest) != manifest_snapshot)
                    throw PublicationBusy("Build configuration changed; waiting for current configuration before publication");
                // Always reopen the coordinator's current revision, not a
                // cached path stored by a prior failed publication attempt.
                const auto current = request({"artifact", target});
                if (current.fields[2] != "ready" || current.fields[0] != "0" ||
                    current.fields[1] != result.fields[1] || current.fields[5] != result.fields[5])
                    throw PublicationBusy("Build superseded; waiting for the current compiled revision");
                if (waiting != pending_publications.end() && observe_dependencies &&
                    coordinator.disk_build_revision(target, current.fields[1])) {
                    const auto dependencies = observe_dependencies(target);
                    if (dependencies.waiting_prerequisites || !dependencies.failure.empty())
                        throw PublicationBusy("Waiting for current prerequisite builds before publication");
                    // A prerequisite can have changed since that observation.
                    // Revalidate its current source and published product.
                    for (const auto& [name, revision] : dependencies.prerequisites) {
                        const auto input = request({"artifact", name});
                        if (input.fields[2] != "ready" || input.fields[0] != "0" || input.fields[1] != revision ||
                            input.fields[5].empty() || !publications.publication_current(name, revision, profile, platform, from_utf8(input.fields[5])))
                            throw PublicationBusy("Waiting for current prerequisite builds before publication");
                    }
                    const auto final = request({"artifact", target});
                    if (final.fields[2] != "ready" || final.fields[0] != "0" ||
                        final.fields[1] != result.fields[1] || final.fields[5] != result.fields[5])
                        throw PublicationBusy("Build superseded; waiting for the current compiled revision");
                }
            }
        };
        try {
            final_fence();
            // Recheck after each staging copy, before either canonical rename.
            // An obsolete second half triggers the existing exact EXE rollback.
            auto output = publish_now(target, result, final_fence);
            pending_publications.erase(target);
            return output;
        } catch (const PublicationBusy& error) {
            if (can_defer) {
                const bool first = waiting == pending_publications.end();
                pending_publications.insert_or_assign(target, PendingPublication{result.fields[1], profile, platform,
                    error.what(), Clock::now() + 100ms});
                terminal.target_state(target, "publication pending");
                if (first) {
                    auto& out = inline_running ? static_cast<std::ostream&>(deferred) : std::cout;
                    out << "[" << target << "] Build compiled; publication pending: " << error.what() << '\n' << std::flush;
                }
            }
            throw;
        }
    };
    const auto published_output = [&](const std::string& target, const Message& state) {
        const auto* receipt = publications.find(target, state.fields[1], profile, platform);
        return receipt ? receipt->output : std::filesystem::path{};
    };
    const auto acquire_launch = [&](const std::string& target, const std::string& revision,
                                   const std::filesystem::path& artifact) {
        return publications.acquire(target, revision, profile, platform, artifact);
    };
    const auto release_launch = [&](const std::string& lease) {
        const bool released = publications.release(lease);
        if (released) wake_background();
        return released;
    };
    const auto publication_current = [&](const std::string& target, const Message& state) {
        return publications.publication_current(target, state.fields[1],
            profile, platform, from_utf8(state.fields[5]));
    };
    const auto explicit_publication_current = [&](const std::string& target, const Message& state) {
        return coordinator.explicit_build_current(target, state.fields[1]) && publication_current(target, state);
    };
    const auto help = [&](std::string_view command) {
        if (!print_shell_help(std::cout, command))
            throw std::runtime_error("unknown help topic: " + std::string(command) + "; type help");
        if (command.empty())
            std::cout << "Selected: " << selected << " | " << profile << " / " << platform
                << " | automatic build on open/save\n";
    };
    std::cout << "Crucible - " << manifest.name << " " << manifest.version << "\n";
    if (!manifest.description.empty())std::cout<<manifest.description<<"\n";
    ShellDependencyGraph graph(manifest, coordinator, active, profile, platform,
        installed_provider, true, workspace_builds);
    const auto library_target = [&](const std::string& name) { return graph.library_target(name); };
    const auto source_contract = [&](const std::string& name) { return graph.source_contract(name); };
    const auto invalidate_foreign = [&](const std::string& name) {
        if (!library_target(name))return;
        publications.forget(name);
        auto destination = build_root() / (target_name(name) + ".cbi");
        if (std::filesystem::weakly_canonical(destination) == manifest.targets.at(name).entry)throw std::runtime_error("interface output would overwrite target entry");
        std::filesystem::remove(safe_output(destination));
    };
    const auto refresh_order = [&] { graph.refresh(); };
    const auto dependency_order = [&](const std::string& target) { return graph.dependency_order(target); };
    observe_dependencies = [&](const std::string& target) {
        LaunchObservation result;
        result.state = coordinator.launch_state(target);
        using Phase = Coordinator::LaunchState::Phase;
        try {
            for (const auto& dependency : graph.dependency_order(target)) {
                if (dependency == target || graph.source_contract(dependency)) continue;
                const auto state = coordinator.launch_state(dependency);
                result.prerequisites.emplace(dependency, state.revision);
                if (state.phase == Phase::failed || state.phase == Phase::cancelled || state.phase == Phase::idle) {
                    result.failure = "Required build is not ready: " + dependency;
                    if (!state.message.empty()) result.failure += " (" + state.message + ")";
                    break;
                }
                if (state.phase == Phase::pending ||
                    !publications.publication_present(dependency, state.revision, profile, platform, state.artifact))
                    result.waiting_prerequisites = true;
            }
        } catch (const std::exception& error) { result.failure = error.what(); }
        return result;
    };
    const auto observe_launch = [&](const std::string& target) {
        auto observed = observe_dependencies(target);
        // No disk polling on an unchanged, ready graph. If a rebuilt library
        // just became public before its consumer was rescheduled, observe
        // that existing saved-input change now; do not queue a native build.
        if (!observed.waiting_prerequisites && observed.failure.empty() &&
            observed.state.phase == Coordinator::LaunchState::Phase::succeeded) {
            const auto previous = published_dependency_fences.find(target);
            if (previous == published_dependency_fences.end() || previous->second != observed.prerequisites) {
                (void)request({"artifact", target});
                observed.state = coordinator.launch_state(target);
                if (observed.state.phase == Coordinator::LaunchState::Phase::succeeded)
                    published_dependency_fences.insert_or_assign(target, observed.prerequisites);
            }
        }
        return observed;
    };
    // Explicit editor builds discover the complete native dependency
    // closure, including local libraries referenced through external CBIs.
    // Keep this graph separate from ordinary semantic/background discovery.
    ShellDependencyGraph editor_build_graph(manifest, coordinator, active, profile, platform, installed_provider, true);
    const auto lsp_dependency_order = [&](const std::string& target, bool rediscover) {
        editor_build_graph.refresh(target, rediscover);
        return editor_build_graph.dependency_order(target);
    };
    const auto start_profile = [&]{
        configure_terminal();
        std::cout<<"[startup] Opening selected target "<<selected<<std::endl;
        if (!workspace_builds) {
            // Batch retains its explicit dependency closure.
            if (core::native_target_matches(core::resolve_target_triple(manifest.platforms.at(platform).triple)) &&
                manifest.platforms.at(platform).linux_link == intermediate::LinuxLinkSettings{})
                for (const auto& [name, target] : manifest.targets) if (library_target(name)) open(name);
            open(selected);
            return;
        }
        for (const auto& name : workspace_targets(manifest, selected, profile, platform, max_projects)) {
            try { open(name); }
            catch (const std::exception& error) {
                terminal.target_state(name, "failed");
                terminal.diagnostics(name, error.what());
                std::cerr << "Could not open " << name << ": " << error.what() << '\n';
            }
        }
    };
    if (!batch_operation.empty()) {
        if (batch_operation != "build" && batch_operation != "check" && batch_operation != "test")
            throw std::runtime_error("invalid batch operation");
        selected = std::string(batch_target);
        return run_shell_batch(manifest, manifest_snapshot, selected, batch_operation, profile, platform, graph,
            start_profile, request, publish, invalidate_foreign);
    }
    // Each ordinary invocation owns a private endpoint. The listener accepts
    // successive editor/control clients without replacing the workspace.
    std::optional<Listener> endpoint;
    if (enable_lsp) {
        endpoint.emplace(true);
        std::cout << "LSP endpoint: " << endpoint->endpoint() << std::endl;
    }
    std::unique_lock startup_lock(mutex);
    const auto mcp_id = enable_mcp ? std::to_string(random_id()) : std::string{};
    std::optional<Listener> mcp_listener;
    std::jthread mcp_thread;
    if (enable_mcp) {
        mcp_listener.emplace(true, mcp_id);
        std::cout << "MCP workspace: " << mcp_id << std::endl;
        mcp_thread = std::jthread([&](std::stop_token stop) {
            serve_mcp_workspace(*mcp_listener, stop, mutex, pending_editor_inputs, mcp_id, manifest, selected, profile, platform, active, coordinator, inspection);
        });
    }
    std::jthread language;
    if (endpoint) language = std::jthread([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            try {
                if (auto connection = endpoint->accept(250ms)) {
                    run_language_server(file, manifest, selected, profile, platform,
                        core::DiagnosticOptions{core::DiagnosticFormat::json}, *connection, stop, mutex, pending_editor_inputs, enable_mcp ? &inspection : nullptr, editor_cache, manifest_snapshot,
                        versions, target_opened, configuration_changed, build_progress, coordinator, active,
                        request, open, publish, artifact_destination, published_output, observe_launch, acquire_launch, release_launch,
                        publication_current, library_target, refresh_order, lsp_dependency_order, true);
                }
            } catch (const std::exception& e) {
                std::lock_guard lock(mutex);
                std::cerr << "LSP connection: " << e.what() << '\n';
            }
        }
    });
    try { start_profile(); }
    catch (...) {
        startup_lock.unlock();
        throw;
    }
    startup_lock.unlock();
    // Interactive CLI is a local host of the same coordinator used by IPC.
    // The background worker and command reader serialize all state changes.
    std::jthread background([&](std::stop_token stop) {
        std::optional<Coordinator::ActiveWork> announced_work;
        while (!stop.stop_requested()) {
            std::uint64_t observed;
            { std::lock_guard lock(wake_mutex); observed = wake_generation; }
            {
                std::lock_guard lock(mutex);
                try {
#ifdef _WIN32
                    for (auto it = console_leases.processes.begin(); it != console_leases.processes.end();) {
                        if (WaitForSingleObject(it->second, 0) != WAIT_OBJECT_0) { ++it; continue; }
                        CloseHandle(it->second);
                        publications.release(it->first);
                        it = console_leases.processes.erase(it);
                    }
#endif
                    if (pending_editor_inputs.load(std::memory_order_acquire) == 0) {
                        refresh_order();
                        auto order = WorkspaceScheduler::order(graph, coordinator, active, selected);
                        const auto publication_present = [&](const std::string& name, const Message& state) {
                            return !state.fields[5].empty() && publications.publication_present(name, state.fields[1],
                                profile, platform, from_utf8(state.fields[5]));
                        };
                        for (const auto& name : order) {
                            if (pending_editor_inputs.load(std::memory_order_acquire) != 0) break;
                            if (!active.contains(name)) continue;
                            auto& announced = active.at(name);
                            auto admission = WorkspaceScheduler::admit(name, graph, coordinator, active, request, publication_present);
                            if (admission == WorkspaceScheduler::Admission::waiting) {
                                coordinator.collect();
                                continue;
                            }
                            if (admission == WorkspaceScheduler::Admission::build) {
                                auto state = request({"status", name});
                                if (state.fields[2] == "pending" && !persistent.attempted_revision(name, state)) {
                                    try {
                                        if (auto key = receipt_key(name)) {
                                            auto destination = artifact_destination(name);
                                            persistent.restore(name, state, *key,
                                                safe_output(WorkspacePublicationCache::receipt_path(destination)),
                                                destination, profile, platform, coordinator, publications,
                                                manifest.targets.at(name).kind == backend::ArtifactKind::executable);
                                        }
                                    } catch (const std::exception&) {
                                        // Cache absence must never prevent an ordinary build.
                                    }
                                }
                                coordinator.tick(name);
                            } else if (admission == WorkspaceScheduler::Admission::editing) coordinator.tick(name);
                            else coordinator.collect();
                            auto work = coordinator.active_work();
                            if (work != announced_work) {
                                announced_work = work;
                                if (work) {
                                    const auto stage = std::string(work->check_only ? "Analyzing: " : "Building: ") +
                                        std::string(compilation_stage_name(work->stage));
                                    const auto ready = coordinator.ready_build_revisions().size();
                                    if (terminal.enabled()) {
                                        terminal.status("workspace", ready, active.size(), stage, work->target);
                                        terminal.target_state(work->target, work->check_only ? "analyzing" : "building");
                                    } else {
                                        auto& out = inline_running ? static_cast<std::ostream&>(deferred) : std::cout;
                                        out << '\n';
                                        write_progress(out, "workspace", ready, active.size(), stage, work->target);
                                        if (!inline_running) out << "crucible> " << std::flush;
                                    }
                                }
                            }
                            if (pending_editor_inputs.load(std::memory_order_acquire) != 0) break;
                            auto state = request({"status", name});
                            if (auto waiting = pending_publications.find(name); waiting != pending_publications.end() &&
                                (waiting->second.revision != state.fields[1] || waiting->second.profile != profile ||
                                 waiting->second.platform != platform || state.fields[2] != "ready" || state.fields[0] != "0"))
                                pending_publications.erase(waiting);
                            if (!coordinator.disk_build_revision(name, state.fields[1])) continue;
                            if (state.fields[2] == "ready" && (state.fields[1] != announced ||
                                (state.fields[0] == "0" && !state.fields[5].empty() && !publication_present(name, state)))) {
                                if (!state.fields[5].empty()) state = request({"artifact", name});
                                if (state.fields[2] != "ready") continue;
                                if (pending_editor_inputs.load(std::memory_order_acquire) != 0) break;
                                try {
                                    if (library_target(name) && state.fields[0] != "0") invalidate_foreign(name);
                                    if (state.fields[0] == "0" && !state.fields[5].empty() && !publication_present(name, state))
                                        publish(name, state);
                                } catch (const PublicationBusy&) {
                                    // Native compilation succeeded. Do not
                                    // destroy its exact private revision or
                                    // schedule another compilation merely to
                                    // retry publication after the lease ends.
                                    continue;
                                } catch (const std::exception& error) {
                                    pending_publications.erase(name);
                                    coordinator.publication_failed(name, error.what());
                                    state = request({"status", name});
                                }
                                announced = state.fields[1];
                                if (explicit_waits.contains(name)) continue;
                                auto& out = inline_running ? static_cast<std::ostream&>(deferred):std::cout;
                                out << '\n';
                                const bool generation_pending = coordinator.external_work_pending(name, state.fields[1]);
                                if (terminal.enabled()) {
                                    terminal.status("workspace", coordinator.ready_build_revisions().size(),
                                        active.size(), generation_pending ? "Build required" : state.fields[0] == "0" ? (state.fields[5].empty() ? "Analysis complete" : "Settled") : "Failed", name);
                                } else write_progress(out, "workspace", coordinator.ready_build_revisions().size(), active.size(),
                                    state.fields[0] == "0" ? (state.fields[5].empty() ? "Analysis complete" : "Settled") : "Failed", name);
                                out<<"["<<name<<"] "
                                   <<(generation_pending && terminal.enabled() ? "Build required" : state.fields[0] == "0" ?
                                       (state.fields[5].empty() ? (terminal.enabled() ? "Analysis succeeded (not built)" : "Check succeeded") :
                                        "Build succeeded") :
                                       terminal.enabled() && !automatic_builds && state.fields[5].empty() ? "Analysis failed" : "Build failed") << "\n";
                                if (!state.fields[4].empty())out<<state.fields[4] << '\n';
                                if (!state.fields[3].empty())out<<state.fields[3] << '\n';
                                if (!inline_running && !terminal.enabled())out<<"crucible> "<<std::flush;
                            }
                        }
                        if (build_progress && pending_editor_inputs.load(std::memory_order_acquire) == 0) build_progress();
                    }
                } catch (const std::exception& e) { (inline_running ? static_cast<std::ostream&>(deferred):std::cerr) << "\nbackground validation: "<<e.what() << '\n'; }
            }
            std::unique_lock lock(wake_mutex);
            background_wake.wait_for(lock, 50ms, [&] {
                return stop.stop_requested() || wake_generation != observed;
            });
        }
    });
    if (interactive_started) { *interactive_started = true; }
    for (;;) {
        if (!terminal.enabled()) {std::lock_guard lock(mutex); std::cout<<"crucible> "<<std::flush;}
        std::string line; if (!terminal.read(line))break;
        std::istringstream input(line);
        std::string command, target, extra; input>>command>>target>>extra;
        if (command.empty())continue;
        if (command == "exit" || command == "quit")break;
        std::filesystem::path run_path;
        std::string run_lease;
        PrivateCheckImage check_image, selection_receipt;
        bool inline_run = false, test_run = false, library_test_run = false, explicit_test_run = false;
        bool static_test_run = false;
        std::optional<TestVerdictCache::Plan> selection_plan;
        std::string selection_mask, check_revision;
        std::filesystem::path check_compiler_artifact;
        std::string check_artifact_digest;
        std::vector<std::string> reused_names;
        std::optional<std::vector<std::string>> test_progress_names;
        usize executed_tests{};
        // Hold the workspace revision/publication fence through successful
        // process creation, not while waiting for the test process.
        std::unique_lock<std::mutex> check_launch_lock;
        if (command == "run" && target == "--tests") { inline_run = true; test_run = true; target = extra; extra.clear(); }
        if (command == "run"&&target == "--inline") { inline_run = true; target = extra; extra.clear(); }
#ifndef _WIN32
        inline_run = true;
#endif
        {
            std::unique_lock lock(mutex);
            try {
                if (!extra.empty())throw std::runtime_error("expected a command and optional target name");
                if (command == "help") {
                    if (target.empty() && terminal.set_mode("help")) continue;
                    if (terminal.enabled()) terminal.set_mode("log");
                    help(target); continue;
                }
                if (command == "copy") {
                    if (!terminal.copy(target.empty() ? "diagnostics" : target))
                        throw std::runtime_error("copy requires the interactive terminal; choose diagnostics or log");
                    continue;
                }
                if (command == "view") {
                    if (!terminal.set_mode(target.empty() ? "workspace" : target))
                        throw std::runtime_error("view requires the interactive terminal; choose workspace or help");
                    continue;
                }
                if (command == "sync") { std::cout << "[crucible] synchronized\n"; continue; }
                if (command == "profile") {
                    if (target.empty() || target == "list") { for (const auto& [name, opt]:manifest.profiles)std::cout<<name<<" "<<opt<<(name == profile ? " [active]":"") << '\n'; continue; }
                    if (!manifest.profiles.contains(target))throw std::runtime_error("unknown profile: "+target);
                    if (target == profile)continue;
                    for (const auto& [name, announced]:active) { auto state = request({"status", name}); request({"close", name, state.fields[1]}); }
                    active.clear(); explicit_waits.clear(); profile = target; start_profile(); announce_configuration(); continue;
                }
                if (command == "platform") {
                    if (target.empty() || target == "list") { for (const auto& [name, settings]:manifest.platforms)std::cout<<name<<" "<<settings.triple<<(name == platform ? " [active]":"") << '\n'; continue; }
                    if (target == platform)continue;
                    // Validate and resolve the new platform before closing current sessions.
                    auto candidate = manifest; select_platform(candidate, target);
                    for (const auto& [name, announced]:active) { auto state = request({"status", name}); request({"close", name, state.fields[1]}); }
                    active.clear(); explicit_waits.clear(); manifest = std::move(candidate); platform = target; start_profile(); announce_configuration(); continue;
                }
                if (command == "info") {
                    if (terminal.enabled()) terminal.set_mode("log");
                    std::cout << manifest.name << ' ' << manifest.version << '\n' << manifest.description
                        << "\nManifest: " << path_text(manifest.file) << "\nTarget: " << selected
                        << "\nProfile: " << profile << "\nPlatform: " << platform
                        << "\nNative mode: " << (incremental_native ? "incremental (--incremental-native)" : "whole-program")
                        << "\nOutput: " << path_text(build_root()) << '\n';
                    continue;
                }
                if (command == "list" || ((command == "run" || command == "build" || command == "check" || command == "test") && target == "list")) {
                    list(command == "run", command == "test"); continue;
                }
                if (command == "target") {
                    if (target.empty() || target == "list") {
                        for (const auto& [name, definition] : manifest.targets)
                            std::cout << name << (name == selected ? " [active]" : "") << '\n';
                        continue;
                    }
                    open(target); selected = target; announce_configuration(); continue;
                }
                if (target.empty())target = selected;
                if (command == "open") { open(target); continue; }
                if (command == "close" || command == "cancel") {
                    if (manifest.targets.contains(target) && library_target(target))
                        throw std::runtime_error("library targets remain active for the current profile");
                    if (!active.contains(target))throw std::runtime_error("target is not active");
                    auto status = request({"status", target});
                    auto result = request({command, target, status.fields[1]});
                    print(result);
                    if (command == "close")active.erase(target);
                    explicit_waits.erase(target);
                    continue;
                }
                if (command != "test-evidence"&&command != "proofs"&&command != "status"&&command != "stats"&&command != "check"&&command != "test"&&command != "build"&&command != "run"&&command != "await-build"&&command != "await-check")
                    throw std::runtime_error("unknown command; type help");
                if (command == "test-evidence") {
                    if (!active.contains(target)) { std::cout << "No test evidence for " << target << '\n'; continue; }
                    const auto state=request({"status",target});
                    auto report=request({"test-evidence",target,state.fields[1]});
                    if (report.fields[0]!="0") std::cout << "No current compiled test evidence. Build the target first.\n";
                    else {
                        auto evidence = nlohmann::json::parse(report.fields[4]);
                        const auto found = runtime_verdicts.find(target);
                        if (found != runtime_verdicts.end() && found->second.revision == state.fields[1] &&
                            found->second.profile == profile && found->second.platform == platform &&
                            !state.fields[5].empty() && found->second.compiler_artifact == from_utf8(state.fields[5]) &&
                            PersistentBuilds::matches_product(found->second.compiler_artifact, found->second.artifact_digest)) {
                            const auto& verdict = found->second;
                            evidence["runtimeVerdict"] = verdict.passed ? "passed" : "failed";
                            if (verdict.executed) evidence["executed"] = *verdict.executed;
                            evidence["reused"] = verdict.reused;
                        } else evidence["runtimeVerdict"] = "not-run";
                        std::cout << evidence.dump() << '\n';
                    }
                    continue;
                }
                if (command == "proofs") {
                    if (!active.contains(target)) { std::cout << "No proof analysis for " << target << '\n'; continue; }
                    const auto state = request({"status",target});
                    auto report = coordinator.state_proofs(target,state.fields[1]);
                    if (report.empty()) std::cout << "No current proof report; build/check the target with state proofs enabled (the default).\n";
                    else std::cout << report << '\n';
                    continue;
                }
                if (command == "stats") {
                    if (terminal.enabled()) terminal.set_mode("log");
                    if (!active.contains(target)) { std::cout << "No compilation performed for " << target << '\n'; continue; }
                    std::cout << request({"stats", target}).fields[7] << std::flush;
                    continue;
                }
                // Ordinary Run waits for the captured active build only.
                // It never opens a closed target or queues/publishes a build.
                if (command == "run") {
                    if (!manifest.targets.contains(target) ||
                        manifest.targets.at(target).kind != backend::ArtifactKind::executable)
                        throw std::runtime_error(test_run ? "use test to run library tests" : "run requires an executable target");
                    if (test_run && !tests_enabled(manifest, profile, backend::ArtifactKind::executable))
                        throw std::runtime_error("test execution requires tests: true in the profile");
                    if (!core::native_target_matches(core::resolve_target_triple(manifest.platforms.at(platform).triple)))
                        throw std::runtime_error("cross-target execution is not supported");
                    const auto launch_profile = profile, launch_platform = platform;
                    auto observation = observe_launch(target);
                    const auto prerequisites = observation.prerequisites;
                    auto revision = observation.state.revision;
                    bool waiting_prerequisites = observation.waiting_prerequisites;
                    const auto deadline = Clock::now() + 5min;
                    for (;;) {
                        observation = observe_launch(target);
                        const auto& state = observation.state;
                        using Phase = Coordinator::LaunchState::Phase;
                        if (profile != launch_profile || platform != launch_platform ||
                            observation.prerequisites != prerequisites || state.phase == Phase::cancelled)
                            throw std::runtime_error("Run build superseded or cancelled");
                        if (!observation.failure.empty()) throw std::runtime_error(observation.failure);
                        if (!observation.waiting_prerequisites) {
                            if (waiting_prerequisites) { revision = state.revision; waiting_prerequisites = false; }
                            if (state.revision != revision) throw std::runtime_error("Run build superseded or cancelled");
                            if (state.phase == Phase::failed)
                                throw std::runtime_error(state.message.empty() ? "Run build failed" : state.message);
                            if (state.phase == Phase::idle)
                                throw std::runtime_error("no ready executable; build the target first");
                            if (state.phase == Phase::succeeded) {
                                auto image = acquire_launch(target, revision, state.artifact);
                                if (!image.executable.empty()) {
                                    run_path = std::move(image.executable);
                                    run_lease = std::move(image.lease);
                                    break;
                                }
                            }
                        }
                        if (Clock::now() >= deadline) throw std::runtime_error("Run build did not settle or publish");
                        lock.unlock();
                        std::this_thread::sleep_for(10ms);
                        lock.lock();
                    }
                } else {
                if (command == "test") {
                    if (!manifest.targets.contains(target)) throw std::runtime_error("unknown target: "+target);
                    if (!tests_enabled(manifest, profile, manifest.targets.at(target).kind))
                        throw std::runtime_error("test execution requires an executable or library target and tests: true in the profile");
                    if (!core::native_target_matches(core::resolve_target_triple(manifest.platforms.at(platform).triple)))
                        throw std::runtime_error("cross-target execution is not supported");
                }
                open(target);
                if (command == "build" || command == "await-build") {
                    if (terminal.enabled()) terminal.clear_completed_test_status();
                    // Explicit Build selects the current editing snapshot and
                    // its strict native dependency graph.
                    auto prepared = prepare_shell_target(manifest, manifest_snapshot, target, "build", editor_build_graph,
                        request, publish, invalidate_foreign, explicit_publication_current, report_progress);
                    if (terminal.enabled()) terminal.operation_duration("build", target, prepared.elapsed);
                    if (prepared.status == 0) active.at(target) = prepared.revision;
                    continue;
                }
                if (command == "check") {
                    if (terminal.enabled()) terminal.clear_completed_test_status();
                    auto prepared = prepare_shell_target(manifest, manifest_snapshot, target, "check", editor_build_graph,
                        request, publish, invalidate_foreign, explicit_publication_current, report_progress);
                    if (terminal.enabled()) terminal.operation_duration("check", target, prepared.elapsed);
                    continue;
                }
                if (command == "test") {
                    explicit_test_run = test_run = inline_run = true;
                    runtime_verdicts.erase(target);
                    static_test_run = manifest.targets.at(target).kind == backend::ArtifactKind::static_library;
                    library_test_run = static_test_run || manifest.targets.at(target).kind == backend::ArtifactKind::shared_library;
                    // Explicit test preparation needs the transitive CBI
                    // dependency discovery of a batch operation, including
                    // an external descriptor consuming a local target.
                    auto prepared = prepare_shell_target(manifest, manifest_snapshot, target, "build", editor_build_graph,
                        request, publish, invalidate_foreign, explicit_publication_current, report_progress);
                    if (prepared.status != 0) {
                        test_verdict_caches.erase(target);
                        std::cout << "[crucible] Tests not run: target preparation failed\n";
                        continue;
                    }
                    // Refresh the selected artifact after the prerequisite
                    // revision fence and before allowing the test process to
                    // acquire the published image.
                    auto current = request({"artifact", target});
                    if (current.fields[2] != "ready" || current.fields[0] != "0" ||
                        current.fields[1] != prepared.revision || current.fields[5].empty() ||
                        prepared.artifact.empty())
                        throw std::runtime_error("target inputs changed during check preparation");
                    if (static_test_run) {
                        auto image = request({"static-test-image", target, current.fields[1]});
                        if (image.fields[0] != "0" || image.fields[5].empty())
                            throw std::runtime_error("could not link transient static test image");
                        check_image.path = from_utf8(image.fields[5]);
                        check_image.directory = check_image.path.parent_path();
                    } else if (library_test_run) {
                        // The child will load the library after process creation.
                        // Preserve these exact image bytes under a private path
                        // in the same directory, retaining native dependency search.
                        const auto selected_image = from_utf8(current.fields[5]);
                        for (int attempt = 0; attempt < 20; ++attempt) {
                            auto candidate = prepared.artifact;
                            candidate += ".check-" + std::to_string(random_id());
                            candidate += prepared.artifact.extension();
                            candidate = safe_output(candidate);
                            std::error_code error;
                            if (std::filesystem::copy_file(selected_image, candidate, error)) {
                                check_image.path = std::move(candidate);
                                break;
                            }
                            if (error != std::errc::file_exists)
                                throw std::filesystem::filesystem_error("could not capture shared test image", selected_image, candidate, error);
                        }
                        if (check_image.path.empty()) throw std::runtime_error("could not reserve private shared test image");
                    }
                    if (!manifest_snapshot || capture_manifest(manifest) != manifest_snapshot)
                        throw std::runtime_error("manifest changed during check preparation");
                    active.at(target) = current.fields[1];
                    check_revision = current.fields[1];
                    check_compiler_artifact = from_utf8(current.fields[5]);
                    // Obtain the ordered registrations from this exact
                    // compiled generation, never a previous proof report.
                    std::vector<TestEvidence> evidence;
                    bool selective = false;
                    std::string compiled_digest;
                    try {
                        auto report = request({"test-evidence",target,check_revision});
                        if (report.fields[0] == "0" && report.fields[1] == check_revision) {
                            auto payload = nlohmann::json::parse(report.fields[4]);
                            selective = payload.at("selectiveRunner").get<bool>();
                            compiled_digest = payload.at("artifactDigest").get<std::string>();
                            for (const auto& test : payload.at("tests")) {
                                evidence.push_back({test.at("identity").get<std::string>(),
                                    test.at("name").get<std::string>(), test.at("dependencyDigest").get<std::string>(),
                                    test.at("unavailableReason").get<std::string>(), test.at("dependencies").get<std::vector<std::string>>(),
                                    test.at("reusable").get<bool>()});
                                selective &= evidence.back().reusable;
                            }
                            test_progress_names.emplace();
                            for (const auto& test : evidence) test_progress_names->push_back(test.name);
                        }
                    } catch (const std::exception&) {
                        selective = false;
                        evidence.clear();
                        test_progress_names.reset();
                    }
                    if (!coordinator.explicit_build_current(target, check_revision)) {
                        test_verdict_caches.erase(target);
                        throw std::runtime_error("target inputs changed while capturing test evidence");
                    }
                    check_artifact_digest = PersistentBuilds::product_fingerprint(check_compiler_artifact).value_or("");
                    executed_tests = evidence.size();
                    if (library_test_run) run_path = check_image.path;
                    else {
                        auto image = acquire_launch(target, current.fields[1], from_utf8(current.fields[5]));
                        if (image.executable.empty()) throw std::runtime_error("no exact test executable");
                        try {
                            if (!check_artifact_digest.empty() && !PersistentBuilds::matches_product(image.executable, check_artifact_digest))
                                throw std::runtime_error("test image differs from the exact compiled generation");
                            if (selective && !evidence.empty() && evidence.size() <= max_selective_tests) {
                                if (check_artifact_digest.empty() || check_artifact_digest != compiled_digest)
                                    throw std::runtime_error("test image differs from the exact compiled generation");
                                if (const auto context = test_selection_context()) {
                                    const auto execution_context = PersistentBuilds::configuration_key(
                                        "crucible-test-selection-v1", *manifest_snapshot, profile, platform, target, *context);
                                    auto plan = test_verdict_caches[target].select(evidence, check_artifact_digest, execution_context);
                                    if (plan.valid) {
                                        // Launch a private copy owned by the shell, so
                                        // a concurrent public artifact replacement cannot
                                        // change the program after the verified snapshot.
                                        for (int attempt = 0; attempt < 20; ++attempt) {
                                            auto candidate = scratch.path / ("selection-" + std::to_string(random_id()));
                                            candidate += image.executable.extension();
                                            std::error_code error;
                                            if (std::filesystem::copy_file(image.executable, candidate, error)) {
                                                check_image.path = std::move(candidate);
                                                break;
                                            }
                                            if (error != std::errc::file_exists)
                                                throw std::filesystem::filesystem_error("could not capture selective test image", image.executable, candidate, error);
                                        }
                                        if (check_image.path.empty() || !PersistentBuilds::matches_product(check_image.path, compiled_digest))
                                            throw std::runtime_error("could not capture exact selective test image");
                                        selection_receipt.path = check_image.path;
                                        selection_receipt.path += ".receipt";
                                        if (std::filesystem::exists(selection_receipt.path)) {
                                            selection_receipt.path.clear();
                                            throw std::runtime_error("could not reserve selective test receipt");
                                        }
                                        const std::set<std::string> reused(plan.reused.begin(), plan.reused.end());
                                        for (const auto& test : evidence) {
                                            const bool reuse = reused.contains(test.identity);
                                            selection_mask += reuse ? '0' : '1';
                                            if (reuse) reused_names.push_back(test.name);
                                        }
                                        executed_tests = plan.run.size();
                                        selection_plan.emplace(std::move(plan));
                                    } else std::cout << "[crucible] Selective evidence identity unavailable; running all tests\n";
                                } else {
#ifdef _WIN32
                                    std::cout << "[crucible] Unreadable environment or unsupported Windows compatibility layer; running all tests without verdict reuse\n";
#else
                                    std::cout << "[crucible] Native loader interposition environment is unsupported; running all tests without verdict reuse\n";
#endif
                                }
                            }
                            run_path = selection_plan ? check_image.path : image.executable;
                        } catch (...) {
                            publications.release(image.lease);
                            test_verdict_caches.erase(target);
                            throw;
                        }
                        run_lease = std::move(image.lease);
                    }
                    if (!selection_plan) test_verdict_caches.erase(target);
                    check_launch_lock = std::move(lock);
                } else {
                    const bool user_check = command == "check";
                    // Static checks never prepare, link or launch tests.
                    // The automated runner owns reporting for explicitly awaited targets.
                    // Background validation still publishes artifacts and reports dependencies.
                    if (command == "await-build" || command == "await-check") {
                        explicit_waits.insert(target);
                        command = command == "await-build" ? "build" : "check";
                    }
                    const auto operation = command == "check" ? "queue-check" : command;
                    auto result = request({operation, target});
                    if (explicit_waits.contains(target) && result.fields[2] == "cancelled") explicit_waits.erase(target);
                    if (explicit_waits.contains(target) && result.fields[2] == "ready") {
                        active.at(target) = result.fields[1];
                        explicit_waits.erase(target);
                    }
                    if (user_check && result.fields[2] == "ready") {
                        std::cout << (result.fields[0] == "0" ? "Check succeeded" : "Check failed") << '\n';
                        if (!result.fields[4].empty()) std::cout << result.fields[4] << '\n';
                        if (!result.fields[3].empty()) std::cout << result.fields[3] << '\n';
                        std::cout << std::flush;
                    } else print(result, command == "stats");
                }
                }
            } catch (const PublicationBusy& e) { std::cout << "Build compiled; publication pending: " << e.what() << '\n'; }
              catch (const std::exception& e) { std::cerr<<"Crucible: "<<e.what() << '\n'; }
        }
        if (!run_path.empty()) {
#ifdef _WIN32
            if (!inline_run) {
                try {
                    auto process = static_cast<HANDLE>(launch_console(run_path));
                    std::lock_guard lock(mutex);
                    console_leases.processes.emplace(run_lease, process);
                } catch (const std::exception& e) {
                    std::lock_guard lock(mutex);
                    publications.release(run_lease); // process creation failed
                    std::cerr<<e.what() << '\n';
                }
                continue;
            }
#endif
            std::unique_lock<std::mutex> run_lock(mutex, std::defer_lock);
            if (check_launch_lock.owns_lock()) run_lock = std::move(check_launch_lock);
            else run_lock.lock();
            inline_running = true;
            if (explicit_test_run) {
                // Preserve the alternate screen and the test log. Only a
                // direct application Run hands its console to the child.
                terminal.set_mode("log");
                terminal.status("test", 0, 0, "Running tests", target);
            } else terminal.suspend();
            std::optional<TestProgress> progress;
            if (explicit_test_run) progress.emplace(std::cout,target,terminal.enabled(),
                [&](const TestProgressSnapshot& state) {
                    terminal.test_status({state.target, state.current, state.completed, state.total,
                        state.passed, state.failed, state.reused, state.blocked, state.elapsed,
                        state.last, state.finished, state.totals_known, state.successful});
                },std::move(test_progress_names),selection_mask);
            const ProcessOutput output = explicit_test_run ? ProcessOutput([&](std::string_view bytes) {
                progress->write(bytes);
            }) : ProcessOutput{};
            std::cout << "\n--- " << (explicit_test_run ? "Testing " : "Running ") << target << " ---\n" << std::flush;
            std::function<void()> started;
            if (explicit_test_run) started = [&] { run_lock.unlock(); };
            else run_lock.unlock();
            const auto finish = [&] { if (!run_lock.owns_lock()) run_lock.lock(); };
            try {
                bool sealed_completion = false;
                auto code = selection_plan ? execute_test_selection(run_path, selection_mask, selection_receipt.path, started, output) :
                    library_test_run ? execute_library_tests(run_path, std::filesystem::absolute(file).parent_path(), started, output) :
                    test_run ? execute_tests(run_path, started, output) : execute(run_path);
                finish();
                if (selection_plan) {
                    const auto launched = PersistentBuilds::product_fingerprint(run_path);
                    const auto context = test_selection_context();
                    const auto fingerprint = context ? PersistentBuilds::configuration_key(
                        "crucible-test-selection-v1", *manifest_snapshot, profile, platform, target, *context) : std::string{};
                    std::map<std::string,bool> verdicts;
                    // The generated private runner emits the completion code
                    // only after every selected call returns, in a closed
                    // proof domain incapable of terminating the process or
                    // emitting an independent result. Never parse PASS text.
                    const auto expected_receipt = std::string(test_selection_receipt_header) + selection_mask + test_selection_receipt_footer;
                    const auto actual_receipt = read_disk(selection_receipt.path, expected_receipt.size());
                    const bool completed = code == test_selection_completed && actual_receipt && *actual_receipt == expected_receipt;
                    if (completed) for (const auto& id : selection_plan->run) verdicts.emplace(id,true);
                    const auto recorded = launched && test_verdict_caches[target].record(
                        *selection_plan, *launched, fingerprint, verdicts, completed);
                    if (recorded) {
                        sealed_completion = true;
                        code = 0;
                    } else {
                        test_verdict_caches.erase(target);
                        reused_names.clear();
                        if (code == 0 || code == test_selection_completed) code = 2;
                        std::cerr << "[crucible] Selective test completion could not be established\n";
                    }
                }
                if (explicit_test_run && !check_artifact_digest.empty()) runtime_verdicts.insert_or_assign(target, RuntimeVerdict{
                    check_revision, profile, platform, check_compiler_artifact, check_artifact_digest, code == 0,
                    sealed_completion ? std::optional<usize>(executed_tests) : std::nullopt, reused_names.size()});
                if (!run_lease.empty()) publications.release(run_lease);
                if (explicit_test_run) progress->finish(code == 0,sealed_completion,reused_names);
                else terminal.resume();
                std::cout << "\n\n----------------------------------------\n[crucible] Process exited with code " << code << "\n";
                if (explicit_test_run) std::cout << "[crucible] " << (code == 0 ? "Test passed" : "Test failed") << "\n";
                std::cout << '\n';
            } catch (const std::exception& e) {
                finish();
                if (explicit_test_run) { runtime_verdicts.erase(target); test_verdict_caches.erase(target); }
                if (!run_lease.empty()) publications.release(run_lease);
                if (explicit_test_run) progress->finish(false);
                else terminal.resume();
                std::cerr << "\n[crucible] " << e.what() << '\n';
            }
            inline_running = false;
            std::cout << deferred.str();
            deferred.str("");
            deferred.clear();
        }
    }
    mcp_thread.request_stop();
    language.request_stop();
    background.request_stop(); wake_background(); background.join();
    if (language.joinable()) language.join();
    return 0;
}

} // namespace driver::daemon
