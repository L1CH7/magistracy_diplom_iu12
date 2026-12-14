#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"
#include <algorithm>
#include <array>
#include <vector>
#include <iostream>
#include <random>
#include <chrono>
#include <atomic>
#include <thread>
#include <latch>
#include <barrier>

#include "router/compute/td_alt_router.hpp"
#include "router/control/volume_manager.hpp"
#include "router/control/router_manager.hpp"
#include "common/graph_types.hpp"
#include "common/thread_pool.hpp"
#include "common/logger.hpp"
#include "common/net/typed_endpoint.hpp"
#include "common/net/inproc_transport.hpp"
#include "common/net/message_pool.hpp"
#include "data_provider/agent_pool.hpp"
#include "data_provider/route_arena.hpp"
#include "data_provider/kinematics_system.hpp"
#include "decision_engine/mpr_engine.hpp"

using namespace traffic;
using namespace traffic::router::compute;
using namespace traffic::data_provider;
using namespace traffic::decision_engine;

TEST_CASE("ThreadPool closes admission atomically and resolves accepted tasks") {
    traffic::core::ThreadPool pool(1);
    std::latch task_started(1);
    std::latch release_task(1);
    std::atomic<int> executed{0};
    std::atomic<int> cancelled{0};
    std::atomic<bool> accepted{false};

    std::thread enqueue_thread([&] {
        accepted.store(pool.Enqueue([&] {
            task_started.count_down();
            release_task.wait();
            executed.fetch_add(1);
        }, [&] { cancelled.fetch_add(1); }), std::memory_order_release);
    });
    enqueue_thread.join();
    CHECK(accepted.load(std::memory_order_acquire));
    task_started.wait();
    CHECK(pool.PendingTasks() == 1);

    std::thread stopper([&] { pool.Stop(); });
    pool.WaitUntilClosed();
    std::atomic<bool> second_accepted{true};
    std::thread late_submitter([&] {
        second_accepted.store(pool.Enqueue([&] { executed.fetch_add(100); },
                                           [&] { cancelled.fetch_add(100); }),
                             std::memory_order_release);
    });
    late_submitter.join();
    CHECK_FALSE(second_accepted.load(std::memory_order_acquire));
    CHECK(pool.PendingTasks() == 1);
    release_task.count_down();
    stopper.join();

    CHECK(executed.load() + cancelled.load() == 1);
    CHECK(executed.load() <= 1);
    CHECK(pool.PendingTasks() == 0);
    pool.Stop();
    CHECK(pool.PendingTasks() == 0);
}

TEST_CASE("ThreadPool stopping paused pool resolves task exactly once") {
    traffic::core::ThreadPool pool(1);
    std::atomic<int> executed{0};
    std::atomic<int> cancelled{0};
    pool.SetPaused(true);
    CHECK(pool.Enqueue([&] { executed.fetch_add(1); }, [&] { cancelled.fetch_add(1); }));
    CHECK(pool.PendingTasks() == 1);
    pool.Stop();
    CHECK(executed.load() + cancelled.load() == 1);
    CHECK(pool.PendingTasks() == 0);
    CHECK_FALSE(pool.Enqueue([&] { executed.fetch_add(100); }, [&] { cancelled.fetch_add(100); }));
    pool.Stop();
    CHECK(executed.load() + cancelled.load() == 1);
    CHECK(pool.PendingTasks() == 0);
}

TEST_CASE("ThreadPool admission race with Stop resolves each accepted request") {
    for (int iteration = 0; iteration < 16; ++iteration) {
        traffic::core::ThreadPool pool(1);
        std::barrier start_gate(3);
        std::atomic<bool> accepted{false};
        std::atomic<int> executed{0};
        std::atomic<int> cancelled{0};

        std::thread submitter([&] {
            start_gate.arrive_and_wait();
            accepted.store(pool.Enqueue([&] { executed.fetch_add(1); },
                                         [&] { cancelled.fetch_add(1); }),
                           std::memory_order_release);
        });
        std::thread stopper([&] {
            start_gate.arrive_and_wait();
            pool.Stop();
        });
        start_gate.arrive_and_wait();
        submitter.join();
        stopper.join();

        const int outcomes = executed.load() + cancelled.load();
        CHECK(pool.PendingTasks() == 0);
        if (accepted.load(std::memory_order_acquire)) {
            CHECK(outcomes == 1);
        } else {
            CHECK(outcomes == 0);
        }
    }
}

TEST_CASE("ThreadPool destructor resolves paused accepted work") {
    std::atomic<int> executed{0};
    std::atomic<int> cancelled{0};
    {
        traffic::core::ThreadPool pool(1);
        pool.SetPaused(true);
        REQUIRE(pool.Enqueue([&] { executed.fetch_add(1); },
                             [&] { cancelled.fetch_add(1); }));
        CHECK(pool.PendingTasks() == 1);
    }
    CHECK(executed.load() + cancelled.load() == 1);
}

TEST_CASE("ThreadPool ClearTasks cancels queued work without completing running work") {
    traffic::core::ThreadPool pool(1);
    std::latch running_started(1);
    std::latch release_running(1);
    std::atomic<int> running_executed{0};
    std::atomic<int> queued_executed{0};
    std::atomic<int> queued_cancelled{0};

    REQUIRE(pool.Enqueue([&] {
        running_started.count_down();
        release_running.wait();
        running_executed.fetch_add(1);
    }));
    running_started.wait();
    REQUIRE(pool.Enqueue([&] { queued_executed.fetch_add(1); },
                         [&] { queued_cancelled.fetch_add(1); }));
    CHECK(pool.PendingTasks() == 2);

    pool.ClearTasks();
    CHECK(queued_cancelled.load() == 1);
    CHECK(queued_executed.load() == 0);
    CHECK(running_executed.load() == 0);
    CHECK(pool.PendingTasks() == 1);

    release_running.count_down();
    pool.WaitForAll();
    CHECK(running_executed.load() == 1);
    CHECK(queued_cancelled.load() == 1);
    CHECK(pool.PendingTasks() == 0);
    pool.Stop();
}

// Глобальный путь к данным для бенчмарка
static std::string g_data_dir = "";

TEST_CASE("Traffic Core Routing & Volume Management Functional Test") {
    // === ИНИЦИАЛИЗАЦИЯ ОБЩЕГО СОСТОЯНИЯ (Выполняется для каждого SUBCASE) ===
    
    // Граф-линия: 0 -> 1 -> 2 -> 3
    EdgeID row_ptr[] = {0, 1, 2, 3, 3};
    NodeID col_ind[] = {1, 2, 3};
    EdgeWeight weights[] = {100, 100, 100}; // T_free = 100s на сегмент
    
    GraphView view{row_ptr, col_ind, weights};
    uint32_t num_nodes = 4;

    EdgeWeight mpr_penalty[] = {0, 0, 0, 0};

    router::compute::TdAltRouter router(view, num_nodes);
    router::control::VolumeManager vol_manager(num_nodes);
    std::array<ExtendedAttributes, 4> edge_attrs{};
    for (auto& attrs : edge_attrs) {
        attrs.t_free_base = 100.0f;
        attrs.visual_capacity = 10;
        attrs.jam_capacity = 100;
        attrs.highway_class = 6;
    }
    const router::compute::TrafficCostInputs traffic_inputs{
        vol_manager.data(), edge_attrs.data(), nullptr, 1, mpr_penalty};
    AbsoluteTime start_time = 0;

    SUBCASE("1. Free Flow Routing (Traffic = false)") {
        MESSAGE("Testing A* Free Flow Routing on 4-node linear graph (0->1->2->3)");
        auto res = router.RouteFreeFlow(0, 3, start_time);
        
        CHECK(res.total_weight == 300);
        CHECK(res.path == std::vector<NodeID>{0, 1, 2, 3});
        CHECK(res.etas == std::vector<AbsoluteTime>{0, 100, 200, 300});
        MESSAGE("  [Result] Total weight: ", res.total_weight, "s (Expected 300s)");
    }

    SUBCASE("2. Dynamic Traffic with Empty Buckets") {
        MESSAGE("Testing Dynamic Traffic with zero occupancy in buckets...");
        auto res = router.RouteTraffic(0, 3, start_time, traffic_inputs);
        REQUIRE(res.has_value());
        CHECK(res->total_weight == 300);
    }

    SUBCASE("3. Dynamic Traffic with Congestion (BPR Penalty)") {
        MESSAGE("Testing Congestion Penalty (BPR) with 50 agents booked on segments 1->2...");
        std::vector<NodeID> sim_path = {1, 2};
        std::vector<AbsoluteTime> sim_etas = {50, 150}; 
        for(int i = 0; i < 50; ++i) vol_manager.book_route(sim_path, sim_etas);

        auto res = router.RouteTraffic(0, 3, start_time, traffic_inputs);
        REQUIRE(res.has_value());
        const auto occupancy_at = [&vol_manager](EdgeID edge, AbsoluteTime time) {
            const auto epoch = router::compute::bucket_epoch(time);
            const auto next_epoch = epoch + 1;
            const float v0 = vol_manager.data()[edge].load_epoch(epoch);
            const float v1 = vol_manager.data()[edge].has_epoch(next_epoch)
                ? vol_manager.data()[edge].load_epoch(next_epoch) : v0;
            const float phase = static_cast<float>(router::compute::bucket_phase_numerator(time)) /
                static_cast<float>(router::compute::BUCKET_WIDTH_NUMERATOR);
            return v0 + (v1 - v0) * std::clamp(phase, 0.0f, 1.0f);
        };
        const auto edge_1 = physics::RoundRoutingSeconds(physics::ComputeRoutingEdgeCost(
            occupancy_at(1, start_time), weights[0], &edge_attrs[1]).tau_phys_sec);
        const auto arrival_edge_2 = start_time + edge_1;
        const auto edge_2 = physics::RoundRoutingSeconds(physics::ComputeRoutingEdgeCost(
            occupancy_at(2, arrival_edge_2), weights[1], &edge_attrs[2]).tau_phys_sec);
        CHECK(res->total_weight == 100 + edge_1 + edge_2);
    }

    SUBCASE("4. Volume Manager Time Advancement (Ring Buffer Clear)") {
        MESSAGE("Testing Volume Manager time advancement (t=0 to t=400)...");
        std::vector<NodeID> sim_path = {1};
        std::vector<AbsoluteTime> sim_etas = {50}; 
        for(int i = 0; i < 50; ++i) vol_manager.book_route(sim_path, sim_etas);

        vol_manager.advance_time(0, 400);
        auto res = router.RouteTraffic(0, 3, 400, traffic_inputs);
        REQUIRE(res.has_value());
        
        CHECK(res->total_weight == 300);
        CHECK(res->etas.back() == 700);
        MESSAGE("  [Result] Old traffic cleared. Route weight back to 300s.");
    }

    SUBCASE("5. Unbooking Routes (Cancellation)") {
        std::vector<NodeID> sim_path = {1};
        std::vector<AbsoluteTime> sim_etas = {50}; 
        for(int i = 0; i < 10; ++i) vol_manager.book_route(sim_path, sim_etas);
        for(int i = 0; i < 10; ++i) vol_manager.unbook_route(sim_path, sim_etas);

        auto res = router.RouteTraffic(0, 3, start_time, traffic_inputs);
        REQUIRE(res.has_value());
        CHECK(res->total_weight == 300);
    }
}

TEST_CASE( "Zero-Allocation Communication Layer Unit Test" )
{
    using namespace traffic::common::net;

    SUBCASE( "1. MessagePool basic Acquire/Release" )
    {
        MESSAGE("Testing MessagePool: acquire new buffer -> release -> acquire reused buffer...");
        MessagePool pool;
        auto buf = pool.Acquire();
        CHECK( buf.empty() );
        
        buf.push_back( 42 );
        size_t cap = buf.capacity();
        pool.Release( std::move( buf ) );
        
        auto buf2 = pool.Acquire();
        CHECK( buf2.empty() );
        CHECK( buf2.capacity() >= cap ); // Capacity preserved
        MESSAGE("  [OK] Buffer capacity preserved (", cap, " bytes)");
    }

    SUBCASE( "2. TypedEndpoint round-trip (std::vector<int>)" )
    {
        MESSAGE("Testing TypedEndpoint: sending std::vector<int>{1, 2, 3, 4, 5} via InProcTransport...");
        auto transport = std::make_unique< InProcTransport >();
        TypedEndpoint< int, int > endpoint( std::move( transport ) );

        std::vector< int > sent_data = { 1, 2, 3, 4, 5 };
        endpoint.Send( sent_data );

        std::vector< int > received_data;
        bool has_data = endpoint.Receive( received_data );

        CHECK( has_data );
        CHECK( received_data == sent_data );
        CHECK( received_data.size() == 5 );
        MESSAGE("  [SUCCESS] Received exactly the same 5 integers.");
    }

    SUBCASE( "3. Zero-Allocation check (Capacity Preservation)" )
    {
        MESSAGE("Testing Zero-Allocation: checking if receiver's vector capacity is preserved...");
        auto transport = std::make_unique< InProcTransport >();
        TypedEndpoint< uint64_t, uint64_t > endpoint( std::move( transport ) );

        std::vector< uint64_t > buffer;
        buffer.reserve( 100 ); // Pre-allocate
        size_t initial_cap = buffer.capacity();

        std::vector< uint64_t > data_to_send( 10, 0xDEADBEEFull );
        endpoint.Send( data_to_send );

        bool ok = endpoint.Receive( buffer );
        CHECK( ok );
        CHECK( buffer.size() == 10 );
        CHECK( buffer.capacity() >= initial_cap ); // Capacity should not be lost
        MESSAGE("  [OK] Capacity ", initial_cap, " kept after ReceiveBytes.");
    }
}

TEST_CASE( "Mesoscopic Simulation (Data Provider) Functional Test" )
{
    using namespace traffic::data_provider;

    RouteArena arena;
    AgentPool pool;
    KinematicsSystem system( pool, arena );

    // Setup: 1 agent, 2 edges (100m each)
    uint32_t agent_id = 0;
    std::vector< traffic::EdgeID > route = { 101, 102 };
    std::vector< uint32_t > etas = { 100, 200 };
    arena.UpdateRoute( agent_id, route, etas );

    pool.Allocate( 1 );
    pool.status[ agent_id ] = AgentStatus::ACTIVE_FREE_FLOW;
    pool.current_edge[ agent_id ] = route[ 0 ];
    pool.velocity_mps[ agent_id ] = 10.0f;      // 10 m/s
    pool.inv_edge_length_m[ agent_id ] = 0.01f; // 1/100m (Total length 100m)
    pool.route_progress_idx[ agent_id ] = 0;

    SUBCASE( "1. Simple Kinematic Advancement" )
    {
        MESSAGE("Testing Kinematics: 10m/s for 1s update...");
        system.AdvanceKinematics( 1.0f ); // Move for 1s (10m)
        
        CHECK( pool.pos_meters[ agent_id ] == doctest::Approx( 10.0f ) );
        CHECK( pool.transition_queue.empty() );
        MESSAGE("  [OK] Position is exactly 10.0m.");
    }

    SUBCASE( "2. Edge Transition (Jump to second edge)" )
    {
        MESSAGE("Testing Edge Transition: move 110m (edge length 100m) -> check overflight...");
        // 11s at 10m/s = 110m total. Edge length is 100m. 
        // We expect transition with 10m overflight on the next edge.
        system.AdvanceKinematics( 11.0f ); 
        
        REQUIRE( pool.transition_queue.size() == 1 );
        CHECK( pool.transition_queue[ 0 ] == agent_id );

        float mock_lengths[200] = {0.0f};
        mock_lengths[101] = 100.0f;
        mock_lengths[102] = 100.0f;
        traffic::data_provider::PhysicsContext mock_ctx{};
        mock_ctx.edge_lengths_m = mock_lengths;

        system.ProcessTransitions( mock_ctx );
        
        // After transition: 
        // pos_meters = 110 - 100 = 10m
        // current_edge = 102
        // route_progress_idx = 1
        CHECK( pool.pos_meters[ agent_id ] == doctest::Approx( 10.0f ) );
        CHECK( pool.current_edge[ agent_id ] == 102 );
        CHECK( pool.route_progress_idx[ agent_id ] == 1 );
        CHECK( pool.status[ agent_id ] == AgentStatus::ACTIVE_FREE_FLOW );
        MESSAGE("  [OK] Agent moved to edge 102, position corrected to 10.0m.");
    }

    SUBCASE( "3. Route Completion (Despawn)" )
    {
        MESSAGE("Testing Route Completion: moving 10m when only 5m left on the last edge...");
        // Start on the last edge
        pool.route_progress_idx[ agent_id ] = 1;
        pool.current_edge[ agent_id ] = 102;
        pool.pos_meters[ agent_id ] = 95.0f; // 5m before end

        system.AdvanceKinematics( 1.0f ); // Move 10m -> 105m pos.
        
        std::vector<uint32_t> completed_agents;
        traffic::data_provider::PhysicsContext mock_ctx{};
        mock_ctx.completed_agents_out = &completed_agents;

        system.ProcessTransitions( mock_ctx );
        
        // End of route detected
        CHECK( pool.status[ agent_id ] == AgentStatus::INACTIVE );
        CHECK( pool.pos_meters[ agent_id ] == 0.0f );
        REQUIRE( completed_agents.size() == 1 );
        CHECK( completed_agents[ 0 ] == agent_id );
        MESSAGE("  [OK] Agent successfully despawned and tracked for TTI (is_active = 0).");
    }
 
    SUBCASE( "4. Spillback & Queue Propagation (Hard Capacity)" )
    {
        MESSAGE("Testing Spillback: transitioning to a completely congested edge 102...");
        
        // Target edge 102 is congested
        float mock_lengths[200] = {0.0f};
        mock_lengths[101] = 100.0f;
        mock_lengths[102] = 100.0f;
        
        uint32_t mock_live_volumes[200] = {0};
        mock_live_volumes[102] = 2; // 2 agents already there

        traffic::ExtendedAttributes mock_attrs[200] = {};
        mock_attrs[102].jam_capacity = 2; // Max capacity is 2

        traffic::data_provider::PhysicsContext mock_ctx{};
        mock_ctx.edge_lengths_m = mock_lengths;
        mock_ctx.live_volumes = mock_live_volumes;
        mock_ctx.edge_attributes = mock_attrs;
        mock_ctx.asf = 1;

        // Position is 110m (overshoot of edge 101)
        system.AdvanceKinematics( 11.0f ); 
        REQUIRE( pool.transition_queue.size() == 1 );

        // Seed to guarantee a predictable outcome in rand()
        std::srand(0);
        
        system.ProcessTransitions( mock_ctx );

        // With 95% probability, the agent remains on 101
        if ( pool.current_edge[ agent_id ] == 101 )
        {
            CHECK( pool.pos_meters[ agent_id ] == doctest::Approx( 100.0f ) );
            CHECK( pool.velocity_mps[ agent_id ] == 0.0f );
            CHECK( pool.route_progress_idx[ agent_id ] == 0 );
            MESSAGE("  [OK] Spillback triggered: agent remained on edge 101, speed set to 0.0m/s.");
        }
        else
        {
            // Elasticity bypassed (5% chance)
            CHECK( pool.current_edge[ agent_id ] == 102 );
            MESSAGE("  [OK] Elasticity bypass: agent successfully squeezed onto edge 102.");
        }
    }
}

TEST_CASE("Spillback & Deadlock Elasticity Mechanics Unit Test") {
    using namespace traffic;
    using namespace traffic::data_provider;

    AgentPool pool;
    RouteArena arena;
    KinematicsSystem system(pool, arena);

    uint32_t agent_id = 0;
    std::vector<traffic::EdgeID> route = {101, 102};
    std::vector<uint32_t> etas = {100, 200};
    arena.UpdateRoute(agent_id, route, etas);

    pool.Allocate(1);
    pool.status[agent_id] = AgentStatus::ACTIVE_FREE_FLOW;
    pool.current_edge[agent_id] = route[0];
    pool.velocity_mps[agent_id] = 10.0f;
    pool.inv_edge_length_m[agent_id] = 0.01f; // Length 100m
    pool.route_progress_idx[agent_id] = 0;

    // Target edge length
    float mock_lengths[200] = {0.0f};
    mock_lengths[101] = 100.0f;
    mock_lengths[102] = 100.0f;

    SUBCASE("1. Under physical capacity - transition accepted") {
        uint32_t mock_live_volumes[200] = {0};
        mock_live_volumes[102] = 1; // 1 agent there (1 * asf 1 = load 1)

        ExtendedAttributes mock_attrs[200] = {};
        mock_attrs[102].jam_capacity = 2; // jam_cap = 2

        PhysicsContext mock_ctx{};
        mock_ctx.edge_lengths_m = mock_lengths;
        mock_ctx.live_volumes = mock_live_volumes;
        mock_ctx.edge_attributes = mock_attrs;
        mock_ctx.asf = 1;

        // Move agent to overshoot edge 101 boundary
        pool.pos_meters[agent_id] = 110.0f;
        system.AdvanceKinematics(0.0f); // trigger transition check
        REQUIRE(pool.transition_queue.size() == 1);

        system.ProcessTransitions(mock_ctx);

        // Transition should succeed
        CHECK(pool.current_edge[agent_id] == 102);
        CHECK(pool.route_progress_idx[agent_id] == 1);
        CHECK(pool.pos_meters[agent_id] == doctest::Approx(10.0f));
    }

    SUBCASE("2. At capacity - Spillback blocks 95% of the time, lets 5% through") {
        uint32_t mock_live_volumes[200] = {0};
        mock_live_volumes[102] = 2; // 2 agents there (load 2)

        ExtendedAttributes mock_attrs[200] = {};
        mock_attrs[102].jam_capacity = 2; // jam_cap = 2

        PhysicsContext mock_ctx{};
        mock_ctx.edge_lengths_m = mock_lengths;
        mock_ctx.live_volumes = mock_live_volumes;
        mock_ctx.edge_attributes = mock_attrs;
        mock_ctx.asf = 1;

        // We run multiple iterations to verify the probability distribution (95% block, 5% bypass)
        uint32_t blocked_count = 0;
        uint32_t bypassed_count = 0;
        const uint32_t iterations = 500;

        uint32_t invalid_blocked_speed_count = 0;
        uint32_t invalid_blocked_pos_count = 0;
        uint32_t invalid_bypassed_pos_count = 0;

        for (uint32_t i = 0; i < iterations; ++i) {
            // Re-allocate / reset pool for clean state
            pool.Allocate(1);
            pool.status[agent_id] = AgentStatus::ACTIVE_FREE_FLOW;
            pool.current_edge[agent_id] = route[0];
            pool.pos_meters[agent_id] = 110.0f;
            pool.velocity_mps[agent_id] = 10.0f;
            pool.inv_edge_length_m[agent_id] = 0.01f;
            pool.route_progress_idx[agent_id] = 0;

            system.AdvanceKinematics(0.0f);
            system.ProcessTransitions(mock_ctx);

            if (pool.current_edge[agent_id] == 101) {
                blocked_count++;
                if (pool.velocity_mps[agent_id] != 0.0f) {
                    invalid_blocked_speed_count++;
                }
                if (std::abs(pool.pos_meters[agent_id] - 100.0f) > 0.001f) {
                    invalid_blocked_pos_count++;
                }
            } else {
                bypassed_count++;
                if (std::abs(pool.pos_meters[agent_id] - 10.0f) > 0.001f) {
                    invalid_bypassed_pos_count++;
                }
            }
        }

        // Single assertions outside the loop to follow doctest best practices
        INFO("Blocked speed violations (expected 0): " << invalid_blocked_speed_count);
        CHECK(invalid_blocked_speed_count == 0);

        INFO("Blocked position violations (expected 0): " << invalid_blocked_pos_count);
        CHECK(invalid_blocked_pos_count == 0);

        INFO("Bypassed position violations (expected 0): " << invalid_bypassed_pos_count);
        CHECK(invalid_bypassed_pos_count == 0);

        // With 500 iterations, 95% block is ~475, 5% bypass is ~25.
        // We set very safe boundaries to avoid test flakiness while ensuring statistical correctness.
        CHECK(blocked_count > 400);
        CHECK(bypassed_count > 0);
        CHECK(bypassed_count < 100);
    }
}

TEST_CASE( "MPR Engine (Decision Engine) Functional Test" )
{
    using namespace traffic;
    using namespace traffic::common::net;
    using namespace traffic::data_provider;
    using namespace traffic::decision_engine;

    // Setup: 10 agent slots
    AgentPool pool;
    pool.Allocate( 10 );
    RouteArena arena;

    // Simulate Router (Endpoint 1) and MPR (Endpoint 2)
    auto mpr_transport = std::make_unique< InProcTransport >();
    auto router_transport = std::make_unique< InProcTransport >();
    
    // Link transports to form a pipe (Bi-directional)
    mpr_transport->SetRemote( router_transport.get() );
    router_transport->SetRemote( mpr_transport.get() );

    TypedEndpoint< RouteRequest, traffic::common::net::RouteResponse > mpr_ep( std::move( mpr_transport ) );
    TypedEndpoint< traffic::common::net::RouteResponse, RouteRequest > router_ep( std::move( router_transport ) );



    SUBCASE( "1. Phase 1: Route Application (Manual via Arena)" )
    {
        MESSAGE("Testing Manual Route Application to Agent 5...");
        
        uint32_t agent_id = 5;
        traffic::common::net::RouteResponse resp {};
        resp.agent_id = agent_id;
        resp.success = true;
        resp.path_len = 3;
        resp.path[ 0 ] = 100;
        resp.path[ 1 ] = 101;
        resp.path[ 2 ] = 102;
        resp.edge_etas_sec[ 0 ] = 60;
        resp.edge_etas_sec[ 1 ] = 120;
        resp.edge_etas_sec[ 2 ] = 180;

        // Apply manually as MprEngine no longer handles internal receiving
        arena.UpdateRoute( agent_id, 
                           { resp.path.data(), resp.path_len },
                           { resp.edge_etas_sec.data(), resp.path_len } );
        pool.route_progress_idx[ agent_id ] = 0;
        pool.edge_enter_time_sec[ agent_id ] = 1000;
        pool.current_edge[ agent_id ] = 100;

        // Verify Arena
        auto path = arena.GetRoute( agent_id );
        REQUIRE( path.size() == 3 );
        CHECK( path[ 0 ] == 100 );

        auto etas = arena.GetEtas( agent_id );
        REQUIRE( etas.size() == 3 );
        CHECK( etas[ 0 ] == 60 );

        // Verify Pool
        CHECK( pool.route_progress_idx[ agent_id ] == 0 );
        CHECK( pool.edge_enter_time_sec[ agent_id ] == 1000 );
        CHECK( pool.current_edge[ agent_id ] == 100 );
        MESSAGE("  [SUCCESS] Route applied manually, state verified.");
    }

    SUBCASE( "2. Reroute Detection (Tolerance 1.5x)" )
    {
        MESSAGE("Testing MPR Reroute detection logic...");
        uint32_t agent_id = 0;
        pool.status[ agent_id ] = AgentStatus::ACTIVE_FREE_FLOW;
        pool.current_edge[ agent_id ] = 500;
        pool.waypoints[ agent_id ][ 0 ] = 500;
        pool.waypoints[ agent_id ][ 1 ] = 999;
        pool.total_waypoints[ agent_id ] = 2;
        pool.next_waypoint_idx[ agent_id ] = 1; // Destination
        pool.route_progress_idx[ agent_id ] = 0;
        pool.edge_enter_time_sec[ agent_id ] = 1000;

        std::vector< traffic::EdgeID > path = { 500, 501 };
        std::vector< uint32_t > etas = { 100, 200 };
        arena.UpdateRoute( agent_id, path, etas ); // Expected 100s for first edge

        std::vector< RouteRequest > requests;
        MprEngine engine;

        // Test A: Within tolerance (elapsed = 140s, expected = 100s, ratio = 1.4 < 1.5)
        engine.Tick( 1140, pool, arena, requests, 1000 );
        CHECK( requests.empty() );
        MESSAGE("  [OK] No reroute for 1.4x delay.");

        // Test B: Exceeds tolerance (elapsed = 160s, expected = 100s, ratio = 1.6 > 1.5)
        engine.Tick( 1160, pool, arena, requests, 1000 );
        REQUIRE( !requests.empty() );
        CHECK( requests[ 0 ].agent_id == agent_id );
        CHECK( requests[ 0 ].waypoints[ 0 ] == 500 );
        CHECK( requests[ 0 ].waypoints[ requests[ 0 ].num_waypoints - 1 ] == 999 );
        MESSAGE("  [OK] Reroute request generated for 1.6x delay.");
    }

    SUBCASE( "3. Multi-agent Batch Scan" )
    {
        MESSAGE("Testing MPR Batch Scan: 10 agents (5 delayed, 5 on time)...");
        uint32_t start_time = 1000;
        
        for( uint32_t i = 0; i < 10; ++i )
        {
            pool.status[ i ] = AgentStatus::ACTIVE_FREE_FLOW;
            pool.edge_enter_time_sec[ i ] = start_time;
            pool.route_progress_idx[ i ] = 0;
            pool.waypoints[ i ][ 0 ] = 1000;
            pool.waypoints[ i ][ 1 ] = 2000 + i;
            pool.total_waypoints[ i ] = 2;
            pool.next_waypoint_idx[ i ] = 1;
            
            std::vector< traffic::EdgeID > path = { 1000, 1001 };
            std::vector< uint32_t > etas = { 100, 200 };
            arena.UpdateRoute( i, path, etas ); // All expect 100s
        }

        // 0-4 are delayed (160s elapsed), 5-9 are okay (110s elapsed)
        uint32_t current_time = start_time + 160;
        for( uint32_t i = 5; i < 10; ++i )
        {
            pool.edge_enter_time_sec[ i ] = start_time + 70; // Only 90s elapsed
        }

        std::vector< RouteRequest > requests;
        MprEngine engine;
        engine.Tick( current_time, pool, arena, requests, 1000 );
        
        CHECK( requests.size() == 5 ); // Only agents 0, 1, 2, 3, 4 should be stuck
        for( size_t i = 0; i < requests.size(); ++i )
        {
            CHECK( requests[ i ].agent_id == static_cast< uint32_t >( i ) );
            CHECK( requests[ i ].waypoints[ requests[ i ].num_waypoints - 1 ] == 2000 + i );
        }
        MESSAGE("  [SUCCESS] Batch scan correctly identified exactly 5 delayed agents.");
    }

    SUBCASE( "4. Rate Limiting (Token Bucket)" )
    {
        MESSAGE("Testing MPR Rate Limiting: 10 agents (5 delayed), but only 2 tokens allowed...");
        uint32_t start_time = 1000;
        
        for( uint32_t i = 0; i < 10; ++i )
        {
            pool.status[ i ] = AgentStatus::ACTIVE_FREE_FLOW;
            pool.is_waiting_route[ i ] = 0; // Reset waiting status
            pool.edge_enter_time_sec[ i ] = start_time;
            pool.route_progress_idx[ i ] = 0;
            pool.waypoints[ i ][ 0 ] = 1000;
            pool.waypoints[ i ][ 1 ] = 2000 + i;
            pool.total_waypoints[ i ] = 2;
            pool.next_waypoint_idx[ i ] = 1;
            
            std::vector< traffic::EdgeID > path = { 1000, 1001 };
            std::vector< uint32_t > etas = { 100, 200 };
            arena.UpdateRoute( i, path, etas );
        }

        // 0-4 are delayed (160s elapsed), 5-9 are okay (110s elapsed)
        uint32_t current_time = start_time + 160;
        for( uint32_t i = 5; i < 10; ++i )
        {
            pool.edge_enter_time_sec[ i ] = start_time + 70; // Only 90s elapsed
        }

        std::vector< RouteRequest > requests;
        MprEngine engine;
        
        // Pass 2 tokens!
        engine.Tick( current_time, pool, arena, requests, 2 );
        
        CHECK( requests.size() == 2 ); // Only 2 requests should be allowed due to rate limiting
        MESSAGE("  [SUCCESS] Rate limiter successfully restricted requests to exactly 2 tokens.");
    }
}

TEST_CASE("Kinematics shadow clones remain isolated and deterministic") {
    using namespace traffic::data_provider;

    AgentPool master_pool;
    master_pool.Allocate(1);
    RouteArena master_arena;
    const std::vector<EdgeID> route{0};
    const std::vector<uint32_t> etas{0};
    master_arena.UpdateRoute(0, route, etas);

    master_pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;
    master_pool.current_edge[0] = 0;
    master_pool.pos_meters[0] = 9.5f;
    master_pool.velocity_mps[0] = 10.0f;
    master_pool.inv_edge_length_m[0] = 0.1f;

    const AgentPool initial_pool = master_pool;
    const RouteArena initial_arena = master_arena;
    std::vector<uint32_t> master_live{1};
    std::vector<uint32_t> master_max{1};
    std::atomic<uint32_t> master_queue[1];
    master_queue[0].store(0, std::memory_order_relaxed);
    std::vector<uint32_t> master_completed;
    uint64_t master_teleported = 0;
    const auto initial_live = master_live;
    const auto initial_max = master_max;
    const uint32_t initial_queue = master_queue[0].load(std::memory_order_relaxed);
    const auto initial_completed = master_completed;
    const uint64_t initial_teleported = master_teleported;
    const float shared_edge_lengths[1]{10.0f};
    const EdgeWeight shared_static_weights[1]{1};
    const traffic::ExtendedAttributes shared_edge_attributes[1]{
        {36.0f, 1, 0, 1, 0, 10.0f, 1.0f, 0, 0.0f, 0.0f, 10, 10}};
    const PenaltyScale shared_k_magic[1]{0};
    PhysicsContext master_context;
    master_context.live_volumes = master_live.data();
    master_context.max_volumes = master_max.data();
    master_context.queue_volumes = master_queue;
    master_context.edge_lengths_m = shared_edge_lengths;
    master_context.static_weights = shared_static_weights;
    master_context.edge_attributes = shared_edge_attributes;
    master_context.k_magic = shared_k_magic;
    master_context.completed_agents_out = &master_completed;
    master_context.teleported_jam_count_out = &master_teleported;

    struct Clone {
        AgentPool pool;
        RouteArena arena;
        std::vector<uint32_t> live_volumes{1};
        std::vector<uint32_t> max_volumes{1};
        std::atomic<uint32_t> queue_volumes[1];
        std::vector<uint32_t> completed;
        uint64_t teleported = 0;
        const float* edge_lengths;
        const EdgeWeight* static_weights;
        const traffic::ExtendedAttributes* edge_attributes;
        const PenaltyScale* k_magic;

        Clone(const AgentPool& source_pool, const RouteArena& source_arena,
              const float* shared_edge_lengths, const EdgeWeight* shared_static_weights,
              const traffic::ExtendedAttributes* shared_edge_attributes,
              const PenaltyScale* shared_k_magic)
            : pool(source_pool), arena(source_arena), edge_lengths(shared_edge_lengths),
              static_weights(shared_static_weights), edge_attributes(shared_edge_attributes),
              k_magic(shared_k_magic) {
            queue_volumes[0].store(0, std::memory_order_relaxed);
        }

        PhysicsContext Context() {
            PhysicsContext context;
            context.live_volumes = live_volumes.data();
            context.max_volumes = max_volumes.data();
            context.queue_volumes = queue_volumes;
            context.edge_lengths_m = edge_lengths;
            context.static_weights = static_weights;
            context.edge_attributes = edge_attributes;
            context.k_magic = k_magic;
            context.current_time_sec = 1;
            context.completed_agents_out = &completed;
            context.deadlock_mitigation_enabled = false;
            context.teleported_jam_count_out = &teleported;
            return context;
        }
    };

    Clone first(master_pool, master_arena, shared_edge_lengths, shared_static_weights,
                shared_edge_attributes, shared_k_magic);
    Clone second(master_pool, master_arena, shared_edge_lengths, shared_static_weights,
                 shared_edge_attributes, shared_k_magic);
    KinematicsSystem first_system(first.pool, first.arena);
    KinematicsSystem second_system(second.pool, second.arena);

    CHECK(first.pool.pos_meters.data() != second.pool.pos_meters.data());
    CHECK(first.pool.velocity_mps.data() != second.pool.velocity_mps.data());
    CHECK(first.pool.inv_edge_length_m.data() != second.pool.inv_edge_length_m.data());
    CHECK(first.pool.current_edge.data() != second.pool.current_edge.data());
    CHECK(first.pool.route_progress_idx.data() != second.pool.route_progress_idx.data());
    CHECK(first.pool.edge_enter_time_sec.data() != second.pool.edge_enter_time_sec.data());
    CHECK(first.pool.waypoints.data() != second.pool.waypoints.data());
    CHECK(first.pool.total_waypoints.data() != second.pool.total_waypoints.data());
    CHECK(first.pool.next_waypoint_idx.data() != second.pool.next_waypoint_idx.data());
    CHECK(first.pool.status.data() != second.pool.status.data());
    CHECK(first.pool.is_waiting_route.data() != second.pool.is_waiting_route.data());
    CHECK(first.pool.in_queue.data() != second.pool.in_queue.data());
    CHECK(first.pool.route_epoch.data() != second.pool.route_epoch.data());
    CHECK(first.pool.home_edge.data() != second.pool.home_edge.data());
    CHECK(first.pool.work_edge.data() != second.pool.work_edge.data());
    CHECK(first.pool.population_type.data() != second.pool.population_type.data());
    CHECK(first.pool.schedule_offset_sec.data() != second.pool.schedule_offset_sec.data());
    CHECK(first.pool.spillback_start_time_sec.data() != second.pool.spillback_start_time_sec.data());
    CHECK(first.pool.virtual_buffer_entry_time_sec.data() != second.pool.virtual_buffer_entry_time_sec.data());
    CHECK(first.pool.virtual_buffer_edges_count.data() != second.pool.virtual_buffer_edges_count.data());
    CHECK(&first.pool.spillback_wait_queue != &second.pool.spillback_wait_queue);
    CHECK(&first.pool.virtual_buffer_queue != &second.pool.virtual_buffer_queue);
    CHECK(&first.pool.transition_queue != &second.pool.transition_queue);
    CHECK(first.arena.flat_edges.data() != second.arena.flat_edges.data());
    CHECK(first.arena.flat_etas_sec.data() != second.arena.flat_etas_sec.data());
    CHECK(first.arena.flat_exit_sec.data() != second.arena.flat_exit_sec.data());
    CHECK(first.arena.agent_spans.data() != second.arena.agent_spans.data());
    CHECK(first.live_volumes.data() != second.live_volumes.data());
    CHECK(first.max_volumes.data() != second.max_volumes.data());
    CHECK(&first.queue_volumes[0] != &second.queue_volumes[0]);
    CHECK(&first.completed != &second.completed);
    CHECK(&first.teleported != &second.teleported);
    CHECK(first.edge_lengths == second.edge_lengths);
    CHECK(first.static_weights == second.static_weights);
    CHECK(first.edge_attributes == second.edge_attributes);
    CHECK(first.k_magic == second.k_magic);
    CHECK(first.edge_lengths == master_context.edge_lengths_m);
    CHECK(first.static_weights == master_context.static_weights);
    CHECK(first.edge_attributes == master_context.edge_attributes);
    CHECK(first.k_magic == master_context.k_magic);

    CHECK(first.pool.pos_meters.data() != master_pool.pos_meters.data());
    CHECK(first.pool.velocity_mps.data() != master_pool.velocity_mps.data());
    CHECK(first.pool.inv_edge_length_m.data() != master_pool.inv_edge_length_m.data());
    CHECK(first.pool.current_edge.data() != master_pool.current_edge.data());
    CHECK(first.pool.route_progress_idx.data() != master_pool.route_progress_idx.data());
    CHECK(first.pool.edge_enter_time_sec.data() != master_pool.edge_enter_time_sec.data());
    CHECK(first.pool.waypoints.data() != master_pool.waypoints.data());
    CHECK(first.pool.total_waypoints.data() != master_pool.total_waypoints.data());
    CHECK(first.pool.next_waypoint_idx.data() != master_pool.next_waypoint_idx.data());
    CHECK(first.pool.status.data() != master_pool.status.data());
    CHECK(first.pool.is_waiting_route.data() != master_pool.is_waiting_route.data());
    CHECK(first.pool.in_queue.data() != master_pool.in_queue.data());
    CHECK(first.pool.route_epoch.data() != master_pool.route_epoch.data());
    CHECK(first.pool.home_edge.data() != master_pool.home_edge.data());
    CHECK(first.pool.work_edge.data() != master_pool.work_edge.data());
    CHECK(first.pool.population_type.data() != master_pool.population_type.data());
    CHECK(first.pool.schedule_offset_sec.data() != master_pool.schedule_offset_sec.data());
    CHECK(first.pool.spillback_start_time_sec.data() != master_pool.spillback_start_time_sec.data());
    CHECK(first.pool.virtual_buffer_entry_time_sec.data() != master_pool.virtual_buffer_entry_time_sec.data());
    CHECK(first.pool.virtual_buffer_edges_count.data() != master_pool.virtual_buffer_edges_count.data());
    CHECK(&first.pool.spillback_wait_queue != &master_pool.spillback_wait_queue);
    CHECK(&first.pool.virtual_buffer_queue != &master_pool.virtual_buffer_queue);
    CHECK(&first.pool.transition_queue != &master_pool.transition_queue);
    CHECK(first.arena.flat_edges.data() != master_arena.flat_edges.data());
    CHECK(first.arena.flat_etas_sec.data() != master_arena.flat_etas_sec.data());
    CHECK(first.arena.flat_exit_sec.data() != master_arena.flat_exit_sec.data());
    CHECK(first.arena.agent_spans.data() != master_arena.agent_spans.data());
    CHECK(first.live_volumes.data() != master_live.data());
    CHECK(first.max_volumes.data() != master_max.data());
    CHECK(&first.queue_volumes[0] != &master_queue[0]);
    CHECK(&first.completed != &master_completed);
    CHECK(&first.teleported != &master_teleported);
    CHECK(second.pool.pos_meters.data() != master_pool.pos_meters.data());
    CHECK(second.pool.velocity_mps.data() != master_pool.velocity_mps.data());
    CHECK(second.pool.inv_edge_length_m.data() != master_pool.inv_edge_length_m.data());
    CHECK(second.pool.current_edge.data() != master_pool.current_edge.data());
    CHECK(second.pool.route_progress_idx.data() != master_pool.route_progress_idx.data());
    CHECK(second.pool.edge_enter_time_sec.data() != master_pool.edge_enter_time_sec.data());
    CHECK(second.pool.waypoints.data() != master_pool.waypoints.data());
    CHECK(second.pool.total_waypoints.data() != master_pool.total_waypoints.data());
    CHECK(second.pool.next_waypoint_idx.data() != master_pool.next_waypoint_idx.data());
    CHECK(second.pool.status.data() != master_pool.status.data());
    CHECK(second.pool.is_waiting_route.data() != master_pool.is_waiting_route.data());
    CHECK(second.pool.in_queue.data() != master_pool.in_queue.data());
    CHECK(second.pool.route_epoch.data() != master_pool.route_epoch.data());
    CHECK(second.pool.home_edge.data() != master_pool.home_edge.data());
    CHECK(second.pool.work_edge.data() != master_pool.work_edge.data());
    CHECK(second.pool.population_type.data() != master_pool.population_type.data());
    CHECK(second.pool.schedule_offset_sec.data() != master_pool.schedule_offset_sec.data());
    CHECK(second.pool.spillback_start_time_sec.data() != master_pool.spillback_start_time_sec.data());
    CHECK(second.pool.virtual_buffer_entry_time_sec.data() != master_pool.virtual_buffer_entry_time_sec.data());
    CHECK(second.pool.virtual_buffer_edges_count.data() != master_pool.virtual_buffer_edges_count.data());
    CHECK(&second.pool.spillback_wait_queue != &master_pool.spillback_wait_queue);
    CHECK(&second.pool.virtual_buffer_queue != &master_pool.virtual_buffer_queue);
    CHECK(&second.pool.transition_queue != &master_pool.transition_queue);
    CHECK(second.arena.flat_edges.data() != master_arena.flat_edges.data());
    CHECK(second.arena.flat_etas_sec.data() != master_arena.flat_etas_sec.data());
    CHECK(second.arena.flat_exit_sec.data() != master_arena.flat_exit_sec.data());
    CHECK(second.arena.agent_spans.data() != master_arena.agent_spans.data());
    CHECK(second.live_volumes.data() != master_live.data());
    CHECK(second.max_volumes.data() != master_max.data());
    CHECK(&second.queue_volumes[0] != &master_queue[0]);
    CHECK(&second.completed != &master_completed);
    CHECK(&second.teleported != &master_teleported);
    CHECK(second.edge_lengths == master_context.edge_lengths_m);
    CHECK(second.static_weights == master_context.static_weights);
    CHECK(second.edge_attributes == master_context.edge_attributes);
    CHECK(second.k_magic == master_context.k_magic);

    auto first_context = first.Context();
    auto second_context = second.Context();
    CHECK(first_context.live_volumes == first.live_volumes.data());
    CHECK(first_context.max_volumes == first.max_volumes.data());
    CHECK(first_context.queue_volumes == first.queue_volumes);
    CHECK(first_context.completed_agents_out == &first.completed);
    CHECK(first_context.teleported_jam_count_out == &first.teleported);
    CHECK(second_context.live_volumes == second.live_volumes.data());
    CHECK(second_context.max_volumes == second.max_volumes.data());
    CHECK(second_context.queue_volumes == second.queue_volumes);
    CHECK(second_context.completed_agents_out == &second.completed);
    CHECK(second_context.teleported_jam_count_out == &second.teleported);
    first_system.AdvanceKinematics(0.1f, first_context);
    first_system.ProcessTransitions(first_context);
    second_system.AdvanceKinematics(0.1f, second_context);
    second_system.ProcessTransitions(second_context);

    CHECK(first.pool.pos_meters == second.pool.pos_meters);
    CHECK(first.pool.velocity_mps == second.pool.velocity_mps);
    CHECK(first.pool.inv_edge_length_m == second.pool.inv_edge_length_m);
    CHECK(first.pool.current_edge == second.pool.current_edge);
    CHECK(first.pool.route_progress_idx == second.pool.route_progress_idx);
    CHECK(first.pool.edge_enter_time_sec == second.pool.edge_enter_time_sec);
    CHECK(first.pool.waypoints == second.pool.waypoints);
    CHECK(first.pool.total_waypoints == second.pool.total_waypoints);
    CHECK(first.pool.next_waypoint_idx == second.pool.next_waypoint_idx);
    CHECK(first.pool.status == second.pool.status);
    CHECK(first.pool.is_waiting_route == second.pool.is_waiting_route);
    CHECK(first.pool.in_queue == second.pool.in_queue);
    CHECK(first.pool.route_epoch == second.pool.route_epoch);
    CHECK(first.pool.home_edge == second.pool.home_edge);
    CHECK(first.pool.work_edge == second.pool.work_edge);
    CHECK(first.pool.population_type == second.pool.population_type);
    CHECK(first.pool.schedule_offset_sec == second.pool.schedule_offset_sec);
    CHECK(first.pool.spillback_start_time_sec == second.pool.spillback_start_time_sec);
    CHECK(first.pool.virtual_buffer_entry_time_sec == second.pool.virtual_buffer_entry_time_sec);
    CHECK(first.pool.virtual_buffer_edges_count == second.pool.virtual_buffer_edges_count);
    CHECK(first.pool.spillback_wait_queue == second.pool.spillback_wait_queue);
    CHECK(first.pool.virtual_buffer_queue == second.pool.virtual_buffer_queue);
    CHECK(first.pool.transition_queue == second.pool.transition_queue);
    CHECK(first.arena.flat_edges == second.arena.flat_edges);
    CHECK(first.arena.flat_etas_sec == second.arena.flat_etas_sec);
    CHECK(first.arena.flat_exit_sec == second.arena.flat_exit_sec);
    REQUIRE(first.arena.agent_spans.size() == second.arena.agent_spans.size());
    for (size_t i = 0; i < first.arena.agent_spans.size(); ++i) {
        CHECK(first.arena.agent_spans[i].offset == second.arena.agent_spans[i].offset);
        CHECK(first.arena.agent_spans[i].length == second.arena.agent_spans[i].length);
        CHECK(first.arena.agent_spans[i].capacity == second.arena.agent_spans[i].capacity);
    }
    CHECK(first.live_volumes == second.live_volumes);
    CHECK(first.max_volumes == second.max_volumes);
    CHECK(first.queue_volumes[0].load(std::memory_order_relaxed) ==
          second.queue_volumes[0].load(std::memory_order_relaxed));
    CHECK(first.completed == second.completed);
    CHECK(first.teleported == second.teleported);

    CHECK(first.pool.status[0] == AgentStatus::INACTIVE);
    CHECK(first.completed == std::vector<uint32_t>{0});
    CHECK(first.live_volumes[0] == 0);
    CHECK(first.pool.transition_queue == std::vector<uint32_t>{0});
    CHECK(first.completed.data() != second.completed.data());
    CHECK(first.pool.transition_queue.data() != second.pool.transition_queue.data());
    CHECK(first.pool.status[0] == second.pool.status[0]);

    CHECK(master_pool.pos_meters == initial_pool.pos_meters);
    CHECK(master_pool.velocity_mps == initial_pool.velocity_mps);
    CHECK(master_pool.inv_edge_length_m == initial_pool.inv_edge_length_m);
    CHECK(master_pool.current_edge == initial_pool.current_edge);
    CHECK(master_pool.route_progress_idx == initial_pool.route_progress_idx);
    CHECK(master_pool.edge_enter_time_sec == initial_pool.edge_enter_time_sec);
    CHECK(master_pool.waypoints == initial_pool.waypoints);
    CHECK(master_pool.total_waypoints == initial_pool.total_waypoints);
    CHECK(master_pool.next_waypoint_idx == initial_pool.next_waypoint_idx);
    CHECK(master_pool.status == initial_pool.status);
    CHECK(master_pool.is_waiting_route == initial_pool.is_waiting_route);
    CHECK(master_pool.in_queue == initial_pool.in_queue);
    CHECK(master_pool.route_epoch == initial_pool.route_epoch);
    CHECK(master_pool.home_edge == initial_pool.home_edge);
    CHECK(master_pool.work_edge == initial_pool.work_edge);
    CHECK(master_pool.population_type == initial_pool.population_type);
    CHECK(master_pool.schedule_offset_sec == initial_pool.schedule_offset_sec);
    CHECK(master_pool.spillback_start_time_sec == initial_pool.spillback_start_time_sec);
    CHECK(master_pool.virtual_buffer_entry_time_sec == initial_pool.virtual_buffer_entry_time_sec);
    CHECK(master_pool.virtual_buffer_edges_count == initial_pool.virtual_buffer_edges_count);
    CHECK(master_pool.spillback_wait_queue == initial_pool.spillback_wait_queue);
    CHECK(master_pool.virtual_buffer_queue == initial_pool.virtual_buffer_queue);
    CHECK(master_pool.transition_queue == initial_pool.transition_queue);
    CHECK(master_arena.flat_edges == initial_arena.flat_edges);
    CHECK(master_arena.flat_etas_sec == initial_arena.flat_etas_sec);
    CHECK(master_arena.flat_exit_sec == initial_arena.flat_exit_sec);
    REQUIRE(master_arena.agent_spans.size() == initial_arena.agent_spans.size());
    for (size_t i = 0; i < master_arena.agent_spans.size(); ++i) {
        CHECK(master_arena.agent_spans[i].offset == initial_arena.agent_spans[i].offset);
        CHECK(master_arena.agent_spans[i].length == initial_arena.agent_spans[i].length);
        CHECK(master_arena.agent_spans[i].capacity == initial_arena.agent_spans[i].capacity);
    }
    CHECK(master_live == initial_live);
    CHECK(master_max == initial_max);
    CHECK(master_queue[0].load(std::memory_order_relaxed) == initial_queue);
    CHECK(master_completed == initial_completed);
    CHECK(master_teleported == initial_teleported);
    CHECK(master_context.live_volumes == master_live.data());
    CHECK(master_context.max_volumes == master_max.data());
    CHECK(master_context.queue_volumes == master_queue);
    CHECK(master_context.completed_agents_out == &master_completed);
    CHECK(master_context.teleported_jam_count_out == &master_teleported);
}

int main(int argc, char** argv) {
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
