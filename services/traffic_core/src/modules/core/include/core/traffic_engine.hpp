#pragma once

#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <thread>
#include <expected>

#include "common/net/typed_endpoint.hpp"
#include "common/net/messages.hpp"
#include "common/thread_pool.hpp"
#include "router/control/router_manager.hpp"
#include "data_provider/agent_pool.hpp"
#include "data_provider/route_arena.hpp"
#include "data_provider/kinematics_system.hpp"
#include "data_provider/scenario_generator.hpp"
#include "decision_engine/mpr_engine.hpp"

namespace traffic::core
{

class TrafficEngine
{
public:
    TrafficEngine();
    explicit TrafficEngine( const std::vector< int > & router_cores );
    ~TrafficEngine();

    // Disable copying
    TrafficEngine( const TrafficEngine & ) = delete;
    TrafficEngine & operator=( const TrafficEngine & ) = delete;

    // Initialization
    std::expected< void, std::string > Init( const std::string & data_path );

    // Simulation Flow
    void SpawnAgents( uint32_t num_agents, uint16_t asf, const std::vector< double > & wp_probs = { 0.90, 0.05, 0.03, 0.02 } );
    void Warmup( const std::atomic<bool>* abort_flag = nullptr );
    void Warmup( uint32_t num_agents, const std::atomic<bool>* abort_flag = nullptr ); // Spawn + Warmup
    void Run(); // Uses internal atomic settings
    void Run( float requested_accel ); // Managed simulation loop
    void Step( float dt );
    void ForceReroute( const std::vector< common::net::RouteRequest > & requests );

    // Control
    void ResetState();
    void Stop();
    void PauseRouter(bool paused) { router_pool_.SetPaused(paused); }
    void SetAcceleration( float accel ) { target_accel_.store( accel ); }
    float GetCurrentAcceleration() const { return target_accel_.load(); }
    float GetCurrentFps() const { return telemetry_fps_.load(); }
    float GetCurrentChaos() const { return chaos_factor_.load(); }
    void ApplySettings( float accel, float fps, float chaos );
    void SetRespawn( bool enabled ) { respawn_enabled_.store( enabled ); }

    struct AgentCounts
    {
        uint32_t driving = 0;
        uint32_t rerouting = 0;
        uint32_t waiting_spawn = 0;
        uint32_t virtual_buffer = 0;
        uint32_t idle = 0;
        uint32_t waiting_in_queue = 0;
    };

    // Accessors for metrics
    AgentCounts GetAgentCounts() const;
    std::string GetAgentDebugSample(uint32_t requested_count) const;
    uint32_t GetActiveAgents() const;
    uint32_t GetDrivingAgents() const;
    uint32_t GetReroutingAgents() const;
    uint32_t GetWaitingSpawnAgents() const;
    uint32_t GetIdleAgents() const;
    uint32_t GetWaitingInQueueAgents() const;
    uint32_t GetVirtualBufferAgents() const;
    uint64_t GetTeleportedJamCount() const { return teleported_jam_count_; }
    float GetTrafficFlowPercent() const;

    size_t GetRoutesComputed() const { return routes_computed_.load(); }
    size_t GetTotalSuccessfulRoutes() const { return total_successful_routes_; }
    size_t GetTotalFailedRoutes() const { return total_failed_routes_; }
    size_t GetTotalDiscardedRoutes() const { return total_discarded_routes_; }
    size_t GetTotalStaleRoutes() const { return total_stale_routes_; }
    size_t GetTotalCompletedRoutes() const { return total_completed_routes_; }
    size_t GetTotalReroutes() const { return reroute_count_.load(); }
    size_t GetTotalSpawns() const { return total_spawns_.load(); }
    float GetRouterLoadFactor() const
    {
        auto elapsed = std::chrono::steady_clock::now() - router_start_time_;
        uint64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
        if (elapsed_us == 0) return 0.0f;
        float ratio = static_cast<float>(router_busy_time_us_.load()) / static_cast<float>(elapsed_us);
        return (ratio > 1.0f) ? 1.0f : ratio;
    }
    float GetTTI() const
    {
        uint64_t cnt = tti_count_.load( std::memory_order_relaxed );
        if( cnt > 0 )
        {
            float tti = static_cast<float>( tti_sum_ / static_cast<double>( cnt ) );
            last_valid_tti_ = tti;
            return tti;
        }
        return last_valid_tti_;
    }
    uint64_t GetTTISampleCount() const { return tti_count_.load(); }
    float GetPlannedVsActualRatio() const
    {
        uint64_t cnt = tti_count_.load( std::memory_order_relaxed );
        if( cnt > 0 ) return static_cast<float>( planned_vs_actual_sum_ / static_cast<double>( cnt ) );
        return 1.0f;
    }
    float GetCurrentSimTime() const { return current_sim_time_; }
    const std::vector< uint32_t >& GetMaxLiveVolumes() const { return max_live_volumes_; }
    const uint32_t* GetLiveVolumes() const { return live_edge_volumes_.data(); }
    const std::atomic<uint32_t>* GetQueueVolumes() const { return queue_edge_volumes_.get(); }
    uint16_t GetASF() const { return asf_; }
    uint32_t GetNumAgentsConfig() const { return num_agents_; }
    uint64_t GetTotalVisitedNodes() const { return total_visited_nodes_.load( std::memory_order_relaxed ); }
    uint64_t GetTotalRouteCycles() const { return total_route_cycles_.load( std::memory_order_relaxed ); }
    uint64_t GetProfiledRoutesCount() const { return profiled_routes_count_.load( std::memory_order_relaxed ); }
    uint32_t GetRouteTimeMaxUs() const { return route_time_max_us_.load( std::memory_order_relaxed ); }
    uint64_t GetRouteTimeSumUs() const { return route_time_sum_us_.load( std::memory_order_relaxed ); }
    uint64_t GetRouteTimeCount() const { return route_time_count_.load( std::memory_order_relaxed ); }
    uint64_t GetRouterWaitTimeUs() const { return router_wait_time_us_.load( std::memory_order_relaxed ); }

    void ResetProfileCounters()
    {
        total_visited_nodes_.store( 0, std::memory_order_relaxed );
        total_route_cycles_.store( 0, std::memory_order_relaxed );
        profiled_routes_count_.store( 0, std::memory_order_relaxed );
    }

    void ResetTTICounters()
    {
        tti_sum_ = 0.0;
        planned_vs_actual_sum_ = 0.0;
        tti_count_.store( 0, std::memory_order_relaxed );
    }

    void ResetRouteTimeCounters()
    {
        route_time_max_us_.store( 0, std::memory_order_relaxed );
        route_time_sum_us_.store( 0, std::memory_order_relaxed );
        route_time_count_.store( 0, std::memory_order_relaxed );
    }

    router::control::RouterManager & GetRouterManager() { return router_manager_; }
    data_provider::AgentPool & GetAgentPool() { return agent_pool_; }

    bool IsBPREnabled() const noexcept;
    bool IsProfilingEnabled() const noexcept;

    void UpdateTelemetry();
    void SetTelemetryWorker( class TelemetryWorker * worker ) { telemetry_worker_ = worker; }

private:
    void StartRouterWorker();
    void HandleResponses();
    data_provider::PhysicsContext MakePhysicsContext( uint32_t time_sec ) const noexcept;

private:
    // Modules
    router::control::RouterManager router_manager_;
    data_provider::AgentPool agent_pool_;
    data_provider::RouteArena route_arena_;
    data_provider::KinematicsSystem kin_system_;
    data_provider::HubScenarioManager hub_scenario_mgr_;
    
    // Communication
    std::unique_ptr< common::net::TypedEndpoint< traffic::common::net::RouteRequest, traffic::common::net::RouteResponse > > mpr_ep_;
    std::unique_ptr< common::net::TypedEndpoint< traffic::common::net::RouteResponse, traffic::common::net::RouteRequest > > router_ep_;
    
    std::unique_ptr< decision_engine::MprEngine > mpr_engine_;

    // Threading
    ThreadPool router_pool_;
    std::thread router_worker_;
    std::atomic< bool >  keep_running_{ true };
    std::atomic< size_t > routes_computed_{ 0 };
    std::atomic< float > target_accel_{ 1000.0f }; // Default 1000x acceleration
    std::atomic< float > telemetry_fps_{ 25.0f };
    std::atomic< float > chaos_factor_{ 0.0f };
    std::atomic< bool >  respawn_enabled_{ true };
    std::atomic< bool >  settings_changed_{ false };
    
    std::atomic< size_t > reroute_count_{ 0 };
    std::atomic< uint64_t > total_spawns_{ 0 };

    size_t total_successful_routes_{ 0 };
    size_t total_failed_routes_{ 0 };
    size_t total_discarded_routes_{ 0 };
    size_t total_stale_routes_{ 0 };
    size_t total_completed_routes_{ 0 };
    uint64_t teleported_jam_count_{ 0 };

    // TTI accumulators — written only from the engine step thread (no data race),
    // read from daemon thread only during STATS command (rare, acceptable torn read for diagnostics)
    std::atomic< uint64_t > tti_count_{ 0 };
    double                  tti_sum_{ 0.0 };
    double                  planned_vs_actual_sum_{ 0.0 };
    mutable float           last_valid_tti_{ 1.0f };

    // Per-agent free-flow trip cost (set on first successful route, used on trip completion for TTI)
    std::vector< float > trip_free_flow_sec_;
    std::vector< float > trip_planned_sec_;
    std::vector< float > trip_spawn_sim_time_;

    // Telemetry & Throttling
    std::chrono::steady_clock::time_point router_start_time_;
    std::atomic< uint64_t > router_busy_time_us_{ 0 };
    std::atomic< uint64_t > total_visited_nodes_{ 0 };
    std::atomic< uint64_t > total_route_cycles_{ 0 };
    std::atomic< uint64_t > profiled_routes_count_{ 0 };
    std::atomic< uint32_t > route_time_max_us_{ 0 };
    std::atomic< uint64_t > route_time_sum_us_{ 0 };
    std::atomic< uint64_t > route_time_count_{ 0 };
    std::atomic< uint64_t > router_wait_time_us_{ 0 };
    class TelemetryWorker * telemetry_worker_{ nullptr };
    std::chrono::steady_clock::time_point last_telemetry_time_;
    std::chrono::steady_clock::time_point sim_start_real_time_;
    float sim_start_sim_time_{ 0.0f };

    // Cached buffers for zero-allocation
    std::vector< traffic::common::net::RouteRequest > mpr_requests_buffer_;

    // State
    float current_sim_time_{ 0.0f };
    uint32_t last_mpr_tick_sim_sec_{ 0 };
    uint32_t num_agents_{ 0 };
    uint32_t last_respawn_idx_{ 0 };
    uint16_t asf_{ 1 };
    bool is_initialized_{ false };

    // Physics cache
    std::vector< uint32_t > live_edge_volumes_;
    std::vector< uint32_t > max_live_volumes_;
    std::vector< float >    edge_lengths_cache_;
    std::unique_ptr< std::atomic< uint32_t >[] > queue_edge_volumes_;
};

} // namespace traffic::core
