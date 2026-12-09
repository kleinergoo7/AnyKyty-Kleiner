cmake_minimum_required(VERSION 3.20)
project(native_backend_rust_probe CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(RN_PROBE_WINDOWS_STATIC_ONLY "Link but do not run Windows link_test (static validation only)" OFF)
set(RN_PROBE_RUST_TARGET "" CACHE STRING "Rust target triple; empty selects from CMAKE_SYSTEM_NAME")
if(NOT RN_PROBE_CARGO)
    unset(RN_PROBE_CARGO CACHE)
    find_program(RN_PROBE_CARGO NAMES cargo REQUIRED)
endif()
message(STATUS "rn_probe cargo: ${RN_PROBE_CARGO}")

if(NOT RN_PROBE_RUST_TARGET)
    if(WIN32)
        set(RN_PROBE_RUST_TARGET "x86_64-pc-windows-gnu")
    else()
        set(RN_PROBE_RUST_TARGET "x86_64-unknown-linux-gnu")
    endif()
endif()
if(WIN32 AND NOT RN_PROBE_RUST_TARGET STREQUAL "x86_64-pc-windows-gnu")
    message(FATAL_ERROR "probe supports x86_64-pc-windows-gnu only, got ${RN_PROBE_RUST_TARGET}")
endif()

set(RN_PROBE_LIB "${CMAKE_BINARY_DIR}/native-backend-rust/${RN_PROBE_RUST_TARGET}/release/libnative_backend_probe.a")

set(RN_PROBE_CARGO_ENV "CARGO_NET_OFFLINE=true")
if(WIN32)
    get_filename_component(rnProbeCompilerDir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    get_filename_component(rnProbeCompilerName "${CMAKE_CXX_COMPILER}" NAME)
    string(REGEX REPLACE "\\+\\+$" "" rnProbeCcName "${rnProbeCompilerName}")
    string(REGEX REPLACE "clang\\+\\+" "clang" rnProbeCcCandidate "${rnProbeCcName}")
    if(EXISTS "${rnProbeCompilerDir}/${rnProbeCcCandidate}" AND NOT rnProbeCcCandidate STREQUAL rnProbeCcName)
        set(RN_PROBE_CARGO_ENV "${RN_PROBE_CARGO_ENV};CC_x86_64_pc_windows_gnu=${rnProbeCompilerDir}/${rnProbeCcCandidate}")
    elseif(EXISTS "${rnProbeCompilerDir}/x86_64-w64-mingw32-gcc")
        set(RN_PROBE_CARGO_ENV "${RN_PROBE_CARGO_ENV};CC_x86_64_pc_windows_gnu=${rnProbeCompilerDir}/x86_64-w64-mingw32-gcc")
    endif()
    if(EXISTS "${rnProbeCompilerDir}/x86_64-w64-mingw32-ar" AND EXISTS "${rnProbeCompilerDir}/x86_64-w64-mingw32-gcc")
        set(RN_PROBE_CARGO_ENV "${RN_PROBE_CARGO_ENV};AR_x86_64_pc_windows_gnu=${rnProbeCompilerDir}/x86_64-w64-mingw32-ar;CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER=${rnProbeCompilerDir}/x86_64-w64-mingw32-gcc")
    endif()
endif()

add_custom_command(
    OUTPUT "${RN_PROBE_LIB}"
    COMMAND ${CMAKE_COMMAND} -E env ${RN_PROBE_CARGO_ENV}
        "${RN_PROBE_CARGO}" build --release --locked --offline --lib
        --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml"
        --target "${RN_PROBE_RUST_TARGET}"
        --target-dir "${CMAKE_BINARY_DIR}/native-backend-rust"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/lib.rs" "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml" "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.lock"
    VERBATIM USES_TERMINAL)
add_custom_target(rn_probe_staticlib DEPENDS "${RN_PROBE_LIB}")

add_library(rn_probe STATIC IMPORTED GLOBAL)
set_target_properties(rn_probe PROPERTIES IMPORTED_LOCATION "${RN_PROBE_LIB}")
add_dependencies(rn_probe rn_probe_staticlib)
target_include_directories(rn_probe INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
if(WIN32)
    target_link_libraries(rn_probe INTERFACE ws2_32 bcrypt userenv ntdll synchronization)
else()
    target_link_libraries(rn_probe INTERFACE pthread dl m)
endif()

add_executable(rn_probe_link_test cpp/link_test.cpp)
target_link_libraries(rn_probe_link_test PRIVATE rn_probe)
if(NOT WIN32)
    add_test(NAME rn_probe_link_test COMMAND rn_probe_link_test)
    enable_testing()
endif()

add_executable(rn_probe_cpp_bench cpp/bench.cpp)
