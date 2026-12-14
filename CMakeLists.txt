## @file
# @brief Builds the exchange, command-line tools and CTest suites.
# @see README.md for the supported toolchain and preset commands.

cmake_minimum_required(VERSION 3.28)
project(ComputeTrade VERSION 0.1.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "This initial Simplx/TCP implementation targets Linux")
endif()

## @brief Probe for a compiler spelling of C++26 before configuring Simplx†.
# CMake 3.28 may lack that mapping even when the compiler supports the mode.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("-std=c++26" COMPUTE_TRADE_HAS_CXX26)
if(COMPUTE_TRADE_HAS_CXX26)
    set(CMAKE_CXX26_STANDARD_COMPILE_OPTION "-std=c++26")
    set(CMAKE_CXX26_EXTENSION_COMPILE_OPTION "-std=gnu++26")
else()
    check_cxx_compiler_flag("-std=c++2c" COMPUTE_TRADE_HAS_CXX2C)
    if(NOT COMPUTE_TRADE_HAS_CXX2C)
        message(FATAL_ERROR "Select a C++26-capable compiler, e.g. CXX=g++-16")
    endif()
    set(CMAKE_CXX26_STANDARD_COMPILE_OPTION "-std=c++2c")
    set(CMAKE_CXX26_EXTENSION_COMPILE_OPTION "-std=gnu++2c")
endif()
set(CMAKE_CXX_STANDARD 26)
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES
    CMAKE_CXX26_STANDARD_COMPILE_OPTION CMAKE_CXX26_EXTENSION_COMPILE_OPTION)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

include(CTest)
option(COMPUTE_TRADE_ACCEPTANCE_LIVE "Register live exchange acceptance tests" OFF)
option(COMPUTE_TRADE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(COMPUTE_TRADE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all
        -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
endif()
set(SIMPLX_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../simplx" CACHE PATH
    "Path to the rthickling/simplx checkout (tested at afe6a481344c21dcd5f30cc3057f22e59406f695)")
if(NOT EXISTS "${SIMPLX_SOURCE_DIR}/include/simplx.h" OR NOT EXISTS "${SIMPLX_SOURCE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "Simplx checkout missing. Clone github.com/rthickling/simplx beside this project, or set SIMPLX_SOURCE_DIR.")
endif()
## @brief Add the local Simplx† engine without configuring its standalone tests and tutorials.
set(compute_trade_testing ${BUILD_TESTING})
set(BUILD_TESTING OFF)
set(SIMPLX_BUILD_TUTORIALS OFF CACHE BOOL "Build Simplx tutorials" FORCE)
add_subdirectory("${SIMPLX_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/simplx" EXCLUDE_FROM_ALL)
set(BUILD_TESTING ${compute_trade_testing})

## @brief Share project headers and compiler diagnostics across C++ targets.
add_library(compute_trade_headers INTERFACE)
target_include_directories(compute_trade_headers INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(compute_trade_headers INTERFACE -Wall -Wextra -Wpedantic -Werror)

option(COMPUTE_TRADE_FLAT_PRICE_DIRECTORY "Use std::flat_map for the matcher's price directories" OFF)
if(COMPUTE_TRADE_FLAT_PRICE_DIRECTORY OR BUILD_TESTING)
    include(CheckCXXSourceCompiles)
    check_cxx_source_compiles("#include <flat_map>
        int main() { std::flat_map<int, int> prices; return prices.size(); }"
        COMPUTE_TRADE_HAS_FLAT_MAP)
endif()
if(COMPUTE_TRADE_FLAT_PRICE_DIRECTORY)
    if(NOT COMPUTE_TRADE_HAS_FLAT_MAP)
        message(FATAL_ERROR "The flat price directory requires a standard library with std::flat_map")
    endif()
    target_compile_definitions(compute_trade_headers INTERFACE COMPUTE_TRADE_FLAT_PRICE_DIRECTORY)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(JSON_C REQUIRED IMPORTED_TARGET json-c)

## @brief Link the exchange CLI to the actor† implementation and its internal dependencies.
add_library(compute_trade_exchange STATIC src/app.cpp src/ingress_order.cpp src/order_transport.cpp src/workers.cpp)
target_link_libraries(compute_trade_exchange PUBLIC compute_trade_headers PRIVATE engine PkgConfig::JSON_C)
option(COMPUTE_TRADE_BACKPRESSURE_TELEMETRY "Compile matcher backpressure telemetry" OFF)
configure_file(src/build_options.hpp.in generated/compute_trade/build_options.hpp @ONLY)
target_include_directories(compute_trade_exchange PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")

add_executable(ct_exchange src/main.cpp)
target_link_libraries(ct_exchange PRIVATE compute_trade_exchange)

## @brief Build the positive control used to verify fresh Event† backing allocation measurements.
add_executable(ct_event_page_probe tools/event_page_positive_control.cpp)
target_link_libraries(ct_event_page_probe PRIVATE compute_trade_headers engine)

## @brief Give the debug-symbol probe stable machine addresses and route malloc through its wrapper.
option(COMPUTE_TRADE_EVENT_PAGE_PROBE "Capture Simplx Event backing allocations" OFF)
if(COMPUTE_TRADE_EVENT_PAGE_PROBE)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR NOT CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo"
        OR COMPUTE_TRADE_SANITIZERS)
        message(FATAL_ERROR "The Event page probe requires GCC RelWithDebInfo without sanitizers")
    endif()
    foreach(target IN ITEMS ct_exchange ct_event_page_probe)
        target_sources(${target} PRIVATE tools/event_page_wrap.cpp)
        target_link_options(${target} PRIVATE -no-pie -Wl,--wrap=malloc)
    endforeach()
endif()

## @brief Build the TCP injector† and the separate in-process matcher† benchmark.
add_executable(ct_injector src/injector.cpp)
target_link_libraries(ct_injector PRIVATE compute_trade_headers PkgConfig::JSON_C)

add_executable(ct_matcher_bench src/matcher_bench.cpp)
target_link_libraries(ct_matcher_bench PRIVATE compute_trade_headers engine)

## @brief Register portable unit and integration tests and the host-dependent isolation check.
if(BUILD_TESTING)
    add_executable(ingress_order_test tests/ingress_order_test.cpp)
    target_include_directories(ingress_order_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(ingress_order_test PRIVATE compute_trade_exchange)
    add_test(NAME ingress_order COMMAND ingress_order_test)
    add_executable(matcher_test tests/matcher_test.cpp)
    target_link_libraries(matcher_test PRIVATE compute_trade_headers)
    add_test(NAME matcher COMMAND matcher_test)
    if(COMPUTE_TRADE_HAS_FLAT_MAP AND NOT COMPUTE_TRADE_FLAT_PRICE_DIRECTORY)
        add_executable(matcher_flat_test tests/matcher_test.cpp)
        target_link_libraries(matcher_flat_test PRIVATE compute_trade_headers)
        target_compile_definitions(matcher_flat_test PRIVATE COMPUTE_TRADE_FLAT_PRICE_DIRECTORY)
        add_test(NAME matcher_flat COMMAND matcher_flat_test)
    endif()
    add_executable(market_wire_test tests/market_wire_test.cpp)
    target_include_directories(market_wire_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(market_wire_test PRIVATE compute_trade_headers engine)
    add_test(NAME market_wire COMMAND market_wire_test)
    add_executable(optiq_encode_test tests/optiq_encode_test.cpp)
    target_link_libraries(optiq_encode_test PRIVATE compute_trade_headers)
    add_test(NAME optiq_encode COMMAND optiq_encode_test)
    add_executable(simplx_alignment_test tests/simplx_alignment_test.cpp)
    target_link_libraries(simplx_alignment_test PRIVATE compute_trade_headers engine)
    add_test(NAME simplx_alignment COMMAND simplx_alignment_test)
    set_tests_properties(simplx_alignment PROPERTIES TIMEOUT 15)
    find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
    set(live_loopback "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/with_loopback.py")
    add_test(NAME exchange_integration COMMAND ${live_loopback} "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration_test.py"
        "$<TARGET_FILE:ct_exchange>" "$<TARGET_FILE:ct_injector>")
    set_tests_properties(exchange_integration PROPERTIES TIMEOUT 60)
    add_test(NAME redzone_isolation COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/isolation_test.py"
        "$<TARGET_FILE:ct_exchange>")
    set_tests_properties(redzone_isolation PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        TIMEOUT 30 SKIP_RETURN_CODE 77)
    add_test(NAME acceptance_framework COMMAND "${Python3_EXECUTABLE}"
        -m unittest discover -s acceptance -t . -v)
    set_tests_properties(acceptance_framework PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/tests"
        LABELS framework TIMEOUT 30)

    ## @brief Register serial groups that drive a fresh live exchange for each case.
    if(COMPUTE_TRADE_ACCEPTANCE_LIVE)
        foreach(group IN ITEMS book flow transport)
            add_test(NAME acceptance_${group} COMMAND ${live_loopback} "${Python3_EXECUTABLE}"
                -m acceptance.runner --group "${group}" --exchange "$<TARGET_FILE:ct_exchange>"
                --injector "$<TARGET_FILE:ct_injector>")
            set_tests_properties(acceptance_${group} PROPERTIES
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/tests"
                LABELS acceptance RUN_SERIAL TRUE TIMEOUT 120)
        endforeach()
    endif()
endif()
