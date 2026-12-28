# Version-pinned experimental MSYS2 clang64 LLVM22 target package layout.
set(CRUCIBLE_WINDOWS_CROSS_ROOT "" CACHE PATH "Directory prepared by prepare.sh")
if(NOT IS_ABSOLUTE "${CRUCIBLE_WINDOWS_CROSS_ROOT}")
    message(FATAL_ERROR "Set CRUCIBLE_WINDOWS_CROSS_ROOT to an absolute prepared directory")
endif()
get_filename_component(_cross_root "${CRUCIBLE_WINDOWS_CROSS_ROOT}" REALPATH)
set(_clang64 "${_cross_root}/msys/clang64")
set(LLVM_MINGW_ROOT "${_cross_root}/toolchain" CACHE PATH "" FORCE)
set(MSYS2_CLANG64_ROOT "${_clang64}/opt/llvm22" CACHE PATH "" FORCE)
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CRUCIBLE_WINDOWS_CROSS_ROOT)
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/windows-clang64-cross.cmake")
list(PREPEND CMAKE_FIND_ROOT_PATH "${_clang64}")
list(PREPEND CMAKE_PREFIX_PATH "${MSYS2_CLANG64_ROOT}" "${_clang64}")
set(LLVM_DIR "${MSYS2_CLANG64_ROOT}/lib/cmake/llvm" CACHE PATH "" FORCE)
set(LLD_DIR "${MSYS2_CLANG64_ROOT}/lib/cmake/lld" CACHE PATH "" FORCE)
set(ZLIB_USE_STATIC_LIBS TRUE CACHE BOOL "Use target static zlib" FORCE)
set(CMAKE_EXE_LINKER_FLAGS_INIT
    "-nostdlib++ -L\"${MSYS2_CLANG64_ROOT}/lib\" -L\"${_clang64}/lib\"")
set(CMAKE_CXX_STANDARD_LIBRARIES
    "-lc++ -lc++abi -lunwind -lkernel32 -luser32 -lgdi32 -lwinspool -lshell32 -lole32 -loleaut32 -luuid -lcomdlg32 -ladvapi32"
    CACHE STRING "Pinned clang64 static C++ runtime and Windows system libraries" FORCE)
