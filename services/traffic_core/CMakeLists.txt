cmake_minimum_required(VERSION 3.20)
project(traffic_core VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Включаем опции компиляции (Runtime Config и Compile-time Constants)
include(cmake/options.cmake)

# Глобальные оптимизации для HFT Hot Path (согласно стандарту кодирования)
if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    add_compile_options(-O2 -march=native -mavx2 -flto)
    add_link_options(-flto)
    add_compile_definitions(QUILL_ACTIVE_LOG_LEVEL=${QUILL_COMPILE_ACTIVE_LOG_LEVEL})
else()
    add_compile_definitions(QUILL_ACTIVE_LOG_LEVEL=QUILL_LOG_LEVEL_TRACE_L3)
endif()

# Интеграция 3rd party
add_subdirectory(3rd_party/quill)
add_subdirectory(3rd_party/concurrentqueue)

# ZeroMQ (Microservice Communication)
find_package(PkgConfig REQUIRED)
pkg_check_modules(ZMQ REQUIRED IMPORTED_TARGET libzmq)
# Create a common alias for easy linkage
if(TARGET PkgConfig::ZMQ AND NOT TARGET ZMQ::ZMQ)
    add_library(ZMQ::ZMQ ALIAS PkgConfig::ZMQ)
endif()

# OpenMP for parallel computing
find_package(OpenMP REQUIRED)

# ============================
# MODULES (Архитектура системы)
# ============================
add_subdirectory(src/modules/router)
add_subdirectory(src/modules/data_provider)
add_subdirectory(src/modules/decision_engine)
add_subdirectory(src/modules/core)
add_subdirectory(src/modules/daemon)

# ============================
# EXECUTABLE: TRAFFIC CORE
# ============================
add_executable(traffic_core
    src/main.cpp
)

target_include_directories(traffic_core PRIVATE src)

# Композиция архитектуры
target_link_libraries(traffic_core PRIVATE
    quill::quill
    concurrentqueue
    traffic_router
    traffic_data_provider
    traffic_decision_engine
    traffic_core_core
    ZMQ::ZMQ
)

# ============================
# EXECUTABLE: GRAPH BUILDER (Offline)
# ============================
option(TRAFFIC_BUILD_GRAPH_BUILDER "Build graph builder utility" OFF)
if(TRAFFIC_BUILD_GRAPH_BUILDER)
    add_subdirectory(src/graph_builder)
endif()


# ============================
# TESTS
# ============================
option(TRAFFIC_BUILD_TESTS "Build unit and functional tests" ON)

if(TRAFFIC_BUILD_TESTS)
    enable_testing()
    add_executable(test_functional tests/test_functional.cpp)
    target_include_directories(test_functional PRIVATE 
        src/modules/router/include 
        src/modules/data_provider/include
        src/modules/decision_engine/include
        src/common
        src
        3rd_party/doctest
    )
    target_link_libraries(test_functional PRIVATE 
        traffic_router
        traffic_data_provider
        traffic_decision_engine
        quill::quill
        concurrentqueue
        ZMQ::ZMQ
    )

    add_executable(test_cap tests/test_cap.cpp)
    target_include_directories(test_cap PRIVATE
        src/modules/router/include
        src/common
        src
    )
    target_link_libraries(test_cap PRIVATE traffic_router)
    add_test(NAME directed_cap_policy COMMAND test_cap)
    set_tests_properties(directed_cap_policy PROPERTIES TIMEOUT 15)

    add_executable(test_cap_runtime tests/test_cap_runtime.cpp)
    target_include_directories(test_cap_runtime PRIVATE
        src/modules/core/include
        src/modules/data_provider/include
        src/modules/router/include
        src/common
        src
    )
    target_link_libraries(test_cap_runtime PRIVATE traffic_data_provider traffic_router)
    add_test(NAME directed_cap_runtime COMMAND test_cap_runtime)
    set_tests_properties(directed_cap_runtime PROPERTIES TIMEOUT 15)

    add_executable(test_strict_fifo tests/test_strict_fifo.cpp)
    target_include_directories(test_strict_fifo PRIVATE src)
    target_link_libraries(test_strict_fifo PRIVATE traffic_core_core)

    add_executable(test_strict_micro_oracle tests/test_strict_micro_oracle.cpp)
    target_compile_options(test_strict_micro_oracle PRIVATE -O0)
    add_test(NAME strict_micro_oracle COMMAND test_strict_micro_oracle)
    set_tests_properties(strict_micro_oracle PROPERTIES TIMEOUT 15)

    add_executable(test_strict_production_replay tests/test_strict_production_replay.cpp)
    target_include_directories(test_strict_production_replay PRIVATE src)
    target_link_libraries(test_strict_production_replay PRIVATE traffic_core_core)
    add_test(NAME strict_production_replay COMMAND test_strict_production_replay)
    set_tests_properties(strict_production_replay PROPERTIES TIMEOUT 15)

    add_executable(test_exact_so_production_oracle tests/test_exact_so_production_oracle.cpp)
    target_include_directories(test_exact_so_production_oracle PRIVATE src)
    target_link_libraries(test_exact_so_production_oracle PRIVATE traffic_core_core)
    add_test(NAME exact_so_production_oracle COMMAND test_exact_so_production_oracle)
    set_tests_properties(exact_so_production_oracle PROPERTIES TIMEOUT 30)

    add_executable(test_strict_priority_merge tests/test_strict_priority_merge.cpp)
    target_include_directories(test_strict_priority_merge PRIVATE src)
    target_link_libraries(test_strict_priority_merge PRIVATE traffic_core_core)
    add_test(NAME strict_priority_merge COMMAND test_strict_priority_merge)
    set_tests_properties(strict_priority_merge PROPERTIES TIMEOUT 15)

    add_executable(test_single_fifo_kinematics tests/test_single_fifo_kinematics.cpp)
    target_include_directories(test_single_fifo_kinematics PRIVATE src)
    target_link_libraries(test_single_fifo_kinematics PRIVATE traffic_core_core)
    add_test(NAME single_fifo_kinematics COMMAND test_single_fifo_kinematics)
    set_tests_properties(single_fifo_kinematics PROPERTIES TIMEOUT 15)

    add_executable(test_single_fifo_coffman tests/test_single_fifo_coffman.cpp)
    target_include_directories(test_single_fifo_coffman PRIVATE src)
    target_link_libraries(test_single_fifo_coffman PRIVATE traffic_core_core)
    add_test(NAME single_fifo_coffman COMMAND test_single_fifo_coffman)
    set_tests_properties(single_fifo_coffman PROPERTIES TIMEOUT 15)

    add_executable(test_single_fifo_cap_release_return tests/test_single_fifo_cap_release_return.cpp)
    target_include_directories(test_single_fifo_cap_release_return PRIVATE src)
    target_link_libraries(test_single_fifo_cap_release_return PRIVATE traffic_core_core)
    add_test(NAME single_fifo_cap_release_return COMMAND test_single_fifo_cap_release_return)
    set_tests_properties(single_fifo_cap_release_return PROPERTIES TIMEOUT 15)

    add_executable(test_exact_tiny_cap_oracle tests/test_exact_tiny_cap_oracle.cpp)
    add_test(NAME exact_tiny_cap_oracle COMMAND test_exact_tiny_cap_oracle)
    set_tests_properties(exact_tiny_cap_oracle PROPERTIES TIMEOUT 15)

    add_executable(test_hyperbolic_tau_contract tests/test_hyperbolic_tau_contract.cpp)
    target_include_directories(test_hyperbolic_tau_contract PRIVATE src)
    target_link_libraries(test_hyperbolic_tau_contract PRIVATE traffic_core_core)
    add_test(NAME hyperbolic_tau_contract COMMAND test_hyperbolic_tau_contract)
    set_tests_properties(hyperbolic_tau_contract PROPERTIES TIMEOUT 15)

    add_executable(throughput_benchmark tests/throughput_benchmark.cpp)
    target_include_directories(throughput_benchmark PRIVATE 
        src/modules/router/include 
        src/common
        src
        3rd_party/doctest
    )
    target_link_libraries(throughput_benchmark PRIVATE 
        traffic_router
        quill::quill
        concurrentqueue
        ZMQ::ZMQ
    )

    add_executable(simulation_benchmark tests/simulation_benchmark.cpp)
    target_include_directories(simulation_benchmark PRIVATE 
        src/modules/router/include 
        src/modules/data_provider/include
        src/modules/decision_engine/include
        src/modules/core/include
        src/common
        src
        3rd_party/doctest
    )
    target_link_libraries(simulation_benchmark PRIVATE 
        traffic_router
        traffic_data_provider
        traffic_decision_engine
        traffic_core_core
        quill::quill
        concurrentqueue
        ZMQ::ZMQ
    )

    add_executable(test_kazan_f2 tests/test_kazan_f2.cpp)
    target_include_directories(test_kazan_f2 PRIVATE src src/modules/router/include)
    target_link_libraries(test_kazan_f2 PRIVATE traffic_router quill::quill)

    add_executable(router_algorithms_comparison tests/router_algorithms_comparison.cpp)
    target_include_directories(router_algorithms_comparison PRIVATE 
        src/modules/router/include 
        src/common
        src
        3rd_party/doctest
    )
    target_link_libraries(router_algorithms_comparison PRIVATE 
        traffic_router
        quill::quill
    )

    add_executable(router_multithreading_comparison tests/router_multithreading_comparison.cpp)
    target_include_directories(router_multithreading_comparison PRIVATE 
        src/modules/router/include 
        src/common
        src
        3rd_party/doctest
    )
    target_link_libraries(router_multithreading_comparison PRIVATE 
        traffic_router
        quill::quill
        pthread
    )
endif()
