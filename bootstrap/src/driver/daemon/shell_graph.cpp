#include "driver/daemon/detail.hpp"
#include "driver/daemon/shell_graph.hpp"
#include "core/native_target.hpp"

namespace driver::daemon {

bool tests_enabled(const Manifest& manifest, const std::string& profile, backend::ArtifactKind kind) {
    return (kind == backend::ArtifactKind::executable || kind == backend::ArtifactKind::shared_library ||
            kind == backend::ArtifactKind::static_library) &&
        manifest.profile_tests.contains(profile) && manifest.profile_tests.at(profile);
}

std::vector<std::string> workspace_targets(const Manifest& manifest, std::string_view selected,
    std::string_view profile, std::string_view platform, std::size_t limit) {
    std::vector<std::string> result;
    if (!limit) return result;
    if (manifest.targets.contains(std::string(selected))) result.emplace_back(selected);
    const auto& settings = manifest.platforms.at(std::string(platform));
    const auto native = core::native_target_matches(core::resolve_target_triple(settings.triple)) &&
        settings.linux_link == intermediate::LinuxLinkSettings{};
    const auto library = [](auto kind) {
        return frontend::library::is_library(kind) || kind == backend::ArtifactKind::library_interface;
    };
    const auto usable = [&](const auto& target) {
        using K = backend::ArtifactKind;
        if (native) return true;
        const auto kind = target.kind;
        if (kind != K::object && kind != K::assembly && kind != K::llvm_ir && kind != K::bitcode &&
            !(kind == K::executable && settings.linux_link != intermediate::LinuxLinkSettings{})) return false;
        return target.link_targets.empty() && target.foreign_link.empty() && target.foreign_runtime.empty() &&
            !tests_enabled(manifest, std::string(profile), kind);
    };
    for (bool libraries : {true, false})
        for (const auto& [name, target] : manifest.targets)
            if (result.size() < limit && name != selected && library(target.kind) == libraries && usable(target))
                result.push_back(name);
    return result;
}

bool ShellDependencyGraph::static_tests_enabled(const std::string& name) const {
    return manifest.targets.at(name).kind == backend::ArtifactKind::static_library &&
        tests_enabled(manifest, profile, backend::ArtifactKind::static_library);
}

std::filesystem::path ShellDependencyGraph::build_root() const {
    auto root = manifest.output_directory / profile;
    return platform == "host" ? root : root / platform;
}

bool ShellDependencyGraph::library_target(const std::string& name) const {
    const auto kind = manifest.targets.at(name).kind;
    return frontend::library::is_library(kind) || kind == backend::ArtifactKind::library_interface;
}

bool ShellDependencyGraph::source_contract(const std::string& name) const {
    const auto& definition = manifest.targets.at(name);
    return definition.kind == backend::ArtifactKind::library_interface && definition.foreign_link.empty();
}

void ShellDependencyGraph::refresh(std::string_view root, bool verify_inputs) {
    // Strict operations only need the requested dependency closure. Unrelated
    // active libraries remain checked by the ordinary background graph.
    bool order_dirty = !root.empty();
    for (auto it = edges.begin(); it != edges.end();) {
        if (!active.contains(it->first)) {
            graph_revisions.erase(it->first);
            discovery_inputs.erase(it->first);
            observed.erase(it->first);
            batch_discovery_errors.erase(it->first);
            it = edges.erase(it);
            order_dirty = true;
        } else ++it;
    }
    frontend::library::Search search;
    for (const auto& [name, target]:manifest.targets)if (library_target(name))search.project_libraries.emplace(target_name(name), build_root());
    search.configured_providers = manifest.platforms.at(platform).providers;
    search.configured_providers.insert(search.configured_providers.end(), manifest.providers.begin(), manifest.providers.end());
    if (!installed_provider.empty())search.providers.push_back(installed_provider);
    const auto refresh_target = [&](const std::string& name) {
        const auto& target = manifest.targets.at(name);
        const auto revision = coordinator.handle({random_id(), {"status", name}}).fields[1];
        if (graph_revisions[name] == revision) {
            if (!verify_inputs) return;
            auto at = discovery_inputs.find(name);
            if (at != discovery_inputs.end()) {
                const auto unchanged = [&](const auto& input) {
                    auto current = coordinator.read_input(name, input.first, disk_only);
                    return static_cast<bool>(current) == static_cast<bool>(input.second) &&
                        (!current || *current == *input.second);
                };
                if (std::all_of(at->second.begin(), at->second.end(), unchanged)) return;
            }
        }
        discovery_inputs.erase(name);
        DiscoveryInputs inputs;
        auto read = [&](const std::filesystem::path& path) {
            auto canonical = frontend::SourceFileTable::canonicalize(path);
            if (auto at = inputs.find(canonical); at != inputs.end()) return at->second;
            auto contents = coordinator.read_input(name, canonical, disk_only);
            inputs.emplace(std::move(canonical), contents);
            return contents;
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
            if (disk_only) observed.insert_or_assign(name, inputs);
            if (batch) discovery_inputs.insert_or_assign(name, std::move(inputs));
            return;
        }
        try {
            IdentifierTable identifiers;
            auto defines = frontend::native_defines();
            const auto& extra = manifest.platforms.at(platform).defines; defines.insert(extra.begin(), extra.end());
            const auto& types = manifest.platforms.at(platform).types; defines.insert(types.begin(), types.end());
            frontend::select_test_build(defines, tests_enabled(manifest, profile, target.kind));
            search.defines = defines;
            search.current_library = library_target(name) ? target_name(name) : std::string{};
            frontend::SourceFileTable files{identifiers, read, manifest.frontends, std::move(defines), manifest.interface_generators}; core::Diagnostics diagnostics;
            if (!files.source_exists(target.entry)) {
                graph_revisions[name] = revision;
                order_dirty |= dependencies != previous;
                if (disk_only) observed.insert_or_assign(name, inputs);
                return;
            }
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
            auto discovered = frontend::library::discover_sources(search, read, files, entry, target.source_paths, diagnostics);
            const auto append_dependency = [&](const std::string& library) {
                for (const auto& [id, definition] : manifest.targets)
                    if (id != name && library_target(id) && target_name(id) == library) dependencies.push_back(id);
            };
            for (const auto& library : files.library_dependencies()) append_dependency(library);
            if (batch) {
                auto local = frontend::library::discover_project_dependencies(search, read, files.library_dependencies());
                if (local) for (const auto& library : *local) append_dependency(library);
                else batch_discovery_errors[name] = local.error().message();
            }
            std::sort(dependencies.begin(), dependencies.end());
            dependencies.erase(std::unique(dependencies.begin(), dependencies.end()), dependencies.end());
            // Explicit source lists can introduce directories that must be
            // enumerated again, not just compared against old file contents.
            // Failed/incomplete scans are also never cached as complete.
            if (disk_only) observed.insert_or_assign(name, inputs);
            if (batch && selected_sources.empty() && discovered && !diagnostics.has_errors() &&
                !batch_discovery_errors.contains(name))
                discovery_inputs.insert_or_assign(name, std::move(inputs));
        } catch (const std::exception&) {
            // Incomplete/invalid source can still be compiled to produce a
            // diagnostic. Preserve previously known prerequisites until it recovers.
            if (disk_only) observed.insert_or_assign(name, inputs);
            dependencies.insert(dependencies.end(), previous.begin(), previous.end());
            std::sort(dependencies.begin(), dependencies.end());
            dependencies.erase(std::unique(dependencies.begin(), dependencies.end()), dependencies.end());
        }
        graph_revisions[name] = revision;
        order_dirty |= dependencies != previous;
    };
    std::set<std::string> scope;
    if (root.empty()) {
        for (const auto& [name, announced] : active) {
            refresh_target(name);
            scope.insert(name);
        }
    } else {
        std::vector<std::string> pending{std::string(root)};
        while (!pending.empty()) {
            auto name = std::move(pending.back());
            pending.pop_back();
            if (!active.contains(name) || !scope.insert(name).second) continue;
            refresh_target(name);
            const auto& dependencies = edges.at(name);
            pending.insert(pending.end(), dependencies.begin(), dependencies.end());
        }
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
    for (const auto& name : scope) if (library_target(name)) add_target(name);
    for (const auto& name : scope) if (!library_target(name)) add_target(name);
    for (const auto& [name, error] : errors)
        if (!graph_errors.contains(name) || graph_errors.at(name) != error) std::cerr << error << '\n';
    graph_errors = std::move(errors);
    library_order = std::move(sorted);
}

std::vector<DocumentSnapshot> ShellDependencyGraph::observed_inputs(const std::string& target) const {
    std::vector<DocumentSnapshot> result;
    if (auto found = observed.find(target); found != observed.end())
        for (const auto& [path, bytes] : found->second)
            result.push_back({path, bytes ? DocumentOrigin::disk : DocumentOrigin::missing, bytes});
    return result;
}

std::vector<std::string> ShellDependencyGraph::dependency_order(const std::string& target) const {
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
}

} // namespace driver::daemon
