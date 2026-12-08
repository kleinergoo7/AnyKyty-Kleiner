cmake_minimum_required(VERSION 3.20)
project(AnyKytyWinelibLoading CXX)

# Winelib-only loading-screen target.  It builds:
#   anykyty_loading.dll.so           ELF DLL with the real Kyty compile-notice
#                                    layout and a native X11 window
#   loading_screen.exe.so            ELF executable importing that DLL
#   loading_screen.exe               generated winelib launcher
#
# No Windows PE files are produced.

if(NOT ANYPS5_WINELIB)
    message(FATAL_ERROR "Configure with -DANYPS5_WINELIB=ON and cmake/toolchains/winelib.cmake")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(ANYPS5_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH "AnyKyty worktree root")
set(KYTY_DIR "${ANYPS5_ROOT}/core/kyty")
set(KYTY_SHIMM_DIR "${ANYPS5_ROOT}/core/libs/prx/libSceAgcDriver")

if(NOT EXISTS "${KYTY_SHIMM_DIR}/KytyShim/src/CompileNotice.cpp")
    message(FATAL_ERROR "CompileNotice.cpp was not found under ${KYTY_SHIMM_DIR}")
endif()

set(KYTY_PLATFORM "5") # KYTY_PLATFORM_LINUX
set(KYTY_COMPILER "GCC")
set(KYTY_BUILD "RELEASE")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake_config.h.in"
               "${CMAKE_CURRENT_BINARY_DIR}/generated/cmake_config.h" @ONLY)

find_path(X11_INCLUDE_DIR X11/Xlib.h)
if(NOT X11_INCLUDE_DIR)
    message(FATAL_ERROR "X11 development headers were not found")
endif()

set(LOADING_SPEC "${CMAKE_CURRENT_BINARY_DIR}/anykyty_loading.spec")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/anykyty_loading.spec"
               "${LOADING_SPEC}" COPYONLY)
set(LOADING_DLL "${CMAKE_CURRENT_BINARY_DIR}/anykyty_loading.dll.so")
set(LOADING_IMPLIB "${CMAKE_CURRENT_BINARY_DIR}/libanykyty_loading.a")
set(LOADING_DLL_LINK "${CMAKE_CURRENT_BINARY_DIR}/anykyty_loading.dll")

add_library(loading_renderer_objects OBJECT
    "${CMAKE_CURRENT_SOURCE_DIR}/renderer.cpp"
    "${KYTY_SHIMM_DIR}/KytyShim/src/CompileNotice.cpp")
target_include_directories(loading_renderer_objects PRIVATE
    "${X11_INCLUDE_DIR}"
    "${KYTY_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${ANYPS5_ROOT}/core/libs"
    "${ANYPS5_ROOT}/3rdparty/fmt/include")
# wineg++ defines _WIN32.  Keep the host libstdc++ POSIX filesystem ABI; the
# Win32 calls used here do not need wide std::filesystem paths.
target_compile_options(loading_renderer_objects PRIVATE -U_WIN32 -fexceptions -Wall -Wextra)

add_custom_command(
    OUTPUT "${LOADING_DLL}" "${LOADING_IMPLIB}" "${LOADING_DLL_LINK}"
    COMMAND "${CMAKE_CXX_COMPILER}" -m64 -shared
            "-Wl,--out-implib,${LOADING_IMPLIB}"
            $<TARGET_OBJECTS:loading_renderer_objects>
            "${LOADING_SPEC}"
            -lX11
            -o "${LOADING_DLL}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${LOADING_DLL_LINK}"
    COMMAND "${CMAKE_COMMAND}" -E create_symlink
            "anykyty_loading.dll.so" "${LOADING_DLL_LINK}"
    DEPENDS loading_renderer_objects "${LOADING_SPEC}"
    COMMAND_EXPAND_LISTS
    VERBATIM)
add_custom_target(loading_renderer ALL
    DEPENDS "${LOADING_DLL}" "${LOADING_IMPLIB}" "${LOADING_DLL_LINK}")

add_executable(loading_screen "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp")
target_include_directories(loading_screen PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(loading_screen PRIVATE -U_WIN32)
target_link_libraries(loading_screen PRIVATE "${LOADING_IMPLIB}")
add_dependencies(loading_screen loading_renderer)
