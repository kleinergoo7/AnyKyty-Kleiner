# Linux-hosted cross-compilation support: build the tools that must EXECUTE on
# the build machine with a native compiler, then expose them under the same
# target names the native build uses so every $<TARGET_FILE:...> reference
# and DEPENDS works unchanged.
#
# Required when CMAKE_CROSSCOMPILING is true (e.g. Windows llvm-mingw builds
# hosted on Linux): a cross-built nid_patcher.exe cannot run on the host.
# Name of the host-tools target for ExternalProject DEPENDS clauses.
# Empty for native builds.
set(ANYPS5_HOST_TOOLS_DEP "")
if(NOT CMAKE_CROSSCOMPILING)
    return()
endif()

set(ANYPS5_HOST_C_COMPILER "" CACHE FILEPATH "Native C compiler for build-time host tools (empty: CMake default)")
set(ANYPS5_HOST_CXX_COMPILER "" CACHE FILEPATH "Native C++ compiler for build-time host tools (empty: CMake default)")
if(ANYPS5_HOST_C_COMPILER STREQUAL "" OR ANYPS5_HOST_CXX_COMPILER STREQUAL "")
    find_program(anyps5HostC NAMES clang-20 clang gcc-14 gcc)
    find_program(anyps5HostCxx NAMES clang++-20 clang++ g++-14 g++)
    if(ANYPS5_HOST_C_COMPILER STREQUAL "")
        set(ANYPS5_HOST_C_COMPILER "${anyps5HostC}")
    endif()
    if(ANYPS5_HOST_CXX_COMPILER STREQUAL "")
        set(ANYPS5_HOST_CXX_COMPILER "${anyps5HostCxx}")
    endif()
    message(STATUS "Host tools compiler: ${ANYPS5_HOST_C_COMPILER} / ${ANYPS5_HOST_CXX_COMPILER}")
endif()
if(ANYPS5_HOST_C_COMPILER STREQUAL "" OR ANYPS5_HOST_CXX_COMPILER STREQUAL "")
    message(FATAL_ERROR "Cross-compiling needs native compilers for the host tools: set ANYPS5_HOST_C_COMPILER and ANYPS5_HOST_CXX_COMPILER")
endif()

include(ExternalProject)
cmake_host_system_information(RESULT anyps5HostCores QUERY NUMBER_OF_LOGICAL_CORES)
math(EXPR anyps5HostJobs "(${anyps5HostCores} + 1) / 2")
ExternalProject_Add(anyps5_host_tools
    SOURCE_DIR "${PROJECT_SOURCE_DIR}/tools/host"
    BINARY_DIR "${CMAKE_BINARY_DIR}/host-tools"
    CMAKE_GENERATOR "${CMAKE_GENERATOR}"
    CMAKE_ARGS
        -DCMAKE_BUILD_TYPE=Release
        -DCMAKE_C_COMPILER=${ANYPS5_HOST_C_COMPILER}
        -DCMAKE_CXX_COMPILER=${ANYPS5_HOST_CXX_COMPILER}
        -DANYPS5_SOURCE_DIR=${PROJECT_SOURCE_DIR}
    BUILD_COMMAND ${CMAKE_COMMAND} --build <BINARY_DIR> --target nid_patcher pe_import_first glslang-standalone sqlite_lemon sqlite_mkkeywordhash sqlite_mksourceid sqlite_jimsh --parallel ${anyps5HostJobs}
    INSTALL_COMMAND ""
    BUILD_ALWAYS ON
    BUILD_BYPRODUCTS
        "${CMAKE_BINARY_DIR}/host-tools/nid_patcher"
        "${CMAKE_BINARY_DIR}/host-tools/pe_import_first"
        "${CMAKE_BINARY_DIR}/host-tools/glslang/StandAlone/glslangValidator"
        "${CMAKE_BINARY_DIR}/host-tools/sqlite_lemon"
        "${CMAKE_BINARY_DIR}/host-tools/sqlite_mkkeywordhash"
        "${CMAKE_BINARY_DIR}/host-tools/sqlite_mksourceid"
        "${CMAKE_BINARY_DIR}/host-tools/sqlite_jimsh"
    EXCLUDE_FROM_ALL ON
)

# Imported executables with the native-build target names: every existing
# $<TARGET_FILE:nid_patcher> / DEPENDS nid_patcher keeps working.
# The binaries are declared as build byproducts of the host-tools project,
# so the outer Ninja orders the .prx rules after the host tools without
# needing file-level rules of its own.
add_executable(nid_patcher IMPORTED GLOBAL)
set_property(TARGET nid_patcher PROPERTY IMPORTED_LOCATION "${CMAKE_BINARY_DIR}/host-tools/nid_patcher")
add_dependencies(nid_patcher anyps5_host_tools)
add_executable(pe_import_first IMPORTED GLOBAL)
set_property(TARGET pe_import_first PROPERTY IMPORTED_LOCATION "${CMAKE_BINARY_DIR}/host-tools/pe_import_first")
add_dependencies(pe_import_first anyps5_host_tools)
foreach(anyps5SqliteTool IN ITEMS lemon mkkeywordhash mksourceid jimsh)
    add_executable(sqlite_${anyps5SqliteTool} IMPORTED GLOBAL)
    set_property(TARGET sqlite_${anyps5SqliteTool} PROPERTY IMPORTED_LOCATION "${CMAKE_BINARY_DIR}/host-tools/sqlite_${anyps5SqliteTool}")
    add_dependencies(sqlite_${anyps5SqliteTool} anyps5_host_tools)
endforeach()

# Name of the host-tools target for ExternalProject DEPENDS clauses below.
# Ordering the nested kyty configure after the host tools guarantees the
# validator binary exists when its path is validated.
set(ANYPS5_HOST_TOOLS_DEP anyps5_host_tools)
# The nested Kyty build embeds shaders with glslangValidator; a cross-built
# validator cannot run on the host, so use the vendored one built natively.
set(ANYPS5_KYTY_GLSLANG_VALIDATOR "${CMAKE_BINARY_DIR}/host-tools/glslang/StandAlone/glslangValidator"
    CACHE FILEPATH "Host glslangValidator for embedded shaders (cross builds)")
