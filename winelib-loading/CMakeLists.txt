cmake_minimum_required(VERSION 3.20)
project(AnyKytyWinelibLoading CXX)

# Winelib-only loading-screen target.  It links the real Kyty compile-notice
# layout code and a native X11 window, so a winelib .exe.so can show the same
# "Compiling shaders" panel the runtime draws before the first game frame.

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

add_executable(loading_screen
    "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp"
    "${KYTY_SHIMM_DIR}/KytyShim/src/CompileNotice.cpp")

target_include_directories(loading_screen PRIVATE
    "${X11_INCLUDE_DIR}"
    "${KYTY_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${ANYPS5_ROOT}/core/libs"
    "${ANYPS5_ROOT}/3rdparty/fmt/include")

# wineg++ defines _WIN32.  Keep the host libstdc++ POSIX filesystem ABI; this
# target uses X11 and does not need the Win32 path ABI.
target_compile_options(loading_screen PRIVATE -U_WIN32 -fexceptions -Wall -Wextra)
target_link_libraries(loading_screen PRIVATE X11)
