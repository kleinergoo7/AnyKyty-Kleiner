# Standalone host test for the Phase 0.5 ResourceBroker facade.
#
# This directory is intentionally NOT wired into core/kyty/CMakeLists.txt by
# Workstream F (no existing files modified). Configure it directly:
#   cmake -S core/kyty/graphics/rage_native/tests -B /tmp/rage-broker-test
#   cmake --build /tmp/rage-broker-test && ctest --test-dir /tmp/rage-broker-test
# A future integrator may add_subdirectory(tests) from a rage_native parent
# CMake; the project()/enable_testing() calls below are top-level-only so
# that remains a one-line change. Note the broker .cpp files are already
# picked up by kyty_gpu's graphics/**/*.cpp glob; this target exists to give
# the broker a GPU-free test binary.
cmake_minimum_required(VERSION 3.20)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(rage_native_resource_broker_tests LANGUAGES CXX)
    enable_testing()
endif()

add_executable(rage_native_resource_broker_tests
    resourceBrokerTest.cpp
    ../resourceBroker/resourceBroker.cpp
    ../resourceBroker/commandTemplate.cpp)
target_include_directories(rage_native_resource_broker_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
target_compile_definitions(rage_native_resource_broker_tests PRIVATE RAGE_NATIVE_RESOURCE_BROKER_TEST_MAIN=1)
target_compile_features(rage_native_resource_broker_tests PRIVATE cxx_std_20)

add_test(NAME rage_native_resource_broker COMMAND rage_native_resource_broker_tests)
set_tests_properties(rage_native_resource_broker PROPERTIES
    PASS_REGULAR_EXPRESSION "rage_native_resource_broker: ok"
    FAIL_REGULAR_EXPRESSION "FAILED")
