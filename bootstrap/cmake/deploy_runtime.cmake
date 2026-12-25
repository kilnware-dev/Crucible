# vcpkg's app-local deployment can supply DLLs not represented by imported
# SHARED targets (notably dependencies of imported LLVM libraries).
file(MAKE_DIRECTORY "${DESTINATION}")
file(GLOB app_local_dlls "${SOURCE_DIR}/*.dll")
set(runtime_files ${RUNTIME_DLLS} ${app_local_dlls})
list(REMOVE_DUPLICATES runtime_files)
foreach(runtime IN LISTS runtime_files)
    get_filename_component(runtime_name "${runtime}" NAME)
    file(COPY_FILE "${runtime}" "${DESTINATION}/${runtime_name}" RESULT copy_result ONLY_IF_DIFFERENT)
    if(NOT copy_result STREQUAL "0")
        message(FATAL_ERROR "Cannot deploy ${runtime}: ${copy_result}")
    endif()
endforeach()
