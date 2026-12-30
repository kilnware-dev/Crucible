// Standalone cloud proof for the editor's exact read-only CompilationSession.
// Link with the compiler objects (without main), then execute:
// generated-editor-session <working directory> <RTSLC executable> <mode>
// The working directory contains the real Triangle shader and its consumer.
#include "driver/compilation_session.hpp"
#include "driver/daemon/detail.hpp"
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;
using namespace driver;

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    const auto root = fs::canonical(argv[1]);
    const auto shader = root / "shader.rtsl";
    const auto main = root / "main.cb";
    const auto mode = std::string(argv[3]);
    const auto read = [](const fs::path& path) {
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("missing proof input: " + path.string());
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    ProjectSettings settings{.entry = main, .state_proofs = false};
    settings.interface_generators[".rtsl"] = fs::canonical(argv[2]).string();
    settings.generated_interface_cache = root / ".build" / ".crucible-generated";
    settings.target.optimization = "O0";
    settings.editor_only = mode != "build";
    if (settings.editor_only) settings.editor_target = backend::ArtifactKind::executable;
    CompilationSession session(mode == "build" ? backend::compile : nullptr);
    session.open_project(settings);
    if (mode == "build") {
        const auto built = session.request_artifact(backend::ArtifactKind::executable, root / "triangle");
        std::cout << built.diagnostics << '\n' << built.message << '\n';
        return built.exit_code();
    }
    session.update_document(main, read(main));
    if (mode == "overlay") session.update_document(shader, read(shader) + "\n// unsaved edit\n");
    const auto result = session.compile(CompileRequest{.validate_intermediate = true, .semantic_highlighting = true});
    bool point = false;
    const auto offset = read(main).find("Point[3]");
    if (const auto found = result.semantic.find(main); found != result.semantic.end())
        for (const auto& mark : found->second)
            if (mark.offset == offset && mark.length == 5 && mark.kind == core::SemanticKind::class_name) point = true;
    const auto exists = result.status == CompilationStatus::success;
    std::cout << "success=" << exists << " PointClass=" << point << " deferred=" << result.external_work_deferred << '\n';
    for (const auto& input : result.inputs)
        if (input.path.extension() == ".snapshot")
            std::cout << "snapshot=" << input.path.string() << " exists=" << bool(input.contents) << '\n';
    if (mode == "editor") return exists && point && !result.external_work_deferred ? 0 : 1;
    return !exists && !point && result.external_work_deferred ? 0 : 1;
}
