# Standalone host test for the Phase 0.5 ResourceBroker facade.
#
# This directory is intentionally NOT wired into core/kyty/CMakeLists.txt by
# Workstream F (no existing files modified). Configure it directly:
#   cmake -S core/kyty/graphics/native_backend/tests -B /tmp/rage-broker-test
#   cmake --build /tmp/rage-broker-test && ctest --test-dir /tmp/rage-broker-test
# A future integrator may add_subdirectory(tests) from a native_backend parent
# CMake; the project()/enable_testing() calls below are top-level-only so
# that remains a one-line change. Note the broker .cpp files are already
# picked up by kyty_gpu's graphics/**/*.cpp glob; this target exists to give
# the broker a GPU-free test binary.
cmake_minimum_required(VERSION 3.20)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(native_backend_resource_broker_tests LANGUAGES CXX)
    enable_testing()
endif()

add_executable(native_backend_resource_broker_tests
    resourceBrokerTest.cpp
    ../resourceBroker/resourceBroker.cpp
    ../resourceBroker/commandTemplate.cpp)
target_include_directories(native_backend_resource_broker_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
target_compile_definitions(native_backend_resource_broker_tests PRIVATE NATIVE_BACKEND_RESOURCE_BROKER_TEST_MAIN=1)
target_compile_features(native_backend_resource_broker_tests PRIVATE cxx_std_20)

add_test(NAME native_backend_resource_broker COMMAND native_backend_resource_broker_tests)
set_tests_properties(native_backend_resource_broker PROPERTIES
    PASS_REGULAR_EXPRESSION "native_backend_resource_broker: ok"
    FAIL_REGULAR_EXPRESSION "FAILED")

# Adapter-layer test (MemoryTrackerBackingStore range tokens, fake timeline
# handoff gate). The TU is macro-guarded the same way as
# resourceBrokerTest.cpp, so kyty_gpu's graphics/**/*.cpp glob still sees an
# empty TU there. The real MemoryTracker/GuestMirror/Vulkan-backed classes
# need ANYPS5_KYTY (set by the kyty_gpu target) and are compile-checked in
# that build instead; this target covers the GPU-free logic over fakes.
add_executable(native_backend_adapter_tests
    adapterTest.cpp
    ../adapter/memoryTrackerBacking.cpp
    ../adapter/timelineSync.cpp
    ../resourceBroker/resourceBroker.cpp
    ../resourceBroker/commandTemplate.cpp)
target_include_directories(native_backend_adapter_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
target_compile_definitions(native_backend_adapter_tests PRIVATE NATIVE_BACKEND_ADAPTER_TEST_MAIN=1)
target_compile_features(native_backend_adapter_tests PRIVATE cxx_std_20)

add_test(NAME native_backend_adapter COMMAND native_backend_adapter_tests)
set_tests_properties(native_backend_adapter PROPERTIES
    PASS_REGULAR_EXPRESSION "native_backend_adapter: ok"
    FAIL_REGULAR_EXPRESSION "FAILED")
# Backend tests (composite + compute), GPU-free (fake dispatch injected).
add_executable(native_backend_backend_tests
    backendTest.cpp
    ../backend/nativeBackend.cpp
    ../backend/vulkanBackend.cpp
    ../production/templateStore.cpp
    ../resourceBroker/resourceBroker.cpp
    ../resourceBroker/commandTemplate.cpp)
target_include_directories(native_backend_backend_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../.." "${CMAKE_CURRENT_SOURCE_DIR}/../../../3rdparty/Vulkan-Headers/include")
target_compile_definitions(native_backend_backend_tests PRIVATE NATIVE_BACKEND_BACKEND_TEST_MAIN=1)
target_compile_features(native_backend_backend_tests PRIVATE cxx_std_20)
add_test(NAME native_backend_backend COMMAND native_backend_backend_tests)

add_executable(native_backend_compute_backend_tests
    computeBackendTest.cpp
    ../backend/nativeBackend.cpp
    ../backend/vulkanBackend.cpp
    ../production/templateStore.cpp
    ../resourceBroker/resourceBroker.cpp
    ../resourceBroker/commandTemplate.cpp)
target_include_directories(native_backend_compute_backend_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../.." "${CMAKE_CURRENT_SOURCE_DIR}/../../../3rdparty/Vulkan-Headers/include")
target_compile_definitions(native_backend_compute_backend_tests PRIVATE NATIVE_BACKEND_COMPUTE_BACKEND_TEST_MAIN=1)
target_compile_features(native_backend_compute_backend_tests PRIVATE cxx_std_20)
add_test(NAME native_backend_compute_backend COMMAND native_backend_compute_backend_tests)


add_executable(native_backend_draw_backend_tests
    drawBackendTest.cpp
    ../backend/nativeBackend.cpp
    ../backend/vulkanBackend.cpp
    ../production/templateStore.cpp
    ../resourceBroker/resourceBroker.cpp
    ../resourceBroker/commandTemplate.cpp)
target_include_directories(native_backend_draw_backend_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../.." "${CMAKE_CURRENT_SOURCE_DIR}/../../../3rdparty/Vulkan-Headers/include")
# Macro name follows the test TU's guard (NATIVE_BACKEND_DRAW_BACKEND_TEST_MAIN).
target_compile_definitions(native_backend_draw_backend_tests PRIVATE NATIVE_BACKEND_DRAW_BACKEND_TEST_MAIN=1)
target_compile_features(native_backend_draw_backend_tests PRIVATE cxx_std_20)
add_test(NAME native_backend_draw_backend COMMAND native_backend_draw_backend_tests)

# Production-wiring test (factory stack, generation hardening, template
# persistence). Macro-guarded the same way, so kyty_gpu's glob sees an empty
# TU there while production/*.cpp are real production TUs for that build.
add_executable(native_backend_production_tests
    productionTest.cpp
    ../production/productionBroker.cpp
    ../production/templateStore.cpp
    ../adapter/memoryTrackerBacking.cpp
    ../adapter/timelineSync.cpp
    ../resourceBroker/resourceBroker.cpp
    ../resourceBroker/commandTemplate.cpp)
target_include_directories(native_backend_production_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
target_compile_definitions(native_backend_production_tests PRIVATE NATIVE_BACKEND_PRODUCTION_TEST_MAIN=1)
target_compile_features(native_backend_production_tests PRIVATE cxx_std_20)
add_test(NAME native_backend_production COMMAND native_backend_production_tests)
set_tests_properties(native_backend_production PROPERTIES
    PASS_REGULAR_EXPRESSION "native_backend_production: ok"
    FAIL_REGULAR_EXPRESSION "FAILED")

# Production-test ANYPS5_KYTY macro-variant (TESTS-S3B): the same sources as
# native_backend_production_tests plus productionTestStubs.cpp, compiled with
# ANYPS5_KYTY=1 so the timeline-validity section of productionTest.cpp (the
# null-device VulkanTimelineSemaphore checks, compiled out of the stock
# target) is exercised GPU-free. The standalone configure has no generated
# cmake_config.h -- core/kyty/CMakeLists.txt configure_file()s it into the
# kyty_gpu build dir, and common/config.h includes it unconditionally -- so
# generate a minimal stub carrying only the macros of
# core/kyty/cmake/cmake_config.h.in into the build dir, exposed only to
# this target. It mirrors the main build's defaults (version 0.3.0,
# strict-manifest OFF, OFFICIAL/FORK/FINAL undefined); the platform /
# compiler / build tokens follow this standalone configure instead.
# Minimal extra includes, verified against the compiled TUs' header chain:
# KytyShim/include (kernel/memory.h via regionDefinitions.h) and the repo
# Vulkan-Headers + fmt (via vulkanCommon.h). VMA, SPIRV-Headers,
# magic_enum, imgui and core/libs are not needed by this chain and are
# intentionally omitted. OPTIONAL: skipped with its ctest entry when the
# Shim/3rdparty headers are absent from the tree.
get_filename_component(_nb_anyps5_repo_root "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)
if(EXISTS "${_nb_anyps5_repo_root}/core/libs/prx/libSceAgcDriver/KytyShim/include/kernel/memory.h" AND
   EXISTS "${_nb_anyps5_repo_root}/3rdparty/Vulkan-Headers/include/vulkan/vulkan.hpp" AND
   EXISTS "${_nb_anyps5_repo_root}/3rdparty/fmt/include/fmt/format.h")
    if(WIN32)
        set(_nb_anyps5_platform KYTY_PLATFORM_WINDOWS)
    else()
        set(_nb_anyps5_platform KYTY_PLATFORM_LINUX)
    endif()
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        set(_nb_anyps5_compiler KYTY_COMPILER_CLANG)
    else()
        set(_nb_anyps5_compiler KYTY_COMPILER_GCC)
    endif()
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        set(_nb_anyps5_build KYTY_BUILD_DEBUG)
    else()
        set(_nb_anyps5_build KYTY_BUILD_RELEASE)
    endif()
    set(_nb_anyps5_stub_dir "${CMAKE_CURRENT_BINARY_DIR}/production_anyps5_stubs")
    set(_nb_anyps5_config "")
    string(APPEND _nb_anyps5_config "#pragma once\n")
    string(APPEND _nb_anyps5_config "/* Generated by tests/CMakeLists.txt for the standalone ANYPS5_KYTY variant; mirrors core/kyty/cmake/cmake_config.h.in defaults. */\n")
    string(APPEND _nb_anyps5_config "#define KYTY_VERSION \"0.3.0\"\n")
    string(APPEND _nb_anyps5_config "#define KYTY_BUILD_REPOSITORY \"\"\n")
    string(APPEND _nb_anyps5_config "#define KYTY_RELEASE_TAG \"\"\n")
    string(APPEND _nb_anyps5_config "#define KYTY_PLATFORM ${_nb_anyps5_platform}\n")
    string(APPEND _nb_anyps5_config "#define KYTY_COMPILER ${_nb_anyps5_compiler}\n")
    string(APPEND _nb_anyps5_config "#define KYTY_TOOLCHAIN \"${CMAKE_CXX_COMPILER_ID}-ld\"\n")
    string(APPEND _nb_anyps5_config "#define KYTY_BUILD ${_nb_anyps5_build}\n")
    string(APPEND _nb_anyps5_config "#define KYTY_STRICT_PIPELINE_MANIFEST_DEFAULT 0\n")
    file(WRITE "${_nb_anyps5_stub_dir}/cmake_config.h" "${_nb_anyps5_config}")
    add_executable(native_backend_production_anyps5_tests
        productionTest.cpp
        productionTestStubs.cpp
        ../production/productionBroker.cpp
        ../production/templateStore.cpp
        ../adapter/memoryTrackerBacking.cpp
        ../adapter/timelineSync.cpp
        ../resourceBroker/resourceBroker.cpp
        ../resourceBroker/commandTemplate.cpp)
    target_include_directories(native_backend_production_anyps5_tests PRIVATE
        "${_nb_anyps5_stub_dir}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../.."
        "${_nb_anyps5_repo_root}/core/libs/prx/libSceAgcDriver/KytyShim/include"
        "${_nb_anyps5_repo_root}/3rdparty/Vulkan-Headers/include"
        "${_nb_anyps5_repo_root}/3rdparty/fmt/include")
    target_compile_definitions(native_backend_production_anyps5_tests PRIVATE
        ANYPS5_KYTY=1
        NATIVE_BACKEND_PRODUCTION_TEST_MAIN=1
        NATIVE_BACKEND_PRODUCTION_ANYPS5_TEST_MAIN=1)
    target_compile_features(native_backend_production_anyps5_tests PRIVATE cxx_std_20)
    add_test(NAME native_backend_production_anyps5 COMMAND native_backend_production_anyps5_tests)
    set_tests_properties(native_backend_production_anyps5 PROPERTIES
        PASS_REGULAR_EXPRESSION "native_backend_production: ok"
        FAIL_REGULAR_EXPRESSION "FAILED")
    unset(_nb_anyps5_platform)
    unset(_nb_anyps5_compiler)
    unset(_nb_anyps5_build)
    unset(_nb_anyps5_stub_dir)
    unset(_nb_anyps5_config)
else()
    message(STATUS "native_backend_production_anyps5_tests skipped: KytyShim/Vulkan-Headers/fmt headers not found under ${_nb_anyps5_repo_root}")
endif()
unset(_nb_anyps5_repo_root)

add_executable(native_backend_template_wiring_tests
    templateWiringTest.cpp
    ../backend/nativeBackend.cpp
    ../backend/vulkanBackend.cpp
    ../production/templateStore.cpp
    ../resourceBroker/resourceBroker.cpp
    ../resourceBroker/commandTemplate.cpp)
target_include_directories(native_backend_template_wiring_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../.." "${CMAKE_CURRENT_SOURCE_DIR}/../../../3rdparty/Vulkan-Headers/include")
target_compile_definitions(native_backend_template_wiring_tests PRIVATE NATIVE_BACKEND_TEMPLATE_WIRING_TEST_MAIN=1)
target_compile_features(native_backend_template_wiring_tests PRIVATE cxx_std_20)
add_test(NAME native_backend_template_wiring COMMAND native_backend_template_wiring_tests)

# Native-module host regression tests (prefixScan / argsGen / visibility /
# meshlet / renderGraph): pure host logic over fake descriptors, no Vulkan
# device. Each TU is macro-guarded the same way, so kyty_gpu's
# graphics/**/*.cpp glob sees empty TUs there. Modules pull in
# vulkanBackend.h (types/dispatch only), hence the Vulkan-Headers include;
# renderGraph additionally needs the broker TUs it validates against.
foreach(native_module prefix_scan args_gen visibility meshlet)
    string(TOUPPER ${native_module} native_module_upper)
    if(native_module STREQUAL "prefix_scan")
        set(native_module_src prefixScan)
    elseif(native_module STREQUAL "args_gen")
        set(native_module_src argsGen)
    elseif(native_module STREQUAL "visibility")
        set(native_module_src visibility)
    else()
        set(native_module_src meshlet)
    endif()
    add_executable(native_backend_${native_module}_tests
        ${native_module_src}Test.cpp
        ../${native_module_src}.cpp)
    target_include_directories(native_backend_${native_module}_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../.." "${CMAKE_CURRENT_SOURCE_DIR}/../../../3rdparty/Vulkan-Headers/include")
    target_compile_definitions(native_backend_${native_module}_tests PRIVATE NATIVE_BACKEND_${native_module_upper}_TEST_MAIN=1)
    target_compile_features(native_backend_${native_module}_tests PRIVATE cxx_std_20)
    add_test(NAME native_backend_${native_module} COMMAND native_backend_${native_module}_tests)
endforeach()
# PASS_REGULAR_EXPRESSION matches each TU's own success line (the imported
# differential tests keep their original summary formats).
set_tests_properties(native_backend_prefix_scan PROPERTIES
    PASS_REGULAR_EXPRESSION "native_backend_prefix_scan: ok"
    FAIL_REGULAR_EXPRESSION "FAILED")
set_tests_properties(native_backend_args_gen PROPERTIES
    PASS_REGULAR_EXPRESSION "argsGenHostTest: PASS="
    FAIL_REGULAR_EXPRESSION "FAIL=[1-9]")
set_tests_properties(native_backend_visibility PROPERTIES
    PASS_REGULAR_EXPRESSION "VISIBILITY_HOST_TEST pass="
    FAIL_REGULAR_EXPRESSION "fail=[1-9]")
set_tests_properties(native_backend_meshlet PROPERTIES
    PASS_REGULAR_EXPRESSION "meshlet host test: PASS"
    FAIL_REGULAR_EXPRESSION "meshlet host test: FAIL")

add_executable(native_backend_render_graph_tests
    renderGraphTest.cpp
    ../renderGraph.cpp
    ../resourceBroker/resourceBroker.cpp
    ../resourceBroker/commandTemplate.cpp)
target_include_directories(native_backend_render_graph_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../.." "${CMAKE_CURRENT_SOURCE_DIR}/../../../3rdparty/Vulkan-Headers/include")
target_compile_definitions(native_backend_render_graph_tests PRIVATE NATIVE_BACKEND_RENDER_GRAPH_TEST_MAIN=1)
target_compile_features(native_backend_render_graph_tests PRIVATE cxx_std_20)
add_test(NAME native_backend_render_graph COMMAND native_backend_render_graph_tests)
set_tests_properties(native_backend_render_graph PROPERTIES
    PASS_REGULAR_EXPRESSION "ALL PASS"
    FAIL_REGULAR_EXPRESSION "FAIL")

# PREFIX-ISO: independent synchronized capture/replay validation of the native
# prefix scan. Pure host TU (no Vulkan, no prefixScan.cpp, no production
# oracle): it parses KYTY_PREFIXSCAN_CAPTURE files written by renderCompute.cpp
# and validates them against a hand-written guest-semantics reference. No args
# runs its own synthetic self-test; a path argument replays a real capture.
#   cmake --build <build> --target native_backend_prefix_scan_capture_tests
#   ./native_backend_prefix_scan_capture_tests [capture.bin]
add_executable(native_backend_prefix_scan_capture_tests
    prefixScanCaptureTest.cpp)
target_compile_definitions(native_backend_prefix_scan_capture_tests PRIVATE NATIVE_BACKEND_PREFIX_SCAN_CAPTURE_TEST_MAIN=1)
target_compile_features(native_backend_prefix_scan_capture_tests PRIVATE cxx_std_20)
add_test(NAME native_backend_prefix_scan_capture COMMAND native_backend_prefix_scan_capture_tests)
set_tests_properties(native_backend_prefix_scan_capture PROPERTIES
    PASS_REGULAR_EXPRESSION "prefix_scan_capture: ok"
    FAIL_REGULAR_EXPRESSION "prefix_scan_capture: FAILED")

# // ACCEL-FIXTURE-STALE
# Host-only stale-indirect-args fixture (audit 5.3): pure producer/consumer
# generation+completion model, no production TUs, no Vulkan/game. The TU is
# macro-guarded so kyty_gpu's graphics/**/*.cpp glob sees an empty TU there.
add_executable(native_backend_stale_args_fixture_tests
    staleArgsFixtureTest.cpp)
target_compile_definitions(native_backend_stale_args_fixture_tests PRIVATE NATIVE_BACKEND_STALE_ARGS_FIXTURE_TEST_MAIN=1)
target_compile_features(native_backend_stale_args_fixture_tests PRIVATE cxx_std_20)
add_test(NAME native_backend_stale_args_fixture COMMAND native_backend_stale_args_fixture_tests)
set_tests_properties(native_backend_stale_args_fixture PROPERTIES
    PASS_REGULAR_EXPRESSION "native_backend_stale_args_fixture: ok"
    FAIL_REGULAR_EXPRESSION "FAILED")

# // ACCEL-FIXTURE-ORDER
# Host-only producer/consumer + label-ordering + defer-not-skip fixture
# (audit 5.3-5.5): discrete-event model, independent checker, naive variant
# must be caught. Macro-guarded TU (empty TU in kyty_gpu glob).
add_executable(native_backend_producer_consumer_fixture_tests
    producerConsumerFixtureTest.cpp)
target_compile_definitions(native_backend_producer_consumer_fixture_tests PRIVATE NATIVE_BACKEND_PRODUCER_CONSUMER_FIXTURE_TEST_MAIN=1)
target_compile_features(native_backend_producer_consumer_fixture_tests PRIVATE cxx_std_20)
add_test(NAME native_backend_producer_consumer_fixture COMMAND native_backend_producer_consumer_fixture_tests)
set_tests_properties(native_backend_producer_consumer_fixture PROPERTIES
    PASS_REGULAR_EXPRESSION "native_backend_producer_consumer_fixture: ok"
    FAIL_REGULAR_EXPRESSION "FAILED")

# // ACCEL-ACTIVATION
# Persistent activation records + state machine (evidence separated from
# activation; identity-bound to exe/impl/shape/device). Host-only.
add_executable(native_backend_activation_tests
    activationStateTest.cpp
    ../activation/ActivationRecord.cpp)
target_include_directories(native_backend_activation_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
target_compile_definitions(native_backend_activation_tests PRIVATE NATIVE_BACKEND_ACTIVATION_TEST_MAIN=1)
target_compile_features(native_backend_activation_tests PRIVATE cxx_std_20)
add_test(NAME native_backend_activation COMMAND native_backend_activation_tests)
set_tests_properties(native_backend_activation PROPERTIES
    PASS_REGULAR_EXPRESSION "native_backend_activation: ok"
    FAIL_REGULAR_EXPRESSION "FAILED")
