#pragma once

#include "core/native_entry.hpp"
#include "driver/compilation_session.hpp"
#include "driver/test_runner.hpp"

#include <map>

namespace driver {

// Link a tiny transient DLL against the already compiled archive. The
// ordinary library-test child isolates failures and drives the same typed
// dispatcher. No application main or second compilation of source is needed.
inline core::Result<void> link_static_test_image(ArtifactEmitter emitter, const StaticTestPlan& plan,
    const std::filesystem::path& archive, const std::filesystem::path& destination) {
    using namespace intermediate;
    IdentifierTable identifiers;
    Program program{identifiers};
    program.target_triple = plan.target_triple;
    program.optimization = "O0";
    program.native_links.push_back(archive);
    program.native_links.insert(program.native_links.end(), plan.native_links.begin(), plan.native_links.end());
    const Type integer{program.find_builtin(frontend::Token::Kind::kw_i32)->id};

    Function dispatcher{};
    dispatcher.id = Function::ID{1};
    dispatcher.native_symbol = core::archive_test_symbol(plan.library_name);
    dispatcher.name = identifiers.intern(dispatcher.native_symbol);
    dispatcher.function_abi = "\"C\"";
    dispatcher.external = true;
    dispatcher.return_type = integer;
    program.functions.push_back(std::move(dispatcher));

    Function entry{};
    entry.id = Function::ID{2};
    entry.name = identifiers.intern(library_test_entry);
    entry.native_symbol = library_test_entry;
    entry.function_abi = "\"C\"";
    entry.return_type = integer;
    entry.has_return = true;
    using Instr = Function::Instruction;
    using Block = Function::BasicBlock;
    const Value::ID result{1};
    entry.blocks.push_back(Block{
        .id = Block::ID{1},
        .instructions = {Instr{.kind = Instr::Kind::Call, .result = result, .type = integer, .callee = Function::ID{1}}},
        .terminator = {.kind = Block::Terminator::Kind::Return, .value = result}
    });
    program.functions.push_back(std::move(entry));

    backend::CompilationTimings timings;
    auto linked = emitter(program, destination, backend::ArtifactKind::shared_library, identifiers, timings, {});
    if (!linked) return std::unexpected(linked.error());

    // The test image is private, not deployed to the project build folder.
    // Copy its runtime dependencies by filename for ordinary DLL/DSO lookup.
    try {
        std::map<std::filesystem::path, std::filesystem::path> names;
        for (const auto& runtime : plan.runtime_libraries) {
            const auto name = runtime.filename();
            if (name == destination.filename()) throw std::runtime_error("runtime library collides with transient static test image");
            if (const auto prior = names.find(name); prior != names.end() && prior->second != runtime)
                throw std::runtime_error("runtime library filename collision in static test image");
            names[name] = runtime;
        }
        for (const auto& [name, runtime] : names)
            std::filesystem::copy_file(runtime, destination.parent_path() / name);
    } catch (const std::exception& error) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, error.what()});
    }
    return {};
}

} // namespace driver
