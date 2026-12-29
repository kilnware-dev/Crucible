#pragma once

#include "driver/session/prepared_graph.hpp"
#include "intermediate/program.hpp"

namespace driver {

// Charge retained payload and conservative container overhead, not process
// RSS. Saturate rather than wrapping. The coordinator holds one accepted
// candidate; a running check may temporarily construct another charged
// candidate before the owner can accept or reject it.
class PreparedCharge {
public:
    static constexpr usize limit = 32 * 1024 * 1024;
    void add(usize count, usize width = 1) {
        if (bytes_ > limit || (width && count > (limit - bytes_) / width)) {
            bytes_ = limit + 1;
            return;
        }
        bytes_ += count * width;
    }
    template<typename T>
    void sequence(const std::vector<T>& values) { add(values.capacity(), sizeof(T)); }
    void string(const std::string& value) { add(value.capacity()); add(1); }
    void path(const std::filesystem::path& value) {
        add(value.native().capacity(), sizeof(std::filesystem::path::value_type));
        // Path decompositions may also own component storage.
        add(value.native().size(), sizeof(std::filesystem::path::value_type) + 2);
    }
    template<typename T>
    void nodes(const T& values) { add(values.size(), sizeof(typename T::value_type) + 64); }
    bool fits() const noexcept { return bytes_ <= limit; }
    usize bytes() const noexcept { return bytes_; }
private:
    usize bytes_{};
};

inline void charge_paths(PreparedCharge& charge, const std::vector<std::filesystem::path>& paths) {
    charge.sequence(paths);
    for (const auto& path : paths) charge.path(path);
}

inline void charge_strings(PreparedCharge& charge, const std::vector<std::string>& values) {
    charge.sequence(values);
    for (const auto& value : values) charge.string(value);
}

inline void charge_modules(PreparedCharge& charge, const frontend::SourceFileTable::ModuleMap& modules) {
    charge.nodes(modules);
    for (const auto& [name, groups] : modules) {
        charge.string(name);
        charge.sequence(groups);
        for (const auto& group : groups) charge.sequence(group);
    }
}

inline void charge_configuration(PreparedCharge& charge, const ProjectSettings& settings) {
    // All remaining configuration collections are required empty by the
    // eligibility gate (external tools, editor projects, native links).
    charge.path(settings.entry);
    charge_paths(charge, settings.source_paths);
    charge_paths(charge, settings.sources);
    charge_paths(charge, settings.include_paths);
    charge_paths(charge, settings.library_paths);
    charge_paths(charge, settings.provider_paths);
    charge.sequence(settings.providers);
    for (const auto& provider : settings.providers) charge.path(provider.path);
    charge.nodes(settings.project_libraries);
    for (const auto& [name, path] : settings.project_libraries) {
        charge.string(name); charge.path(path);
    }
    charge.nodes(settings.project_contracts);
    for (const auto& [name, path] : settings.project_contracts) {
        charge.string(name); charge.path(path);
    }
    charge.nodes(settings.defines);
    for (const auto& define : settings.defines) charge.string(define);
    charge.string(settings.build_variant);
    charge.string(settings.target.triple);
    charge.string(settings.target.cpu);
    charge.string(settings.target.features);
    charge.string(settings.target.abi);
    charge.string(settings.target.data_layout);
    charge.string(settings.target.optimization);
}

inline void charge_source_graph(PreparedCharge& charge, const frontend::SourceFileTable& sources,
    const DocumentStore::Capture& capture) {
    charge.add(sources.size(), sizeof(PreparedGraph::Source));
    for (const auto& file : sources.all()) {
        charge.path(file->canonical_path); charge.string(file->contents);
        charge.sequence(file->imports); charge.sequence(file->module_imports); charge.sequence(file->modules);
        for (const auto& edge : file->module_imports) charge.string(edge.name);
        for (const auto& module : file->modules) {
            charge.string(module.name); charge.sequence(module.imports); charge.sequence(module.modules);
            for (const auto& edge : module.modules) charge.string(edge.name);
        }
    }
    charge_strings(charge, sources.library_dependencies());
    charge_modules(charge, sources.library_modules);
    charge.nodes(sources.library_scopes);
    for (const auto& [name, modules] : sources.library_scopes) {
        charge.string(name); charge_modules(charge, modules);
    }
    charge.add(capture.inputs.size(), sizeof(DocumentSnapshot));
    for (const auto& [path, input] : capture.inputs) {
        charge.path(input.path);
        if (input.contents) { charge.add(sizeof(std::string) + 64); charge.string(*input.contents); }
        charge.nodes(input.directory_extensions);
        for (const auto& extension : input.directory_extensions) charge.string(extension);
    }
}

inline void charge_template_arguments(PreparedCharge& charge,
    const std::vector<intermediate::instantiation::TemplateArgument>& arguments) {
    // Explicit stack keeps nested packs from adding native recursion here.
    std::vector<const intermediate::instantiation::TemplateArgument*> pending;
    charge.sequence(arguments);
    if (!charge.fits()) return;
    for (const auto& arg : arguments) pending.push_back(&arg);
    while (!pending.empty() && charge.fits()) {
        const auto& arg = *pending.back(); pending.pop_back();
        charge.sequence(arg.value);
        charge.sequence(arg.elements);
        if (arg.pointer) charge.string(arg.pointer->code_units);
        if (!charge.fits()) return;
        for (const auto& element : arg.elements) pending.push_back(&element);
    }
}

inline void charge_program(PreparedCharge& charge, const intermediate::Program& program) {
    charge.add(program.classes.size(), sizeof(intermediate::ClassDefinition) + 64);
    charge.sequence(program.functions);
    if (!charge.fits()) return;
    for (const auto& cls : program.classes) {
        charge_template_arguments(charge, cls.template_arguments);
        charge_template_arguments(charge, cls.primary_arguments);
        charge.sequence(cls.result_alternatives); charge.sequence(cls.fields);
        charge.sequence(cls.virtual_slots); charge.sequence(cls.constants); charge.sequence(cls.methods);
        charge.sequence(cls.signature_types); charge.string(cls.function_abi);
        for (const auto& field : cls.virtual_slots) {
            charge.sequence(field.path); charge.sequence(field.implementation_path); charge.sequence(field.result_path);
        }
        for (const auto& constant : cls.constants) charge.string(constant.integer);
        if (!charge.fits()) return;
    }
    for (const auto& fn : program.functions) {
        charge.sequence(fn.parameters); charge.sequence(fn.blocks);
        charge.sequence(fn.debug_scopes); charge.sequence(fn.debug_bindings);
        charge.string(fn.function_abi); charge.string(fn.native_symbol);
        charge_template_arguments(charge, fn.template_arguments);
        charge_template_arguments(charge, fn.owner_arguments);
        for (const auto& block : fn.blocks) {
            charge.sequence(block.instructions);
            for (const auto& instruction : block.instructions) {
                charge.string(instruction.integer); charge.string(instruction.string_literal);
                charge.sequence(instruction.arguments);
                if (instruction.pointer_constant) charge.string(instruction.pointer_constant->code_units);
            }
            if (!charge.fits()) return;
        }
        if (!charge.fits()) return;
    }
    charge.sequence(program.globals); charge.sequence(program.attribute_values);
    for (const auto& value : program.attribute_values) charge.string(value.content);
    charge.sequence(program.entity_attributes);
    charge.nodes(program.thread_local_slots); charge.nodes(program.thread_local_accessors);
    charge.add(program.thread_local_slots.bucket_count(), sizeof(void*));
    charge.add(program.thread_local_accessors.bucket_count(), sizeof(void*));
    charge.sequence(program.named_storage);
    for (const auto& storage : program.named_storage) {
        charge.string(storage.import_library); charge.string(storage.native_symbol);
    }
    charge.sequence(program.startup_functions);
    charge.string(program.library_name); charge.string(program.optimization); charge.string(program.target_triple);
    charge_paths(charge, program.native_include_paths);
    // The eligibility gate requires the remaining backend-owned inputs empty.
}

struct PreparedProgram {
    // Program contains a reference to this exact identifier table. Holding a
    // const owning pointer also forces CompilationSession to replace its
    // shared interner before any subsequent mutation.
    const std::shared_ptr<const IdentifierTable> identifiers;
    const intermediate::Program program;
    const PreparedGraph graph;
    const usize charged_bytes;

    PreparedProgram(std::shared_ptr<IdentifierTable> owner, intermediate::Program&& lowered,
        const ProjectSettings& settings, const DocumentStore::Capture& capture,
        const frontend::SourceFileTable& sources, usize charged)
        : identifiers(std::move(owner)), program(std::move(lowered)),
          graph(settings, capture, sources), charged_bytes(charged) {}
    PreparedProgram(const PreparedProgram&) = delete;
    PreparedProgram& operator=(const PreparedProgram&) = delete;
};

inline std::shared_ptr<const PreparedProgram> prepare_program(std::shared_ptr<IdentifierTable> owner,
    intermediate::Program&& program, const ProjectSettings& settings,
    const DocumentStore::Capture& capture, const frontend::SourceFileTable& sources) {
    PreparedCharge charge;
    charge.add(sizeof(PreparedProgram));
    // Arena blocks can leave unused tails. Include an entire additional
    // default arena block and generous symbol-index/node overhead.
    charge.add(owner->storage_bytes(), 2);
    charge.add(1024 * 1024);
    charge.add(owner->size(), 96);
    charge_configuration(charge, settings);
    charge_source_graph(charge, sources, capture);
    charge_program(charge, program);
    if (!charge.fits()) return {};
    return std::make_shared<const PreparedProgram>(std::move(owner), std::move(program),
        settings, capture, sources, charge.bytes());
}

} // namespace driver
