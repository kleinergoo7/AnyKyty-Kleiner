# AnyKyty host build tools.
#
# Built with a NATIVE compiler (never the cross toolchain) and executed on the
# build machine while the main project targets another platform (Windows
# cross-compilation from Linux). The tools themselves are platform-independent:
# nid_patcher reads/writes ELF, PE/COFF and Mach-O files, pe_import_first
# reorders PE imports with standard C++ only, and glslang-standalone compiles
# the embedded shaders from the vendored glslang sources.
cmake_minimum_required(VERSION 3.25)
project(AnyKytyHostTools LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(ANYPS5_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "Root of the AnyPS5 tree")

add_executable(nid_patcher
    ${ANYPS5_SOURCE_DIR}/core/libs/nid/src/Sha1.cpp
    ${ANYPS5_SOURCE_DIR}/core/libs/nid/src/NidCompute.cpp
    ${ANYPS5_SOURCE_DIR}/core/libs/nid/src/NidResolver.cpp
    ${ANYPS5_SOURCE_DIR}/core/libs/nid/src/ExportExclusions.cpp
    ${ANYPS5_SOURCE_DIR}/core/libs/nid/src/ElfNidPatcher.cpp
    ${ANYPS5_SOURCE_DIR}/core/libs/nid/src/PeNidPatcher.cpp
    ${ANYPS5_SOURCE_DIR}/core/libs/nid/src/MachONidPatcher.cpp
    ${ANYPS5_SOURCE_DIR}/core/libs/nid/src/BinaryPatcherFactory.cpp
    ${ANYPS5_SOURCE_DIR}/core/libs/nid/src/main.cpp)
target_include_directories(nid_patcher PRIVATE ${ANYPS5_SOURCE_DIR}/core/libs/nid/include)

add_executable(pe_import_first
    ${ANYPS5_SOURCE_DIR}/core/libs/allocator/PeImportFirstMain.cpp
    ${ANYPS5_SOURCE_DIR}/core/libs/allocator/PeImportFirst.cpp)
target_include_directories(pe_import_first PRIVATE ${ANYPS5_SOURCE_DIR}/core/libs/allocator)

# SQLite amalgamation generators: single-file C tools, built for the host.
foreach(sqliteTool IN ITEMS lemon mkkeywordhash mksourceid)
    add_executable(sqlite_${sqliteTool} ${ANYPS5_SOURCE_DIR}/3rdparty/sqlite/tool/${sqliteTool}.c)
endforeach()
add_executable(sqlite_jimsh ${ANYPS5_SOURCE_DIR}/3rdparty/sqlite/autosetup/jimsh0.c)
target_compile_definitions(sqlite_jimsh PRIVATE HAVE_REALPATH)

set(GLSLANG_TESTS OFF)
set(GLSLANG_ENABLE_INSTALL OFF)
set(ENABLE_GLSLANG_BINARIES ON)
set(ENABLE_SPVREMAPPER OFF)
set(ENABLE_SPIRV ON)
set(ENABLE_OPT ON)
set(ALLOW_EXTERNAL_SPIRV_TOOLS OFF)
set(SPIRV-Headers_SOURCE_DIR "${ANYPS5_SOURCE_DIR}/3rdparty/SPIRV-Headers")
set(SPIRV_SKIP_EXECUTABLES ON)
set(SPIRV_SKIP_TESTS ON)
set(SPIRV_TOOLS_BUILD_STATIC ON)
set(SPIRV_WERROR OFF)
add_subdirectory("${ANYPS5_SOURCE_DIR}/3rdparty/SPIRV-Tools" "${CMAKE_BINARY_DIR}/spirv-tools" EXCLUDE_FROM_ALL)
include("${ANYPS5_SOURCE_DIR}/core/kyty/cmake/PatchSpirvTools.cmake")
set(BUILD_EXTERNAL OFF)
add_subdirectory("${ANYPS5_SOURCE_DIR}/3rdparty/glslang" "${CMAKE_BINARY_DIR}/glslang" EXCLUDE_FROM_ALL)
