cmake_minimum_required(VERSION 3.20)
project(traffic_core VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Включаем опции компиляции (Runtime Config и Compile-time Constants)
include(cmake/options.cmake)

# AVX2 — требование используемых заголовочных очередей, независимо от оптимизации.
add_compile_options(-mavx2)
# Глобальные оптимизации для HFT Hot Path (согласно стандарту кодирования)
if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    add_compile_options(-O2 -march=native -flto)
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
    add_executable(test_volume_forecast tests/test_volume_forecast.cpp)
    target_include_directories(test_volume_forecast PRIVATE
        src/modules/router/include src)
    add_test(NAME volume_forecast COMMAND test_volume_forecast)

    add_executable(test_temporal_zonal_potential_field tests/test_temporal_zonal_potential_field.cpp)
    target_include_directories(test_temporal_zonal_potential_field PRIVATE
        src/modules/router/include)
    add_test(NAME temporal_zonal_potential_field
        COMMAND test_temporal_zonal_potential_field)

    add_executable(test_temporal_zone_policy tests/test_temporal_zone_policy.cpp)
    target_include_directories(test_temporal_zone_policy PRIVATE
        src/modules/router/include src)
    add_test(NAME temporal_zone_policy COMMAND test_temporal_zone_policy)

    add_executable(test_routing_cost_contract tests/test_routing_cost_contract.cpp)
    target_include_directories(test_routing_cost_contract PRIVATE
        src/modules/router/include
        src
        3rd_party/doctest
    )
    add_test(NAME routing_cost_contract COMMAND test_routing_cost_contract)

    add_executable(test_traffic_engine_route_admission tests/test_traffic_engine_route_admission.cpp)
    target_include_directories(test_traffic_engine_route_admission PRIVATE
        src src/common src/modules/router/include src/modules/data_provider/include
        src/modules/decision_engine/include src/modules/core/include 3rd_party/doctest)
    target_link_libraries(test_traffic_engine_route_admission PRIVATE
        traffic_router traffic_data_provider traffic_decision_engine traffic_core_core
        quill::quill concurrentqueue ZMQ::ZMQ)
    add_test(NAME traffic_engine_route_admission COMMAND test_traffic_engine_route_admission)

    add_executable(test_oracle_policy tests/test_oracle_policy.cpp)
    target_include_directories(test_oracle_policy PRIVATE
        src/modules/router/include
        src/modules/data_provider/include
        src
        3rd_party/doctest
    )
    target_link_libraries(test_oracle_policy PRIVATE OpenMP::OpenMP_CXX)
    add_test(NAME oracle_policy COMMAND test_oracle_policy)

    add_executable(test_router_forecast tests/test_router_forecast.cpp)
    target_include_directories(test_router_forecast PRIVATE
        src src/common src/modules/router/include)
    target_link_libraries(test_router_forecast PRIVATE
        traffic_router quill::quill OpenMP::OpenMP_CXX)
    add_test(NAME router_forecast_integration
        COMMAND ${CMAKE_COMMAND}
            -DFIXTURE_GENERATOR=$<TARGET_FILE:test_oracle_policy>
            -DROUTER_TEST=$<TARGET_FILE:test_router_forecast>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_router_forecast.cmake)
    set_tests_properties(router_forecast_integration PROPERTIES TIMEOUT 180)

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

    add_test(NAME functional COMMAND test_functional)

    find_package(Python3 3.11 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME simulation_config
            COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_simulation_config.py
                    --binary $<TARGET_FILE:simulation_benchmark>)
    endif()

    add_executable(test_demand_tape tests/test_demand_tape.cpp)
    target_include_directories(test_demand_tape PRIVATE
        src/modules/core/include src)
    target_link_libraries(test_demand_tape PRIVATE traffic_core_core)
    add_test(NAME demand_tape COMMAND test_demand_tape)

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

    add_executable(test_engine_admission tests/test_engine_admission.cpp)
    target_include_directories(test_engine_admission PRIVATE
        src src/common src/modules/router/include src/modules/data_provider/include
        src/modules/decision_engine/include src/modules/core/include)
    target_link_libraries(test_engine_admission PRIVATE traffic_router traffic_data_provider
        traffic_decision_engine traffic_core_core quill::quill concurrentqueue ZMQ::ZMQ)
    add_test(NAME engine_admission
        COMMAND ${CMAKE_COMMAND}
            -DFIXTURE_GENERATOR=$<TARGET_FILE:test_oracle_policy>
            -DENGINE_TEST=$<TARGET_FILE:test_engine_admission>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_engine_admission.cmake)
    set_tests_properties(engine_admission PROPERTIES TIMEOUT 300)

    add_executable(test_engine_temporal_od tests/test_engine_temporal_od.cpp)
    target_include_directories(test_engine_temporal_od PRIVATE
        src src/common src/modules/router/include src/modules/data_provider/include
        src/modules/decision_engine/include src/modules/core/include)
    target_link_libraries(test_engine_temporal_od PRIVATE traffic_router traffic_data_provider
        traffic_decision_engine traffic_core_core quill::quill concurrentqueue ZMQ::ZMQ)
    add_test(NAME engine_temporal_od
        COMMAND ${CMAKE_COMMAND}
            -DFIXTURE_GENERATOR=$<TARGET_FILE:test_oracle_policy>
            -DENGINE_TEST=$<TARGET_FILE:test_engine_temporal_od>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_engine_temporal_od.cmake)
    set_tests_properties(engine_temporal_od PROPERTIES TIMEOUT 120)

    add_executable(prepare_oracle_zones src/graph_builder/prepare_oracle_zones.cpp)
    target_include_directories(prepare_oracle_zones PRIVATE src src/modules/router/include)

    add_executable(simulation_benchmark tests/simulation_benchmark.cpp)
    find_path(TOMLPLUSPLUS_INCLUDE_DIR toml++/toml.h REQUIRED)
    target_include_directories(simulation_benchmark PRIVATE
        ${TOMLPLUSPLUS_INCLUDE_DIR}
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
