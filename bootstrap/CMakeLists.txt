cmake_minimum_required(VERSION 3.25)

project(Crucible VERSION 0.2.0 LANGUAGES C CXX)
include(CTest)

# The compiler release is independent of the Cinnabar language edition,
# the manifest schema and the library interface formats.
set(CRUCIBLE_RELEASE "26.12b10")
configure_file(src/core/version.hpp.in generated/core/version.hpp @ONLY)

option(CRUCIBLE_ENABLE_ASAN "Build Crucible with AddressSanitizer" OFF)
option(CRUCIBLE_BUILD_CONFORMANCE "Build the standalone compiler conformance runner without Catch2" OFF)

find_package(CLI11 CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(magic_enum CONFIG REQUIRED)
find_package(LLVM CONFIG REQUIRED)
find_package(Threads REQUIRED)

set(CRUCIBLE_ARCHIVE_TOOL_NAME llvm-ar)
if(WIN32)
    set(CRUCIBLE_ARCHIVE_TOOL_NAME llvm-lib)
endif()

find_program(CRUCIBLE_ARCHIVE_TOOL
    NAMES "${CRUCIBLE_ARCHIVE_TOOL_NAME}"
    HINTS "${LLVM_TOOLS_BINARY_DIR}"
)

llvm_map_components_to_libnames(LLVM_COMPONENT_LIBRARIES
    Analysis
    AsmParser
    BitReader
    BitWriter
    CodeGen
    Core
    MC
    Object
    Passes
    native
    nativecodegen
    Support
    Target
    TransformUtils
)

set(CRUCIBLE_COMPILER_SOURCES
    src/core/arena_allocator.cpp
    src/core/resident_budget.cpp
    src/core/native_stack.cpp
    src/core/diagnostic.cpp
    src/core/identifier_table.cpp
    src/driver/command_line.cpp
    src/driver/compilation_session.cpp
    src/driver/generated_interface.cpp
    src/driver/generated_materialization.cpp
    src/driver/test_runner.cpp
    src/driver/test_evidence.cpp
    src/driver/daemon/daemon.cpp
    src/driver/daemon/coordinator.cpp
    src/driver/daemon/file_notifications.cpp
    src/driver/daemon/persistent_builds.cpp
    src/driver/daemon/lsp/session.cpp
    src/driver/daemon/mcp/server.cpp
    src/driver/daemon/mcp/workspace.cpp
    src/driver/daemon/editor_inspection.cpp
    src/driver/daemon/shell.cpp
    src/driver/daemon/shell_batch.cpp
    src/driver/daemon/shell_graph.cpp
    src/driver/daemon/terminal/input.cpp
    src/driver/daemon/terminal/view.cpp
    src/driver/daemon/local_transport.cpp
    src/driver/daemon/manifest.cpp
    src/frontend/ast/build.cpp
    src/frontend/ast/construction/common.cpp
    src/frontend/ast/construction/type.cpp
    src/frontend/ast/construction/validation.cpp
    src/frontend/ast/construction/expression.cpp
    src/frontend/ast/construction/statement.cpp
    src/frontend/ast/construction/requirements.cpp
    src/frontend/ast/construction/function.cpp
    src/frontend/ast/construction/class.cpp
    src/frontend/ast/construction/materialize.cpp
    src/frontend/ast/construction/declaration.cpp
    src/frontend/ast/builder.cpp
    src/frontend/ast/storage.cpp
    src/frontend/ast/type/type.cpp
    src/frontend/lexer/lexer.cpp
    src/frontend/lexer/literals.cpp
    src/frontend/parser/descent.cpp
    src/frontend/source.cpp
    src/frontend/source_registration.cpp
    src/frontend/completion.cpp
    src/intermediate/class_instance.cpp
    src/intermediate/construction_lowering.cpp
    src/intermediate/class_conversion.cpp
    src/intermediate/default_construction.cpp
    src/intermediate/expression_lowering.cpp
    src/intermediate/construction/member_call.cpp
    src/intermediate/construction/local.cpp
    src/intermediate/type/layout.cpp
    src/intermediate/type/indexed.cpp
    src/intermediate/type/lookup.cpp
    src/intermediate/type/overload.cpp
    src/intermediate/expression/unary.cpp
    src/intermediate/expression/binary.cpp
    src/intermediate/expression/conversion.cpp
    src/intermediate/expression/call.cpp
    src/intermediate/expression/lambda.cpp
    src/intermediate/expression/dispatch.cpp
    src/intermediate/meta_execution.cpp
    src/backend/llvm/instructions.cpp
    src/backend/llvm/functions.cpp
    src/intermediate/function_instance.cpp
    src/intermediate/instantiation/instantiator.cpp
    src/intermediate/lifetime_lowering.cpp
    src/intermediate/test_harness_lowering.cpp
    src/intermediate/loop_lowering.cpp
    src/intermediate/lvalue_lowering.cpp
    src/intermediate/program.cpp
    src/intermediate/proof/domain.cpp
    src/intermediate/proof/engine.cpp
    src/intermediate/proof/class_ranges.cpp
    src/intermediate/proof/record_contract.cpp
    src/intermediate/proof/instructions.cpp
    src/intermediate/proof/primitives.cpp
    src/intermediate/proof/lifetimes.cpp
    src/intermediate/proof/transfer.cpp
    src/intermediate/program_storage.cpp
    src/intermediate/result_dispatch_lowering.cpp
    src/intermediate/statement_lowering.cpp
    src/intermediate/diagnostic_replay.cpp
    src/intermediate/statement/expression.cpp
    src/frontend/library/load.cpp
    src/frontend/library/build.cpp
    src/driver/session/timings.cpp
    src/driver/session/parsing.cpp
    src/driver/session/semantic_ast.cpp
    src/driver/session/state.cpp
    src/frontend/ast/environment.cpp
    src/intermediate/type_resolution.cpp
    src/backend/llvm/backend.cpp
    src/backend/llvm/native_cache.cpp
    src/backend/llvm/lowering.cpp
    src/frontend/library/interface.cpp
    src/frontend/library/native.cpp
)

# Compile the compiler implementation once per build configuration. Both entry
# points retain their own sources, link settings and output names.
add_library(CrucibleCompiler OBJECT ${CRUCIBLE_COMPILER_SOURCES})
if(WIN32)
    target_sources(CrucibleCompiler PRIVATE src/driver/daemon/workspace_console.cpp)
endif()

add_executable(Crucible
    src/main.cpp
    $<TARGET_OBJECTS:CrucibleCompiler>
)

set_target_properties(Crucible PROPERTIES
    OUTPUT_NAME crucible
)

# The proof interpreter has bounded logical recursion, but its C++ frames
# can be substantially larger than the default 1 MiB Windows stack.
# Reserve headroom for the compiler and its default worker threads only;
# unused reserved pages are not committed. Runtime proof stack protection
# still rejects exhausted native headroom instead of assuming a proof.
if(WIN32)
    if(MSVC)
        target_link_options(Crucible PRIVATE "/STACK:8388608")
    else()
        target_link_options(Crucible PRIVATE "-Wl,--stack,8388608")
    endif()
endif()

function(crucible_configure_target target)
    target_compile_features(${target} PRIVATE cxx_std_23)
    target_include_directories(${target} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_BINARY_DIR}/generated"
    )
    target_include_directories(${target} SYSTEM PRIVATE
        ${LLVM_INCLUDE_DIRS}
    )
endfunction()

function(crucible_link_llvm target)
    target_link_libraries(${target} PRIVATE
        ${LLVM_COMPONENT_LIBRARIES}
        Threads::Threads
        ${CMAKE_DL_LIBS}
    )
endfunction()

function(crucible_configure_compiler target)
    crucible_configure_target(${target})
    get_target_property(target_type ${target} TYPE)

    target_link_libraries(${target} PRIVATE
        nlohmann_json::nlohmann_json
        CLI11::CLI11
        magic_enum::magic_enum
    )
    crucible_link_llvm(${target})

    if(CRUCIBLE_ARCHIVE_TOOL AND NOT CMAKE_CROSSCOMPILING)
        file(TO_CMAKE_PATH
            "${CRUCIBLE_ARCHIVE_TOOL}"
            CRUCIBLE_ARCHIVE_PATH
        )

        target_compile_definitions(${target} PRIVATE
            CRUCIBLE_ARCHIVER="${CRUCIBLE_ARCHIVE_PATH}"
        )
    endif()

    if(WIN32)
        target_link_libraries(${target} PRIVATE
            advapi32
            shell32
            user32
        )
    endif()

    if(WIN32)
        find_package(LLD CONFIG REQUIRED)

        target_link_libraries(${target} PRIVATE
            lldCOFF
            lldCommon
        )
        target_compile_definitions(${target} PRIVATE CRUCIBLE_HAS_COFF_LINKER)

    else()
        target_compile_definitions(${target} PRIVATE
            CRUCIBLE_LINKER_DRIVER="${CMAKE_CXX_COMPILER}"
        )
    endif()

    if(CRUCIBLE_ENABLE_ASAN)
        target_compile_definitions(${target} PRIVATE
            _DISABLE_STRING_ANNOTATION
            _DISABLE_VECTOR_ANNOTATION
        )

        if(MSVC)
            target_compile_options(${target} PRIVATE /fsanitize=address)
            set_target_properties(${target} PROPERTIES COMPILE_PDB_NAME ${target}_asan)
            if(NOT target_type STREQUAL "OBJECT_LIBRARY")
                target_link_options(${target} PRIVATE /INCREMENTAL:NO)
                set_target_properties(${target} PROPERTIES PDB_NAME ${target}_asan)
            endif()
        else()
            target_compile_options(${target} PRIVATE
                -fsanitize=address
                -fno-omit-frame-pointer
            )
            if(NOT target_type STREQUAL "OBJECT_LIBRARY")
                target_link_options(${target} PRIVATE -fsanitize=address)
            endif()
        endif()
    endif()
endfunction()

crucible_configure_compiler(CrucibleCompiler)
crucible_configure_compiler(Crucible)
if(CRUCIBLE_ENABLE_ASAN)
    set_target_properties(Crucible PROPERTIES OUTPUT_NAME crucible_asan)
endif()

# Installation

if(DEFINED ENV{KILNWARE_ROOT})
    file(TO_CMAKE_PATH
        "$ENV{KILNWARE_ROOT}"
        CRUCIBLE_INSTALL_PREFIX
    )

    set(CMAKE_INSTALL_PREFIX
        "${CRUCIBLE_INSTALL_PREFIX}"
        CACHE PATH "Installation prefix" FORCE
    )
endif()

install(
    TARGETS Crucible
    RUNTIME DESTINATION bin
)

if(BUILD_TESTING OR CRUCIBLE_BUILD_CONFORMANCE)
    find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)

    # The test-only binary embeds the validated suite catalog and exact fixture
    # source bytes, including intentionally invalid inputs. Refreshing this
    # catalog never requires reconfiguring when a fixture is edited or added.
    set(CRUCIBLE_CONFORMANCE_CATALOG "${CMAKE_CURRENT_BINARY_DIR}/generated/conformance_catalog.hpp")
    add_custom_target(CrucibleTestCatalog
        COMMAND "${CMAKE_COMMAND}" -E env PYTHONDONTWRITEBYTECODE=1
            "${Python3_EXECUTABLE}" -E -B "${CMAKE_CURRENT_SOURCE_DIR}/../tests/generate_conformance.py"
            "${CRUCIBLE_CONFORMANCE_CATALOG}"
        BYPRODUCTS "${CRUCIBLE_CONFORMANCE_CATALOG}"
        VERBATIM)
    add_library(CrucibleConformanceRunner OBJECT src/tests/conformance.cpp)
    add_dependencies(CrucibleConformanceRunner CrucibleTestCatalog)
    crucible_configure_compiler(CrucibleConformanceRunner)

    # Development compiler and the dedicated legacy runner use the same
    # embedded catalog object and compiler implementation. The ordinary
    # shipping compiler (both options OFF) has no test data or dependency.
    target_sources(Crucible PRIVATE $<TARGET_OBJECTS:CrucibleConformanceRunner>)
    target_compile_definitions(Crucible PRIVATE CRUCIBLE_EMBED_TEST_SUITE)
    add_custom_target(CrucibleTestSuite DEPENDS Crucible)
endif()

# Cross-compiled development test distributions may not have a target-host
# Catch2 package. They can ship the same independent conformance executable
# without building the C++ unit-test suite or modifying the compiler binary.
if(CRUCIBLE_BUILD_CONFORMANCE)
    add_executable(CrucibleConformance
        src/tests/conformance_main.cpp
        $<TARGET_OBJECTS:CrucibleCompiler>
        $<TARGET_OBJECTS:CrucibleConformanceRunner>)
    set_target_properties(CrucibleConformance PROPERTIES OUTPUT_NAME crucible_conformance)
    crucible_configure_compiler(CrucibleConformance)
endif()

if(BUILD_TESTING)
    find_package(Catch2 3 CONFIG REQUIRED)
    add_executable(CrucibleTest
        src/tests/main.cpp
        $<TARGET_OBJECTS:CrucibleConformanceRunner>
        src/tests/backend/native_units.cpp
        src/tests/daemon/test_verdict_cache.cpp
        src/tests/cinnabar/ast.cpp
        src/tests/cinnabar/descent.cpp
        src/tests/cinnabar/diagnostics.cpp
        src/tests/cinnabar/grammar.cpp
        src/tests/cinnabar/libraries.cpp
        src/tests/cinnabar/session.cpp
        src/tests/cinnabar/storage.cpp
        src/tests/daemon/coordinator.cpp
        src/tests/daemon/file_notifications.cpp
        src/tests/daemon/persistent_builds.cpp
        src/tests/daemon/editor_build.cpp
        src/tests/daemon/workspace_scheduler.cpp
        src/tests/daemon/executable_generations.cpp
        src/tests/daemon/terminal_frame.cpp
        src/tests/lexer/cache.cpp
        src/tests/semantic/completion.cpp
        src/tests/semantic/navigation.cpp
        $<TARGET_OBJECTS:CrucibleCompiler>
    )
    set_target_properties(CrucibleTest PROPERTIES OUTPUT_NAME crucible_test)
    crucible_configure_compiler(CrucibleTest)
    target_link_libraries(CrucibleTest PRIVATE Catch2::Catch2)

    include(Catch)
    catch_discover_tests(CrucibleTest DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS cpp TIMEOUT 30)

    # CTest is the bootstrap test entry point; the executable also supports Catch2
    # listing and filtering. External suites retain their process isolation.
    set(CRUCIBLE_TEST_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../tests")
    if(MSVC)
        set(CRUCIBLE_CRASH_PROBE_ARGS --crash-probe $<TARGET_FILE:CrucibleTest> --crash-probe-config $<CONFIG>)
    endif()
    add_test(NAME compiler_version COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/manifest/version.py" $<TARGET_FILE:Crucible> "${CRUCIBLE_RELEASE}")
    set_tests_properties(compiler_version PROPERTIES LABELS integration TIMEOUT 10)
    add_test(NAME runner_self_test COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CRUCIBLE_TEST_ROOT}/test_runner.py" ${CRUCIBLE_CRASH_PROBE_ARGS})
    add_test(NAME daemon_integration COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/integration.py" $<TARGET_FILE:Crucible> --native)
    add_test(NAME daemon_incremental_build COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/incremental_build.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_incremental_build PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_state_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/state_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_state_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_proof_stack COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/proof_stack.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_proof_stack PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_heap_relocation_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/heap_relocation_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_heap_relocation_proofs PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_string_storage_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/string_storage_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_string_storage_proofs PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME default_state_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/default_state_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(default_state_proofs PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME provider_reachability COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/provider_reachability.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(provider_reachability PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_scalar_loop_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/scalar_loop_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_scalar_loop_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_scalar_temporary_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/scalar_temporary_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_scalar_temporary_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_initializer_list_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/initializer_list_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_initializer_list_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_local_scalar_summary_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/local_scalar_summary_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_local_scalar_summary_proofs PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_local_linear_summary_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/local_linear_summary_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_local_linear_summary_proofs PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_memory_loop_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/memory_loop_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_memory_loop_proofs PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_wide_range_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/wide_range_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_wide_range_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_aligned_state_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/aligned_state_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_aligned_state_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_foreign_output_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/foreign_output_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_foreign_output_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_abstract_native_io_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/abstract_native_io_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_abstract_native_io_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_abstract_cstring_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/abstract_cstring_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_abstract_cstring_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_abstract_helper_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/abstract_helper_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_abstract_helper_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_clib_native_descriptor_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/clib_native_descriptor_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_clib_native_descriptor_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_construction_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/construction_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_construction_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_resource_transfer_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/resource_transfer_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_resource_transfer_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_reference_member_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/reference_member_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_reference_member_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_readonly_equality_induction_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/readonly_equality_induction_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_readonly_equality_induction_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_class_state_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/class_state_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_class_state_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_atomic_state_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/atomic_state_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_atomic_state_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_local_callback_summary_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/local_callback_summary_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_local_callback_summary_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_cbi_thread_contract_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/cbi_thread_contract_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_cbi_thread_contract_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_thread_state_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/thread_state_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_thread_state_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_abstract_thread_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/abstract_thread_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_abstract_thread_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_abstract_handle_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/abstract_handle_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_abstract_handle_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_abstract_address_sync_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/abstract_address_sync_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_abstract_address_sync_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_mutex_permission_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/mutex_permission_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_mutex_permission_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_win32_concurrency_contract_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/win32_concurrency_contract_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_win32_concurrency_contract_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_win32_console_output_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/win32_console_output_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_win32_console_output_proofs PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_cbi_state_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/cbi_state_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_cbi_state_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_cbi_record_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/cbi_record_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_cbi_record_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_symbolic_range_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/symbolic_range_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_symbolic_range_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_refined_extent_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/refined_extent_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_refined_extent_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_typed_prefix_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/typed_prefix_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_typed_prefix_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_class_range_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/class_range_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_class_range_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_readonly_nested_loop_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/readonly_nested_loop_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_readonly_nested_loop_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_quantified_record_read_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/quantified_record_read_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_quantified_record_read_proofs PROPERTIES LABELS integration TIMEOUT 120)
    if (UNIX)
        add_test(NAME daemon_linux_utf8_path_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
            "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/linux_utf8_path_proofs.py" $<TARGET_FILE:Crucible>)
        set_tests_properties(daemon_linux_utf8_path_proofs PROPERTIES LABELS integration TIMEOUT 120)
        add_test(NAME daemon_linux_process_backend_guards COMMAND "${Python3_EXECUTABLE}" -E -u
            "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/linux_process_backend_guards.py" $<TARGET_FILE:Crucible>)
        set_tests_properties(daemon_linux_process_backend_guards PROPERTIES LABELS integration TIMEOUT 120)
    endif()
    add_test(NAME daemon_cbi_byte_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/cbi_byte_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_cbi_byte_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_process_exit_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/process_exit_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_process_exit_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_payload_relocation_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/payload_relocation_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_payload_relocation_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_tagged_union_state_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/tagged_union_state_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_tagged_union_state_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_immutable_shared_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/immutable_shared_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_immutable_shared_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_record_input_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/record_input_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_record_input_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_abstract_trust_boundary_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/abstract_trust_boundary_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_abstract_trust_boundary_proofs PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_compilation_timing COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/compilation_timing.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_compilation_timing PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_terminal COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/terminal.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_terminal PROPERTIES LABELS integration TIMEOUT 150)
    add_test(NAME terminal_input_probe COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/terminal.py" "$<TARGET_FILE:CrucibleTest>" --probe)
    set_tests_properties(terminal_input_probe PROPERTIES LABELS integration TIMEOUT 150)
    add_test(NAME lsp_editor COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/lsp.py" $<TARGET_FILE:Crucible>)
    add_test(NAME daemon_lsp_editor COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/lsp.py" $<TARGET_FILE:Crucible> --editor)
    set_tests_properties(daemon_lsp_editor PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME mcp_protocol COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/mcp_integration.py" $<TARGET_FILE:Crucible> --protocol-only)
    add_test(NAME mcp_workspace COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/mcp_integration.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(mcp_protocol mcp_workspace PROPERTIES LABELS integration TIMEOUT 90)
    if(WIN32)
        add_executable(WorkspaceConsoleTest
            src/driver/daemon/workspace_console.cpp
            src/tests/daemon/workspace_console_helper.cpp)
        target_include_directories(WorkspaceConsoleTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_features(WorkspaceConsoleTest PRIVATE cxx_std_20)
        add_test(NAME workspace_console_helper COMMAND "${Python3_EXECUTABLE}" -E -u
            "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/workspace_console.py" $<TARGET_FILE:WorkspaceConsoleTest> --helper-only)
        set_tests_properties(workspace_console_helper PROPERTIES LABELS integration TIMEOUT 90)
        add_test(NAME workspace_console COMMAND "${Python3_EXECUTABLE}" -E -u
            "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/workspace_console.py" $<TARGET_FILE:Crucible>)
        set_tests_properties(workspace_console PROPERTIES LABELS integration TIMEOUT 90)
    endif()
    add_test(NAME manifest_batch COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/manifest/batch.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(manifest_batch PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME manifest_generated_object COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/manifest/generated_object.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(manifest_generated_object PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME manifest_generated_immutable_storage COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/manifest/generated_immutable_storage.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(manifest_generated_immutable_storage PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME manifest_shell_no_lsp COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/manifest/no_lsp.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(manifest_shell_no_lsp PROPERTIES LABELS integration TIMEOUT 90)
    add_test(NAME daemon_native_incremental COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/native_incremental.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_native_incremental PROPERTIES LABELS integration TIMEOUT 90)
    add_test(NAME daemon_semantic_replay COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/semantic_replay.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_semantic_replay PROPERTIES LABELS integration TIMEOUT 90)
    add_test(NAME daemon_registration_replay COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/registration_replay.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_registration_replay PROPERTIES LABELS integration TIMEOUT 90)

    add_test(NAME daemon_test_evidence COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/test_evidence.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_test_evidence PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_test_progress COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/test_progress.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_test_progress PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_native_function_granularity COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/native_function_granularity.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_native_function_granularity PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_native_function_granularity_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/native_function_granularity.py" $<TARGET_FILE:Crucible> --proofs)
    set_tests_properties(daemon_native_function_granularity_proofs PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_native_harness COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/native_harness.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_native_harness PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME daemon_native_retained COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/native_retained.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_native_retained PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_native_debug_retained COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/native_debug_retained.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_native_debug_retained PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_native_meta_inline COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/native_meta_inline.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_native_meta_inline PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_native_literal_identity COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/native_literal_identity.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_native_literal_identity PROPERTIES LABELS integration TIMEOUT 120)
    add_test(NAME daemon_executable_generations COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/daemon/executable_generation_shell.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(daemon_executable_generations PROPERTIES LABELS integration TIMEOUT 90)
    add_test(NAME manifest_shell COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/manifest/shell.py" $<TARGET_FILE:Crucible> --native)
    add_test(NAME native_libraries COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/libraries/native.py" $<TARGET_FILE:Crucible>)
    add_test(NAME source_location COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/libraries/source_location.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(source_location PROPERTIES LABELS integration TIMEOUT 150)
    add_test(NAME phase_functions COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/libraries/phase_functions.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(phase_functions PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME test_diagnostics COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/libraries/test_diagnostics.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(test_diagnostics PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME test_diagnostic_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/libraries/test_diagnostic_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(test_diagnostic_proofs PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME string_view_proofs COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/libraries/string_view_proofs.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(string_view_proofs PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME source_provider_cbi COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/libraries/source_provider_cbi.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(source_provider_cbi PROPERTIES LABELS integration TIMEOUT 180)
    add_test(NAME library_global_state COMMAND "${Python3_EXECUTABLE}" -E -u
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/libraries/global_state.py" $<TARGET_FILE:Crucible>)
    set_tests_properties(library_global_state PROPERTIES LABELS integration TIMEOUT 300)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME native_tls_dso COMMAND "${Python3_EXECUTABLE}" -E -u
            "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/libraries/tls.py" $<TARGET_FILE:Crucible>)
        set_tests_properties(native_tls_dso PROPERTIES LABELS integration TIMEOUT 150)
    endif()
    set_tests_properties(runner_self_test daemon_integration
        lsp_editor manifest_shell native_libraries PROPERTIES LABELS integration)
    # The dedicated compiler-test executable runs semantic and executable
    # conformance fixtures without a separate compiler process per case.
    add_test(NAME native_conformance COMMAND $<TARGET_FILE:CrucibleTest> --conformance)
    set_tests_properties(native_conformance PROPERTIES LABELS conformance TIMEOUT 1800)
    # Bound the continuous LSP smoke test even if a pipe read/write stalls.
    set_tests_properties(runner_self_test lsp_editor PROPERTIES TIMEOUT 30)
    # These are multi-case runners, each with its own operation timeout.
    set_tests_properties(daemon_integration manifest_shell native_libraries PROPERTIES TIMEOUT 1800)
endif()
