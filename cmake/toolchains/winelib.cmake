# Compile Windows source with Wine's Winelib compilers.
#
# winegcc/wineg++ are wrappers around the native Linux GCC backend.  They
# produce ELF objects and, depending on the target, .exe.so/.dll.so modules
# that Wine loads as Win32 modules.  No MinGW cross-compiler and no PE output
# are used.
#
# Usage:
#   cmake -S <dir> -B <build> -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/winelib.cmake \
#         -DANYPS5_WINELIB=ON
#
# The generated .exe launcher still needs a working Wine runtime.

if(NOT CMAKE_SYSTEM_NAME)
    set(CMAKE_SYSTEM_NAME Linux)
endif()

find_program(ANYPS5_WINEGCC winegcc)
find_program(ANYPS5_WINEGXX wineg++)
if(NOT ANYPS5_WINEGCC OR NOT ANYPS5_WINEGXX)
    message(FATAL_ERROR
        "winegcc/wineg++ were not found. Install Wine's development package "
        "(wine-devel on Fedora, wine64-dev on Debian/Ubuntu).")
endif()

set(CMAKE_C_COMPILER "${ANYPS5_WINEGCC}")
set(CMAKE_CXX_COMPILER "${ANYPS5_WINEGXX}")
set(CMAKE_CROSSCOMPILING FALSE)
