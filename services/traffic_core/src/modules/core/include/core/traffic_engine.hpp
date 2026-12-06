#pragma once

#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <thread>
#include <expected>
#include <filesystem>
#include <span>
#include <mutex>

#include "common/net/typed_endpoint.hpp"
#include "common/net/messages.hpp"
#include "common/thread_pool.hpp"
#include "router/control/router_manager.hpp"
#include "data_provider/agent_pool.hpp"
#include "data_provider/route_arena.hpp"
#include "data_provider/kinematics_system.hpp"
#include "data_provider/scenario_generator.hpp"
#include "decision_engine/mpr_engine.hpp"
#include "core/demand_tape.hpp"
#include "router/compute/split_flow_policy.hpp"
#include "router/compute/msa_split_calculator.hpp"
#include "router/compute/cap_buffer_policy.hpp"
#include <deque>
#include <map>
namespace traffic::core
{

struct TrafficEngineRouteAdmissionTest;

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
    std::expected< void, std::string > Init( const std::string & data_path,
                                             const std::filesystem::path & scenario_path = {} );

    // Simulation Flow
    void SpawnAgents( uint32_t num_agents, uint16_t asf,
                      const std::vector< double > & wp_probs = { 0.90, 0.05, 0.03, 0.02 },
                      uint32_t seed = 0xC0FFEEu );
    void Warmup( const std::atomic<bool>* abort_flag = nullptr );
    void Warmup( uint32_t num_agents, const std::atomic<bool>* abort_flag = nullptr ); // Spawn + Warmup
    void Run(); // Uses internal atomic settings
    void Run( float requested_accel ); // Managed simulation loop
    void Step( float dt );
    void ForceReroute( const std::vector< common::net::RouteRequest > & requests );
    void EnableDemandTapeRecording( const std::filesystem::path& path );
    void FinalizeDemandTapeRecording();
    [[nodiscard]] uint64_t GetDemandTapeRecordedEvents() const noexcept { return demand_tape_recorded_events_; }
    void LoadDemandTapeForReplay( const std::filesystem::path& path );
    [[nodiscard]] const std::string& GetDemandTapeHash() const noexcept { return demand_tape_hash_; }
    [[nodiscard]] uint64_t GetDemandTapeLoadedEvents() const noexcept { return demand_tape_loaded_events_; }
    [[nodiscard]] uint64_t GetDemandTapeDueEvents() const noexcept { return demand_tape_due_events_; }
    [[nodiscard]] uint64_t GetDemandTapeDispatchedEvents() const noexcept { return demand_tape_dispatched_events_; }
    [[nodiscard]] uint64_t GetDemandTapePendingEvents() const noexcept { return demand_tape_pending_events_; }
    [[nodiscard]] bool IsDemandTapeReplay() const noexcept { return demand_tape_replay_; }

    // Control
    void ResetState();
    void Stop();
    void PauseRouter(bool paused) { router_pool_.SetPaused(paused); }
    void SetAcceleration( float accel ) { target_accel_.store( accel ); }
    float GetCurrentAcceleration() const { return target_accel_.load(); }
    float GetCurrentFps() const { return telemetry_fps_.load(); }
    float GetCurrentChaos() const { return chaos_factor_.load(); }
    void ApplySettings( float accel, float fps, float chaos );
    void SetDiurnalProfileEnabled( bool enabled ) { diurnal_profile_enabled_.store( enabled ); }
    void SetRespawn( bool enabled ) { SetDiurnalProfileEnabled( enabled ); }
    void SetOracleCostMode( router::control::RouterManager::OracleCostMode mode ) {
        router_manager_.SetOracleCostMode( mode );
    }
    router::control::RouterManager::OracleCostMode GetOracleCostMode() const noexcept {
        return router_manager_.GetOracleCostMode();
    }

    struct AgentCounts
    {
        uint32_t driving = 0;
        uint32_t rerouting = 0;
        uint32_t waiting_spawn = 0;
        uint32_t waiting_admission = 0;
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
    uint32_t GetWaitingAdmissionAgents() const;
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
    size_t GetTotalStaleInitialRoutes() const { return total_stale_initial_routes_; }
    size_t GetTotalStaleRerouteRoutes() const { return total_stale_reroute_routes_; }
    size_t GetRerouteRetries() const { return total_reroute_retries_; }
    size_t GetRerouteTerminalFailures() const { return total_reroute_terminal_failures_; }
    size_t GetTotalCompletedRoutes() const { return total_completed_routes_; }
    [[nodiscard]] uint8_t GetAgentTripFinished(uint32_t agent_id) const {
        return agent_id < trip_finished_.size() ? trip_finished_[agent_id] : 0;
    }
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
    uint64_t GetStartedTrips() const { return total_spawns_.load( std::memory_order_relaxed ); }
    uint64_t GetRequestedTrips() const { return requested_trips_; }
    uint64_t GetUnfinishedTrips() const;
    uint64_t GetUnresolvedDemandTrips() const { return requested_trips_ - total_completed_routes_; }
    double GetDemandTimeSec() const;
    double GetExternalWaitTimeSec() const;
    uint64_t GetInitialDemandHash() const { return initial_demand_hash_; }
    uint64_t GetDemandSequenceHash() const { return demand_sequence_hash_; }
    double GetCompletedTravelTimeSec() const { return completed_travel_time_sec_; }
    double GetCompletedTravelTimeSqSec2() const { return completed_travel_time_sq_sec2_; }
    uint64_t GetCompletedTripCount() const { return completed_travel_time_count_; }
    double GetTTISum() const { return tti_sum_; }
    double GetTTISqSum() const { return tti_sq_sum_; }
    uint64_t GetLifetimeTTISampleCount() const { return lifetime_tti_count_; }
    double GetLifetimeTTISum() const { return lifetime_tti_sum_; }
    double GetLifetimeTTISqSum() const { return lifetime_tti_sq_sum_; }
    float GetLifetimeTTI() const
    {
        return lifetime_tti_count_ > 0
            ? static_cast<float>( lifetime_tti_sum_ / static_cast<double>( lifetime_tti_count_ ) )
            : 1.0f;
    }
    float GetLifetimePlannedVsActualRatio() const
    {
        return lifetime_tti_count_ > 0
            ? static_cast<float>( planned_vs_actual_lifetime_sum_ / static_cast<double>( lifetime_tti_count_ ) )
            : 1.0f;
    }
    double GetPlannedVsActualSum() const { return planned_vs_actual_sum_; }
    double GetActiveTravelTimeSec() const;
    double GetTotalTravelTimeSec() const { return completed_travel_time_sec_ + GetActiveTravelTimeSec(); }
    uint32_t GetPendingRouteAgents() const { return GetWaitingSpawnAgents() + GetReroutingAgents(); }
    uint64_t GetForecastBuildCount() const noexcept { return forecast_build_count_; }
    uint64_t GetForecastAttemptCount() const noexcept { return forecast_attempt_count_; }
    uint64_t GetForecastValidCount() const noexcept { return forecast_valid_count_; }
    uint64_t GetForecastInvalidCount() const noexcept { return forecast_invalid_count_; }
    uint64_t GetForecastLimitedCount() const noexcept { return forecast_limited_count_; }
    uint64_t GetForecastPublishCount() const noexcept { return forecast_publish_count_; }
    uint64_t GetForecastPublishFailureCount() const noexcept { return forecast_publish_failure_count_; }
    uint64_t GetForecastApproximationLimitedCount() const noexcept { return forecast_approximation_limited_count_; }
    double GetForecastBuildWallTimeMs() const noexcept { return forecast_build_wall_time_ms_; }
    uint32_t GetForecastBucketCount() const noexcept { return router::compute::NUM_BUCKETS; }
    double GetForecastBucketWidthSec() const noexcept { return router::compute::BUCKET_WIDTH_SECONDS; }
    const std::string& GetForecastLastInvalidReason() const noexcept { return forecast_last_invalid_reason_; }
    const router::control::ForecastDiagnostics& GetForecastDiagnostics() const noexcept { return forecast_last_diagnostics_; }
    uint32_t GetOracleFieldUpdateCount() const { return static_cast<uint32_t>(router_manager_.GetOracleFieldUpdateCount()); }
    uint64_t GetOracleFieldUpdateTimeUs() const { return router_manager_.GetOracleFieldUpdateTimeUs(); }
    uint64_t GetOracleFieldLastUpdateTimeUs() const { return router_manager_.GetOracleLastUpdateTimeUs(); }
    uint32_t GetOracleFieldUpdateIntervalSec() const { return router::control::RouterManager::kOracleFieldUpdateIntervalSec; }
    bool GetDiurnalProfileEnabled() const { return diurnal_profile_enabled_.load(std::memory_order_relaxed); }
    bool GetRespawnEnabled() const { return GetDiurnalProfileEnabled(); }
    bool GetDeadlockMitigationEnabled() const { return hub_scenario_mgr_.GetDeadlockMitigationEnabled(); }
    bool GetStrictCapEnabled() const { return hub_scenario_mgr_.GetStrictCapEnabled(); }
    uint8_t GetDeadlockMitigationMode() const { return hub_scenario_mgr_.GetDeadlockMitigationMode(); }
    float GetTimeToTeleportSec() const { return hub_scenario_mgr_.GetTimeToTeleportSec(); }
    float GetMinVirtualSpeedMps() const { return hub_scenario_mgr_.GetMinVirtualSpeedMps(); }
    float GetMesoJamThresholdPct() const { return hub_scenario_mgr_.GetMesoJamThresholdPct(); }

    // ---- Strict SO mode (изолированный модуль, этап 5) ----
    // Конфиг строго СО-режима. По умолчанию enabled=false — поведение
    // движка байт-в-байт прежнее (CAP-гейтинг телепорта не активен).
    void ConfigureStrictSo(const router::compute::StrictSoConfig & cfg) {
        if (is_initialized_) {
            auto frozen = cfg;
            frozen.enabled = strict_so_config_.enabled;
            frozen.buffer_mode = strict_so_config_.buffer_mode;
            frozen.single_fifo_ignore_lanes = strict_so_config_.single_fifo_ignore_lanes;
            strict_so_config_ = frozen;
            return;
        }
        strict_so_config_ = cfg;
    }
    const router::compute::StrictSoConfig & GetStrictSoConfig() const noexcept { return strict_so_config_; }
    void ConfigureStrictCapForTest(const data_provider::PhysicsContext &ctx) noexcept {
        strict_so_cap_context_ = ctx;
        strict_so_cap_context_.strict_cap_enabled = true;
    }
    void ProcessStrictCapForTest(float dt) noexcept {
        kin_system_.ProcessStrictCap(dt, strict_so_cap_context_);
    }
    // Мониторинг CAP: тики с обнаруженным циклом Коффмана / тики, где CAP
    // разрешил телепорт (для CAP: только тики с циклом).
    [[nodiscard]] uint64_t GetStrictSoCapCycleTicks() const noexcept { return strict_so_cap_cycle_ticks_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t GetStrictSoCapTeleportTicks() const noexcept { return strict_so_cap_teleport_ticks_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t GetStrictSoCapHeadsReleased() const noexcept { return strict_so_cap_heads_released_; }
    [[nodiscard]] uint64_t GetStrictSoCapReturns() const noexcept { return strict_so_cap_returns_; }
    [[nodiscard]] uint32_t GetStrictCapHoldCapacity() const noexcept { return strict_cap_hold_capacity_; }
    [[nodiscard]] uint32_t GetStrictCapHoldEdge() const noexcept { return strict_cap_hold_edge_; }
    [[nodiscard]] uint32_t GetStrictCapHoldOccupancy() const noexcept { return strict_cap_hold_occupancy_; }
    [[nodiscard]] const data_provider::PhysicsContext::CapTrace & GetStrictCapTrace() const noexcept { return strict_cap_trace_; }
    [[nodiscard]] const data_provider::AgentPool & GetStrictCapAgentsForTest() const noexcept { return agent_pool_; }
    [[nodiscard]] const data_provider::RouteArena & GetStrictCapRoutesForTest() const noexcept { return route_arena_; }
    // Мониторинг MSA-калькулятора (при отсутствии конфигурации diverge-узлов
    // пересчётов нет — честно отражаем это в отчёте).
    const router::compute::MsaSplitCalculator::Monitoring & GetStrictSoMsaMonitoring() const noexcept { return strict_so_msa_.monitoring(); }

    void ResetProfileCounters()
    {
        total_visited_nodes_.store( 0, std::memory_order_relaxed );
        total_route_cycles_.store( 0, std::memory_order_relaxed );
        profiled_routes_count_.store( 0, std::memory_order_relaxed );
    }

    void ResetTTICounters()
    {
        tti_sum_ = 0.0;
        tti_sq_sum_ = 0.0;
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
    [[nodiscard]] std::span<const traffic::EdgeID> GetAgentRoute(uint32_t agent_id) const {
        return route_arena_.GetRoute(agent_id);
    }
    [[nodiscard]] std::span<const uint32_t> GetAgentETAs(uint32_t agent_id) const {
        return route_arena_.GetEtas(agent_id);
    }

    bool IsBPREnabled() const noexcept;
    bool IsProfilingEnabled() const noexcept;

    bool SaveCheckpoint(const std::string& path, uint32_t step) const;
    bool LoadCheckpoint(const std::string& path, uint32_t& out_step);

    void UpdateTelemetry();
    void SetTelemetryWorker( class TelemetryWorker * worker ) { telemetry_worker_ = worker; }

private:
    friend struct TrafficEngineRouteAdmissionTest;
    void StartRouterWorker();
    void HandleResponses();
    void QueueRerouteRetry(uint32_t id, uint32_t epoch);
    void CollectRerouteRetries(uint32_t tick, int& tokens);
    void RegisterRerouteRequests(std::span<common::net::RouteRequest> requests);
    void AdmitWaitingAgents();
    uint32_t ComputeMfdAdmitBudget(uint32_t active_now, double dt, uint32_t waiting_count);
    void StepStrictPriorityRoundV2(data_provider::PhysicsContext &ctx);
    void GuidedPibtYieldOnS1(data_provider::PhysicsContext &ctx,
                             data_provider::AgentPool &pool,
                             const StrictCapDetector::Snapshot &snap,
                             const std::vector<std::vector<std::size_t>> &s1_forward,
                             const std::vector<uint8_t> &in_cycle);
    // Только тестовый friend: детерминированная выдача маршрута без асинхронного
    // worker и управляемый порядок допуска. Обычный путь вызывает прежнюю
    // AdmitWaitingAgents() и эти методы не использует.
    void EnableDeterministicRouteInjectionForTest();
    void ReleaseDueEventsForTest();
    void SpawnDemandEventForTest(uint32_t logical_agent);
    void InjectRouteForTest(uint32_t id,
                            std::span<const traffic::EdgeID> path,
                            std::span<const uint32_t> etas,
                            std::span<const uint32_t> exits);
    void InjectRouteResponseForTest(uint32_t id, uint32_t epoch,
                                    std::span<const traffic::EdgeID> path,
                                    std::span<const uint32_t> etas,
                                    std::span<const uint32_t> exits);
    void DecideAdmissionForTest(std::span<const uint32_t> order);
    bool AdmitOneForTest(uint32_t id);
    void DisableDeadlockMitigationForTest();
    void DisableStrictCapReleaseForTest();
    void SetStrictCapFailAfterP1ForTest(bool v) noexcept { strict_cap_fail_after_p1_for_test_ = v; }
    void SetStrictCapForceReleaseAgentForTest(uint32_t id) noexcept { strict_cap_force_release_agent_for_test_ = id; }
    void SetStrictCapNoReleaseForTest(bool v) noexcept { strict_cap_no_release_for_test_ = v; }
    void SetStrictCapFailAfterRetryForTest(bool v) noexcept { strict_cap_fail_after_retry_for_test_ = v; }
    public:
    void DisableMprForTest();
    private:
    void DisableRespawnForTest();
    void EnablePriorityMergeForTest(bool enabled = true);
    void SetTripPriorityMetaForTest(uint32_t id, uint32_t priority_rank, double due_time_sec,
                                    uint64_t demand_ordinal, uint32_t epoch);
    friend struct StrictPriorityMergeTestAccess;
    [[nodiscard]] const std::vector<uint32_t> &GetTestAdmissionQueue() const noexcept { return admission_queue_; }
    [[nodiscard]] bool GetTestRouteInjectionEnabled() const noexcept { return deterministic_route_injection_for_test_; }
    // Локальные действия на границе маршрута только тестового exact-стенда.
    void DecideBoundaryTransitionForTest(uint32_t id, bool transition_now);
    void BuildAndPublishForecast();
    void ServiceOracleFieldMaintenance(float old_sim_time, float new_sim_time);
    void RecordDemandRequest(const common::net::RouteRequest& request, double due_time_sec);
    void DispatchReplayDueEvents();
    data_provider::PhysicsContext MakePhysicsContext( uint32_t time_sec ) const noexcept;
    // CAP (критерий Коффмана): цикл взаимного ожидания queued-агентов.
    // Детекция по рёбрам: ребро u ждёт ребро v, если queued-агент на u
    // собирается войти в v. DFS по wait-for графу рёбер — O(agents + edges).
    bool StrictSoDetectWaitForCycle() const;

private:
    // Modules
    router::control::RouterManager router_manager_;
    data_provider::AgentPool agent_pool_;
    data_provider::RouteArena route_arena_;
    data_provider::KinematicsSystem kin_system_;
    data_provider::HubScenarioManager hub_scenario_mgr_;

    // Strict SO mode (этап 5): пассивен при enabled=false (дефолт).
    router::compute::StrictSoConfig strict_so_config_;
    router::compute::SplitFlowPolicy strict_so_split_;
    router::compute::MsaSplitCalculator strict_so_msa_{0};
    mutable std::atomic< uint64_t > strict_so_cap_cycle_ticks_{ 0 };
    mutable std::atomic< uint64_t > strict_so_cap_teleport_ticks_{ 0 };
    mutable uint64_t strict_so_cap_heads_released_{ 0 };
    mutable uint64_t strict_so_cap_returns_{ 0 };
    mutable uint32_t strict_cap_hold_capacity_{ 0 };
    mutable uint32_t strict_cap_hold_edge_{ UINT32_MAX };
    mutable uint32_t strict_cap_hold_occupancy_{ 0 };
    bool strict_cap_fail_after_p1_for_test_{false};
    uint32_t strict_cap_force_release_agent_for_test_{UINT32_MAX};
    std::vector<std::vector<std::size_t>> last_s1_forward_;
    std::vector<std::vector<std::size_t>> last_s1_reverse_;
    std::vector<uint32_t> last_s1_v_candidates_;
    std::vector<uint8_t> last_s1_in_cycle_;
    bool last_s1_no_release_{false};
    std::vector<std::pair<uint32_t, uint32_t>> last_finish_events_;
    bool strict_cap_no_release_for_test_{false};
    bool strict_cap_fail_after_retry_for_test_{false};
    mutable data_provider::PhysicsContext::CapTrace strict_cap_trace_{};
    mutable data_provider::PhysicsContext strict_so_cap_context_{};

    // Быстрый инкрементальный кэш физически активных агентов и переиспользуемые буферы для StepStrictPriorityRoundV2
    std::vector<uint32_t> active_agents_;
    std::vector<uint32_t> active_agent_pos_;
    std::vector<uint32_t> moved_gen_;
    uint32_t current_moved_gen_{1};
    std::vector<uint32_t> p1_head_;
    std::vector<uint32_t> p1_touched_edges_;
    void RebuildActiveAgentsCache();
    void MarkAgentActive(uint32_t id) noexcept;
    void MarkAgentInactive(uint32_t id) noexcept;

    // Communication
    std::unique_ptr< common::net::TypedEndpoint< traffic::common::net::RouteRequest, traffic::common::net::RouteResponse > > mpr_ep_;
    std::unique_ptr< common::net::TypedEndpoint< traffic::common::net::RouteResponse, traffic::common::net::RouteRequest > > router_ep_;
    
    std::unique_ptr< decision_engine::MprEngine > mpr_engine_;

    // Threading
    ThreadPool router_pool_;
    std::thread router_worker_;
    std::atomic< bool >  keep_running_{ true };
    std::mutex router_enqueue_mutex_;
    std::atomic< size_t > routes_computed_{ 0 };
    std::atomic< float > target_accel_{ 1000.0f }; // Default 1000x acceleration
    std::atomic< float > telemetry_fps_{ 25.0f };
    std::atomic< float > chaos_factor_{ 0.0f };
    std::atomic< bool >  diurnal_profile_enabled_{ true };
    std::atomic< bool >  settings_changed_{ false };
    
    std::atomic< size_t > reroute_count_{ 0 };
    std::atomic< uint64_t > total_spawns_{ 0 };

    size_t total_successful_routes_{ 0 };
    size_t total_failed_routes_{ 0 };
    size_t total_discarded_routes_{ 0 };
    size_t total_stale_routes_{ 0 };
    size_t total_stale_initial_routes_{ 0 };
    size_t total_stale_reroute_routes_{ 0 };
    size_t total_reroute_retries_{ 0 };
    size_t total_reroute_terminal_failures_{ 0 };
    struct RerouteContext {
        common::net::RouteRequest snapshot;
        uint32_t next_retry_tick = 0;
        uint8_t retries = 0;
        bool retry_pending = false;
    };
    // Поток симуляции хранит только активные перестроения, не всю популяцию.
    std::map<uint32_t, RerouteContext> reroute_contexts_;
    std::vector<uint8_t> suppress_mpr_;
    std::vector<uint16_t> suppressed_mpr_progress_;
    size_t total_completed_routes_{ 0 };
    double completed_travel_time_sec_{ 0.0 };
    double completed_travel_time_sq_sec2_{ 0.0 };
    uint64_t completed_travel_time_count_{ 0 };
    double completed_demand_time_sec_{ 0.0 };
    double completed_external_wait_sec_{ 0.0 };
    uint64_t requested_trips_{ 0 };
    uint64_t initial_demand_hash_{ 0 };
    uint64_t demand_sequence_hash_{ 14695981039346656037ull };
    uint64_t teleported_jam_count_{ 0 };

    // TTI accumulators — written only from the engine step thread (no data race),
    // read from daemon thread only during STATS command (rare, acceptable torn read for diagnostics)
    std::atomic< uint64_t > tti_count_{ 0 };
    double                  tti_sum_{ 0.0 };
    double                  tti_sq_sum_{ 0.0 };
    uint64_t                lifetime_tti_count_{ 0 };
    double                  lifetime_tti_sum_{ 0.0 };
    double                  lifetime_tti_sq_sum_{ 0.0 };
    double                  planned_vs_actual_lifetime_sum_{ 0.0 };
    double                  planned_vs_actual_sum_{ 0.0 };
    mutable float           last_valid_tti_{ 1.0f };

    // Per-agent free-flow trip cost (set on first successful route, used on trip completion for TTI)
    std::vector< float > trip_free_flow_sec_;
    std::vector< float > trip_planned_sec_;
    std::vector< float > trip_spawn_sim_time_;
    std::vector< float > trip_request_sim_time_;
    std::vector< uint8_t > trip_requested_;
    std::vector< uint8_t > trip_finished_;
    // Готовый маршрут не означает физический выпуск и начало времени поездки.
    std::vector< uint8_t > trip_started_;
    std::vector< uint8_t > waiting_admission_;
    std::vector< uint32_t > admission_queue_;
    double mfd_pi_integral_ = 0.0;
    std::vector< double > lane_credit_buf_;
    std::vector< double > lane_credit_last_time_;
    bool priority_merge_enabled_ = false;
    std::vector< data_provider::PhysicsContext::TripPriorityMeta > trip_priority_meta_;
    std::vector< uint32_t > trip_epoch_;
    void PreflightPriorityState() const;
    // Включается только тестовым friend для детерминированного path injection;
    // production worker/admission остаются прежними при false.
    bool deterministic_route_injection_for_test_{ false };
    bool test_deadlock_mitigation_disabled_{ false };
    bool test_mpr_disabled_{ false };
    bool test_respawn_disabled_{ false };
    std::vector< uint32_t > test_admission_order_;
    bool test_admission_decision_active_{ false };
    std::mt19937 respawn_generator_{0xC0FFEEu};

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
    uint32_t route_epoch_floor_{ 0 };
    uint32_t last_respawn_idx_{ 0 };
    uint16_t asf_{ 1 };
    bool is_initialized_{ false };
    bool test_strict_cap_release_disabled_{ false };

    std::unique_ptr< DemandTapeWriter > demand_tape_writer_;
    DemandTape demand_tape_;
    std::vector< size_t > demand_tape_agent_next_;
    std::vector< std::deque< size_t > > demand_tape_backlog_;
    std::vector< uint32_t > demand_tape_nonempty_agents_;
    bool forecast_invalidated_for_single_fifo_{ false };
    std::string demand_tape_hash_;
    uint64_t demand_tape_loaded_events_{ 0 };
    uint64_t demand_tape_recorded_events_{ 0 };
    uint64_t demand_tape_due_events_{ 0 };
    uint64_t demand_tape_dispatched_events_{ 0 };
    uint64_t demand_tape_pending_events_{ 0 };
    size_t demand_tape_tape_index_{ 0 };
    bool demand_tape_replay_{ false };

    // Счётчики реального использования ограниченного прогноза.
    uint64_t forecast_build_count_ = 0;
    uint64_t forecast_attempt_count_ = 0;
    uint64_t forecast_valid_count_ = 0;
    uint64_t forecast_invalid_count_ = 0;
    uint64_t forecast_limited_count_ = 0;
    uint64_t forecast_publish_count_ = 0;
    uint64_t forecast_publish_failure_count_ = 0;
    uint64_t forecast_approximation_limited_count_ = 0;
    double forecast_build_wall_time_ms_ = 0.0;
    std::string forecast_last_invalid_reason_;
    router::control::ForecastDiagnostics forecast_last_diagnostics_;

    // Physics cache
    std::vector< uint32_t > live_edge_volumes_;
    std::vector< uint32_t > max_live_volumes_;
    std::vector< float >    edge_lengths_cache_;
    std::vector< uint32_t > edge_gate_capacities_;
    std::unique_ptr< std::atomic< uint32_t >[] > queue_edge_volumes_;
};

} // namespace traffic::core
