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
