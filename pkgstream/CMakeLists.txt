# Standalone CPU-only build of the PS5 package-streaming reader.
#
# Produces the shared library target `libpkgstream` (output libpkgstream.so on
# Linux, libpkgstream.dll on native Windows, pkgstream.dll.so for winelib) from
# the vendored KytyPS5 sources under core/kyty/common/pkg, plus the
# Common::ArchiveReader base (core/kyty/common/archiveReader.cpp) and the
# extern "C" shim (core/libs/prx/libc/src/pkgstream.cpp).
#
# Deliberately independent from the main AnyKyty build: no app.elf, no Vulkan,
# no GPU precompile. Configure with: cmake -S pkgstream -B <build> -G Ninja
# and build with: cmake --build <build> -j2

cmake_minimum_required(VERSION 3.20)
project(AnyKytyPkgStream CXX)

option(ANYPS5_WINELIB "Build the Windows sources as a native winelib ELF binary" OFF)
option(PKGSTREAM_STATIC_TEST "Compile the CPU test and the reader into one winelib executable" OFF)

if(ANYPS5_WINELIB)
    # winegcc defines _WIN32.  Keep it for the Windows API headers, but do not
    # let libstdc++ select its Windows wchar_t std::filesystem::path ABI: the
    # host libstdc++ is built with the POSIX char path ABI.  Source files use
    # __WINE__ for the few Win32 path calls that need an A/W conversion.
    set(PKGSTREAM_WINELIB_FLAGS -U_WIN32)
else()
    set(PKGSTREAM_WINELIB_FLAGS "")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Repo root is the parent of this directory (the worktree root).
set(PKGSTREAM_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH "AnyKyty worktree root")
set(KYTY_DIR "${PKGSTREAM_ROOT}/core/kyty")
set(LIBC_INCLUDE_DIR "${PKGSTREAM_ROOT}/core/libs/prx/libc/include")

if(NOT EXISTS "${KYTY_DIR}/common/pkg/packageSource.h")
	message(FATAL_ERROR "Vendored pkg sources not found under ${KYTY_DIR}/common/pkg")
endif()
if(NOT EXISTS "${KYTY_DIR}/common/archiveReader.h")
	message(FATAL_ERROR "Vendored archiveReader.h not found under ${KYTY_DIR}/common")
endif()
if(NOT EXISTS "${PKGSTREAM_ROOT}/core/libs/prx/libc/src/pkgstream.cpp")
	message(FATAL_ERROR "pkgstream shim not found under core/libs/prx/libc/src")
endif()

# Minimal cmake_config.h for common/config.h (standalone build only).
# The vendored sources only key off KYTY_PLATFORM; the rest is informational.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
	set(PKGSTREAM_COMPILER "GCC")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
	set(PKGSTREAM_COMPILER "CLANG")
else()
	message(FATAL_ERROR "libpkgstream standalone build supports GCC or Clang, not ${CMAKE_CXX_COMPILER_ID}")
endif()
# WIN32 is false for a Linux-hosted MinGW cross-compiler without a toolchain
# file, so also detect the Windows target from the compiler name. Native
# MinGW/MSVC builds keep working through WIN32.
if(WIN32 OR ANYPS5_WINELIB OR CMAKE_CXX_COMPILER MATCHES "w64-mingw32|mingw32")
    set(PKGSTREAM_PLATFORM "1") # KYTY_PLATFORM_WINDOWS
else()
    set(PKGSTREAM_PLATFORM "5") # KYTY_PLATFORM_LINUX
endif()
set(PKGSTREAM_BUILD "2")    # KYTY_BUILD_RELEASE
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake_config.h.in"
               "${CMAKE_CURRENT_BINARY_DIR}/generated/cmake_config.h" @ONLY)

file(GLOB PKG_SOURCES CONFIGURE_DEPENDS
	"${KYTY_DIR}/common/pkg/*.cpp"
	"${KYTY_DIR}/common/pkg/kraken/*.cpp")

set(PKGSTREAM_COMMON_SOURCES
	${PKG_SOURCES}
	"${KYTY_DIR}/common/archiveReader.cpp"
	"${PKGSTREAM_ROOT}/core/libs/prx/libc/src/pkgstream.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkgArchiveHooks.cpp")

if(PKGSTREAM_STATIC_TEST)
    add_executable(pkgstream_cpu_test
        ${PKGSTREAM_COMMON_SOURCES}
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_pkgstream_cpu.cpp")
    target_compile_definitions(pkgstream_cpu_test PRIVATE PKGSTREAM_BUILD_DLL=1)
    target_include_directories(pkgstream_cpu_test PRIVATE
        "${KYTY_DIR}" "${LIBC_INCLUDE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_compile_options(pkgstream_cpu_test PRIVATE -fexceptions -fPIC -Wall -Wextra ${PKGSTREAM_WINELIB_FLAGS})
    if(ANYPS5_MARCH)
        target_compile_options(pkgstream_cpu_test PRIVATE "-march=${ANYPS5_MARCH}")
    endif()
    if(ANYPS5_MTUNE)
        target_compile_options(pkgstream_cpu_test PRIVATE "-mtune=${ANYPS5_MTUNE}")
    endif()
elseif(ANYPS5_WINELIB)
    # Winelib builds both a real ELF shared object with Wine module metadata
    # (pkgstream.dll.so) and an executable that imports it through the Win32
    # loader.  The module is named pkgstream.dll, so the launcher's app
    # directory needs an unprefixed pkgstream.dll entry; the file itself keeps
    # the .dll.so suffix so its format is unambiguous.
    set(PKGSTREAM_WINELIB_SPEC "${CMAKE_CURRENT_BINARY_DIR}/pkgstream.spec")
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/winelib/pkgstream.spec"
                   "${PKGSTREAM_WINELIB_SPEC}" COPYONLY)
    set(PKGSTREAM_WINELIB_DLL "${CMAKE_CURRENT_BINARY_DIR}/pkgstream.dll.so")
    set(PKGSTREAM_WINELIB_IMPLIB "${CMAKE_CURRENT_BINARY_DIR}/libpkgstream.a")
    set(PKGSTREAM_WINELIB_DLL_LINK "${CMAKE_CURRENT_BINARY_DIR}/pkgstream.dll")

    add_library(pkgstream_winelib_objects OBJECT ${PKGSTREAM_COMMON_SOURCES})
    target_compile_definitions(pkgstream_winelib_objects PRIVATE PKGSTREAM_BUILD_DLL=1)
    target_include_directories(pkgstream_winelib_objects PRIVATE
        "${KYTY_DIR}" "${LIBC_INCLUDE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_compile_options(pkgstream_winelib_objects PRIVATE
        -fexceptions -fPIC -Wall -Wextra ${PKGSTREAM_WINELIB_FLAGS})
    if(ANYPS5_MARCH)
        target_compile_options(pkgstream_winelib_objects PRIVATE "-march=${ANYPS5_MARCH}")
    endif()
    if(ANYPS5_MTUNE)
        target_compile_options(pkgstream_winelib_objects PRIVATE "-mtune=${ANYPS5_MTUNE}")
    endif()

    add_custom_command(
        OUTPUT "${PKGSTREAM_WINELIB_DLL}" "${PKGSTREAM_WINELIB_IMPLIB}"
               "${PKGSTREAM_WINELIB_DLL_LINK}"
        COMMAND "${CMAKE_CXX_COMPILER}" -m64 -shared
                "-Wl,--out-implib,${PKGSTREAM_WINELIB_IMPLIB}"
                $<TARGET_OBJECTS:pkgstream_winelib_objects>
                "${PKGSTREAM_WINELIB_SPEC}"
                -o "${PKGSTREAM_WINELIB_DLL}"
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${PKGSTREAM_WINELIB_DLL_LINK}"
        COMMAND "${CMAKE_COMMAND}" -E create_symlink
                "pkgstream.dll.so" "${PKGSTREAM_WINELIB_DLL_LINK}"
        DEPENDS pkgstream_winelib_objects "${PKGSTREAM_WINELIB_SPEC}"
        COMMAND_EXPAND_LISTS
        VERBATIM)
    add_custom_target(pkgstream_winelib_dll ALL
        DEPENDS "${PKGSTREAM_WINELIB_DLL}" "${PKGSTREAM_WINELIB_DLL_LINK}")

    add_executable(pkgstream_cpu_test
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_pkgstream_cpu.cpp")
    target_include_directories(pkgstream_cpu_test PRIVATE "${LIBC_INCLUDE_DIR}")
    target_compile_options(pkgstream_cpu_test PRIVATE ${PKGSTREAM_WINELIB_FLAGS})
    target_link_libraries(pkgstream_cpu_test PRIVATE "${PKGSTREAM_WINELIB_IMPLIB}")
    add_dependencies(pkgstream_cpu_test pkgstream_winelib_dll)
else()
    add_library(libpkgstream SHARED ${PKGSTREAM_COMMON_SOURCES})
    if(WIN32)
        set_target_properties(libpkgstream PROPERTIES OUTPUT_NAME "libpkgstream" PREFIX "")
    else()
        set_target_properties(libpkgstream PROPERTIES OUTPUT_NAME "pkgstream")
    endif()
    target_compile_definitions(libpkgstream PRIVATE PKGSTREAM_BUILD_DLL=1)
    target_include_directories(libpkgstream PRIVATE
        "${KYTY_DIR}" "${LIBC_INCLUDE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/generated")
    if(MSVC)
        target_compile_options(libpkgstream PRIVATE /EHsc /O2 /W3)
    else()
        target_compile_options(libpkgstream PRIVATE -fexceptions -Wall -Wextra ${PKGSTREAM_WINELIB_FLAGS})
        if(ANYPS5_MARCH)
            target_compile_options(libpkgstream PRIVATE "-march=${ANYPS5_MARCH}")
        endif()
        if(ANYPS5_MTUNE)
            target_compile_options(libpkgstream PRIVATE "-mtune=${ANYPS5_MTUNE}")
        endif()
    endif()
    if(UNIX)
        target_link_libraries(libpkgstream PRIVATE dl pthread)
    endif()
    add_executable(pkgstream_cpu_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_pkgstream_cpu.cpp")
    target_include_directories(pkgstream_cpu_test PRIVATE "${LIBC_INCLUDE_DIR}")
    target_link_libraries(pkgstream_cpu_test PRIVATE libpkgstream)
endif()
