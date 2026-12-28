#include "driver/daemon/detail.hpp"
#include "core/native_target.hpp"
#include "driver/daemon/runtime.hpp"
#include "driver/daemon/lsp/session.hpp"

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
void publish_artifact(const std::filesystem::path& source, const std::filesystem::path& destination) {
    std::filesystem::create_directories(destination.parent_path());
    // Publishing an unchanged interface must not invalidate its consumers.
    if (std::filesystem::is_regular_file(destination) &&
        std::filesystem::file_size(source) == std::filesystem::file_size(destination)) {
        std::ifstream a(source, std::ios::binary), b(destination, std::ios::binary);
        if (a && b && std::equal(std::istreambuf_iterator<char>(a), std::istreambuf_iterator<char>(),
                                std::istreambuf_iterator<char>(b), std::istreambuf_iterator<char>())) return;
    }
    auto temp = destination;
    temp += ".tmp-"+std::to_string(random_id());
    try {
        std::filesystem::copy_file(source, temp);
#ifdef _WIN32
        if (!MoveFileExW(temp.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("could not publish build output (it may be in use)");
#else
        std::filesystem::rename(temp, destination);
#endif
    } catch (...) { std::error_code ec; std::filesystem::remove(temp, ec); throw; }
}
} // namespace

int shell(const std::filesystem::path& file, ArtifactEmitter emitter, const std::filesystem::path& installed_provider,
          std::string_view batch_operation, std::string_view batch_target) {
    auto manifest = read_manifest(file);
    auto manifest_snapshot = capture_manifest(manifest);
    std::string selected = manifest.default_target, profile = manifest.default_profile, platform = manifest.default_platform;
    bool trusted_frontends = false;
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
    core::DiagnosticOptions options;
#ifdef _WIN32
    DWORD mode{};
    auto output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (GetConsoleMode(output, &mode) && SetConsoleMode(output, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING))
        options.color_depth = core::DiagnosticColorDepth::ansi16;
#else
    if (isatty(STDOUT_FILENO))options.color_depth = core::DiagnosticColorDepth::ansi16;
#endif
    std::mutex wake_mutex;
    std::condition_variable background_wake;
    std::uint64_t wake_generation{};
    const auto wake_background = [&] {
        { std::lock_guard lock(wake_mutex); ++wake_generation; }
        background_wake.notify_one();
    };
    Coordinator coordinator(emitter, scratch.path, installed_provider, options, wake_background);
    std::mutex mutex;
    std::atomic_uint pending_editor_inputs{};
    bool inline_running = false;
    std::ostringstream deferred;
    std::map<std::string, std::string> active; // last announced ready revision
    std::set<std::string> explicit_waits; // automated commands own their terminal report
    std::map<std::string, std::map<std::filesystem::path, std::uint64_t>> versions;
    std::function<void(const std::string&)> target_opened;
    std::function<void()> configuration_changed;
    std::function<void()> build_progress;
    const auto announce_configuration = [&] { if (configuration_changed) configuration_changed(); };
    const auto tests_enabled = [&](backend::ArtifactKind kind) {
        return (kind == backend::ArtifactKind::executable || kind == backend::ArtifactKind::shared_library) &&
            manifest.profile_tests.contains(profile) && manifest.profile_tests.at(profile);
    };
    const auto request = [&](std::vector<std::string> fields) {
        const auto command = fields.front();
        auto reply = coordinator.handle({random_id(), std::move(fields)});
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
        for (const auto& [extension, compiler]:manifest.frontends) { fields.push_back("--frontend"); fields.push_back(extension); fields.push_back(compiler); }
        if (trusted_frontends)fields.push_back("--trusted-frontends");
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
        if ((target.kind == backend::ArtifactKind::executable || target.kind == backend::ArtifactKind::shared_library) && manifest.profile_tests.contains(profile)) {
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
    const auto list = [&](bool executable_only) {
        for (const auto& [name, target]:manifest.targets) {
            if (executable_only && target.kind != backend::ArtifactKind::executable)continue;
            std::cout<<name<<"  "<<artifact_kind_name(target.kind) << "  "<<path_text(target.entry)
                << (name == manifest.default_target ? "  [default]":"") << '\n';
        }
    };
    const auto publish = [&](const std::string& target, const Message& result)->std::filesystem::path{
        if (result.fields[0] != "0" || result.fields[5].empty())return {};
        auto source = from_utf8(result.fields[5]);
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
        publish_artifact(source, safe_output(destination));
        std::vector<std::filesystem::path> companions;
        for (const auto& entry:std::filesystem::directory_iterator(source.parent_path()))
            if (entry.is_regular_file() && entry.path() != source)companions.push_back(entry.path());
        std::stable_sort(companions.begin(), companions.end(), [](const auto& a, const auto& b) {
            return (a.extension() == ".cbi")<(b.extension() == ".cbi");
        });
        for (const auto& companion:companions)publish_artifact(companion, safe_output(destination.parent_path() / companion.filename()));
        return destination;
    };
    const auto help = []{
        std::cout<<"list | run list | info | status [target] | stats [target] | check [target] | build [target] | run [--inline | --tests] [target]\n"
                   "open <target> | close <target> | cancel [target] | target [name] | profile [name] | platform [name] | trust frontends | help | exit\n";
    };
    std::cout<<"Crucible — "<<manifest.name<<" "<<manifest.version<<"\n";
    if (!manifest.description.empty())std::cout<<manifest.description<<"\n";
    const auto library_target = [&](const std::string& name) { auto kind = manifest.targets.at(name).kind; return frontend::library::is_library(kind) || kind == backend::ArtifactKind::library_interface; };
    const auto source_contract = [&](const std::string& name) {
        const auto& definition = manifest.targets.at(name);
        return definition.kind == backend::ArtifactKind::library_interface &&
            definition.foreign_link.empty();
    };
    const auto invalidate_foreign = [&](const std::string& name) {
        if (!library_target(name))return;
        auto destination = build_root() / (target_name(name) + ".cbi");
        if (std::filesystem::weakly_canonical(destination) == manifest.targets.at(name).entry)throw std::runtime_error("interface output would overwrite target entry");
        std::filesystem::remove(safe_output(destination));
    };
    std::vector<std::string> library_order;
    std::map<std::string, std::vector<std::string>> edges;
    std::map<std::string, std::string> graph_revisions;
    std::map<std::string, std::string> graph_errors;
    std::map<std::string, std::string> batch_discovery_errors;
    const auto refresh_order = [&]{
        bool order_dirty = false;
        for (auto it = edges.begin(); it != edges.end();) {
            if (!active.contains(it->first)) { graph_revisions.erase(it->first); it = edges.erase(it); order_dirty = true; }
            else ++it;
        }
        frontend::library::Search search;
        for (const auto& [name, target]:manifest.targets)if (library_target(name))search.project_libraries.emplace(target_name(name), build_root());
        search.configured_providers = manifest.platforms.at(platform).providers;
        search.configured_providers.insert(search.configured_providers.end(), manifest.providers.begin(), manifest.providers.end());
        if (!installed_provider.empty())search.providers.push_back(installed_provider);
        for (const auto& [name, announced] : active) {
            const auto& target = manifest.targets.at(name);
            const auto revision = request({"status", name}).fields[1];
            if (graph_revisions[name] == revision) continue;
            auto read = [&](const std::filesystem::path& path) {
                return coordinator.read_input(name, frontend::SourceFileTable::canonicalize(path));
            };
            order_dirty = true;
            auto& dependencies = edges[name];
            auto previous = dependencies;
            dependencies.clear();
            batch_discovery_errors.erase(name);
            for (const auto& link : target.link_targets) if (library_target(link)) dependencies.push_back(link);
            if (!core::native_target_matches(core::resolve_target_triple(manifest.platforms.at(platform).triple)) ||
                manifest.platforms.at(platform).linux_link != intermediate::LinuxLinkSettings{}) {
                // Cross object emission does not consume any CBI or native
                // link output. Its own session diagnoses unsupported imports.
                // Do not probe a host provider or queue host-library builds.
                dependencies.clear();
                graph_revisions[name] = revision;
                order_dirty |= dependencies != previous;
                continue;
            }
            try {
                IdentifierTable identifiers;
                auto defines = frontend::native_defines();
                const auto& extra = manifest.platforms.at(platform).defines; defines.insert(extra.begin(), extra.end());
                const auto& types = manifest.platforms.at(platform).types; defines.insert(types.begin(), types.end());
                frontend::select_test_build(defines, tests_enabled(target.kind));
                search.defines = defines;
                search.current_library = library_target(name) ? target_name(name) : std::string{};
                frontend::SourceFileTable files{identifiers, read, manifest.frontends, std::move(defines)}; core::Diagnostics diagnostics;
                if (!files.source_exists(target.entry)) { graph_revisions[name] = revision; order_dirty |= dependencies != previous; continue; }
                auto entry = files.load(target.entry);
                auto selected_sources = target.sources;
                const auto& platform_sources = manifest.platforms.at(platform).sources;
                selected_sources.insert(selected_sources.end(), platform_sources.begin(), platform_sources.end());
                for (const auto& path:selected_sources) {
                    if (path.extension() == ".cb"&&files.source_exists(path))files.load(path);
                    else if (std::filesystem::is_directory(path))for (auto it = std::filesystem::recursive_directory_iterator(path); it != std::filesystem::recursive_directory_iterator(); ++it) {
                        if (it->is_directory() && (it->is_symlink() || it->path().filename().string().starts_with('.'))) { it.disable_recursion_pending(); continue; }
                        if (it->is_regular_file() && !it->is_symlink() && it->path().extension() == ".cb")files.load(it->path());
                    }
                }
                frontend::register_source_closure(files, entry, target.source_paths, diagnostics);
                search.library_paths = target.library_paths;
                frontend::library::discover_sources(search, read, files, entry, target.source_paths, diagnostics);
                const auto append_dependency = [&](const std::string& library) {
                    for (const auto& [id, definition] : manifest.targets)
                        if (id != name && library_target(id) && target_name(id) == library) dependencies.push_back(id);
                };
                for (const auto& library : files.library_dependencies()) append_dependency(library);
                if (!batch_operation.empty()) {
                    auto local = frontend::library::discover_project_dependencies(search, read, files.library_dependencies());
                    if (local) for (const auto& library : *local) append_dependency(library);
                    else batch_discovery_errors[name] = local.error().message();
                }
                std::sort(dependencies.begin(), dependencies.end());
                dependencies.erase(std::unique(dependencies.begin(), dependencies.end()), dependencies.end());
            } catch (const std::exception&) {
                // Incomplete/invalid source can still be compiled to produce a
                // diagnostic. Preserve previously known prerequisites until it recovers.
                dependencies.insert(dependencies.end(), previous.begin(), previous.end());
                std::sort(dependencies.begin(), dependencies.end());
                dependencies.erase(std::unique(dependencies.begin(), dependencies.end()), dependencies.end());
            }
            graph_revisions[name] = revision;
            order_dirty |= dependencies != previous;
        }
        if (!order_dirty) return;
        std::vector<std::string> sorted;
        std::set<std::string> emitted;
        std::map<std::string, std::string> errors;
        const auto add_target = [&](const std::string& root) {
            std::set<std::string> visiting, visited;
            std::vector<std::string> closure;
            auto visit = [&](auto&& self, const std::string& name) -> void {
                if (!active.contains(name) || visited.contains(name)) return;
                if (auto error = batch_discovery_errors.find(name); error != batch_discovery_errors.end())
                    throw std::runtime_error(error->second);
                if (!visiting.insert(name).second)
                    throw std::runtime_error("local native library dependency cycle involving " + name);
                std::set<std::string> contracts;
                auto prerequisite = [&](auto&& recurse, const std::string& dependency) -> void {
                    // A source-only contract does not need its own CBI, but
                    // native dependencies reached through it still do.
                    if (dependency == name) return;
                    if (auto error = batch_discovery_errors.find(dependency); error != batch_discovery_errors.end())
                        throw std::runtime_error(error->second);
                    if (source_contract(dependency)) {
                        if (!contracts.insert(dependency).second) return;
                        for (const auto& nested : edges.at(dependency)) recurse(recurse, nested);
                    } else self(self, dependency);
                };
                for (const auto& dependency : edges.at(name)) prerequisite(prerequisite, dependency);
                visiting.erase(name); visited.insert(name); closure.push_back(name);
            };
            try {
                visit(visit, root);
                for (const auto& name : closure) if (emitted.insert(name).second) sorted.push_back(name);
            } catch (const std::exception& e) { errors[root] = e.what(); }
        };
        for (const auto& [name, dependencies] : edges) if (library_target(name)) add_target(name);
        for (const auto& [name, dependencies] : edges) if (!library_target(name)) add_target(name);
        for (const auto& [name, error] : errors)
            if (!graph_errors.contains(name) || graph_errors.at(name) != error) std::cerr << error << '\n';
        graph_errors = std::move(errors);
        library_order = std::move(sorted);
    };
    const auto dependency_order = [&](const std::string& target) {
        std::set<std::string> required;
        auto visit = [&](auto&& self, const std::string& name) -> void {
            if (!required.insert(name).second) return;
            if (auto error = graph_errors.find(name); error != graph_errors.end()) throw std::runtime_error(error->second);
            if (auto at = edges.find(name); at != edges.end())
                for (const auto& dependency : at->second) self(self, dependency);
        };
        visit(visit, target);
        std::vector<std::string> order;
        for (const auto& name : library_order)
            if (required.contains(name) && name != target) order.push_back(name);
        order.push_back(target);
        return order;
    };
    const auto start_profile = [&]{
        // Local library targets establish their interfaces before consumers.
        if (core::native_target_matches(core::resolve_target_triple(manifest.platforms.at(platform).triple)) &&
            manifest.platforms.at(platform).linux_link == intermediate::LinuxLinkSettings{})
            for (const auto& [name, target]:manifest.targets)if (library_target(name)) {
                open(name);
            }
        // The background worker resolves prerequisites and builds in order.
        // Opening a workspace must not block editor requests on native linking.
        std::cout<<"[startup] Opening selected target "<<selected<<std::endl;
        open(selected);
    };
    if (!batch_operation.empty()) {
        // The noninteractive path owns the same manifest, target settings,
        // dependency graph and publication rules, but no editor endpoint,
        // background compiler, prompt, or implicit external frontend trust.
        if (batch_operation != "build" && batch_operation != "check")
            throw std::runtime_error("invalid batch operation");
        selected = std::string(batch_target);
        const auto ensure_manifest = [&] {
            if (!manifest_snapshot || capture_manifest(manifest) != manifest_snapshot)
                throw std::runtime_error("manifest changed during batch compilation");
        };
        ensure_manifest();
        start_profile();
        std::map<std::string, std::string> built;
        for (;;) {
            refresh_order();
            const auto prerequisites = dependency_order(selected);
            bool published = false;
            for (const auto& name : prerequisites) {
                if (name == selected || source_contract(name)) continue;
                if (auto existing = built.find(name); existing != built.end()) {
                    auto state = request({"artifact", name});
                    if (state.fields[2] != "ready" || state.fields[0] != "0" || state.fields[1] != existing->second)
                        throw std::runtime_error("dependency inputs changed during batch compilation: " + name);
                    continue;
                }
                auto result = request({"build", name});
                if (result.fields[2] == "ready" && result.fields[0] == "0")
                    result = request({"artifact", name});
                if (result.fields[2] != "ready" || result.fields[0] != "0") {
                    invalidate_foreign(name);
                    std::cerr << "dependency build failed: " << name << '\n';
                    print(result);
                    return 2;
                }
                ensure_manifest();
                if (publish(name, result).empty())
                    throw std::runtime_error("dependency produced no artifact: " + name);
                built.emplace(name, result.fields[1]);
                // A new CBI may reveal further prerequisites. Never depend on
                // stale discovery results from before it was published.
                graph_revisions.clear();
                published = true;
                break;
            }
            if (!published) break;
            if (built.size() > max_projects)
                throw std::runtime_error("batch dependency limit exceeded");
        }
        // Source-only contracts need no published CBI. Validate them after
        // their native prerequisites so failure cannot satisfy a rejected
        // consumer. A contract depending on the selected native target is
        // part of that target's source cycle and is validated in its build.
        std::map<std::string, std::string> checked_contracts;
        for (const auto& name : dependency_order(selected)) {
            if (name == selected || !source_contract(name)) continue;
            const auto contract_dependencies = dependency_order(name);
            if (std::find(contract_dependencies.begin(), contract_dependencies.end(), selected) != contract_dependencies.end())
                continue;
            auto result = request({"check", name});
            if (result.fields[2] == "ready") result = request({"check-result", name});
            if (result.fields[2] != "ready" || result.fields[0] != "0") {
                std::cerr << "dependency check failed: " << name << '\n';
                print(result);
                return 2;
            }
            checked_contracts.emplace(name, result.fields[1]);
        }
        ensure_manifest();
        const bool building = batch_operation == "build";
        auto result = request({std::string(batch_operation), selected});
        if (result.fields[2] == "ready")
            result = request({building ? "artifact" : "check-result", selected});
        ensure_manifest();
        // Compilation snapshots include imported artifacts, but not the
        // source files that produced those artifacts. Recheck prerequisite
        // revisions before accepting even a diagnostic result; an edit to
        // a dependency cannot masquerade as a selected-target rejection.
        for (const auto& [name, revision] : built) {
            auto state = request({"artifact", name});
            if (state.fields[2] != "ready" || state.fields[0] != "0" || state.fields[1] != revision)
                throw std::runtime_error("dependency inputs changed during batch compilation: " + name);
        }
        for (const auto& [name, revision] : checked_contracts) {
            auto state = request({"check-result", name});
            if (state.fields[2] != "ready" || state.fields[0] != "0" || state.fields[1] != revision)
                throw std::runtime_error("dependency inputs changed during batch compilation: " + name);
        }
        if (result.fields[2] != "ready") { print(result); return 3; }
        if (building && result.fields[0] != "0") invalidate_foreign(selected);
        if (building && result.fields[0] == "0" && publish(selected, result).empty())
            throw std::runtime_error("batch build produced no artifact");
        return print(result);
    }
    // Each ordinary invocation owns a private endpoint. The listener accepts
    // successive editor/control clients without replacing the workspace.
    Listener endpoint(true);
    std::cout << "LSP endpoint: " << endpoint.endpoint() << std::endl;
    std::unique_lock startup_lock(mutex);
    std::jthread language([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            try {
                if (auto connection = endpoint.accept(250ms)) {
                    run_language_server(file, manifest, selected, profile, platform,
                        core::DiagnosticOptions{core::DiagnosticFormat::json}, *connection, stop, mutex, pending_editor_inputs, manifest_snapshot,
                        versions, target_opened, configuration_changed, build_progress, coordinator, active,
                        request, open, publish, library_target, refresh_order, dependency_order);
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
        while (!stop.stop_requested()) {
            std::uint64_t observed;
            { std::lock_guard lock(wake_mutex); observed = wake_generation; }
            {
                std::lock_guard lock(mutex);
                try {
                    if (pending_editor_inputs.load(std::memory_order_acquire) == 0) {
                        refresh_order();
                        auto order = library_order;
                        // If the graph has an error, harvest already-running work
                        // without starting another compile against incomplete prerequisites.
                        for (const auto& [name, error] : graph_errors) coordinator.defer(name);
                        if (!graph_errors.empty()) coordinator.collect();
                        for (const auto& name : order) {
                            if (pending_editor_inputs.load(std::memory_order_acquire) != 0) break;
                            if (!active.contains(name)) continue;
                            auto& announced = active.at(name);
                            bool blocked = false;
                            std::vector<std::string> prerequisites;
                            try { prerequisites = dependency_order(name); }
                            catch (const std::exception&) { coordinator.defer(name); continue; }
                            for (const auto& dependency : prerequisites) {
                                if (dependency == name) continue;
                                auto state = request({"status", dependency});
                                if (!source_contract(dependency) && state.fields[2] == "pending") { blocked = true; break; }
                            }
                            if (blocked) { coordinator.defer(name); continue; }
                            if (pending_editor_inputs.load(std::memory_order_acquire) != 0) break;
                            coordinator.tick(name);
                            if (pending_editor_inputs.load(std::memory_order_acquire) != 0) break;
                            auto state = request({"status", name});
                            if (state.fields[2] == "ready"&&state.fields[1] != announced) {
                                if (!state.fields[5].empty()) state = request({"artifact", name});
                                if (state.fields[2] != "ready") continue;
                                if (pending_editor_inputs.load(std::memory_order_acquire) != 0) break;
                                if (library_target(name) && state.fields[0] != "0") invalidate_foreign(name);
                                if (state.fields[0] == "0"&&!state.fields[5].empty())publish(name, state);
                                announced = state.fields[1];
                                if (explicit_waits.contains(name)) continue;
                                auto& out = inline_running ? static_cast<std::ostream&>(deferred):std::cout;
                                out<<"\n["<<name<<"] "
                                   <<(state.fields[0] == "0" ? (state.fields[5].empty() ? "Check succeeded":"Build succeeded"):"Build failed") << "\n";
                                if (!state.fields[4].empty())out<<state.fields[4] << '\n';
                                if (!state.fields[3].empty())out<<state.fields[3] << '\n';
                                if (!inline_running)out<<"crucible> "<<std::flush;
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
    for (;;) {
        {std::lock_guard lock(mutex); std::cout<<"crucible> "<<std::flush;}
        std::string line; if (!std::getline(std::cin, line))break;
        std::istringstream input(line);
        std::string command, target, extra; input>>command>>target>>extra;
        if (command.empty())continue;
        if (command == "exit" || command == "quit")break;
        std::filesystem::path run_path;
        bool inline_run = false, test_run = false, library_test_run = false;
        if (command == "run" && target == "--tests") { inline_run = true; test_run = true; target = extra; extra.clear(); }
        if (command == "run"&&target == "--inline") { inline_run = true; target = extra; extra.clear(); }
#ifndef _WIN32
        inline_run = true;
#endif
        {
            std::lock_guard lock(mutex);
            try {
                if (!extra.empty())throw std::runtime_error("expected a command and optional target name");
                if (command == "help") { help(); continue; }
                if (command == "sync") { std::cout << "[crucible] synchronized\n"; continue; }
                if (command == "profile") {
                    if (target.empty() || target == "list") { for (const auto& [name, opt]:manifest.profiles)std::cout<<name<<" "<<opt<<(name == profile ? " [active]":"") << '\n'; continue; }
                    if (!manifest.profiles.contains(target))throw std::runtime_error("unknown profile: "+target);
                    if (target == profile)continue;
                    for (const auto& [name, announced]:active) { auto state = request({"status", name}); request({"close", name, state.fields[1]}); }
                    active.clear(); explicit_waits.clear(); profile = target; start_profile(); announce_configuration(); continue;
                }
                if (command == "trust"&&target == "frontends") {
                    if (trusted_frontends)continue;
                    if (manifest.frontends.empty()) { std::cout<<"No external frontends configured\n"; continue; }
                    for (const auto& [extension, compiler]:manifest.frontends)std::cout<<"Authorizing "<<extension<<" -> "<<compiler<<" for this session\n";
                    for (const auto& [name, announced]:active) { auto state = request({"status", name}); request({"close", name, state.fields[1]}); }
                    active.clear(); explicit_waits.clear(); trusted_frontends = true; start_profile(); announce_configuration(); continue;
                }
                if (command == "platform") {
                    if (target.empty() || target == "list") { for (const auto& [name, settings]:manifest.platforms)std::cout<<name<<" "<<settings.triple<<(name == platform ? " [active]":"") << '\n'; continue; }
                    if (target == platform)continue;
                    // Validate and resolve the new platform before closing current sessions.
                    auto candidate = manifest; select_platform(candidate, target);
                    for (const auto& [name, announced]:active) { auto state = request({"status", name}); request({"close", name, state.fields[1]}); }
                    active.clear(); explicit_waits.clear(); manifest = std::move(candidate); platform = target; start_profile(); announce_configuration(); continue;
                }
                if (command == "info") { std::cout<<manifest.name<<" "<<manifest.version<<"\n"<<manifest.description<<"\n"; continue; }
                if (command == "list" || ((command == "run" || command == "build" || command == "check") && target == "list")) {
                    list(command == "run"); continue;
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
                if (command != "status"&&command != "stats"&&command != "check"&&command != "build"&&command != "run"&&command != "await-build"&&command != "await-check")
                    throw std::runtime_error("unknown command; type help");
                if (command == "stats") {
                    if (!active.contains(target)) { std::cout << "No compilation performed for " << target << '\n'; continue; }
                    std::cout << request({"stats", target}).fields[7] << std::flush;
                    continue;
                }
                open(target);
                if (command == "run") {
                    if (!core::native_target_matches(core::resolve_target_triple(manifest.platforms.at(platform).triple)))
                        throw std::runtime_error("cross-target execution is not supported");
                    library_test_run = test_run && manifest.targets.at(target).kind == backend::ArtifactKind::shared_library;
                    if (test_run && ((!library_test_run && manifest.targets.at(target).kind != backend::ArtifactKind::executable) ||
                        !manifest.profile_tests.contains(profile) || !manifest.profile_tests.at(profile)))
                        throw std::runtime_error("test execution requires an executable or shared library target and tests: true in the profile");
                    refresh_order();
                    for (const auto& dependency : dependency_order(target)) {
                        if (dependency == target || source_contract(dependency)) continue;
                        auto state = request({"artifact", dependency});
                        if (state.fields[2] != "ready" || state.fields[0] != "0")
                            throw std::runtime_error("dependency is not ready: " + dependency);
                    }
                }
                // The automated runner owns reporting for explicitly awaited targets.
                // Background validation still publishes artifacts and reports dependencies.
                if (command == "await-build" || command == "await-check") {
                    explicit_waits.insert(target);
                    command = command == "await-build" ? "build" : "check";
                }
                const auto operation = command == "build" ? "queue-build" : command == "check" ? "queue-check" : command;
                auto result = request({library_test_run ? "artifact" : operation, target});
                if (library_test_run && (result.fields[2] != "ready" || result.fields[0] != "0"))
                    throw std::runtime_error("shared test artifact is not ready; build the target first");
                if (explicit_waits.contains(target) && result.fields[2] == "cancelled") explicit_waits.erase(target);
                if (explicit_waits.contains(target) && result.fields[2] == "ready") {
                    if (result.fields[0] == "0" && !result.fields[5].empty()) publish(target, result);
                    active.at(target) = result.fields[1];
                    explicit_waits.erase(target);
                }
                if (command != "run" || result.fields[0] != "0")print(result, command == "stats");
                if (command == "build" || command == "run") {
                    auto published = publish(target, result);
                    if (result.fields[2] == "ready")active.at(target) = result.fields[1];
                    if (command == "run")run_path = std::move(published);
                }
            } catch (const std::exception& e) { std::cerr<<"Crucible: "<<e.what() << '\n'; }
        }
        if (!run_path.empty()) {
#ifdef _WIN32
            if (!inline_run) {
                try { launch_console(run_path); }
                catch (const std::exception& e) { std::lock_guard lock(mutex); std::cerr<<e.what() << '\n'; }
                continue;
            }
#endif
            {std::lock_guard lock(mutex); inline_running = true; std::cout<<"\n--- Running "<<target<<" ---\n"<<std::flush;}
            try { auto code = library_test_run ? execute_library_tests(run_path, std::filesystem::absolute(file).parent_path()) : test_run ? execute_tests(run_path) : execute(run_path); std::lock_guard lock(mutex); std::cout<<"\n\n----------------------------------------\n[crucible] Process exited with code "<<code<<"\n\n"; }
            catch (const std::exception& e) { std::lock_guard lock(mutex); std::cerr<<"\n[crucible] "<<e.what() << '\n'; }
            {std::lock_guard lock(mutex); inline_running = false; std::cout<<deferred.str(); deferred.str(""); deferred.clear();}
        }
    }
    language.request_stop();
    background.request_stop(); wake_background(); background.join();
    language.join();
    return 0;
}

} // namespace driver::daemon
