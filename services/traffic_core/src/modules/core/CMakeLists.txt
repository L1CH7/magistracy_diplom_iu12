add_library(traffic_core_core STATIC
    src/traffic_engine.cpp
    src/telemetry_worker.cpp
)

target_include_directories(traffic_core_core PUBLIC include)
target_include_directories(traffic_core_core PRIVATE ../../../../src) # for common and other modules

target_link_libraries(traffic_core_core PUBLIC
    traffic_router
    traffic_data_provider
    traffic_decision_engine
    concurrentqueue
    ZMQ::ZMQ
)

if(TRAFFIC_BUILD_TESTS AND TRAFFIC_BUILD_DEMAND_TAPE_TEST)
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    add_library(traffic_demand_tape STATIC src/demand_tape.cpp)
    target_include_directories(traffic_demand_tape PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../..")
    target_link_libraries(traffic_demand_tape PRIVATE OpenSSL::Crypto)
endif()
