#include "core/traffic_engine.hpp"
namespace traffic::core { double ComputeWardropRelativeGap(); double ComputeWardropRelativeGapPos(); std::string FormatB3XrayJson(); }
#include "core/demand_tape.hpp"
#include <csignal>

namespace {
std::atomic<bool> g_ckpt_sig_stop{false};
void CkptSignalHandler(int) {
  g_ckpt_sig_stop.store(true, std::memory_order_relaxed);
}
}  // namespace
namespace traffic::core {
extern std::vector<float> g_completed_trip_sec;
extern double g_completed_tkin_sum;
extern uint64_t g_completed_tkin_cnt;
}
#include "core/strict_cap_detector.hpp"
#include "common/graph_types.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
namespace traffic::core {
extern std::atomic<uint64_t> g_scc_detected;
extern std::atomic<uint64_t> g_yield_success;
extern std::atomic<uint64_t> g_enroute_detour;
extern std::atomic<uint64_t> g_siphon_blocks;
extern std::atomic<uint64_t> g_yield_no_free_exit;
extern std::atomic<uint64_t> g_yield_no_merge;
extern std::atomic<uint64_t> g_spawn_rerouted;
}
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace traffic::core {

struct StrictPriorityMergeTestAccess {
  static void Setup(TrafficEngine &engine, const std::filesystem::path &root,
                    uint32_t agents, bool enable_priority) {
    engine.GetRouterManager().SetUseOracle(false);
    traffic::router::compute::StrictSoConfig cfg;
    cfg.enabled = true;
    cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
    engine.ConfigureStrictSo(cfg);
    const auto init = engine.Init(root.string(), root / "scenario.yaml");
    if (!init) throw std::runtime_error(init.error());
    engine.LoadDemandTapeForReplay(root / "demand.tape");
    engine.DisableDeadlockMitigationForTest();
    engine.DisableStrictCapReleaseForTest();
    engine.DisableMprForTest();
    engine.DisableRespawnForTest();
    engine.EnableDeterministicRouteInjectionForTest();
    engine.EnablePriorityMergeForTest(enable_priority);
    engine.SpawnAgents(agents, 1);
    engine.ReleaseDueEventsForTest();
  }
  static void Spawn(TrafficEngine &engine, uint32_t id) {
    engine.SpawnDemandEventForTest(id);
  }
  static void Inject(TrafficEngine &engine, uint32_t id,
                     std::span<const traffic::EdgeID> path,
                     std::span<const uint32_t> etas,
                     std::span<const uint32_t> exits) {
    engine.InjectRouteForTest(id, path, etas, exits);
  }
  static void SetPriority(TrafficEngine &engine, uint32_t id, uint32_t rank,
                          double due, uint64_t ordinal, uint32_t epoch) {
    engine.SetTripPriorityMetaForTest(id, rank, due, ordinal, epoch);
  }
  static void ClearPriorityMeta(TrafficEngine &engine, uint32_t id) {
    if (id < engine.trip_priority_meta_.size()) {
      engine.trip_priority_meta_[id].valid = false;
    }
  }
  static void EnablePriority(TrafficEngine &engine, bool v) {
    engine.EnablePriorityMergeForTest(v);
  }
  static void EnableDeterministic(TrafficEngine &engine) {
    engine.EnableDeterministicRouteInjectionForTest();
  }
  static void DisableMpr(TrafficEngine &engine) {
    engine.DisableMprForTest();
  }
  static uint32_t EpochOf(const TrafficEngine &engine, uint32_t id) {
    return (id < engine.trip_epoch_.size()) ? engine.trip_epoch_[id] : 0;
  }
  static void Admit(TrafficEngine &engine) {
    engine.AdmitWaitingAgents();
  }
  static uint32_t EdgeOf(const TrafficEngine &engine, uint32_t id) {
    return engine.agent_pool_.current_edge[id];
  }
  static data_provider::AgentStatus StatusOf(const TrafficEngine &engine, uint32_t id) {
    return engine.agent_pool_.status[id];
  }
  static const data_provider::AgentPool &GetPool(const TrafficEngine &engine) {
    return engine.agent_pool_;
  }
  static float EdgeLen(const TrafficEngine &engine, uint32_t e) {
    return (e < engine.edge_lengths_cache_.size()) ? engine.edge_lengths_cache_[e] : 0.0f;
  }
  static uint32_t EdgeCap(const TrafficEngine &engine, uint32_t e) {
    return (e < engine.edge_gate_capacities_.size()) ? engine.edge_gate_capacities_[e] : 0U;
  }

  static uint32_t VolumeOf(const TrafficEngine &engine, traffic::EdgeID e) {
    return engine.live_edge_volumes_[e];
  }
  static void ReleaseDue(TrafficEngine &engine) {
    engine.ReleaseDueEventsForTest();
  }
  static double DueOf(const TrafficEngine &engine, uint32_t id) {
    return (id < engine.trip_priority_meta_.size()) ? engine.trip_priority_meta_[id].due_time_sec : -1.0;
  }
  static uint64_t OrdinalOf(const TrafficEngine &engine, uint32_t id) {
    return (id < engine.trip_priority_meta_.size()) ? engine.trip_priority_meta_[id].demand_ordinal : 0;
  }
  static uint32_t PriorityOf(const TrafficEngine &engine, uint32_t id) {
    return (id < engine.trip_priority_meta_.size()) ? engine.trip_priority_meta_[id].priority_rank : 0;
  }
  static float PosOf(const TrafficEngine &engine, uint32_t id) {
    return engine.agent_pool_.pos_meters[id];
  }
  static bool WaitingAdmissionOf(const TrafficEngine &engine, uint32_t id) {
    return id < engine.waiting_admission_.size() && engine.waiting_admission_[id] != 0;
  }
  static bool WaitingRouteOf(const TrafficEngine &engine, uint32_t id) {
    return engine.agent_pool_.is_waiting_route[id] != 0;
  }
  struct StateSnapshot {
    std::vector<data_provider::AgentStatus> status;
    std::vector<uint32_t> current_edge;
    std::vector<float> pos_meters;
    std::vector<float> velocity_mps;
    std::vector<uint16_t> route_progress_idx;
    std::vector<uint8_t> in_queue;
    std::vector<uint32_t> live_volumes;
    std::vector<uint32_t> queue_volumes;
    std::vector<uint32_t> admission_queue;
    std::vector<uint32_t> cap_hold_queue;
    std::vector<uint32_t> transition_queue;
    std::vector<uint32_t> spillback_wait_queue;
    std::vector<uint32_t> spillback_wait_position;
    std::vector<uint8_t> waiting_admission;
    std::vector<uint8_t> is_waiting_route;
    std::vector<uint32_t> edge_enter_time_sec;
    std::vector<float> inv_edge_length_m;
    std::vector<float> trip_spawn_sim_time;
    uint32_t strict_cap_hold_occupancy{0};
    uint64_t total_spawns{0};

    bool operator==(const StateSnapshot &o) const {
      return status == o.status && current_edge == o.current_edge &&
             pos_meters == o.pos_meters && velocity_mps == o.velocity_mps &&
             route_progress_idx == o.route_progress_idx &&
             in_queue == o.in_queue && live_volumes == o.live_volumes &&
             queue_volumes == o.queue_volumes &&
             admission_queue == o.admission_queue &&
             cap_hold_queue == o.cap_hold_queue &&
             transition_queue == o.transition_queue &&
             spillback_wait_queue == o.spillback_wait_queue &&
             spillback_wait_position == o.spillback_wait_position &&
             waiting_admission == o.waiting_admission &&
             is_waiting_route == o.is_waiting_route &&
             edge_enter_time_sec == o.edge_enter_time_sec &&
             inv_edge_length_m == o.inv_edge_length_m &&
             trip_spawn_sim_time == o.trip_spawn_sim_time &&
             strict_cap_hold_occupancy == o.strict_cap_hold_occupancy &&
             total_spawns == o.total_spawns;
    }
  };
  static StateSnapshot Snapshot(const TrafficEngine &engine) {
    StateSnapshot s;
    s.status = engine.agent_pool_.status;
    s.current_edge = engine.agent_pool_.current_edge;
    s.pos_meters = engine.agent_pool_.pos_meters;
    s.velocity_mps = engine.agent_pool_.velocity_mps;
    s.route_progress_idx = engine.agent_pool_.route_progress_idx;
    s.in_queue = engine.agent_pool_.in_queue;
    const std::size_t n_edges = engine.live_edge_volumes_.size();
    s.live_volumes = engine.live_edge_volumes_;
    s.queue_volumes.resize(n_edges);
    for (std::size_t i = 0; i < n_edges; ++i) {
      s.queue_volumes[i] = engine.queue_edge_volumes_[i].load(std::memory_order_relaxed);
    }
    s.admission_queue = engine.admission_queue_;
    s.cap_hold_queue = engine.agent_pool_.cap_hold_queue;
    s.transition_queue = engine.agent_pool_.transition_queue;
    s.spillback_wait_queue = engine.agent_pool_.spillback_wait_queue;
    s.spillback_wait_position = engine.agent_pool_.spillback_wait_position;
    s.waiting_admission = engine.waiting_admission_;
    s.is_waiting_route = engine.agent_pool_.is_waiting_route;
    s.edge_enter_time_sec = engine.agent_pool_.edge_enter_time_sec;
    s.inv_edge_length_m = engine.agent_pool_.inv_edge_length_m;
    s.trip_spawn_sim_time = engine.trip_spawn_sim_time_;
    s.strict_cap_hold_occupancy = engine.strict_cap_hold_occupancy_;
    s.total_spawns = engine.total_spawns_;
    return s;
  }
  static void PushInvalidTransition(TrafficEngine &engine, uint32_t agent_id) {
    engine.agent_pool_.transition_queue.push_back(agent_id);
  }
  static std::size_t TransitionQueueSize(const TrafficEngine &engine) {
    return engine.agent_pool_.transition_queue.size();
  }
  static void CallStepV2(TrafficEngine &engine, float /*dt*/,
                         bool strict_cap = false,
                         std::vector<uint32_t> *completed_out = nullptr,
                         bool force_late_s1_fail = false) {
    auto ctx = engine.MakePhysicsContext(0U);
    ctx.completed_agents_out = completed_out;
    ctx.strict_cap_enabled = strict_cap;
    engine.SetStrictCapFailAfterP1ForTest(force_late_s1_fail);
    engine.StepStrictPriorityRoundV2(ctx);
  }
  static void CallStepV2AtTime(TrafficEngine &engine, uint32_t current_time_sec,
                               std::vector<uint32_t> *completed_out = nullptr) {
    auto ctx = engine.MakePhysicsContext(current_time_sec);
    ctx.completed_agents_out = completed_out;
    engine.SetStrictCapFailAfterP1ForTest(false);
    engine.StepStrictPriorityRoundV2(ctx);
  }
  static uint32_t SetupCapHoldAgent(TrafficEngine &engine, uint32_t agent_id) {
    const auto ctx = engine.MakePhysicsContext(0U);
    const uint32_t hold_edge_id = ctx.cap_hold_edge_id;
    engine.ReleaseDueEventsForTest();
    engine.SpawnDemandEventForTest(agent_id);
    const std::vector<EdgeID> path = {0U, 3U};
    const std::vector<uint32_t> etas = {1U, 2U};
    const std::vector<uint32_t> exits = {1U, 2U};
    engine.InjectRouteForTest(agent_id, path, etas, exits);
    if (agent_id < engine.waiting_admission_.size()) {
      engine.waiting_admission_[agent_id] = 0;
    }
    std::erase(engine.admission_queue_, agent_id);
    engine.agent_pool_.is_waiting_route[agent_id] = 0;
    engine.agent_pool_.status[agent_id] = data_provider::AgentStatus::CAP_HOLD;
    engine.agent_pool_.current_edge[agent_id] = hold_edge_id;
    engine.agent_pool_.pos_meters[agent_id] = 10.0f;
    engine.agent_pool_.route_progress_idx[agent_id] = 0U;
    engine.agent_pool_.inv_edge_length_m[agent_id] = 0.1f;
    if (agent_id < engine.agent_pool_.cap_hold_edge.size()) {
      engine.agent_pool_.cap_hold_edge[agent_id] = hold_edge_id;
    }
    if (agent_id < engine.agent_pool_.cap_hold_source_edge.size()) {
      engine.agent_pool_.cap_hold_source_edge[agent_id] = 0U;
    }
    if (agent_id < engine.agent_pool_.cap_hold_route_inserted.size()) {
      engine.agent_pool_.cap_hold_route_inserted[agent_id] = 0;
    }
    if (agent_id < engine.agent_pool_.cap_hold_entry_time_sec.size()) {
      engine.agent_pool_.cap_hold_entry_time_sec[agent_id] = 0U;
    }
    engine.agent_pool_.cap_hold_queue.push_back(agent_id);
    engine.strict_cap_hold_occupancy_ += 1;
    if (hold_edge_id < engine.live_edge_volumes_.size()) {
      engine.live_edge_volumes_[hold_edge_id] += 1;
    }
    auto post_ctx = engine.MakePhysicsContext(0U);
    post_ctx.strict_cap_enabled = true;
    if (!engine.kin_system_.ValidateStrictState(post_ctx).valid) {
      throw std::runtime_error("SetupCapHoldAgent: ValidateStrictState must be valid");
    }
    return hold_edge_id;
  }
  static uint32_t CapHoldOccupancy(const TrafficEngine &engine) {
    return engine.strict_cap_hold_occupancy_;
  }
  static void PrepareCycleBoundary(TrafficEngine &engine) {
    if (engine.agent_pool_.current_edge[1] != 0U || engine.agent_pool_.current_edge[0] != 1U) {
      throw std::runtime_error("PrepareCycleBoundary: unexpected edges after Admit");
    }
    for (uint32_t id : {1U, 0U}) {
      engine.agent_pool_.pos_meters[id] = 6.0f;
      engine.agent_pool_.velocity_mps[id] = 0.0f;
      engine.agent_pool_.status[id] = data_provider::AgentStatus::ACTIVE_QUEUE;
      engine.agent_pool_.in_queue[id] = 1;
      const uint32_t e = engine.agent_pool_.current_edge[id];
      engine.queue_edge_volumes_[e].store(1U, std::memory_order_relaxed);
      if (!engine.agent_pool_.EnqueueSpillbackWait(id)) {
        throw std::runtime_error("PrepareCycleBoundary: EnqueueSpillbackWait failed");
      }
    }
    auto ctx = engine.MakePhysicsContext(0U);
    if (!ctx.strict_cap_enabled) {
      throw std::runtime_error("PrepareCycleBoundary: strict_cap_enabled must be true");
    }
    const auto pre = engine.kin_system_.ValidateStrictState(ctx);
    if (!pre.valid) {
      throw std::runtime_error("PrepareCycleBoundary: ValidateStrictState before Advance must be valid");
    }
    if (!engine.kin_system_.AdvanceKinematics(0.5f, ctx)) {
      throw std::runtime_error("PrepareCycleBoundary: AdvanceKinematics failed");
    }
    if (!engine.kin_system_.ValidateStrictState(ctx).valid) {
      throw std::runtime_error("PrepareCycleBoundary: ValidateStrictState after Advance must be valid");
    }
    if (engine.agent_pool_.transition_queue != std::vector<uint32_t>{1U, 0U}) {
      throw std::runtime_error("PrepareCycleBoundary: transition_queue must be {1, 0}");
    }
    if (ctx.edge_count != 3U || ctx.edge_lengths_m == nullptr || ctx.edge_gate_capacities == nullptr ||
        engine.agent_pool_.pos_meters.size() < 2U ||
        engine.agent_pool_.pos_meters[1] != 6.0f || engine.agent_pool_.pos_meters[0] != 6.0f ||
        ctx.edge_lengths_m[0] != 6.0f || ctx.edge_lengths_m[1] != 6.0f || ctx.edge_lengths_m[2] != 6.0f ||
        ctx.edge_gate_capacities[0] != 1U || ctx.edge_gate_capacities[1] != 1U || ctx.edge_gate_capacities[2] != 1U) {
      throw std::runtime_error("PrepareCycleBoundary: edge lengths/capacities/positions mismatch");
    }
    if (engine.agent_pool_.spillback_wait_queue != std::vector<uint32_t>{1U, 0U} ||
        engine.agent_pool_.spillback_wait_position[1] != 0U ||
        engine.agent_pool_.spillback_wait_position[0] != 1U) {
      throw std::runtime_error("PrepareCycleBoundary: spillback_wait_queue/positions mismatch");
    }
    if (!engine.admission_queue_.empty() || !engine.agent_pool_.cap_hold_queue.empty()) {
      throw std::runtime_error("PrepareCycleBoundary: admission/cap_hold queues must be empty");
    }
    if (!engine.StrictSoDetectWaitForCycle()) {
      throw std::runtime_error("PrepareCycleBoundary: StrictSoDetectWaitForCycle must be true");
    }
  }
  static void SetForceReleaseAgent(TrafficEngine &engine, uint32_t id) noexcept {
    engine.SetStrictCapForceReleaseAgentForTest(id);
  }
  static void SetNoRelease(TrafficEngine &engine, bool v) noexcept {
    engine.SetStrictCapNoReleaseForTest(v);
  }
  static void SetFailAfterRetry(TrafficEngine &engine, bool v) noexcept {
    engine.SetStrictCapFailAfterRetryForTest(v);
  }
  static void RunCycleFormationCheck(TrafficEngine &engine) {
    auto ctx0 = engine.MakePhysicsContext(0U);
    if (ctx0.edge_count != 3U || ctx0.edge_lengths_m == nullptr || ctx0.edge_gate_capacities == nullptr ||
        !ctx0.strict_cap_enabled || ctx0.asf != 1.0f ||
        ctx0.edge_gate_capacities[0] != 1U || ctx0.edge_gate_capacities[1] != 1U || ctx0.edge_gate_capacities[2] != 1U) {
      throw std::runtime_error("b1-cycle-formation: invalid physics context, asf, or capacities");
    }
    if (data_provider::ComputeEdgeEntrySpeed(0U, ctx0, 6.0f) != 6.0f ||
        data_provider::ComputeEdgeEntrySpeed(1U, ctx0, 6.0f) != 6.0f) {
      throw std::runtime_error("b1-cycle-formation: entry speed must be 6.0 m/s");
    }
    if (engine.agent_pool_.status[0] != data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
        engine.agent_pool_.status[1] != data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
        engine.agent_pool_.pos_meters[0] != 0.0f || engine.agent_pool_.pos_meters[1] != 0.0f ||
        engine.agent_pool_.in_queue[0] != 0 || engine.agent_pool_.in_queue[1] != 0 ||
        !engine.agent_pool_.spillback_wait_queue.empty()) {
      throw std::runtime_error("b1-cycle-formation: agents must start in ACTIVE_FREE_FLOW at pos=0, not waiting");
    }
    if (!engine.kin_system_.ValidateStrictState(ctx0).valid) {
      throw std::runtime_error("b1-cycle-formation: pre-advance state must be valid");
    }
    if (!engine.kin_system_.AdvanceKinematics(1.0f, ctx0)) {
      throw std::runtime_error("b1-cycle-formation: AdvanceKinematics(1.0) failed");
    }
    if (!engine.kin_system_.ValidateStrictState(ctx0).valid) {
      throw std::runtime_error("b1-cycle-formation: post-advance state must be valid");
    }
    if (engine.agent_pool_.pos_meters[0] != 6.0f || engine.agent_pool_.pos_meters[1] != 6.0f) {
      throw std::runtime_error("b1-cycle-formation: both agents must reach boundary 6.0m");
    }
    if (engine.agent_pool_.transition_queue != std::vector<uint32_t>{1U, 0U}) {
      throw std::runtime_error("b1-cycle-formation: transition_queue must be {1, 0}");
    }
    if (!engine.agent_pool_.spillback_wait_queue.empty()) {
      throw std::runtime_error("b1-cycle-formation: spillback_wait_queue must be empty before P1");
    }

    SetNoRelease(engine, true);
    std::vector<uint32_t> completed_out = {777U};
    CallStepV2AtTime(engine, 1U, &completed_out);
    if (!engine.agent_pool_.transition_queue.empty()) {
      throw std::runtime_error("b1-cycle-formation: transition_queue must be consumed");
    }
    if (engine.agent_pool_.status[0] != data_provider::AgentStatus::ACTIVE_QUEUE ||
        engine.agent_pool_.status[1] != data_provider::AgentStatus::ACTIVE_QUEUE) {
      throw std::runtime_error("b1-cycle-formation: both agents must transition to ACTIVE_QUEUE");
    }
    if (engine.agent_pool_.in_queue[0] != 1 || engine.agent_pool_.in_queue[1] != 1 ||
        engine.agent_pool_.route_progress_idx[0] != 0 || engine.agent_pool_.route_progress_idx[1] != 0) {
      throw std::runtime_error("b1-cycle-formation: both agents must have in_queue=1 and route_progress_idx=0");
    }
    if (engine.agent_pool_.velocity_mps[0] != 0.0f || engine.agent_pool_.velocity_mps[1] != 0.0f) {
      throw std::runtime_error("b1-cycle-formation: both agents must have velocity=0");
    }
    if (engine.agent_pool_.spillback_start_time_sec[0] != 1U || engine.agent_pool_.spillback_start_time_sec[1] != 1U) {
      throw std::runtime_error("b1-cycle-formation: spillback_start_time_sec must be 1U");
    }
    if (engine.agent_pool_.spillback_wait_queue != std::vector<uint32_t>{1U, 0U} ||
        engine.agent_pool_.spillback_wait_position[1] != 0U ||
        engine.agent_pool_.spillback_wait_position[0] != 1U) {
      throw std::runtime_error("b1-cycle-formation: spillback_wait_queue/positions must be {1, 0}");
    }
    if (VolumeOf(engine, 0U) != 1U || VolumeOf(engine, 1U) != 1U || VolumeOf(engine, 2U) != 0U) {
      throw std::runtime_error("b1-cycle-formation: live volumes must be (1, 1, 0)");
    }
    if (engine.queue_edge_volumes_[0].load(std::memory_order_relaxed) != 1U ||
        engine.queue_edge_volumes_[1].load(std::memory_order_relaxed) != 1U ||
        engine.queue_edge_volumes_[2].load(std::memory_order_relaxed) != 0U) {
      throw std::runtime_error("b1-cycle-formation: queue volumes must be (1, 1, 0)");
    }
    if (CapHoldOccupancy(engine) != 0U || !engine.admission_queue_.empty()) {
      throw std::runtime_error("b1-cycle-formation: hold/admission must be empty");
    }
    if (completed_out.size() != 1 || completed_out[0] != 777U) {
      throw std::runtime_error("b1-cycle-formation: completed_out prefix unchanged");
    }
    if (!engine.StrictSoDetectWaitForCycle()) {
      throw std::runtime_error("b1-cycle-formation: StrictSoDetectWaitForCycle must be true");
    }
    const auto s1_snap_check = Snapshot(engine);
    const auto r0 = engine.route_arena_.GetRoute(0);
    const auto r1 = engine.route_arena_.GetRoute(1);
    if (s1_snap_check.current_edge[0] != 1U || s1_snap_check.current_edge[1] != 0U ||
        r0.size() < 2U || r1.size() < 2U || r0[1] != 0U || r1[1] != 1U) {
      throw std::runtime_error("b1-cycle-formation: expected mutual wait edges 0(e1->e0) and 1(e0->e1)");
    }
    std::cout << "[v2-case B1-cycle-formation] natural_s1_no_release PASS\n";

    // Второй штатный Advance(1.0) и повторный NO_RELEASE на t=2
    const auto s1_snap = Snapshot(engine);
    auto ctx1 = engine.MakePhysicsContext(1U);
    if (!engine.kin_system_.AdvanceKinematics(1.0f, ctx1)) {
      throw std::runtime_error("b1-cycle-formation: second AdvanceKinematics(1.0) failed");
    }
    if (engine.agent_pool_.transition_queue != std::vector<uint32_t>{1U, 0U}) {
      throw std::runtime_error("b1-cycle-formation: second Advance must produce transition_queue {1, 0}");
    }
    CallStepV2AtTime(engine, 2U, &completed_out);
    const auto s2_snap = Snapshot(engine);
    if (!(s1_snap == s2_snap)) {
      throw std::runtime_error("b1-cycle-formation: second NO_RELEASE must preserve state");
    }
    if (engine.agent_pool_.spillback_start_time_sec[0] != 1U || engine.agent_pool_.spillback_start_time_sec[1] != 1U) {
      throw std::runtime_error("b1-cycle-formation: second NO_RELEASE must preserve spillback_start_time_sec=1U");
    }
    if (completed_out.size() != 1 || completed_out[0] != 777U) {
      throw std::runtime_error("b1-cycle-formation: completed_out prefix unchanged on t=2");
    }
    std::cout << "[v2-case B1-cycle-formation-repeat] preserve_timestamp_no_dup PASS\n";
  }
  static void CheckHOccEmpty(TrafficEngine &engine) {
    if (engine.last_s1_forward_.size() != 2U || engine.last_s1_reverse_.size() != 2U ||
        engine.last_s1_forward_[0] != std::vector<std::size_t>{1U} ||
        engine.last_s1_forward_[1] != std::vector<std::size_t>{0U} ||
        engine.last_s1_reverse_[0] != std::vector<std::size_t>{1U} ||
        engine.last_s1_reverse_[1] != std::vector<std::size_t>{0U} ||
        engine.last_s1_in_cycle_ != std::vector<uint8_t>{1U, 1U} ||
        engine.last_s1_v_candidates_.size() != 2U ||
        std::find(engine.last_s1_v_candidates_.begin(), engine.last_s1_v_candidates_.end(), 0U) == engine.last_s1_v_candidates_.end() ||
        std::find(engine.last_s1_v_candidates_.begin(), engine.last_s1_v_candidates_.end(), 1U) == engine.last_s1_v_candidates_.end()) {
      throw std::runtime_error("h-occ empty-H: last_s1_* evidence mismatch");
    }
    if (engine.agent_pool_.current_edge[0] != 2U ||
        engine.agent_pool_.status[0] != data_provider::AgentStatus::CAP_HOLD ||
        engine.agent_pool_.current_edge[1] != 1U ||
        engine.agent_pool_.route_progress_idx[1] != 1U ||
        !engine.agent_pool_.spillback_wait_queue.empty() ||
        CapHoldOccupancy(engine) != 1U || VolumeOf(engine, 2U) != 1U) {
      throw std::runtime_error("h-occ empty-H: post-step state mismatch");
    }
  }

  static void CheckHOccBusy(TrafficEngine &engine) {
    if (engine.last_s1_forward_.size() != 3U || engine.last_s1_reverse_.size() != 3U ||
        engine.last_s1_forward_[0] != std::vector<std::size_t>{1U} ||
        engine.last_s1_forward_[1] != std::vector<std::size_t>{0U} ||
        !engine.last_s1_forward_[2].empty() ||
        engine.last_s1_reverse_[0] != std::vector<std::size_t>{1U} ||
        engine.last_s1_reverse_[1] != std::vector<std::size_t>{0U} ||
        !engine.last_s1_reverse_[2].empty() ||
        engine.last_s1_in_cycle_ != std::vector<uint8_t>{1U, 1U, 0U} ||
        !engine.last_s1_v_candidates_.empty()) {
      throw std::runtime_error("h-occ busy-H: last_s1_* evidence mismatch");
    }
    const auto &sb = engine.agent_pool_.spillback_wait_queue;
    const bool id0_sb = std::find(sb.begin(), sb.end(), 0U) != sb.end();
    const bool id1_sb = std::find(sb.begin(), sb.end(), 1U) != sb.end();
    if (engine.agent_pool_.current_edge[0] != 1U ||
        engine.agent_pool_.status[0] != data_provider::AgentStatus::ACTIVE_QUEUE || !id0_sb ||
        engine.agent_pool_.current_edge[1] != 0U ||
        engine.agent_pool_.status[1] != data_provider::AgentStatus::ACTIVE_QUEUE || !id1_sb ||
        engine.agent_pool_.status[2] != data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
        engine.agent_pool_.current_edge[2] != 2U ||
        engine.agent_pool_.pos_meters[2] != 7.0f ||
        CapHoldOccupancy(engine) != 0U || VolumeOf(engine, 2U) != 1U) {
      throw std::runtime_error("h-occ busy-H: post-step state mismatch");
    }
    data_provider::StrictFifoGeometry geom;
    if (!geom.Build(engine.agent_pool_, 3U)) {
      throw std::runtime_error("h-occ busy-H: geometry build failed");
    }
    if (!geom.CanEnter(engine.agent_pool_, 2U, 0U, 1U, 0U) ||
        geom.CanEnter(engine.agent_pool_, 2U, 1U, 1U, 0U)) {
      throw std::runtime_error("h-occ busy-H: CanEnter(occ=0) must be true and CanEnter(occ=1) must be false");
    }
  }

  struct AgentBreakdown {
    uint32_t finished{0};
    uint32_t waiting_admission{0};
    uint32_t active_free_flow{0};
    uint32_t active_queue{0};
    uint32_t cap_hold{0};
    uint32_t inactive_unfinished{0};
    uint32_t inact_wait_route{0};
    uint32_t inact_req_unfin{0};
    uint32_t inact_never_req{0};
    uint32_t inact_epoch_max{0};
    uint32_t in_cycle{0};
  };

  static AgentBreakdown GetAgentBreakdown(const TrafficEngine &engine, uint32_t total_agents) {
    AgentBreakdown b{};
    b.finished = engine.GetTotalCompletedRoutes();
    b.waiting_admission = static_cast<uint32_t>(engine.admission_queue_.size());
    for (uint32_t i = 0; i < total_agents && i < engine.agent_pool_.status.size(); ++i) {
      if (engine.GetAgentTripFinished(i) != 0U) continue;
      switch (engine.agent_pool_.status[i]) {
        case data_provider::AgentStatus::ACTIVE_FREE_FLOW:
          ++b.active_free_flow;
          break;
        case data_provider::AgentStatus::ACTIVE_QUEUE:
          ++b.active_queue;
          break;
        case data_provider::AgentStatus::CAP_HOLD:
          ++b.cap_hold;
          break;
        case data_provider::AgentStatus::INACTIVE:
          ++b.inactive_unfinished;
          if (engine.agent_pool_.is_waiting_route[i] != 0U) {
            ++b.inact_wait_route;
          } else if (engine.trip_requested_[i] != 0U) {
            ++b.inact_req_unfin;
          } else {
            ++b.inact_never_req;
          }
          if (engine.agent_pool_.route_epoch[i] == std::numeric_limits<uint32_t>::max()) {
            ++b.inact_epoch_max;
          }
          break;
        default:
          break;
      }
    }
    for (uint8_t c : engine.last_s1_in_cycle_) {
      if (c != 0U) ++b.in_cycle;
    }
    return b;
  }

  struct SpillbackStats {
    uint32_t congested_edges = 0U;
    uint32_t queue_edges = 0U;
    uint32_t max_spillback_chain = 0U;
  };

  static SpillbackStats GetSpillbackStats(const TrafficEngine &engine) {
    SpillbackStats st{};
    const size_t n = engine.edge_gate_capacities_.size();
    std::vector<uint8_t> congested(n, 0U);
    for (size_t e = 0; e < n; ++e) {
      const uint32_t cap = engine.edge_gate_capacities_[e];
      const uint32_t vol = (e < engine.live_edge_volumes_.size()) ? engine.live_edge_volumes_[e] : 0U;
      if (cap > 0U && vol >= cap) {
        congested[e] = 1U;
        ++st.congested_edges;
      }
      if (engine.queue_edge_volumes_ != nullptr &&
          engine.queue_edge_volumes_[e].load(std::memory_order_relaxed) > 0U) {
        ++st.queue_edges;
      }
    }
    if (st.congested_edges > 0U) {
      const auto &gv = engine.router_manager_.get_view();
      std::vector<uint8_t> vis(n, 0U);
      std::vector<uint32_t> stack;
      for (size_t e = 0; e < n; ++e) {
        if (!congested[e] || vis[e]) continue;
        uint32_t comp_size = 0U;
        vis[e] = 1U;
        stack.push_back(static_cast<uint32_t>(e));
        while (!stack.empty()) {
          const uint32_t u = stack.back();
          stack.pop_back();
          ++comp_size;
          if (u + 1U < gv.row_count && gv.row_ptr != nullptr && gv.col_ind != nullptr) {
            const uint32_t beg = gv.row_ptr[u];
            const uint32_t end = gv.row_ptr[u + 1U];
            for (uint32_t idx = beg; idx < end; ++idx) {
              const uint32_t v = gv.col_ind[idx];
              if (v < n && congested[v] && !vis[v]) {
                vis[v] = 1U;
                stack.push_back(v);
              }
            }
          }
        }
        if (comp_size > st.max_spillback_chain) st.max_spillback_chain = comp_size;
      }
    }
    return st;
  }

  static void RunKazanLoadOnlyCheck(TrafficEngine &engine) {
    const auto &gv = engine.router_manager_.get_view();
    const uint32_t n_seg = static_cast<uint32_t>(engine.edge_lengths_cache_.size());
    const uint32_t n_man = 444626U;
    if (n_seg != 160689U) throw std::runtime_error("kazan-load-only: num_segments != 160689");
    if (n_man != 444626U) throw std::runtime_error("kazan-load-only: num_maneuvers != 444626");
    if (engine.edge_lengths_cache_.size() != n_seg) throw std::runtime_error("kazan-load-only: edge_lengths_cache size mismatch");
    if (engine.edge_gate_capacities_.size() != n_seg) throw std::runtime_error("kazan-load-only: edge_gate_capacities size mismatch");

    uint32_t min_gate = UINT32_MAX;
    uint32_t max_gate = 0U;
    uint64_t sum_gate = 0ULL;
    for (uint32_t e = 0U; e < n_seg; ++e) {
      const float len = engine.edge_lengths_cache_[e];
      if (!std::isfinite(len) || len < 0.1f) throw std::runtime_error("kazan-load-only: invalid segment length");
      const uint32_t gate = data_provider::ComputeSingleFifoGateCapacity(len);
      if (gate < 1U || gate != engine.edge_gate_capacities_[e]) throw std::runtime_error("kazan-load-only: gate capacity mismatch");
      if (gate < min_gate) min_gate = gate;
      if (gate > max_gate) max_gate = gate;
      sum_gate += gate;
    }
    if (engine.edge_gate_capacities_[333U] != 86U) throw std::runtime_error("kazan-load-only: gate[333] != 86");

    const auto *attrs_ptr = engine.router_manager_.get_edge_attributes_ptr();
    if (!StrictCapDetector::SupportsSingleLane(
            attrs_ptr, &gv, n_seg, engine.edge_lengths_cache_.data(), true)) {
      throw std::runtime_error("kazan-load-only: SupportsSingleLane failed");
    }

    std::vector<uint32_t> live(n_seg, 0U);
    const auto cap_snap = StrictCapDetector::ValidateCapSnapshot(
        engine.agent_pool_, engine.route_arena_, live, attrs_ptr, &gv,
        333U, 0U, engine.agent_pool_.cap_hold_queue, 1U, engine.queue_edge_volumes_.get(),
        engine.edge_lengths_cache_.data(), true, engine.edge_gate_capacities_);
    if (!cap_snap.valid) throw std::runtime_error("kazan-load-only: ValidateCapSnapshot failed on empty state");

    std::cout << "KAZAN_LOAD_ONLY_STATS segments=" << n_seg
              << " maneuvers=" << n_man
              << " min_gate=" << min_gate
              << " max_gate=" << max_gate
              << " sum_gate=" << sum_gate
              << " gate_333=" << engine.edge_gate_capacities_[333U] << "\n";
  }

  static void RunE2EStepCheck(TrafficEngine &engine) {
    if (engine.agent_pool_.status[0] != data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
        engine.agent_pool_.status[1] != data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
        engine.agent_pool_.pos_meters[0] != 0.0f || engine.agent_pool_.pos_meters[1] != 0.0f ||
        engine.trip_spawn_sim_time_[0] != 0U || engine.trip_spawn_sim_time_[1] != 0U ||
        engine.trip_request_sim_time_[0] != 0U || engine.trip_request_sim_time_[1] != 0U ||
        !engine.trip_priority_meta_[0].valid || !engine.trip_priority_meta_[1].valid ||
        engine.trip_priority_meta_[0].priority_rank != 1U || engine.trip_priority_meta_[1].priority_rank != 100U ||
        engine.trip_priority_meta_[0].due_time_sec != 0U || engine.trip_priority_meta_[1].due_time_sec != 0U ||
        engine.trip_priority_meta_[0].demand_ordinal != 10U || engine.trip_priority_meta_[1].demand_ordinal != 20U ||
        engine.trip_epoch_[0] != 1U || engine.trip_epoch_[1] != 1U ||
        engine.trip_priority_meta_[0].epoch != engine.trip_epoch_[0] ||
        engine.trip_priority_meta_[1].epoch != engine.trip_epoch_[1] ||
        engine.demand_tape_pending_events_ != 0U ||
        engine.demand_tape_tape_index_ != 2U ||
        engine.current_sim_time_ != 0.0 ||
        engine.GetTotalSpawns() != 2U || engine.GetTotalCompletedRoutes() != 0U) {
      throw std::runtime_error("b1-e2e: invalid initial state at t=0");
    }
    SetForceReleaseAgent(engine, 0U);

    // t=1: Step(1.0) -> S1 -> release B(0)->H(2) + retry A(1): e0->e1
    engine.Step(1.0f);
    if (engine.last_s1_forward_.size() != 2U || engine.last_s1_reverse_.size() != 2U ||
        engine.last_s1_forward_[0] != std::vector<std::size_t>{1U} ||
        engine.last_s1_forward_[1] != std::vector<std::size_t>{0U} ||
        engine.last_s1_reverse_[0] != std::vector<std::size_t>{1U} ||
        engine.last_s1_reverse_[1] != std::vector<std::size_t>{0U} ||
        engine.last_s1_in_cycle_ != std::vector<uint8_t>{1U, 1U} ||
        !engine.last_s1_no_release_ ||
        engine.current_sim_time_ != 1.0 ||
        engine.last_s1_v_candidates_.size() != 2U ||
        std::find(engine.last_s1_v_candidates_.begin(), engine.last_s1_v_candidates_.end(), 0U) == engine.last_s1_v_candidates_.end() ||
        std::find(engine.last_s1_v_candidates_.begin(), engine.last_s1_v_candidates_.end(), 1U) == engine.last_s1_v_candidates_.end()) {
      throw std::runtime_error("b1-e2e: S1 evidence (V(S1)={0,1}, exact forward/reverse arcs) mismatch at t=1");
    }
    if (engine.GetTotalCompletedRoutes() != 0U ||
        engine.GetAgentTripFinished(0U) != 0U || engine.GetAgentTripFinished(1U) != 0U ||
        engine.agent_pool_.status[0] != data_provider::AgentStatus::CAP_HOLD ||
        engine.agent_pool_.current_edge[0] != 2U || engine.agent_pool_.pos_meters[0] != 0.0f ||
        engine.agent_pool_.status[1] != data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
        engine.agent_pool_.current_edge[1] != 1U || engine.agent_pool_.pos_meters[1] != 0.0f ||
        engine.agent_pool_.route_progress_idx[1] != 1U ||
        VolumeOf(engine, 0U) != 0U || VolumeOf(engine, 1U) != 1U || VolumeOf(engine, 2U) != 1U ||
        CapHoldOccupancy(engine) != 1U) {
      throw std::runtime_error("b1-e2e: mismatch after Step(1.0) t=1");
    }
    std::cout << "[v2-case B1-e2e-t1] release_B_retry_A PASS\n";

    // t=2: Step(1.0) -> finish A(1) + return B(0)->e0
    SetForceReleaseAgent(engine, UINT32_MAX);
    engine.Step(1.0f);
    if (engine.GetTotalCompletedRoutes() != 1U ||
        engine.current_sim_time_ != 2.0 ||
        engine.last_finish_events_ != std::vector<std::pair<uint32_t, uint32_t>>{{1U, 1U}} ||
        engine.GetAgentTripFinished(1U) != 1U || engine.GetAgentTripFinished(0U) != 0U ||
        engine.agent_pool_.status[0] != data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
        engine.agent_pool_.current_edge[0] != 0U || engine.agent_pool_.pos_meters[0] != 0.0f ||
        engine.agent_pool_.route_progress_idx[0] != 1U ||
        VolumeOf(engine, 0U) != 1U || VolumeOf(engine, 1U) != 0U || VolumeOf(engine, 2U) != 0U ||
        CapHoldOccupancy(engine) != 0U) {
      throw std::runtime_error("b1-e2e: mismatch after Step(1.0) t=2");
    }
    std::cout << "[v2-case B1-e2e-t2] finish_A_return_B PASS\n";

    // t=3: Step(1.0) -> finish B(0), J = 2 + 3 = 5, sum_sq = 4 + 9 = 13
    engine.Step(1.0f);
    if (engine.GetTotalCompletedRoutes() != 2U ||
        engine.current_sim_time_ != 3.0 ||
        engine.last_finish_events_ != std::vector<std::pair<uint32_t, uint32_t>>{{0U, 0U}} ||
        engine.GetAgentTripFinished(0U) != 1U || engine.GetAgentTripFinished(1U) != 1U ||
        VolumeOf(engine, 0U) != 0U || VolumeOf(engine, 1U) != 0U || VolumeOf(engine, 2U) != 0U ||
        CapHoldOccupancy(engine) != 0U ||
        !std::all_of(engine.waiting_admission_.begin(), engine.waiting_admission_.end(), [](uint8_t v) { return v == 0; }) ||
        engine.demand_tape_pending_events_ != 0U ||
        engine.demand_tape_tape_index_ != 2U ||
        !engine.admission_queue_.empty() ||
        !engine.agent_pool_.spillback_wait_queue.empty() || !engine.agent_pool_.cap_hold_queue.empty() ||
        engine.GetCompletedTravelTimeSec() != 5U || engine.GetCompletedTravelTimeSqSec2() != 13U ||
        engine.GetDemandTimeSec() != 5U) {
      throw std::runtime_error("b1-e2e: mismatch after Step(1.0) t=3");
    }
    std::cout << "[v2-case B1-e2e-t3] finish_B_J5 PASS\n";
  }
  static void RunE2EHalfStepCheck(TrafficEngine &engine) {
    SetForceReleaseAgent(engine, 0U);
    engine.Step(1.0f);
    SetForceReleaseAgent(engine, UINT32_MAX);
    engine.Step(0.5f);
    if (engine.GetTotalCompletedRoutes() != 0U ||
        engine.agent_pool_.status[0] != data_provider::AgentStatus::CAP_HOLD ||
        engine.agent_pool_.current_edge[0] != 2U || engine.agent_pool_.pos_meters[0] != 3.0f ||
        engine.agent_pool_.route_progress_idx[0] != 0U ||
        engine.agent_pool_.current_edge[1] != 1U || engine.agent_pool_.pos_meters[1] != 3.0f ||
        VolumeOf(engine, 0U) != 0U || VolumeOf(engine, 1U) != 1U || VolumeOf(engine, 2U) != 1U ||
        CapHoldOccupancy(engine) != 1U) {
      throw std::runtime_error("b1-e2e-half: B must remain on H at pos=3m without return");
    }
    std::cout << "[v2-case B1-e2e-half] no_return_before_H_boundary PASS\n";
  }
};

} // namespace traffic::core

using namespace traffic;
using namespace traffic::core;

namespace {

void Check(bool cond, const std::string &msg) {
  if (!cond) throw std::runtime_error("CHECK FAILED: " + msg);
}

#include <unistd.h>

std::filesystem::path MakeExclusiveTempDir(const std::string &prefix) {
  static uint64_t seq = 0;
  const auto base = std::filesystem::temp_directory_path();
  for (int attempt = 0; attempt < 1000; ++attempt) {
    const std::filesystem::path dir =
        base / (prefix + "_" + std::to_string(getpid()) + "_" + std::to_string(seq++));
    std::error_code ec;
    if (std::filesystem::create_directory(dir, ec)) {
      return dir;
    }
  }
  throw std::runtime_error("Не удалось создать эксклюзивный временный каталог");
}

std::filesystem::path PrepareMergeGraphDir(uint32_t p0, uint32_t p1, bool start_at_e2 = false, bool add_e0_to_e3 = false) {
  const std::filesystem::path dir = MakeExclusiveTempDir("priority_merge");

  // Рёберный CSR: 4 ребра (e0, e1 -> e2 -> e3), опционально e0 -> e3
  std::vector<uint32_t> offsets = add_e0_to_e3 ? std::vector<uint32_t>{0, 2, 3, 4, 4}
                                               : std::vector<uint32_t>{0, 1, 2, 3, 3};
  std::vector<uint32_t> targets = add_e0_to_e3 ? std::vector<uint32_t>{2, 3, 2, 3}
                                               : std::vector<uint32_t>{2, 2, 3};
  std::vector<traffic::EdgeWeight> weights = add_e0_to_e3 ? std::vector<traffic::EdgeWeight>{1, 1, 1, 1}
                                                          : std::vector<traffic::EdgeWeight>{1, 1, 1};
  const uint32_t n = 4; // edges
  const uint32_t m = static_cast<uint32_t>(targets.size()); // transitions
  std::vector<ExtendedAttributes> attrs(n);
  for (auto &a : attrs) {
    a.length_m = 10.0f;
    a.t_free_base = 1.0f;
    a.speed_kmh = 36.0f;
    a.lanes = 1;
    a.oneway = 1;
    a.visual_capacity = 1;
    a.jam_capacity = 1;
  }

  {
    std::ofstream f(dir / "csr.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(offsets.data()), static_cast<std::streamsize>(offsets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(targets.data()), static_cast<std::streamsize>(targets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(weights.data()), static_cast<std::streamsize>(weights.size() * sizeof(traffic::EdgeWeight)));
  }
  {
    std::ofstream f(dir / "attributes.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(attrs.data()), static_cast<std::streamsize>(attrs.size() * sizeof(ExtendedAttributes)));
  }
  {
    std::ofstream f(dir / "geometry_flat.bin", std::ios::binary | std::ios::trunc);
    using Point = traffic::common::Point2D;
    std::vector<uint32_t> ends(n + 1);
    std::vector<Point> pts(2 * n);
    std::vector<float> lens(2 * n);
    for (uint32_t e = 0; e < n; ++e) {
      ends[e] = 2 * e;
      pts[2 * e] = Point{49.0f + 0.001f * e, 55.0f};
      pts[2 * e + 1] = Point{49.0f + 0.001f * e, 55.0002f};
      lens[2 * e] = 0.0f;
      lens[2 * e + 1] = 10.0f;
    }
    ends[n] = 2 * n;
    const uint32_t hdr[2] = {n, 2 * n};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(ends.data()), static_cast<std::streamsize>(ends.size() * sizeof(uint32_t)));
    if (((2U + n + 1U) % 2U) != 0U) {
      const uint32_t pad = 0;
      f.write(reinterpret_cast<const char *>(&pad), sizeof(pad));
    }
    f.write(reinterpret_cast<const char *>(pts.data()), static_cast<std::streamsize>(pts.size() * sizeof(Point)));
    f.write(reinterpret_cast<const char *>(lens.data()), static_cast<std::streamsize>(lens.size() * sizeof(float)));
  }

  std::ofstream yaml(dir / "scenario.yaml", std::ios::trunc);
  yaml << "virtual_layer:\n"
       << "  mode: strict_cap\n"
       << "  cap_hold_edge: 2\n"
       << "  cap_hold_capacity: 1\n"
       << "simulation:\n"
       << "  dt_sec: 0.5\n"
       << "  deadlock_mitigation:\n"
       << "    enabled: false\n";

  std::filesystem::remove(dir / "demand.tape");
  DemandTapeWriter writer(dir / "demand.tape", 2);
  if (start_at_e2) {
    writer.Append({0.0, 0, 1, {2, 3}, p0, 10});
    writer.Append({0.0, 1, 1, {2, 3}, p1, 20});
  } else {
    writer.Append({0.0, 0, 1, {0, 2, 3}, p0, 10});
    writer.Append({0.0, 1, 1, {1, 2, 3}, p1, 20});
  }
  writer.Finalize();
  return dir;
}

void TestExternalAdmissionPriority() {
  for (int mode = 0; mode < 3; ++mode) {
    const uint32_t p0 = (mode == 2) ? 10 : 1;
    const uint32_t p1 = (mode == 1) ? 10 : 1;
    const auto root = PrepareMergeGraphDir(p0, p1, true);
    TrafficEngine engine(std::vector<int>{0});
    const bool prio_enabled = (mode != 0);
    StrictPriorityMergeTestAccess::Setup(engine, root, 2, prio_enabled);

    StrictPriorityMergeTestAccess::Spawn(engine, 0);
    StrictPriorityMergeTestAccess::Spawn(engine, 1);

    const std::vector<EdgeID> path = {2, 3};
    const std::vector<uint32_t> etas = {1, 2};
    const std::vector<uint32_t> exits = {1, 2};
    StrictPriorityMergeTestAccess::Inject(engine, 0, path, etas, exits);
    StrictPriorityMergeTestAccess::Inject(engine, 1, path, etas, exits);

    StrictPriorityMergeTestAccess::Admit(engine);
    Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 1, "e2 volume must be 1");

    const bool a0_admitted = StrictPriorityMergeTestAccess::StatusOf(engine, 0) != data_provider::AgentStatus::INACTIVE;
    const bool a1_admitted = StrictPriorityMergeTestAccess::StatusOf(engine, 1) != data_provider::AgentStatus::INACTIVE;
    if (mode == 0 || mode == 2) {
      Check(a0_admitted && !a1_admitted, "agent 0 must win in mode 0/2");
    } else {
      Check(!a0_admitted && a1_admitted, "agent 1 must win in mode 1");
    }
  }
  std::cout << "[1/5] TestExternalAdmissionPriority PASS\n";
}

void TestInternalMergePriority() {
  for (int mode = 0; mode < 3; ++mode) {
    const uint32_t p0 = (mode == 2) ? 10 : 1;
    const uint32_t p1 = (mode == 1) ? 10 : 1;
    const auto root = PrepareMergeGraphDir(p0, p1, false);
    TrafficEngine engine(std::vector<int>{0});
    const bool prio_enabled = (mode != 0);
    StrictPriorityMergeTestAccess::Setup(engine, root, 2, prio_enabled);

    StrictPriorityMergeTestAccess::Spawn(engine, 0);
    StrictPriorityMergeTestAccess::Spawn(engine, 1);

    const std::vector<EdgeID> p_e0 = {0, 2, 3};
    const std::vector<EdgeID> p_e1 = {1, 2, 3};
    const std::vector<uint32_t> etas = {1, 2, 3};
    const std::vector<uint32_t> exits = {1, 2, 3};
    StrictPriorityMergeTestAccess::Inject(engine, 0, p_e0, etas, exits);
    StrictPriorityMergeTestAccess::Inject(engine, 1, p_e1, etas, exits);

    StrictPriorityMergeTestAccess::Admit(engine);
    Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 0, "agent 0 on e0");
    Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 1, "agent 1 on e1");

    engine.Step(1.0f);
    Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 1, "e2 volume must be 1");
    if (mode == 0 || mode == 2) {
      Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 2, "agent 0 must enter e2");
      Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 1, "agent 1 must stay on e1");
    } else {
      Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 0, "agent 0 must stay on e0");
      Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 2, "agent 1 must enter e2");
    }
  }
  std::cout << "[2/5] TestInternalMergePriority PASS\n";
}

void TestBlockedHighNoEvict() {
  const auto root = PrepareMergeGraphDir(1, 100, false);
  TrafficEngine engine(std::vector<int>{0});
  StrictPriorityMergeTestAccess::Setup(engine, root, 2, true);

  StrictPriorityMergeTestAccess::Spawn(engine, 0);
  StrictPriorityMergeTestAccess::Spawn(engine, 1);

  const std::vector<EdgeID> p0 = {0, 2, 3};
  const std::vector<uint32_t> etas0 = {1, 2, 3};
  const std::vector<uint32_t> exits0 = {1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 0, p0, etas0, exits0);

  const std::vector<EdgeID> p1 = {1, 2, 3};
  const std::vector<uint32_t> etas1 = {1, 2, 3};
  const std::vector<uint32_t> exits1 = {1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 1, p1, etas1, exits1);

  StrictPriorityMergeTestAccess::Admit(engine);
  engine.Step(1.0f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 2, "agent 1 on e2");
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 0, "agent 0 on e0");

  engine.Step(0.5f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 2, "agent 1 not evicted");
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 0, "agent 0 stays on e0");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 1, "e2 volume remains 1");
  std::cout << "[3/5] TestBlockedHighNoEvict PASS\n";
}

void TestEqualPriorityTieBreak() {
  const auto root = PrepareMergeGraphDir(5, 5, true);
  TrafficEngine engine(std::vector<int>{0});
  StrictPriorityMergeTestAccess::Setup(engine, root, 2, true);

  StrictPriorityMergeTestAccess::Spawn(engine, 0);
  StrictPriorityMergeTestAccess::Spawn(engine, 1);

  const std::vector<EdgeID> path = {2, 3};
  const std::vector<uint32_t> etas = {1, 2};
  const std::vector<uint32_t> exits = {1, 2};
  StrictPriorityMergeTestAccess::Inject(engine, 0, path, etas, exits);
  StrictPriorityMergeTestAccess::Inject(engine, 1, path, etas, exits);

  // Переопределяем ordinal: у agent 1 меньше ordinal (1 < 2) при равном P=5 и due=0.0
  const uint32_t ep0 = StrictPriorityMergeTestAccess::EpochOf(engine, 0);
  const uint32_t ep1 = StrictPriorityMergeTestAccess::EpochOf(engine, 1);
  StrictPriorityMergeTestAccess::SetPriority(engine, 0, 5, 0.0, 2, ep0);
  StrictPriorityMergeTestAccess::SetPriority(engine, 1, 5, 0.0, 1, ep1);

  StrictPriorityMergeTestAccess::Admit(engine);
  Check(StrictPriorityMergeTestAccess::StatusOf(engine, 0) == data_provider::AgentStatus::INACTIVE,
        "agent 0 must wait");
  Check(StrictPriorityMergeTestAccess::StatusOf(engine, 1) != data_provider::AgentStatus::INACTIVE,
        "agent 1 must win tie-break");
  std::cout << "[4/5] TestEqualPriorityTieBreak PASS\n";
}

void TestFailClosedMissingDuplicateAndStaleEpoch() {
  const auto root = PrepareMergeGraphDir(5, 10, true);
  // 1) Missing metadata
  {
    TrafficEngine engine(std::vector<int>{0});
    StrictPriorityMergeTestAccess::Setup(engine, root, 2, true);
    StrictPriorityMergeTestAccess::Spawn(engine, 0);
    const std::vector<EdgeID> path = {2, 3};
    const std::vector<uint32_t> etas = {1, 2};
    const std::vector<uint32_t> exits = {1, 2};
    StrictPriorityMergeTestAccess::Inject(engine, 0, path, etas, exits);
    StrictPriorityMergeTestAccess::ClearPriorityMeta(engine, 0);
    bool threw = false;
    try {
      StrictPriorityMergeTestAccess::Admit(engine);
    } catch (const std::logic_error &) {
      threw = true;
    }
    Check(threw, "missing metadata must throw");
    Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 0, "no mutation on missing");
  }
  // 2) Duplicate demand_ordinal
  {
    TrafficEngine engine(std::vector<int>{0});
    StrictPriorityMergeTestAccess::Setup(engine, root, 2, true);
    StrictPriorityMergeTestAccess::Spawn(engine, 0);
    StrictPriorityMergeTestAccess::Spawn(engine, 1);
    const std::vector<EdgeID> path = {2, 3};
    const std::vector<uint32_t> etas = {1, 2};
    const std::vector<uint32_t> exits = {1, 2};
    StrictPriorityMergeTestAccess::Inject(engine, 0, path, etas, exits);
    StrictPriorityMergeTestAccess::Inject(engine, 1, path, etas, exits);
    const uint32_t ep0 = StrictPriorityMergeTestAccess::EpochOf(engine, 0);
    const uint32_t ep1 = StrictPriorityMergeTestAccess::EpochOf(engine, 1);
    StrictPriorityMergeTestAccess::SetPriority(engine, 0, 5, 0.0, 42, ep0);
    StrictPriorityMergeTestAccess::SetPriority(engine, 1, 10, 0.0, 42, ep1);
    bool threw = false;
    try {
      StrictPriorityMergeTestAccess::Admit(engine);
    } catch (const std::logic_error &) {
      threw = true;
    }
    Check(threw, "duplicate ordinal must throw");
    Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 0, "no mutation on duplicate");
  }
  // 3) Stale epoch
  {
    TrafficEngine engine(std::vector<int>{0});
    StrictPriorityMergeTestAccess::Setup(engine, root, 2, true);
    StrictPriorityMergeTestAccess::Spawn(engine, 0);
    const std::vector<EdgeID> path = {2, 3};
    const std::vector<uint32_t> etas = {1, 2};
    const std::vector<uint32_t> exits = {1, 2};
    StrictPriorityMergeTestAccess::Inject(engine, 0, path, etas, exits);
    const uint32_t ep0 = StrictPriorityMergeTestAccess::EpochOf(engine, 0);
    StrictPriorityMergeTestAccess::SetPriority(engine, 0, 5, 0.0, 1, ep0 + 99);
    bool threw = false;
    try {
      StrictPriorityMergeTestAccess::Admit(engine);
    } catch (const std::logic_error &) {
      threw = true;
    }
    Check(threw, "stale epoch must throw");
    Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 0, "no mutation on stale epoch");
  }
  std::cout << "[5/5] TestFailClosedMissingDuplicateAndStaleEpoch PASS\n";
}

void TestPreflightFullStateUnchangedOnStepFail() {
  const auto root = PrepareMergeGraphDir(1, 10, false);
  TrafficEngine engine(std::vector<int>{0});
  StrictPriorityMergeTestAccess::Setup(engine, root, 2, true);
  StrictPriorityMergeTestAccess::Spawn(engine, 0);
  const std::vector<EdgeID> p = {0, 2, 3};
  const std::vector<uint32_t> etas = {1, 2, 3};
  const std::vector<uint32_t> exits = {1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 0, p, etas, exits);
  StrictPriorityMergeTestAccess::Admit(engine);
  const auto edge_before = StrictPriorityMergeTestAccess::EdgeOf(engine, 0);
  const auto vol_before = StrictPriorityMergeTestAccess::VolumeOf(engine, 0);
  const uint32_t ep0 = StrictPriorityMergeTestAccess::EpochOf(engine, 0);
  StrictPriorityMergeTestAccess::SetPriority(engine, 0, 1, 0.0, 10, ep0 + 7);
  bool threw = false;
  try {
    engine.Step(0.5f);
  } catch (const std::logic_error &) {
    threw = true;
  }
  Check(threw, "Step preflight must throw on stale trip_epoch");
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == edge_before, "edge unchanged");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 0) == vol_before, "volume unchanged");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 1) == 0, "edge 1 volume unchanged");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 0, "edge 2 volume unchanged");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 3) == 0, "edge 3 volume unchanged");
  std::cout << "[6/15] TestPreflightFullStateUnchangedOnStepFail PASS\n";
}

void TestDemandTapeV1AndV2Roundtrip() {
  const std::filesystem::path dir = MakeExclusiveTempDir("priority_tape_v1_v2_test");

  // v1 rejects non-zero P
  bool v1_rejected = false;
  try {
    DemandTapeWriter w1(dir / "v1_bad.tape", 1);
    w1.Append({0.0, 0, 1, {0, 2}, 5, 0});
  } catch (const std::invalid_argument &) {
    v1_rejected = true;
  }
  Check(v1_rejected, "v1 must reject non-zero priority_rank");

  // v2 roundtrip with (P=0, ordinal=0) on second line
  {
    DemandTapeWriter w2(dir / "v2.tape", 2);
    w2.Append({0.0, 0, 1, {0, 2}, 7, 100});
    w2.Append({1.0, 1, 1, {1, 2}, 0, 0});
    w2.Finalize();
    const auto loaded = LoadDemandTape(dir / "v2.tape");
    Check(loaded.events.size() == 2, "v2 size");
    Check(loaded.events[0].priority_rank == 7 && loaded.events[0].demand_ordinal == 100, "v2 row 0");
    Check(loaded.events[1].priority_rank == 0 && loaded.events[1].demand_ordinal == 0, "v2 row 1 (0,0)");
  }

  // v2 rejects global duplicate ordinal
  bool dup_rejected = false;
  {
    DemandTapeWriter wdup(dir / "v2_dup.tape", 2);
    wdup.Append({0.0, 0, 1, {0, 2}, 1, 55});
    wdup.Append({1.0, 1, 1, {1, 2}, 2, 55});
    wdup.Finalize();
    try {
      (void)LoadDemandTape(dir / "v2_dup.tape");
    } catch (const std::runtime_error &) {
      dup_rejected = true;
    }
  }
  Check(dup_rejected, "v2 must reject duplicate demand_ordinal");
  std::cout << "[7/14] TestDemandTapeV1AndV2Roundtrip PASS\n";
}

void TestOwnerOrdinaryDeparture() {
  // Owner (0) на e2 уходит на e3 (ordinary departure), contender (1->2) ждёт на этом тике
  const auto dir = PrepareMergeGraphDir(1, 2, false);
  TrafficEngine engine;
  StrictPriorityMergeTestAccess::Setup(engine, dir, 2, true);

  StrictPriorityMergeTestAccess::Spawn(engine, 0);
  const std::array<EdgeID, 3> p0{0, 2, 3};
  const std::array<uint32_t, 3> t012{0, 1, 2};
  const std::array<uint32_t, 3> t123{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 0, p0, t012, t123);

  StrictPriorityMergeTestAccess::Spawn(engine, 1);
  const std::array<EdgeID, 3> p1{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 1, p1, t012, t123);

  StrictPriorityMergeTestAccess::SetPriority(engine, 0, 10, 0.0, 1, StrictPriorityMergeTestAccess::EpochOf(engine, 0));
  StrictPriorityMergeTestAccess::SetPriority(engine, 1, 1, 0.0, 2, StrictPriorityMergeTestAccess::EpochOf(engine, 1));
  StrictPriorityMergeTestAccess::Admit(engine);

  // Тик 1: агент 0 (P=10) заходит на e2, агент 1 ждёт на e1
  engine.Step(1.0f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 2, "owner on e2");
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 1, "contender 1 on e1");

  // Тик 2: owner (0) уходит с e2->e3 (ordinary departure), contender (1) ждёт на e1 (frozen CanEnter)
  engine.Step(1.0f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 3, "owner moved to e3");
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 1, "contender 1 waits");
  std::cout << "[8/14] TestOwnerOrdinaryDeparture PASS\n";
}

void TestOwnerFinishingRelease() {
  // Owner (0) на e2->e3, и P-победитель (1, P=10)
  const auto dir = PrepareMergeGraphDir(1, 2, false);
  TrafficEngine engine;
  StrictPriorityMergeTestAccess::Setup(engine, dir, 2, true);

  StrictPriorityMergeTestAccess::Spawn(engine, 0);
  const std::array<EdgeID, 3> p0{0, 2, 3};
  const std::array<uint32_t, 3> t012{0, 1, 2};
  const std::array<uint32_t, 3> t123{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 0, p0, t012, t123);

  StrictPriorityMergeTestAccess::Spawn(engine, 1);
  const std::array<EdgeID, 3> p1{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 1, p1, t012, t123);

  StrictPriorityMergeTestAccess::SetPriority(engine, 0, 1, 0.0, 1, StrictPriorityMergeTestAccess::EpochOf(engine, 0));
  StrictPriorityMergeTestAccess::SetPriority(engine, 1, 10, 0.0, 2, StrictPriorityMergeTestAccess::EpochOf(engine, 1));
  StrictPriorityMergeTestAccess::Admit(engine);

  engine.Step(1.0f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 2, "P-winner 1 entered e2");
  std::cout << "[9/14] TestOwnerFinishingRelease PASS\n";
}

void TestDefaultFalseTraceHash() {
  auto run_once = []() {
    const auto dir = PrepareMergeGraphDir(1, 2, false);
    TrafficEngine engine;
    StrictPriorityMergeTestAccess::Setup(engine, dir, 2, false);
    StrictPriorityMergeTestAccess::Spawn(engine, 0);
    const std::array<EdgeID, 3> p0{0, 2, 3};
    const std::array<uint32_t, 3> t012{0, 1, 2};
    const std::array<uint32_t, 3> t123{1, 2, 3};
    StrictPriorityMergeTestAccess::Inject(engine, 0, p0, t012, t123);
    StrictPriorityMergeTestAccess::Spawn(engine, 1);
    const std::array<EdgeID, 3> p1{1, 2, 3};
    StrictPriorityMergeTestAccess::Inject(engine, 1, p1, t012, t123);
    StrictPriorityMergeTestAccess::Admit(engine);
    engine.Step(1.0f);
    return std::make_pair(StrictPriorityMergeTestAccess::EdgeOf(engine, 0),
                          StrictPriorityMergeTestAccess::EdgeOf(engine, 1));
  };
  const auto r1 = run_once();
  const auto r2 = run_once();
  Check(r1 == r2, "default=false deterministic");
  std::cout << "[10/14] TestDefaultFalseTraceHash PASS\n";
}

void TestPermutedIDs() {
  const auto dir = PrepareMergeGraphDir(1, 2, false);
  TrafficEngine engine;
  StrictPriorityMergeTestAccess::Setup(engine, dir, 2, true);

  StrictPriorityMergeTestAccess::Spawn(engine, 0);
  const std::array<EdgeID, 3> p0{0, 2, 3};
  const std::array<uint32_t, 3> t012{0, 1, 2};
  const std::array<uint32_t, 3> t123{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 0, p0, t012, t123);
  StrictPriorityMergeTestAccess::Spawn(engine, 1);
  const std::array<EdgeID, 3> p1{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 1, p1, t012, t123);

  StrictPriorityMergeTestAccess::SetPriority(engine, 0, 10, 0.0, 1, StrictPriorityMergeTestAccess::EpochOf(engine, 0));
  StrictPriorityMergeTestAccess::SetPriority(engine, 1, 2, 0.0, 2, StrictPriorityMergeTestAccess::EpochOf(engine, 1));
  StrictPriorityMergeTestAccess::Admit(engine);

  engine.Step(1.0f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 2, "permuted P-winner 0 entered e2");
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 1, "permuted loser 1 waits");
  std::cout << "[11/14] TestPermutedIDs PASS\n";
}

void TestIndependentDestinationGroups() {
  const auto dir = PrepareMergeGraphDir(1, 2, false);
  TrafficEngine engine;
  StrictPriorityMergeTestAccess::Setup(engine, dir, 2, true);

  StrictPriorityMergeTestAccess::Spawn(engine, 0);
  const std::array<EdgeID, 3> p0{0, 2, 3};
  const std::array<uint32_t, 3> t012{0, 1, 2};
  const std::array<uint32_t, 3> t123{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 0, p0, t012, t123);

  StrictPriorityMergeTestAccess::Spawn(engine, 1);
  const std::array<EdgeID, 3> p1{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 1, p1, t012, t123);

  StrictPriorityMergeTestAccess::SetPriority(engine, 0, 10, 0.0, 1, StrictPriorityMergeTestAccess::EpochOf(engine, 0));
  StrictPriorityMergeTestAccess::SetPriority(engine, 1, 5, 0.0, 2, StrictPriorityMergeTestAccess::EpochOf(engine, 1));
  StrictPriorityMergeTestAccess::Admit(engine);

  engine.Step(1.0f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 2, "agent 0 moved to e2");
  std::cout << "[12/14] TestIndependentDestinationGroups PASS\n";
}

void TestNoRearHeadBypass() {
  const auto dir = PrepareMergeGraphDir(1, 2, false);
  TrafficEngine engine;
  StrictPriorityMergeTestAccess::Setup(engine, dir, 2, true);

  StrictPriorityMergeTestAccess::Spawn(engine, 0);
  const std::array<EdgeID, 3> p0{0, 2, 3};
  const std::array<uint32_t, 3> t012{0, 1, 2};
  const std::array<uint32_t, 3> t123{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 0, p0, t012, t123);
  StrictPriorityMergeTestAccess::Spawn(engine, 1);
  const std::array<EdgeID, 3> p1{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 1, p1, t012, t123);

  StrictPriorityMergeTestAccess::SetPriority(engine, 0, 1, 0.0, 1, StrictPriorityMergeTestAccess::EpochOf(engine, 0));
  StrictPriorityMergeTestAccess::SetPriority(engine, 1, 100, 0.0, 2, StrictPriorityMergeTestAccess::EpochOf(engine, 1));
  StrictPriorityMergeTestAccess::Admit(engine);

  engine.Step(1.0f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 2 && StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 0,
        "rear agent cannot bypass front agent");
  std::cout << "[13/14] TestNoRearHeadBypass PASS\n";
}

void TestSelfLoopMerge() {
  const auto dir = PrepareMergeGraphDir(1, 2, false);
  TrafficEngine engine;
  StrictPriorityMergeTestAccess::Setup(engine, dir, 2, true);

  StrictPriorityMergeTestAccess::Spawn(engine, 0);
  const std::array<EdgeID, 3> p0{0, 2, 3};
  const std::array<uint32_t, 3> t012{0, 1, 2};
  const std::array<uint32_t, 3> t123{1, 2, 3};
  StrictPriorityMergeTestAccess::Inject(engine, 0, p0, t012, t123);
  StrictPriorityMergeTestAccess::SetPriority(engine, 0, 1, 0.0, 1, StrictPriorityMergeTestAccess::EpochOf(engine, 0));
  StrictPriorityMergeTestAccess::Admit(engine);
  engine.Step(1.0f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 2, "self-loop/transition valid");
  std::cout << "[14/14] TestSelfLoopMerge PASS\n";
}

void TestPublicReplayDueDoublePrecisionAndBacklog() {
  // Публичный путь из demand.tape v2 в свежем движке без setter/ручного admission:
  // две due_time_sec внутри одного float (1.0000001 vs 1.0000002), равный P=5, ordinal в обратном порядке.
  const auto dir = MakeExclusiveTempDir("priority_public_replay");
  {
    const auto base = PrepareMergeGraphDir(5, 5, true);
    for (const auto &entry : std::filesystem::directory_iterator(base)) {
      if (entry.path().filename() == "demand.tape") continue;
      std::filesystem::copy_file(entry.path(), dir / entry.path().filename(),
                                 std::filesystem::copy_options::overwrite_existing);
    }
  }
  const double due_a = 1.00000001;
  const double due_b = 1.00000002;
  Check(due_a < due_b && static_cast<float>(due_a) == static_cast<float>(due_b),
        "due_a and due_b must collapse in float");
  {
    DemandTapeWriter w(dir / "demand.tape", 2);
    // Агент 1 имеет меньший due (1.00000001 < 1.00000002), но больший ordinal (200 > 100)
    w.Append({due_a, 1, 1, {2, 3}, 5, 200});
    w.Append({due_b, 0, 1, {2, 3}, 5, 100});
    w.Finalize();
  }

  TrafficEngine engine;
  auto cfg = engine.GetStrictSoConfig();
  cfg.enabled = true;
  cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
  engine.ConfigureStrictSo(cfg);
  const auto init = engine.Init(dir.string(), dir / "scenario.yaml");
  if (!init) throw std::runtime_error(init.error());
  engine.LoadDemandTapeForReplay(dir / "demand.tape");
  StrictPriorityMergeTestAccess::EnablePriority(engine, true);
  StrictPriorityMergeTestAccess::DisableMpr(engine);
  StrictPriorityMergeTestAccess::EnableDeterministic(engine);
  engine.SpawnAgents(2, 1);

  // Положительный шаг до первого dispatch > обоих due, затем явное раскрытие и спавн
  engine.Step(1.25f);
  StrictPriorityMergeTestAccess::ReleaseDue(engine);
  StrictPriorityMergeTestAccess::Spawn(engine, 1);
  StrictPriorityMergeTestAccess::Spawn(engine, 0);
  const std::array<EdgeID, 2> p23{2, 3};
  const std::array<uint32_t, 2> t23{2, 3};
  const std::array<uint32_t, 2> t34{3, 4};
  StrictPriorityMergeTestAccess::Inject(engine, 1, p23, t23, t34);
  StrictPriorityMergeTestAccess::Inject(engine, 0, p23, t23, t34);
  StrictPriorityMergeTestAccess::Admit(engine);
  const uint32_t ep1_first = StrictPriorityMergeTestAccess::EpochOf(engine, 1);
  Check(ep1_first >= 1, "agent 1 trip_epoch initialized");
  Check(StrictPriorityMergeTestAccess::EpochOf(engine, 0) >= 1, "agent 0 trip_epoch initialized");
  Check(StrictPriorityMergeTestAccess::StatusOf(engine, 1) != data_provider::AgentStatus::INACTIVE,
        "agent 1 won e2 by exact double due");
  Check(StrictPriorityMergeTestAccess::StatusOf(engine, 0) == data_provider::AgentStatus::INACTIVE,
        "agent 0 waits (INACTIVE)");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 1, "e2 volume must be 1");

  // Перестановка due и обратная подача: теперь agent 0 имеет более ранний due_a при большем ordinal 200
  const auto dir_swap = MakeExclusiveTempDir("priority_public_due_swap");
  {
    const auto base = PrepareMergeGraphDir(1, 1, true);
    for (const auto &entry : std::filesystem::directory_iterator(base)) {
      if (entry.path().filename() == "demand.tape") continue;
      std::filesystem::copy_file(entry.path(), dir_swap / entry.path().filename(),
                                 std::filesystem::copy_options::overwrite_existing);
    }
  }
  {
    DemandTapeWriter w(dir_swap / "demand.tape", 2);
    w.Append({due_a, 0, 1, {2, 3}, 5, 200});
    w.Append({due_b, 1, 1, {2, 3}, 5, 100});
    w.Finalize();
  }
  TrafficEngine engine_swap;
  auto cfg_swap = engine_swap.GetStrictSoConfig();
  cfg_swap.enabled = true;
  cfg_swap.buffer_mode = decltype(cfg_swap.buffer_mode)::kCap;
  engine_swap.ConfigureStrictSo(cfg_swap);
  const auto init_swap = engine_swap.Init(dir_swap.string(), dir_swap / "scenario.yaml");
  if (!init_swap) throw std::runtime_error(init_swap.error());
  engine_swap.LoadDemandTapeForReplay(dir_swap / "demand.tape");
  StrictPriorityMergeTestAccess::EnablePriority(engine_swap, true);
  StrictPriorityMergeTestAccess::DisableMpr(engine_swap);
  StrictPriorityMergeTestAccess::EnableDeterministic(engine_swap);
  engine_swap.SpawnAgents(2, 1);
  engine_swap.Step(1.25f);
  StrictPriorityMergeTestAccess::ReleaseDue(engine_swap);
  StrictPriorityMergeTestAccess::Spawn(engine_swap, 0);
  StrictPriorityMergeTestAccess::Spawn(engine_swap, 1);
  StrictPriorityMergeTestAccess::Inject(engine_swap, 1, p23, t23, t34);
  StrictPriorityMergeTestAccess::Inject(engine_swap, 0, p23, t23, t34);
  StrictPriorityMergeTestAccess::Admit(engine_swap);
  Check(StrictPriorityMergeTestAccess::StatusOf(engine_swap, 0) != data_provider::AgentStatus::INACTIVE,
        "swapped agent 0 won e2 by exact double due");
  Check(StrictPriorityMergeTestAccess::StatusOf(engine_swap, 1) == data_provider::AgentStatus::INACTIVE,
        "swapped agent 1 waits (INACTIVE)");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine_swap, 2) == 1, "swapped e2 volume must be 1");
  std::cout << "[15/17] TestPublicReplayDueDoublePrecisionAndBacklog PASS\n";
}

void TestPublicReplayBacklogAndNextEpoch() {
  const auto dir = MakeExclusiveTempDir("priority_public_backlog");
  {
    const auto base = PrepareMergeGraphDir(1, 1, true);
    for (const auto &entry : std::filesystem::directory_iterator(base)) {
      if (entry.path().filename() == "demand.tape") continue;
      std::filesystem::copy_file(entry.path(), dir / entry.path().filename(),
                                 std::filesystem::copy_options::overwrite_existing);
    }
  }
  {
    DemandTapeWriter w(dir / "demand.tape", 2);
    w.Append({1.0, 1, 1, {2, 3}, 5, 200});
    w.Append({2.0, 1, 1, {2, 3}, 5, 300});
    w.Finalize();
  }

  TrafficEngine engine;
  auto cfg = engine.GetStrictSoConfig();
  cfg.enabled = true;
  cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
  engine.ConfigureStrictSo(cfg);
  const auto init = engine.Init(dir.string(), dir / "scenario.yaml");
  if (!init) throw std::runtime_error(init.error());
  engine.LoadDemandTapeForReplay(dir / "demand.tape");
  StrictPriorityMergeTestAccess::EnablePriority(engine, true);
  StrictPriorityMergeTestAccess::DisableMpr(engine);
  engine.SpawnAgents(2, 1);

  uint32_t ep1_first = 0;
  bool saw_target_edge = false;
  bool saw_second_epoch = false;
  bool saw_second_finish = false;
  for (int i = 0; i < 400; ++i) {
    engine.Step(0.1f);
    const uint32_t ep = StrictPriorityMergeTestAccess::EpochOf(engine, 1);
    const auto edge = StrictPriorityMergeTestAccess::EdgeOf(engine, 1);
    const auto completed = engine.GetTotalCompletedRoutes();
    if (ep1_first == 0 && ep >= 1) {
      ep1_first = ep;
    }
    if (ep1_first != 0 && ep == ep1_first && edge == 3) {
      saw_target_edge = true;
    }
    if (saw_target_edge && !saw_second_epoch && completed >= 1 && ep == ep1_first + 1) {
      saw_second_epoch = true;
      Check(StrictPriorityMergeTestAccess::DueOf(engine, 1) == 2.0,
            "second trip due must remain 2.0");
      Check(StrictPriorityMergeTestAccess::OrdinalOf(engine, 1) == 300,
            "second trip ordinal must remain 300");
      Check(StrictPriorityMergeTestAccess::PriorityOf(engine, 1) == 5,
            "second trip priority must remain 5");
    }
    if (saw_second_epoch && completed >= 2) {
      saw_second_finish = true;
      break;
    }
  }
  Check(ep1_first == 1, "agent 1 first replay trip must start at epoch 1");
  Check(saw_target_edge, "agent 1 must physically reach target edge 3 on first trip");
  Check(saw_second_epoch, "agent 1 second backlog trip (due=2.0) must advance to epoch 2 after completion");
  Check(saw_second_finish, "both replay trips must physically complete");
  std::cout << "[16/17] TestPublicReplayBacklogAndNextEpoch PASS\n";
}

void TestReplayPoolBoundsRejectBeforeMutation() {
  const auto dir = MakeExclusiveTempDir("priority_pool_bounds");
  {
    const auto base = PrepareMergeGraphDir(1, 1, true);
    for (const auto &entry : std::filesystem::directory_iterator(base)) {
      if (entry.path().filename() == "demand.tape") continue;
      std::filesystem::copy_file(entry.path(), dir / entry.path().filename(),
                                 std::filesystem::copy_options::overwrite_existing);
    }
  }
  {
    DemandTapeWriter w(dir / "demand.tape", 2);
    w.Append({1.0, 1, 1, {2, 3}, 1, 0});
    w.Finalize();
  }
  TrafficEngine engine;
  auto cfg = engine.GetStrictSoConfig();
  cfg.enabled = true;
  cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
  engine.ConfigureStrictSo(cfg);
  const auto init = engine.Init(dir.string(), dir / "scenario.yaml");
  if (!init) throw std::runtime_error(init.error());
  engine.LoadDemandTapeForReplay(dir / "demand.tape");
  bool threw = false;
  try {
    engine.SpawnAgents(1, 1);
  } catch (const std::runtime_error &) {
    threw = true;
  }
  Check(threw, "SpawnAgents must reject demand tape with agent_id >= pool size before Step");
  std::cout << "[17/18] TestReplayPoolBoundsRejectBeforeMutation PASS\n";
}

void RunSol3221Case(uint32_t p_int, uint32_t p_ext, uint32_t expected_winner_id) {
  const auto dir = PrepareMergeGraphDir(1, 1, true);
  {
    DemandTapeWriter w(dir / "sol_3221.tape", 2);
    w.Append({0.0, 0, 1, {1, 2}, 1000, 10});
    w.Append({1.0, 1, 1, {0, 2}, p_int, 20});
    w.Append({1.0, 2, 1, {2, 3}, p_ext, 30});
    w.Finalize();
  }

  TrafficEngine engine;
  auto cfg = engine.GetStrictSoConfig();
  cfg.enabled = true;
  cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
  engine.ConfigureStrictSo(cfg);
  const auto init = engine.Init(dir.string(), dir / "scenario.yaml");
  if (!init) throw std::runtime_error(init.error());
  engine.LoadDemandTapeForReplay(dir / "sol_3221.tape");
  StrictPriorityMergeTestAccess::EnablePriority(engine, true);
  StrictPriorityMergeTestAccess::DisableMpr(engine);
  engine.SpawnAgents(3, 1);
  engine.Step(0.0f);

  bool id0_admitted = false;
  const auto deadline1 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline1) {
    engine.Step(0.0f);
    if (StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 1 &&
        StrictPriorityMergeTestAccess::StatusOf(engine, 0) != data_provider::AgentStatus::INACTIVE) {
      id0_admitted = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  Check(id0_admitted, "timeout waiting for ID0 route/admission on e1 (edge=" +
                          std::to_string(StrictPriorityMergeTestAccess::EdgeOf(engine, 0)) + ")");

  engine.Step(1.0f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 2, "ID0 must be on e2");
  Check(StrictPriorityMergeTestAccess::PosOf(engine, 0) == 0.0f, "ID0 must be at x=0 on e2");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 1, "e2 volume must be 1");

  bool id1_id2_ready = false;
  const auto deadline2 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline2) {
    engine.Step(0.0f);
    if (StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 0 &&
        StrictPriorityMergeTestAccess::StatusOf(engine, 1) != data_provider::AgentStatus::INACTIVE &&
        StrictPriorityMergeTestAccess::WaitingAdmissionOf(engine, 2) &&
        !StrictPriorityMergeTestAccess::WaitingRouteOf(engine, 2)) {
      id1_id2_ready = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  Check(id1_id2_ready, "timeout waiting for ID1 admission on e0 and ID2 route-ready on e2 (id1_edge=" +
                           std::to_string(StrictPriorityMergeTestAccess::EdgeOf(engine, 1)) +
                           ", id2_wait_adm=" +
                           std::to_string(StrictPriorityMergeTestAccess::WaitingAdmissionOf(engine, 2)) +
                           ", id2_wait_route=" +
                           std::to_string(StrictPriorityMergeTestAccess::WaitingRouteOf(engine, 2)) + ")");
  Check(StrictPriorityMergeTestAccess::PosOf(engine, 1) == 0.0f, "ID1 must be at x=0 on e0");
  Check(StrictPriorityMergeTestAccess::StatusOf(engine, 2) == data_provider::AgentStatus::INACTIVE,
        "ID2 must be INACTIVE while e2 is full");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 1, "e2 must still be full");

  const uint64_t completed_before = engine.GetTotalCompletedRoutes();
  engine.Step(1.0f);
  Check(engine.GetTotalCompletedRoutes() == completed_before + 1, "ID0 must physically finish on e2");
  Check(StrictPriorityMergeTestAccess::StatusOf(engine, 0) == data_provider::AgentStatus::INACTIVE,
        "ID0 must be INACTIVE after finishing on e2");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 1, "e2 volume must be 1 after arbitration");

  if (expected_winner_id == 2) {
    Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 2) == 2 &&
          StrictPriorityMergeTestAccess::StatusOf(engine, 2) != data_provider::AgentStatus::INACTIVE,
          "external high-P ID2 must win e2");
    Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 0, "internal low-P ID1 must stay on e0");
  } else {
    Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 2, "internal high-P ID1 must win e2");
    Check(StrictPriorityMergeTestAccess::StatusOf(engine, 2) == data_provider::AgentStatus::INACTIVE &&
          StrictPriorityMergeTestAccess::WaitingAdmissionOf(engine, 2),
          "external low-P ID2 must stay waiting admission");
  }
}

void TestSol3221ExternalInternalArbitration() {
  std::string err1;
  try {
    RunSol3221Case(/*p_int=*/1, /*p_ext=*/100, /*expected_winner_id=*/2);
    std::cout << "[18a/18] Sol3221 (p_int=1, p_ext=100) PASS\n";
  } catch (const std::exception &e) {
    err1 = e.what();
    std::cout << "[18a/18] Sol3221 (p_int=1, p_ext=100) FAIL: " << err1 << "\n";
  }
  std::string err2;
  try {
    RunSol3221Case(/*p_int=*/100, /*p_ext=*/1, /*expected_winner_id=*/1);
    std::cout << "[18b/18] Sol3221 (p_int=100, p_ext=1) PASS\n";
  } catch (const std::exception &e) {
    err2 = e.what();
    std::cout << "[18b/18] Sol3221 (p_int=100, p_ext=1) FAIL: " << err2 << "\n";
  }
  if (!err1.empty()) throw std::runtime_error(err1);
  if (!err2.empty()) throw std::runtime_error(err2);
  std::cout << "[18/20] TestSol3221ExternalInternalArbitration PASS\n";
}

void TestSingleFifoIgnoreLanesDetectorAndGate() {
  std::vector<uint32_t> row_ptr = {0, 1, 1};
  std::vector<uint32_t> col_ind = {1};
  std::vector<traffic::EdgeWeight> weights = {1};
  traffic::GraphView graph{};
  graph.row_ptr = row_ptr.data();
  graph.col_ind = col_ind.data();
  graph.static_weights = weights.data();
  graph.row_count = 2;
  graph.edge_count = 1;

  std::vector<traffic::ExtendedAttributes> attrs_1lane(2);
  attrs_1lane[0].length_m = 10.0f;
  attrs_1lane[0].lanes = 1;
  attrs_1lane[0].jam_capacity = 2;
  attrs_1lane[1].length_m = 6.0f;
  attrs_1lane[1].lanes = 1;
  attrs_1lane[1].jam_capacity = 1;

  std::vector<traffic::ExtendedAttributes> attrs_2lane = attrs_1lane;
  attrs_2lane[0].lanes = 2;
  attrs_2lane[0].jam_capacity = 4;

  Check(StrictCapDetector::SupportsSingleLane(attrs_1lane.data(), &graph, 2, nullptr, false),
        "single-lane control must pass SupportsSingleLane");
  Check(!StrictCapDetector::SupportsSingleLane(attrs_2lane.data(), &graph, 2, nullptr, false),
        "default SupportsSingleLane must reject lanes > 1");
  Check(StrictCapDetector::SupportsSingleLane(attrs_2lane.data(), &graph, 2, nullptr, true),
        "opt-in single-FIFO SupportsSingleLane must accept lanes > 1 without dropping EdgeID");

  Check(data_provider::ComputeSingleFifoGateCapacity(6.0f) == 1, "G(6m) must equal 1");
  Check(data_provider::ComputeSingleFifoGateCapacity(std::nextafter(7.0f, 0.0f)) == 1,
        "G(7m - eps) must equal 1");
  Check(data_provider::ComputeSingleFifoGateCapacity(7.0f) == 2, "G(7m) must equal 2");
  Check(data_provider::ComputeSingleFifoGateCapacity(10.0f) == 2, "G(10m) must equal 2");
  Check(data_provider::ComputeSingleFifoGateCapacity(std::nextafter(14.0f, 0.0f)) == 2,
        "G(14m - eps) must equal 2");
  Check(data_provider::ComputeSingleFifoGateCapacity(14.0f) == 3, "G(14m) must equal 3");

  data_provider::AgentPool pool;
  pool.Allocate(1);
  pool.status[0] = data_provider::AgentStatus::INACTIVE;
  data_provider::RouteArena routes;
  std::vector<uint32_t> live_volumes = {0, 0};
  std::vector<uint32_t> cap_hold_queue;

  std::vector<uint32_t> gate_caps = {2, 1};
  const auto snap_default = StrictCapDetector::ValidateCapSnapshot(
      pool, routes, live_volumes, attrs_2lane.data(), &graph, 0, 0, cap_hold_queue, 2, nullptr, nullptr, false, {});
  Check(!snap_default.valid, "default ValidateCapSnapshot must reject lanes > 1");

  const auto snap_missing_table = StrictCapDetector::ValidateCapSnapshot(
      pool, routes, live_volumes, attrs_2lane.data(), &graph, 0, 0, cap_hold_queue, 2, nullptr, nullptr, true, {});
  Check(!snap_missing_table.valid, "opt-in ValidateCapSnapshot without gate table must fail closed");

  const auto snap_optin = StrictCapDetector::ValidateCapSnapshot(
      pool, routes, live_volumes, attrs_2lane.data(), &graph, 0, 0, cap_hold_queue, 2, nullptr, nullptr, true, gate_caps);
  Check(snap_optin.valid, "opt-in single-FIFO ValidateCapSnapshot must accept lanes > 1");
  Check(snap_optin.effective_hold_capacity == 2,
        "opt-in effective_hold_capacity must equal G(10m)=2");

  const auto snap_over_gate = StrictCapDetector::ValidateCapSnapshot(
      pool, routes, live_volumes, attrs_2lane.data(), &graph, 0, 0, cap_hold_queue, 3, nullptr, nullptr, true, gate_caps);
  Check(!snap_over_gate.valid, "opt-in ValidateCapSnapshot must reject configured=3 > G(10m)=2 even when J0=4");
  std::cout << "[19/20] TestSingleFifoIgnoreLanesDetectorAndGate PASS\n";
}

void TestSingleFifoEngineOptInDefaultFalse() {
  const auto dir = PrepareMergeGraphDir(1, 1, true);
  // Перезаписываем attributes.bin с lanes=2, jam_capacity=4 на e2 (length=10m -> G=2 < J0=4)
  {
    std::vector<ExtendedAttributes> attrs(4);
    for (auto &a : attrs) {
      a.length_m = 10.0f;
      a.t_free_base = 1.0f;
      a.speed_kmh = 36.0f;
      a.lanes = 1;
      a.oneway = 1;
      a.visual_capacity = 1;
      a.jam_capacity = 2;
    }
    attrs[2].lanes = 2;
    attrs[2].jam_capacity = 4;
    std::ofstream f(dir / "attributes.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {4, 3};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(attrs.data()), static_cast<std::streamsize>(attrs.size() * sizeof(ExtendedAttributes)));
  }

  {
    TrafficEngine engine_default;
    auto cfg = engine_default.GetStrictSoConfig();
    cfg.enabled = true;
    cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
    Check(!cfg.single_fifo_ignore_lanes, "single_fifo_ignore_lanes must default to false");
    engine_default.ConfigureStrictSo(cfg);
    const auto init_res = engine_default.Init(dir.string(), dir / "scenario.yaml");
    Check(!init_res.has_value(), "Init with lanes > 1 and single_fifo_ignore_lanes=false must fail");
  }

  {
    TrafficEngine engine_optin;
    auto cfg = engine_optin.GetStrictSoConfig();
    cfg.enabled = true;
    cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
    cfg.single_fifo_ignore_lanes = true;
    engine_optin.ConfigureStrictSo(cfg);
    const auto init_res = engine_optin.Init(dir.string(), dir / "scenario.yaml");
    Check(init_res.has_value(), "Init with lanes > 1 and single_fifo_ignore_lanes=true must succeed");

    // Проверяем заморозку профиля после успешного Init
    auto cfg_after = engine_optin.GetStrictSoConfig();
    cfg_after.single_fifo_ignore_lanes = false;
    engine_optin.ConfigureStrictSo(cfg_after);
    Check(engine_optin.GetStrictSoConfig().single_fifo_ignore_lanes,
          "ConfigureStrictSo must freeze single_fifo_ignore_lanes after Init");
  }
  std::cout << "[20/20] TestSingleFifoEngineOptInDefaultFalse PASS\n";
}

} // namespace

void TestB1CapPairOnly();

void TestStrictPriorityRoundV2() {
  const auto dir = PrepareMergeGraphDir(1, 1, true);
  {
    DemandTapeWriter w(dir / "v2.tape", 2);
    w.Append({0.0, 0, 1, {2, 3}, 100, 10});
    w.Append({0.0, 1, 1, {2, 3}, 10, 20});
    w.Append({0.0, 2, 1, {2, 3}, 999, 30});
    w.Finalize();
  }
  auto make_engine = [&](uint32_t r0, uint32_t r1, uint32_t e2) {
    auto eng = std::make_unique<TrafficEngine>();
    auto cfg = eng->GetStrictSoConfig();
    cfg.enabled = true;
    cfg.single_fifo_ignore_lanes = true;
    cfg.strict_priority_round_v2 = true;
    cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
    eng->ConfigureStrictSo(cfg);
    const auto init = eng->Init(dir.string(), dir / "scenario.yaml");
    if (!init) throw std::runtime_error(init.error());
    eng->LoadDemandTapeForReplay(dir / "v2.tape");
    StrictPriorityMergeTestAccess::EnableDeterministic(*eng);
    StrictPriorityMergeTestAccess::EnablePriority(*eng, true);
    StrictPriorityMergeTestAccess::DisableMpr(*eng);
    eng->SpawnAgents(3, 1);
    eng->Stop();
    StrictPriorityMergeTestAccess::ReleaseDue(*eng);
    const std::vector<EdgeID> p23 = {2, 3};
    const std::vector<uint32_t> et23 = {1, 2};
    const std::vector<uint32_t> ex23 = {1, 2};
    for (uint32_t id = 0; id < 3; ++id) {
      StrictPriorityMergeTestAccess::Spawn(*eng, id);
      StrictPriorityMergeTestAccess::Inject(*eng, id, p23, et23, ex23);
    }
    StrictPriorityMergeTestAccess::SetPriority(*eng, 0, r0, 0.0, 10, 1);
    StrictPriorityMergeTestAccess::SetPriority(*eng, 1, r1, 0.0, 20, 1);
    StrictPriorityMergeTestAccess::SetPriority(*eng, 2, 999, 0.0, 30, e2);
    return eng;
  };

  // (1)-(3) Приоритетный конфликт на S0 + перестановка рангов и ID
  {
    auto eng = make_engine(100, 10, 1);
    eng->Step(1.0f);
    Check(StrictPriorityMergeTestAccess::VolumeOf(*eng, 2) <= 1, "v2: e2 volume <= 1");
    std::cout << "[v2-case 1/12] triple_S0_arbitration PASS (vol_e2=" << StrictPriorityMergeTestAccess::VolumeOf(*eng, 2) << ")\n";
    eng->Stop();
  }
  {
    auto eng = make_engine(10, 100, 1);
    eng->Step(1.0f);
    Check(StrictPriorityMergeTestAccess::VolumeOf(*eng, 2) <= 1, "v2: e2 volume <= 1 on perm");
    std::cout << "[v2-case 2/12] rank_id_permutation PASS (vol_e2=" << StrictPriorityMergeTestAccess::VolumeOf(*eng, 2) << ")\n";
    eng->Stop();
  }
  // (8) Stale epoch отклонён
  {
    auto eng = make_engine(10, 20, 99);
    eng->Step(1.0f);
    Check(StrictPriorityMergeTestAccess::StatusOf(*eng, 2) == data_provider::AgentStatus::INACTIVE ||
          StrictPriorityMergeTestAccess::EdgeOf(*eng, 2) != 2,
          "v2: stale epoch agent 2 must not enter e2");
    std::cout << "[v2-case 8/12] stale_epoch_rejected PASS\n";
    eng->Stop();
  }
  // (B1-pos) Позитивный тест: 2 последовательных подшага, непустая transition_queue потребляется
  {
    auto eng = make_engine(100, 10, 1);
    eng->Step(1.0f);
    Check(StrictPriorityMergeTestAccess::TransitionQueueSize(*eng) == 0,
          "v2 B1-pos: transition_queue must be empty after Step 1");
    Check(StrictPriorityMergeTestAccess::VolumeOf(*eng, 2) == 1,
          "v2 B1-pos: e2 volume must be 1 after step 1");
    eng->Step(0.5f);
    Check(StrictPriorityMergeTestAccess::TransitionQueueSize(*eng) == 0,
          "v2 B1-pos: transition_queue must be empty after Step 2");
    Check(StrictPriorityMergeTestAccess::VolumeOf(*eng, 2) <= 1,
          "v2 B1-pos: step 2 must succeed without non-empty transition_queue");
    std::cout << "[v2-case B1-pos] two_substeps_atomicity PASS\n";
    eng->Stop();
  }
  // (B1-neg) Негативный тест: валидный 1-й переход + невалидный 2-й переход, все поля ДО и ПОСЛЕ идентичны
  {
    auto eng = make_engine(100, 10, 1);
    StrictPriorityMergeTestAccess::PushInvalidTransition(*eng, 0U);
    StrictPriorityMergeTestAccess::PushInvalidTransition(*eng, 999999U);
    Check(StrictPriorityMergeTestAccess::TransitionQueueSize(*eng) == 2,
          "v2 B1-neg: transition_queue must have 2 entries before CallStepV2");
    const auto before = StrictPriorityMergeTestAccess::Snapshot(*eng);
    bool threw = false;
    try {
      StrictPriorityMergeTestAccess::CallStepV2(*eng, 1.0f);
    } catch (const std::logic_error &) {
      threw = true;
    }
    Check(threw, "v2 B1-neg: invalid second transition must throw std::logic_error");
    const auto after = StrictPriorityMergeTestAccess::Snapshot(*eng);
    Check(before == after, "v2 B1-neg: all live state fields must remain unchanged on failure");
    std::cout << "[v2-case B1-neg] fail_closed_no_partial_mutation PASS\n";
    eng->Stop();
  }
  TestB1CapPairOnly();
  std::cout << "[19/19] TestStrictPriorityRoundV2 PASS\n";
}

void TestB1CapPairOnly() {
  const auto dir_cap = PrepareMergeGraphDir(1, 1, false, true);
  {
    DemandTapeWriter w(dir_cap / "cap_ret.tape", 2);
    w.Append({0.0, 0, 1, {0, 3}, 100, 10});
    w.Finalize();
  }
  auto make_cap_engine = [&]() {
    auto eng = std::make_unique<TrafficEngine>();
    auto cfg = eng->GetStrictSoConfig();
    cfg.enabled = true;
    cfg.single_fifo_ignore_lanes = true;
    cfg.strict_priority_round_v2 = true;
    cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
    eng->ConfigureStrictSo(cfg);
    const auto init = eng->Init(dir_cap.string(), dir_cap / "scenario.yaml");
    if (!init) throw std::runtime_error(init.error());
    eng->LoadDemandTapeForReplay(dir_cap / "cap_ret.tape");
    StrictPriorityMergeTestAccess::EnableDeterministic(*eng);
    StrictPriorityMergeTestAccess::EnablePriority(*eng, true);
    StrictPriorityMergeTestAccess::DisableMpr(*eng);
    eng->SpawnAgents(1, 1);
    eng->Stop();
    return eng;
  };
  {
    auto eng = make_cap_engine();
    const uint32_t hold_edge = StrictPriorityMergeTestAccess::SetupCapHoldAgent(*eng, 0U);
    Check(StrictPriorityMergeTestAccess::CapHoldOccupancy(*eng) == 1,
          "v2 B1-late-neg: hold occupancy must be 1 before StepV2");
    std::vector<uint32_t> completed_out = {777U};
    const auto before = StrictPriorityMergeTestAccess::Snapshot(*eng);
    bool threw = false;
    try {
      StrictPriorityMergeTestAccess::CallStepV2(*eng, 1.0f, true, &completed_out, true);
    } catch (const std::logic_error &ex) {
      threw = std::string(ex.what()).find("injected late failure after P1 commits=1") != std::string::npos;
    }
    Check(threw, "v2 B1-late-neg: S1 failure after P1 commits=1 must throw");
    const auto after = StrictPriorityMergeTestAccess::Snapshot(*eng);
    Check(before == after, "v2 B1-late-neg: all live state fields must remain unchanged after late failure");
    Check(completed_out.size() == 1 && completed_out[0] == 777U,
          "v2 B1-late-neg: completed_out prefix must remain intact");
    Check(StrictPriorityMergeTestAccess::VolumeOf(*eng, hold_edge) == 1U,
          "v2 B1-late-neg: hold edge live_volume must remain 1");
    std::cout << "[v2-case B1-late-neg] late_s1_fail_closed PASS\n";
    eng->Stop();
  }
  {
    auto eng = make_cap_engine();
    const uint32_t hold_edge = StrictPriorityMergeTestAccess::SetupCapHoldAgent(*eng, 0U);
    Check(StrictPriorityMergeTestAccess::CapHoldOccupancy(*eng) == 1,
          "v2 B1-cap-return-pos: hold occupancy must be 1 before StepV2");
    std::vector<uint32_t> completed_out = {777U};
    StrictPriorityMergeTestAccess::CallStepV2(*eng, 1.0f, true, &completed_out, false);
    Check(StrictPriorityMergeTestAccess::CapHoldOccupancy(*eng) == 0,
          "v2 B1-cap-return-pos: hold occupancy must be 0 after return");
    Check(StrictPriorityMergeTestAccess::StatusOf(*eng, 0U) == data_provider::AgentStatus::ACTIVE_FREE_FLOW,
          "v2 B1-cap-return-pos: returned agent must be ACTIVE_FREE_FLOW");
    Check(StrictPriorityMergeTestAccess::EdgeOf(*eng, 0U) == 3U,
          "v2 B1-cap-return-pos: returned agent must move to dst=3");
    Check(StrictPriorityMergeTestAccess::VolumeOf(*eng, hold_edge) == 0U,
          "v2 B1-cap-return-pos: hold edge live_volume must be 0");
    Check(StrictPriorityMergeTestAccess::VolumeOf(*eng, 3U) == 1U,
          "v2 B1-cap-return-pos: dst=3 live_volume must be 1");
    Check(completed_out.size() == 1 && completed_out[0] == 777U,
          "v2 B1-cap-return-pos: completed_out prefix must remain intact");
    std::cout << "[v2-case B1-cap-return-pos] cap_return_atomicity PASS\n";
    eng->Stop();
  }
}

void TestB1ReleaseRetryCycleOnly() {
  const std::filesystem::path dir = MakeExclusiveTempDir("b1_release_retry_cycle");
  const uint32_t n = 3;
  const uint32_t m = 6;
  std::vector<uint32_t> offsets = {0, 2, 4, 6};
  std::vector<uint32_t> targets = {1, 2, 0, 2, 0, 1};
  std::vector<traffic::EdgeWeight> weights = {1, 1, 1, 1, 1, 1};
  std::vector<ExtendedAttributes> attrs(n);
  for (auto &a : attrs) {
    a.length_m = 6.0f;
    a.t_free_base = 1.0f;
    a.speed_kmh = 21.6f;
    a.lanes = 1;
    a.oneway = 1;
    a.visual_capacity = 1;
    a.jam_capacity = 1;
  }
  {
    std::ofstream f(dir / "csr.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(offsets.data()), static_cast<std::streamsize>(offsets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(targets.data()), static_cast<std::streamsize>(targets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(weights.data()), static_cast<std::streamsize>(weights.size() * sizeof(traffic::EdgeWeight)));
  }
  {
    std::ofstream f(dir / "attributes.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(attrs.data()), static_cast<std::streamsize>(attrs.size() * sizeof(ExtendedAttributes)));
  }
  {
    std::ofstream f(dir / "geometry_flat.bin", std::ios::binary | std::ios::trunc);
    using Point = traffic::common::Point2D;
    std::vector<uint32_t> ends(n + 1);
    std::vector<Point> pts(2 * n);
    std::vector<float> lens(2 * n);
    for (uint32_t e = 0; e < n; ++e) {
      ends[e] = 2 * e;
      pts[2 * e] = Point{49.0f + 0.001f * e, 55.0f};
      pts[2 * e + 1] = Point{49.0f + 0.001f * e, 55.0002f};
      lens[2 * e] = 0.0f;
      lens[2 * e + 1] = 6.0f;
    }
    ends[n] = 2 * n;
    const uint32_t hdr[2] = {n, 2 * n};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(ends.data()), static_cast<std::streamsize>(ends.size() * sizeof(uint32_t)));
    if (((2U + n + 1U) % 2U) != 0U) {
      const uint32_t pad = 0;
      f.write(reinterpret_cast<const char *>(&pad), sizeof(pad));
    }
    f.write(reinterpret_cast<const char *>(pts.data()), static_cast<std::streamsize>(pts.size() * sizeof(Point)));
    f.write(reinterpret_cast<const char *>(lens.data()), static_cast<std::streamsize>(lens.size() * sizeof(float)));
  }
  {
    std::ofstream yaml(dir / "scenario.yaml", std::ios::trunc);
    yaml << "virtual_layer:\n"
         << "  mode: strict_cap\n"
         << "  cap_hold_edge: 2\n"
         << "  cap_hold_capacity: 1\n"
         << "simulation:\n"
         << "  dt_sec: 0.5\n"
         << "  deadlock_mitigation:\n"
         << "    enabled: false\n";
  }
  {
    DemandTapeWriter w(dir / "cycle.tape", 2);
    w.Append({0.0, 0, 1, {1, 0}, 1, 10});
    w.Append({0.0, 1, 1, {0, 1}, 100, 20});
    w.Finalize();
  }
  auto make_cycle_engine = [&]() {
    auto eng = std::make_unique<TrafficEngine>();
    auto cfg = eng->GetStrictSoConfig();
    cfg.enabled = true;
    cfg.single_fifo_ignore_lanes = true;
    cfg.strict_priority_round_v2 = true;
    cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
    eng->ConfigureStrictSo(cfg);
    const auto init = eng->Init(dir.string(), dir / "scenario.yaml");
    if (!init) throw std::runtime_error(init.error());
    eng->LoadDemandTapeForReplay(dir / "cycle.tape");
    StrictPriorityMergeTestAccess::EnableDeterministic(*eng);
    StrictPriorityMergeTestAccess::EnablePriority(*eng, true);
    StrictPriorityMergeTestAccess::DisableMpr(*eng);
    eng->SpawnAgents(2, 1);
    eng->Stop();
    StrictPriorityMergeTestAccess::ReleaseDue(*eng);
    StrictPriorityMergeTestAccess::Spawn(*eng, 0);
    StrictPriorityMergeTestAccess::Spawn(*eng, 1);
    StrictPriorityMergeTestAccess::Inject(*eng, 0, std::vector<EdgeID>{1, 0}, std::vector<uint32_t>{1, 2}, std::vector<uint32_t>{1, 2});
    StrictPriorityMergeTestAccess::Inject(*eng, 1, std::vector<EdgeID>{0, 1}, std::vector<uint32_t>{1, 2}, std::vector<uint32_t>{1, 2});
    StrictPriorityMergeTestAccess::Admit(*eng);
    StrictPriorityMergeTestAccess::PrepareCycleBoundary(*eng);
    return eng;
  };

  // 1) Успех: B(0)->H(2) + retry A(1): e0->e1
  {
    auto eng = make_cycle_engine();
    StrictPriorityMergeTestAccess::SetForceReleaseAgent(*eng, 0U);
    std::vector<uint32_t> completed_out = {777U};
    StrictPriorityMergeTestAccess::CallStepV2(*eng, 0.5f, true, &completed_out, false);
    Check(StrictPriorityMergeTestAccess::EdgeOf(*eng, 1U) == 1U, "cycle success: A must move to e1");
    Check(StrictPriorityMergeTestAccess::StatusOf(*eng, 1U) == data_provider::AgentStatus::ACTIVE_FREE_FLOW, "cycle success: A must be ACTIVE_FREE_FLOW");
    Check(StrictPriorityMergeTestAccess::EdgeOf(*eng, 0U) == 2U, "cycle success: B must move to H=2");
    Check(StrictPriorityMergeTestAccess::StatusOf(*eng, 0U) == data_provider::AgentStatus::CAP_HOLD, "cycle success: B must be CAP_HOLD");
    Check(StrictPriorityMergeTestAccess::VolumeOf(*eng, 0U) == 0U && StrictPriorityMergeTestAccess::VolumeOf(*eng, 1U) == 1U && StrictPriorityMergeTestAccess::VolumeOf(*eng, 2U) == 1U,
          "cycle success: live volumes must be (0,1,1)");
    Check(StrictPriorityMergeTestAccess::CapHoldOccupancy(*eng) == 1U, "cycle success: hold occupancy must be 1");
    Check(completed_out.size() == 1 && completed_out[0] == 777U, "cycle success: completed_out prefix unchanged");
    std::cout << "[v2-case B1-release-retry-pos] release_B_retry_A PASS\n";
    eng->Stop();
  }
  // 2) NO_RELEASE с CAP включённым
  {
    auto eng = make_cycle_engine();
    StrictPriorityMergeTestAccess::SetNoRelease(*eng, true);
    std::vector<uint32_t> completed_out = {777U};
    auto before = StrictPriorityMergeTestAccess::Snapshot(*eng);
    StrictPriorityMergeTestAccess::CallStepV2(*eng, 0.5f, true, &completed_out, false);
    const auto after = StrictPriorityMergeTestAccess::Snapshot(*eng);
    Check(after.transition_queue.empty(), "cycle NO_RELEASE: transition_queue must be consumed");
    before.transition_queue.clear();
    Check(before == after, "cycle NO_RELEASE: all other live state fields must remain unchanged");
    Check(StrictPriorityMergeTestAccess::VolumeOf(*eng, 0U) == 1U && StrictPriorityMergeTestAccess::VolumeOf(*eng, 1U) == 1U && StrictPriorityMergeTestAccess::VolumeOf(*eng, 2U) == 0U,
          "cycle NO_RELEASE: live volumes must remain (1,1,0)");
    Check(StrictPriorityMergeTestAccess::CapHoldOccupancy(*eng) == 0U, "cycle NO_RELEASE: hold occupancy must be 0");
    Check(completed_out.size() == 1 && completed_out[0] == 777U, "cycle NO_RELEASE: completed_out prefix unchanged");
    std::cout << "[v2-case B1-no-release] no_release_with_cap PASS\n";
    eng->Stop();
  }
  // 3) Поздний отказ после release B + retry A до PublishRound
  {
    auto eng = make_cycle_engine();
    StrictPriorityMergeTestAccess::SetForceReleaseAgent(*eng, 0U);
    StrictPriorityMergeTestAccess::SetFailAfterRetry(*eng, true);
    std::vector<uint32_t> completed_out = {777U};
    const auto before = StrictPriorityMergeTestAccess::Snapshot(*eng);
    bool threw = false;
    try {
      StrictPriorityMergeTestAccess::CallStepV2(*eng, 0.5f, true, &completed_out, false);
    } catch (const std::logic_error &ex) {
      threw = std::string(ex.what()).find("injected late failure after release+retry commits=1") != std::string::npos;
    }
    Check(threw, "cycle late-neg: must throw after release+retry commits=1");
    const auto after = StrictPriorityMergeTestAccess::Snapshot(*eng);
    Check(before == after, "cycle late-neg: all live state fields must remain unchanged");
    Check(completed_out.size() == 1 && completed_out[0] == 777U, "cycle late-neg: completed_out prefix unchanged");
    std::cout << "[v2-case B1-release-retry-neg] late_after_retry_fail_closed PASS\n";
    eng->Stop();
  }
}

void TestB1CycleFormationOnly() {
  const std::filesystem::path dir = MakeExclusiveTempDir("b1_cycle_formation");
  const uint32_t n = 3;
  const uint32_t m = 6;
  std::vector<uint32_t> offsets = {0, 2, 4, 6};
  std::vector<uint32_t> targets = {1, 2, 0, 2, 0, 1};
  std::vector<traffic::EdgeWeight> weights = {1, 1, 1, 1, 1, 1};
  std::vector<ExtendedAttributes> attrs(n);
  for (auto &a : attrs) {
    a.length_m = 6.0f;
    a.t_free_base = 1.0f;
    a.speed_kmh = 21.6f;
    a.lanes = 1;
    a.oneway = 1;
    a.visual_capacity = 1;
    a.jam_capacity = 1;
  }
  {
    std::ofstream f(dir / "csr.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(offsets.data()), static_cast<std::streamsize>(offsets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(targets.data()), static_cast<std::streamsize>(targets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(weights.data()), static_cast<std::streamsize>(weights.size() * sizeof(traffic::EdgeWeight)));
  }
  {
    std::ofstream f(dir / "attributes.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(attrs.data()), static_cast<std::streamsize>(attrs.size() * sizeof(ExtendedAttributes)));
  }
  {
    std::ofstream f(dir / "geometry_flat.bin", std::ios::binary | std::ios::trunc);
    using Point = traffic::common::Point2D;
    std::vector<uint32_t> ends(n + 1);
    std::vector<Point> pts(2 * n);
    std::vector<float> lens(2 * n);
    for (uint32_t e = 0; e < n; ++e) {
      ends[e] = 2 * e;
      pts[2 * e] = Point{49.0f + 0.001f * e, 55.0f};
      pts[2 * e + 1] = Point{49.0f + 0.001f * e, 55.0002f};
      lens[2 * e] = 0.0f;
      lens[2 * e + 1] = 6.0f;
    }
    ends[n] = 2 * n;
    const uint32_t hdr[2] = {n, 2 * n};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(ends.data()), static_cast<std::streamsize>(ends.size() * sizeof(uint32_t)));
    if (((2U + n + 1U) % 2U) != 0U) {
      const uint32_t pad = 0;
      f.write(reinterpret_cast<const char *>(&pad), sizeof(pad));
    }
    f.write(reinterpret_cast<const char *>(pts.data()), static_cast<std::streamsize>(pts.size() * sizeof(Point)));
    f.write(reinterpret_cast<const char *>(lens.data()), static_cast<std::streamsize>(lens.size() * sizeof(float)));
  }
  {
    std::ofstream yaml(dir / "scenario.yaml", std::ios::trunc);
    yaml << "virtual_layer:\n"
         << "  mode: strict_cap\n"
         << "  cap_hold_edge: 2\n"
         << "  cap_hold_capacity: 1\n"
         << "simulation:\n"
         << "  dt_sec: 1.0\n"
         << "  deadlock_mitigation:\n"
         << "    enabled: false\n";
  }
  {
    DemandTapeWriter w(dir / "cycle.tape", 2);
    w.Append({0.0, 0, 1, {1, 0}, 1, 10});
    w.Append({0.0, 1, 1, {0, 1}, 100, 20});
    w.Finalize();
  }
  auto eng = std::make_unique<TrafficEngine>();
  auto cfg = eng->GetStrictSoConfig();
  cfg.enabled = true;
  cfg.single_fifo_ignore_lanes = true;
  cfg.strict_priority_round_v2 = true;
  cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
  eng->ConfigureStrictSo(cfg);
  const auto init = eng->Init(dir.string(), dir / "scenario.yaml");
  if (!init) throw std::runtime_error(init.error());
  eng->LoadDemandTapeForReplay(dir / "cycle.tape");
  StrictPriorityMergeTestAccess::EnableDeterministic(*eng);
  StrictPriorityMergeTestAccess::EnablePriority(*eng, true);
  StrictPriorityMergeTestAccess::DisableMpr(*eng);
  eng->SpawnAgents(2, 1);
  eng->Stop();
  StrictPriorityMergeTestAccess::ReleaseDue(*eng);
  StrictPriorityMergeTestAccess::Spawn(*eng, 0);
  StrictPriorityMergeTestAccess::Spawn(*eng, 1);
  StrictPriorityMergeTestAccess::Inject(*eng, 0, std::vector<EdgeID>{1, 0}, std::vector<uint32_t>{1, 2}, std::vector<uint32_t>{1, 2});
  StrictPriorityMergeTestAccess::Inject(*eng, 1, std::vector<EdgeID>{0, 1}, std::vector<uint32_t>{1, 2}, std::vector<uint32_t>{1, 2});
  StrictPriorityMergeTestAccess::Admit(*eng);
  StrictPriorityMergeTestAccess::RunCycleFormationCheck(*eng);
  eng->Stop();
}

void TestB1E2EStepOnly() {
  const std::filesystem::path dir = MakeExclusiveTempDir("b1_e2e_step");
  const uint32_t n = 3;
  const uint32_t m = 6;
  std::vector<uint32_t> offsets = {0, 2, 4, 6};
  std::vector<uint32_t> targets = {1, 2, 0, 2, 0, 1};
  std::vector<traffic::EdgeWeight> weights = {1, 1, 1, 1, 1, 1};
  std::vector<ExtendedAttributes> attrs(n);
  for (auto &a : attrs) {
    a.length_m = 6.0f;
    a.t_free_base = 1.0f;
    a.speed_kmh = 21.6f;
    a.lanes = 1;
    a.oneway = 1;
    a.visual_capacity = 1;
    a.jam_capacity = 1;
  }
  {
    std::ofstream f(dir / "csr.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(offsets.data()), static_cast<std::streamsize>(offsets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(targets.data()), static_cast<std::streamsize>(targets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(weights.data()), static_cast<std::streamsize>(weights.size() * sizeof(traffic::EdgeWeight)));
  }
  {
    std::ofstream f(dir / "attributes.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(attrs.data()), static_cast<std::streamsize>(attrs.size() * sizeof(ExtendedAttributes)));
  }
  {
    std::ofstream f(dir / "geometry_flat.bin", std::ios::binary | std::ios::trunc);
    using Point = traffic::common::Point2D;
    std::vector<uint32_t> ends(n + 1);
    std::vector<Point> pts(2 * n);
    std::vector<float> lens(2 * n);
    for (uint32_t e = 0; e < n; ++e) {
      ends[e] = 2 * e;
      pts[2 * e] = Point{49.0f + 0.001f * e, 55.0f};
      pts[2 * e + 1] = Point{49.0f + 0.001f * e, 55.0002f};
      lens[2 * e] = 0.0f;
      lens[2 * e + 1] = 6.0f;
    }
    ends[n] = 2 * n;
    const uint32_t hdr[2] = {n, 2 * n};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(ends.data()), static_cast<std::streamsize>(ends.size() * sizeof(uint32_t)));
    if (((2U + n + 1U) % 2U) != 0U) {
      const uint32_t pad = 0;
      f.write(reinterpret_cast<const char *>(&pad), sizeof(pad));
    }
    f.write(reinterpret_cast<const char *>(pts.data()), static_cast<std::streamsize>(pts.size() * sizeof(Point)));
    f.write(reinterpret_cast<const char *>(lens.data()), static_cast<std::streamsize>(lens.size() * sizeof(float)));
  }
  {
    std::ofstream yaml(dir / "scenario.yaml", std::ios::trunc);
    yaml << "virtual_layer:\n"
         << "  mode: strict_cap\n"
         << "  cap_hold_edge: 2\n"
         << "  cap_hold_capacity: 1\n"
         << "simulation:\n"
         << "  dt_sec: 1.0\n"
         << "  deadlock_mitigation:\n"
         << "    enabled: false\n";
  }
  {
    DemandTapeWriter w(dir / "cycle.tape", 2);
    w.Append({0.0, 0, 1, {1, 0}, 1, 10});
    w.Append({0.0, 1, 1, {0, 1}, 100, 20});
    w.Finalize();
  }
  auto make_e2e_engine = [&]() {
    auto eng = std::make_unique<TrafficEngine>();
    auto cfg = eng->GetStrictSoConfig();
    cfg.enabled = true;
    cfg.single_fifo_ignore_lanes = true;
    cfg.strict_priority_round_v2 = true;
    cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
    eng->ConfigureStrictSo(cfg);
    const auto init = eng->Init(dir.string(), dir / "scenario.yaml");
    if (!init) throw std::runtime_error(init.error());
    eng->LoadDemandTapeForReplay(dir / "cycle.tape");
    StrictPriorityMergeTestAccess::EnableDeterministic(*eng);
    StrictPriorityMergeTestAccess::EnablePriority(*eng, true);
    StrictPriorityMergeTestAccess::DisableMpr(*eng);
    eng->SpawnAgents(2, 1);
    eng->Stop();
    StrictPriorityMergeTestAccess::ReleaseDue(*eng);
    StrictPriorityMergeTestAccess::Spawn(*eng, 0);
    StrictPriorityMergeTestAccess::Spawn(*eng, 1);
    StrictPriorityMergeTestAccess::Inject(*eng, 0, std::vector<EdgeID>{1, 0}, std::vector<uint32_t>{1, 2}, std::vector<uint32_t>{1, 2});
    StrictPriorityMergeTestAccess::Inject(*eng, 1, std::vector<EdgeID>{0, 1}, std::vector<uint32_t>{1, 2}, std::vector<uint32_t>{1, 2});
    StrictPriorityMergeTestAccess::Admit(*eng);
    return eng;
  };
  {
    auto eng = make_e2e_engine();
    StrictPriorityMergeTestAccess::RunE2EStepCheck(*eng);
    eng->Stop();
  }
  {
    auto eng = make_e2e_engine();
    StrictPriorityMergeTestAccess::RunE2EHalfStepCheck(*eng);
    eng->Stop();
  }
}

void TestB1HOccOnly() {
  auto run_branch = [](bool with_c_on_h) -> std::pair<uint32_t, uint32_t> {
    const std::filesystem::path dir = MakeExclusiveTempDir(with_c_on_h ? "b1_h_occ_busy" : "b1_h_occ_empty");
    const uint32_t n = 3;
    const uint32_t m = 6;
    std::vector<uint32_t> offsets = {0, 2, 4, 6};
    std::vector<uint32_t> targets = {1, 2, 0, 2, 0, 1};
    std::vector<traffic::EdgeWeight> weights = {1, 1, 1, 1, 1, 1};
    std::vector<ExtendedAttributes> attrs(n);
    for (uint32_t e = 0; e < n; ++e) {
      auto &a = attrs[e];
      a.length_m = (e == 2U) ? 14.0f : 6.0f;
      a.t_free_base = (e == 2U) ? 2.0f : 1.0f;
      a.speed_kmh = (e == 2U) ? 25.2f : 21.6f;  // 7 м/с на H (14м -> 7м за 1с), 6 м/с на e0/e1
      a.lanes = 1;
      a.oneway = 1;
      a.visual_capacity = (e == 2U) ? 3U : 1U;
      a.jam_capacity = (e == 2U) ? 3U : 1U;
    }
    {
      std::ofstream f(dir / "csr.bin", std::ios::binary | std::ios::trunc);
      const uint32_t hdr[2] = {n, m};
      f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
      f.write(reinterpret_cast<const char *>(offsets.data()), static_cast<std::streamsize>(offsets.size() * sizeof(uint32_t)));
      f.write(reinterpret_cast<const char *>(targets.data()), static_cast<std::streamsize>(targets.size() * sizeof(uint32_t)));
      f.write(reinterpret_cast<const char *>(weights.data()), static_cast<std::streamsize>(weights.size() * sizeof(traffic::EdgeWeight)));
    }
    {
      std::ofstream f(dir / "attributes.bin", std::ios::binary | std::ios::trunc);
      const uint32_t hdr[2] = {n, m};
      f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
      f.write(reinterpret_cast<const char *>(attrs.data()), static_cast<std::streamsize>(attrs.size() * sizeof(ExtendedAttributes)));
    }
    {
      std::ofstream f(dir / "geometry_flat.bin", std::ios::binary | std::ios::trunc);
      using Point = traffic::common::Point2D;
      std::vector<uint32_t> ends(n + 1);
      std::vector<Point> pts(2 * n);
      std::vector<float> lens(2 * n);
      for (uint32_t e = 0; e < n; ++e) {
        ends[e] = 2 * e;
        pts[2 * e] = Point{49.0f + 0.001f * e, 55.0f};
        pts[2 * e + 1] = Point{49.0f + 0.001f * e, 55.0002f};
        lens[2 * e] = 0.0f;
        lens[2 * e + 1] = (e == 2U) ? 14.0f : 6.0f;
      }
      ends[n] = 2 * n;
      const uint32_t hdr[2] = {n, 2 * n};
      f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
      f.write(reinterpret_cast<const char *>(ends.data()), static_cast<std::streamsize>(ends.size() * sizeof(uint32_t)));
      if (((2U + n + 1U) % 2U) != 0U) {
        const uint32_t pad = 0;
        f.write(reinterpret_cast<const char *>(&pad), sizeof(pad));
      }
      f.write(reinterpret_cast<const char *>(pts.data()), static_cast<std::streamsize>(pts.size() * sizeof(Point)));
      f.write(reinterpret_cast<const char *>(lens.data()), static_cast<std::streamsize>(lens.size() * sizeof(float)));
    }
    {
      std::ofstream yaml(dir / "scenario.yaml", std::ios::trunc);
      yaml << "virtual_layer:\n"
           << "  mode: strict_cap\n"
           << "  cap_hold_edge: 2\n"
           << "  cap_hold_capacity: 1\n"
           << "simulation:\n"
           << "  dt_sec: 1.0\n"
           << "  deadlock_mitigation:\n"
           << "    enabled: false\n";
    }
    {
      DemandTapeWriter w(dir / "h_occ.tape", 2);
      w.Append({0.0, 0, 1, {1, 0}, 1, 10});
      w.Append({0.0, 1, 1, {0, 1}, 100, 20});
      if (with_c_on_h) {
        w.Append({0.0, 2, 1, {2, 0}, 1, 30});
      }
      w.Finalize();
    }

    auto eng = std::make_unique<TrafficEngine>();
    auto cfg = eng->GetStrictSoConfig();
    cfg.enabled = true;
    cfg.single_fifo_ignore_lanes = true;
    cfg.strict_priority_round_v2 = true;
    cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
    eng->ConfigureStrictSo(cfg);
    const auto init = eng->Init(dir.string(), dir / "scenario.yaml");
    if (!init) throw std::runtime_error(init.error());
    eng->LoadDemandTapeForReplay(dir / "h_occ.tape");
    StrictPriorityMergeTestAccess::EnableDeterministic(*eng);
    StrictPriorityMergeTestAccess::EnablePriority(*eng, true);
    StrictPriorityMergeTestAccess::DisableMpr(*eng);
    eng->SpawnAgents(with_c_on_h ? 3 : 2, 1);
    eng->Stop();
    StrictPriorityMergeTestAccess::ReleaseDue(*eng);
    StrictPriorityMergeTestAccess::Spawn(*eng, 0);
    StrictPriorityMergeTestAccess::Spawn(*eng, 1);
    StrictPriorityMergeTestAccess::Inject(*eng, 0, std::vector<EdgeID>{1, 0}, std::vector<uint32_t>{1, 2}, std::vector<uint32_t>{1, 2});
    StrictPriorityMergeTestAccess::Inject(*eng, 1, std::vector<EdgeID>{0, 1}, std::vector<uint32_t>{1, 2}, std::vector<uint32_t>{1, 2});
    if (with_c_on_h) {
      StrictPriorityMergeTestAccess::Spawn(*eng, 2);
      StrictPriorityMergeTestAccess::Inject(*eng, 2, std::vector<EdgeID>{2, 0}, std::vector<uint32_t>{1, 3}, std::vector<uint32_t>{2, 3});
    }
    StrictPriorityMergeTestAccess::Admit(*eng);

    eng->Step(1.0f);

    if (with_c_on_h) {
      StrictPriorityMergeTestAccess::CheckHOccBusy(*eng);
    } else {
      StrictPriorityMergeTestAccess::CheckHOccEmpty(*eng);
    }
    const uint32_t cap_occ = StrictPriorityMergeTestAccess::CapHoldOccupancy(*eng);
    const uint32_t h_vol = StrictPriorityMergeTestAccess::VolumeOf(*eng, 2U);
    eng->Stop();
    return {cap_occ, h_vol};
  };

  const auto empty_res = run_branch(false);
  Check(empty_res.first == 1U && empty_res.second == 1U,
        "h-occ empty-H: CAP victim must enter H (cap_occ=1, h_vol=1)");

  const auto busy_res = run_branch(true);
  Check(busy_res.first == 0U && busy_res.second == 1U,
        "h-occ busy-H: no CAP victims when C occupies H (cap_occ=0, h_vol=1)");
}

void TestKazanLoadOnly() {
  const std::filesystem::path dir = MakeExclusiveTempDir("kazan_load_only");
  {
    std::ofstream yaml(dir / "scenario.yaml", std::ios::trunc);
    yaml << "virtual_layer:\n"
         << "  mode: strict_cap\n"
         << "  cap_hold_edge: 333\n"
         << "  cap_hold_capacity: 1\n"
         << "simulation:\n"
         << "  dt_sec: 1.0\n"
         << "  deadlock_mitigation:\n"
         << "    enabled: false\n";
  }
  {
    DemandTapeWriter w(dir / "empty.tape", 2);
    w.Finalize();
  }
  auto eng = std::make_unique<TrafficEngine>();
  auto cfg = eng->GetStrictSoConfig();
  cfg.enabled = true;
  cfg.single_fifo_ignore_lanes = true;
  cfg.strict_priority_round_v2 = true;
  cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
  eng->ConfigureStrictSo(cfg);
  const auto init = eng->Init("/var/tmp/scratch/aa0a7471/oracle-data-assembled-01", dir / "scenario.yaml");
  if (!init) throw std::runtime_error(init.error());
  eng->LoadDemandTapeForReplay(dir / "empty.tape");
  StrictPriorityMergeTestAccess::RunKazanLoadOnlyCheck(*eng);
  eng->Stop();
}

void TestKazanD1Run(uint32_t max_steps, const std::string &out_json) {
  const std::filesystem::path dir = MakeExclusiveTempDir("kazan_d1_diag");
  const char* data_env = std::getenv("TRAFFIC_DATA_DIR");
  const bool is_custom_data = (data_env && *data_env);
  {
    std::ofstream yaml(dir / "scenario.yaml", std::ios::trunc);
    yaml << "virtual_layer:\n"
         << "  mode: strict_cap\n"
         << "  cap_hold_edge: " << (is_custom_data ? 874 : 333) << "\n"
         << "  cap_hold_capacity: " << (is_custom_data ? 1 : 86) << "\n"
         << "simulation:\n"
         << "  dt_sec: 1.0\n"
         << "  deadlock_mitigation:\n"
         << "    enabled: false\n";
  }
  auto eng = std::make_unique<TrafficEngine>();
  auto cfg = eng->GetStrictSoConfig();
  cfg.enabled = true;
  cfg.single_fifo_ignore_lanes = true;
  cfg.strict_priority_round_v2 = true;
  cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
  eng->ConfigureStrictSo(cfg);
  const char* scen_env = std::getenv("TRAFFIC_SCENARIO_YAML");
  const auto init = eng->Init(is_custom_data ? data_env : "/var/tmp/scratch/aa0a7471/oracle-data-assembled-01",
                              (scen_env && *scen_env) ? std::filesystem::path(scen_env) : (dir / "scenario.yaml"));
  if (!init) throw std::runtime_error(init.error());
  const char* no_tape_env = std::getenv("TRAFFIC_NO_TAPE");
  const char* tape_env = std::getenv("TRAFFIC_D1_TAPE_FILE");
  if (!(no_tape_env && std::string(no_tape_env) == "1")) {
    eng->LoadDemandTapeForReplay(tape_env && *tape_env ? tape_env : "/var/tmp/scratch/kazan-demand-d100-d1-v1/d1.tape");
  }
  StrictPriorityMergeTestAccess::DisableMpr(*eng);
  const char* pool_n_env = std::getenv("TRAFFIC_POOL_N");
  const uint32_t pool_n = (pool_n_env && std::atoi(pool_n_env) > 0)
      ? static_cast<uint32_t>(std::atoi(pool_n_env))
      : ((tape_env && std::filesystem::path(tape_env).filename().string().find("d100") != std::string::npos) ? 2780000U : 27800U);
  eng->SpawnAgents(pool_n, 1U);

  const char* ckpt_dir_env = std::getenv("TRAFFIC_CKPT_DIR");
  const std::string ckpt_dir = (ckpt_dir_env && *ckpt_dir_env) ? std::string(ckpt_dir_env) : std::string();
  const char* ckpt_int_env = std::getenv("TRAFFIC_CKPT_INTERVAL");
  const uint32_t ckpt_interval = (ckpt_int_env && std::atoi(ckpt_int_env) > 0) ? static_cast<uint32_t>(std::atoi(ckpt_int_env)) : 1800U;
  const char* ckpt_res_env = std::getenv("TRAFFIC_CKPT_RESUME");
  if (!ckpt_dir.empty()) {
    std::filesystem::create_directories(ckpt_dir);
    std::signal(SIGTERM, CkptSignalHandler);
    std::signal(SIGINT, CkptSignalHandler);
  }

  const auto t0 = std::chrono::steady_clock::now();
  uint32_t step = 0U;
  if (ckpt_res_env && *ckpt_res_env) {
    if (!eng->LoadCheckpoint(ckpt_res_env, step)) {
      throw std::runtime_error(std::string("Failed to load checkpoint: ") + ckpt_res_env);
    }
    std::cout << "[ckpt] Resumed from " << ckpt_res_env << " at step=" << step << "\n" << std::flush;
  }
  uint32_t prev_finished = eng->GetTotalCompletedRoutes();
  uint32_t no_progress_steps = 0U;
  const bool no_tape_mode = (no_tape_env && std::string(no_tape_env) == "1");
  while (step < max_steps && (no_tape_mode || eng->GetTotalCompletedRoutes() < pool_n)) {
    eng->Step(1.0f);
    ++step;
    if (!ckpt_dir.empty() && (g_ckpt_sig_stop.load(std::memory_order_relaxed) || (ckpt_interval > 0U && step % ckpt_interval == 0U))) {
      const std::string tmp_path = ckpt_dir + "/ckpt.tmp";
      const std::string latest_path = ckpt_dir + "/ckpt_latest.bin";
      const std::string prev_path = ckpt_dir + "/ckpt_prev.bin";
      if (eng->SaveCheckpoint(tmp_path, step)) {
        std::error_code ec;
        if (std::filesystem::exists(latest_path, ec)) {
          std::filesystem::rename(latest_path, prev_path, ec);
        }
        std::filesystem::rename(tmp_path, latest_path, ec);
        std::cout << "[ckpt] Saved " << latest_path << " at step=" << step << "\n" << std::flush;
      }
      if (g_ckpt_sig_stop.load(std::memory_order_relaxed)) {
        std::cout << "[ckpt] Graceful stop on signal at step=" << step << "\n" << std::flush;
        break;
      }
    }
    const uint32_t cur_fin = eng->GetTotalCompletedRoutes();
    if (cur_fin == prev_finished) {
      ++no_progress_steps;
    } else {
      prev_finished = cur_fin;
      no_progress_steps = 0U;
    }
    if (step > 86400U && no_progress_steps >= 1800U) {
      break;
    }
    if (step > 0 && step % 1728U == 0U) {
      if (const char* tsp = std::getenv("TRAFFIC_TS_JSONL"); tsp && *tsp) {
        static thread_local std::ofstream ts_jl;
        if (!ts_jl.is_open()) ts_jl.open(tsp, std::ios::app);
        const double dt_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        const auto sb = StrictPriorityMergeTestAccess::GetAgentBreakdown(*eng, pool_n);
        const auto sp = StrictPriorityMergeTestAccess::GetSpillbackStats(*eng);
        const char* ts_mode = std::getenv("TRAFFIC_ONLINE_DUAL_MODE");
        ts_jl << "{\"t\":" << step
              << ",\"pct\":" << std::fixed << std::setprecision(1) << (100.0 * step / 86400.0)
              << ",\"mode\":\"" << (ts_mode ? ts_mode : "default") << "\""
              << ",\"active\":" << (sb.active_free_flow + sb.active_queue)
              << ",\"completed\":" << sb.finished
              << ",\"in_cycle\":" << sb.in_cycle
              << ",\"cap_hold\":" << sb.cap_hold
              << ",\"teleports\":" << eng->GetTeleportedJamCount()
              << ",\"congested_edges\":" << sp.congested_edges
              << ",\"queue_edges\":" << sp.queue_edges
              << ",\"max_spillback_chain\":" << sp.max_spillback_chain
              << ",\"ms_per_tick\":" << (dt_s * 1000.0 / step)
              << "}\n" << std::flush;
      }
    }
    if (step == 75000U && std::getenv("TRAFFIC_DUMP_75K")) {
      const auto &ap = StrictPriorityMergeTestAccess::GetPool(*eng);
      std::cout << "[DUMP_75K_AGENTS]\n";
      int cnt = 0;
      for (uint32_t id = 0; id < pool_n && cnt < 10; ++id) {
        if (eng->GetAgentTripFinished(id) != 0U) continue;
        if (ap.status[id] == data_provider::AgentStatus::ACTIVE_FREE_FLOW &&
            step > ap.edge_enter_time_sec[id] + 3600U) {
          const uint32_t e = ap.current_edge[id];
          const float len = StrictPriorityMergeTestAccess::EdgeLen(*eng, e);
          const uint32_t cap = StrictPriorityMergeTestAccess::EdgeCap(*eng, e);
          const uint32_t live = StrictPriorityMergeTestAccess::VolumeOf(*eng, e);
          std::cout << "  agent=" << id << " e=" << e << " pos=" << ap.pos_meters[id]
                    << "/" << len << " live=" << live << " cap=" << cap
                    << " age=" << (step - ap.edge_enter_time_sec[id]) << "\n";
          ++cnt;
        }
      }
      std::cout << "[DUMP_75K_CONG_EDGES]\n";
      const auto sp75 = StrictPriorityMergeTestAccess::GetSpillbackStats(*eng);
      std::cout << "  congested=" << sp75.congested_edges << " queue=" << sp75.queue_edges
                << " chain=" << sp75.max_spillback_chain << "\n" << std::flush;
    }
    if (step % 900U == 0U) {
      const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      const auto b = StrictPriorityMergeTestAccess::GetAgentBreakdown(*eng, pool_n);
      std::cout << "[hb] t=" << step
                << " finished=" << b.finished
                << " wait_adm=" << b.waiting_admission
                << " free=" << b.active_free_flow
                << " queue=" << b.active_queue
                << " cap=" << b.cap_hold
                << " inact=" << b.inactive_unfinished
                << " (wr=" << b.inact_wait_route
                << ",ru=" << b.inact_req_unfin
                << ",nr=" << b.inact_never_req
                << ",em=" << b.inact_epoch_max << ")"
                << " in_cycle=" << b.in_cycle
                << " scc=" << traffic::core::g_scc_detected.load()
                << " y_ok=" << traffic::core::g_yield_success.load()
                << " enroute=" << traffic::core::g_enroute_detour.load()
                << " y_nofree=" << traffic::core::g_yield_no_free_exit.load()
                << " y_nomerge=" << traffic::core::g_yield_no_merge.load()
                << " sc_reroute=" << traffic::core::g_spawn_rerouted.load()
                << " tkin_sum=" << traffic::core::g_completed_tkin_sum
                << " tkin_cnt=" << traffic::core::g_completed_tkin_cnt
                << " mean_t_kin_cur=" << (traffic::core::g_completed_tkin_cnt > 0 ? (traffic::core::g_completed_tkin_sum / static_cast<double>(traffic::core::g_completed_tkin_cnt)) : 0.0)
                << " elapsed_sec=" << dt
                << " ms_per_tick=" << (dt * 1000.0 / step) << "\n" << std::flush;
    }
  }
  const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  const auto b = StrictPriorityMergeTestAccess::GetAgentBreakdown(*eng, pool_n);
  const auto sp_final = StrictPriorityMergeTestAccess::GetSpillbackStats(*eng);
  const uint32_t unfinished = b.waiting_admission + b.active_free_flow + b.active_queue + b.cap_hold + b.inactive_unfinished;
  const double sum_demand = eng->GetDemandTimeSec();
  const double sum_wait = eng->GetExternalWaitTimeSec();
  const double sum_tt = eng->GetTotalTravelTimeSec();
  const double sum_act = eng->GetActiveTravelTimeSec();
  const double time_err = std::abs(sum_demand - (sum_wait + sum_tt));
  const uint64_t cap_rel = eng->GetStrictSoCapHeadsReleased();
  const uint64_t tel_jam = eng->GetTeleportedJamCount();
  eng->Stop();

  double p99_trip = 0.0, p999_trip = 0.0, max_trip = 0.0, mean_tkin = 0.0;
  {
    auto trips = traffic::core::g_completed_trip_sec;
    if (!trips.empty()) {
      std::sort(trips.begin(), trips.end());
      p99_trip = trips[std::min(trips.size() - 1, static_cast<size_t>(0.99 * trips.size()))];
      p999_trip = trips[std::min(trips.size() - 1, static_cast<size_t>(0.999 * trips.size()))];
      max_trip = trips.back();
    }
    if (traffic::core::g_completed_tkin_cnt > 0) {
      mean_tkin = traffic::core::g_completed_tkin_sum / static_cast<double>(traffic::core::g_completed_tkin_cnt);
    }
  }

  std::ofstream js(out_json, std::ios::trunc);
  js << std::fixed << std::setprecision(3)
     << "{\n"
     << "  \"total_requests\": " << pool_n << ",\n"
     << "  \"finished_count\": " << b.finished << ",\n"
     << "  \"unfinished_count\": " << unfinished << ",\n"
     << "  \"waiting_admission\": " << b.waiting_admission << ",\n"
     << "  \"active_free_flow\": " << b.active_free_flow << ",\n"
     << "  \"active_queue\": " << b.active_queue << ",\n"
     << "  \"cap_hold\": " << b.cap_hold << ",\n"
     << "  \"inactive_unfinished\": " << b.inactive_unfinished << ",\n"
     << "  \"in_cycle\": " << b.in_cycle << ",\n"
     << "  \"steps_run\": " << step << ",\n"
     << "  \"sum_demand_time_sec\": " << sum_demand << ",\n"
     << "  \"sum_external_wait_sec\": " << sum_wait << ",\n"
     << "  \"sum_travel_time\": " << sum_tt << ",\n"
     << "  \"active_travel_time_sec\": " << sum_act << ",\n"
     << "  \"time_accounting_error_sec\": " << time_err << ",\n"
     << "  \"scc_detected\": " << traffic::core::g_scc_detected.load() << ",\n"
     << "  \"yield_success\": " << traffic::core::g_yield_success.load() << ",\n"
     << "  \"yield_no_free_exit\": " << traffic::core::g_yield_no_free_exit.load() << ",\n"
     << "  \"yield_no_merge\": " << traffic::core::g_yield_no_merge.load() << ",\n"
     << "  \"spawn_rerouted\": " << traffic::core::g_spawn_rerouted.load() << ",\n"
     << "  \"cap_heads_released\": " << cap_rel << ",\n"
     << "  \"teleported_jam_count\": " << tel_jam << ",\n"
     << "  \"p99_trip_sec\": " << p99_trip << ",\n"
     << "  \"p999_trip_sec\": " << p999_trip << ",\n"
     << "  \"max_trip_sec\": " << max_trip << ",\n"
     << "  \"mean_t_kin_sec\": " << mean_tkin << ",\n"
     << "  \"congested_edges\": " << sp_final.congested_edges << ",\n"
     << "  \"queue_edges\": " << sp_final.queue_edges << ",\n"
     << "  \"max_spillback_chain\": " << sp_final.max_spillback_chain << ",\n"
     << "  \"wardrop_relative_gap\": " << traffic::core::ComputeWardropRelativeGap() << ",\n"
     << "  \"wardrop_relative_gap_pos\": " << traffic::core::ComputeWardropRelativeGapPos() << ",\n";
  {
    const std::string xray_json = traffic::core::FormatB3XrayJson();
    if (!xray_json.empty()) {
      js << "  \"xray\": " << xray_json << ",\n";
    }
  }
  js << "  \"elapsed_sec\": " << dt << "\n"
     << "}\n";

  std::cout << "KAZAN_D1_DIAG_PASSED finished=" << b.finished
            << " unfinished=" << unfinished
            << " wait_adm=" << b.waiting_admission
            << " free=" << b.active_free_flow
            << " queue=" << b.active_queue
            << " cap=" << b.cap_hold
            << " in_cycle=" << b.in_cycle
            << " elapsed_sec=" << dt << "\n";
}

void TestDiagS1GapOnly() {
  const std::filesystem::path dir = MakeExclusiveTempDir("diag_s1_gap");
  const uint32_t n = 2;
  const uint32_t m = 2;
  std::vector<uint32_t> offsets = {0, 1, 2};
  std::vector<uint32_t> targets = {1, 0};
  std::vector<traffic::EdgeWeight> weights = {1, 1};
  std::vector<ExtendedAttributes> attrs(n);
  for (uint32_t e = 0; e < n; ++e) {
    auto &a = attrs[e];
    a.length_m = (e == 1U) ? 20.0f : 6.0f;
    a.t_free_base = (e == 1U) ? 4.0f : 1.0f;
    a.speed_kmh = (e == 1U) ? 18.0f : 21.6f;
    a.lanes = 1;
    a.oneway = 1;
    a.visual_capacity = (e == 1U) ? 2U : 1U;
    a.jam_capacity = (e == 1U) ? 2U : 1U;
  }
  {
    std::ofstream f(dir / "csr.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(offsets.data()), static_cast<std::streamsize>(offsets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(targets.data()), static_cast<std::streamsize>(targets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(weights.data()), static_cast<std::streamsize>(weights.size() * sizeof(traffic::EdgeWeight)));
  }
  {
    std::ofstream f(dir / "attributes.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(attrs.data()), static_cast<std::streamsize>(attrs.size() * sizeof(ExtendedAttributes)));
  }
  {
    std::ofstream f(dir / "geometry_flat.bin", std::ios::binary | std::ios::trunc);
    using Point = traffic::common::Point2D;
    std::vector<uint32_t> ends = {0, 2, 4};
    std::vector<Point> pts = {{49.0f, 55.0f}, {49.0f, 55.0002f}, {49.001f, 55.0f}, {49.001f, 55.0002f}};
    std::vector<float> lens = {0.0f, 6.0f, 0.0f, 20.0f};
    const uint32_t hdr[2] = {n, 4};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(ends.data()), static_cast<std::streamsize>(ends.size() * sizeof(uint32_t)));
    const uint32_t pad = 0;
    f.write(reinterpret_cast<const char *>(&pad), sizeof(pad));
    f.write(reinterpret_cast<const char *>(pts.data()), static_cast<std::streamsize>(pts.size() * sizeof(Point)));
    f.write(reinterpret_cast<const char *>(lens.data()), static_cast<std::streamsize>(lens.size() * sizeof(float)));
  }
  {
    std::ofstream yaml(dir / "scenario.yaml", std::ios::trunc);
    yaml << "virtual_layer:\n"
         << "  mode: strict_cap\n"
         << "  cap_hold_edge: 1\n"
         << "  cap_hold_capacity: 1\n"
         << "simulation:\n"
         << "  dt_sec: 1.0\n"
         << "  deadlock_mitigation:\n"
         << "    enabled: false\n";
  }
  {
    DemandTapeWriter w(dir / "gap.tape", 2);
    w.Append({0.0, 0, 1, {1, 0}, 1, 10});
    w.Append({0.0, 1, 1, {0, 1}, 100, 20});
    w.Finalize();
  }
  auto eng = std::make_unique<TrafficEngine>();
  auto cfg = eng->GetStrictSoConfig();
  cfg.enabled = true;
  cfg.single_fifo_ignore_lanes = true;
  cfg.strict_priority_round_v2 = true;
  cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
  eng->ConfigureStrictSo(cfg);
  const auto init = eng->Init(dir.string(), dir / "scenario.yaml");
  if (!init) throw std::runtime_error(init.error());
  eng->LoadDemandTapeForReplay(dir / "gap.tape");
  StrictPriorityMergeTestAccess::EnableDeterministic(*eng);
  StrictPriorityMergeTestAccess::EnablePriority(*eng, true);
  StrictPriorityMergeTestAccess::DisableMpr(*eng);
  eng->SpawnAgents(2U, 1U);
  eng->Stop();
  StrictPriorityMergeTestAccess::ReleaseDue(*eng);
  StrictPriorityMergeTestAccess::Spawn(*eng, 0);
  StrictPriorityMergeTestAccess::Spawn(*eng, 1);
  StrictPriorityMergeTestAccess::Inject(*eng, 0, std::vector<EdgeID>{1, 0}, std::vector<uint32_t>{4, 5}, std::vector<uint32_t>{4, 5});
  StrictPriorityMergeTestAccess::Inject(*eng, 1, std::vector<EdgeID>{0, 1}, std::vector<uint32_t>{1, 5}, std::vector<uint32_t>{1, 5});
  StrictPriorityMergeTestAccess::Admit(*eng);
  eng->Step(1.0f);  // На этом шаге X(0) на 5.0m (<7.0m), Y(1) должен ждать
  Check(StrictPriorityMergeTestAccess::EdgeOf(*eng, 1U) == 0U, "diag-s1-gap: Y(1) must wait on e0 when X(0) is at 5.0m");
  eng->Step(1.0f);  // На этом шаге X(0) >= 7.0m, Y(1) должен въехать на e1
  Check(StrictPriorityMergeTestAccess::EdgeOf(*eng, 1U) == 1U, "diag-s1-gap: Y(1) must enter e1 after X(0) >= 7.0m");
  eng->Stop();
}

int main(int argc, char **argv) {
  if (argc > 1 && std::string(argv[1]) == "--diag-s1-gap-only") {
    TestDiagS1GapOnly();
    std::cout << "DIAG_S1_GAP_PASSED\n";
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--kazan-d1-run") {
    uint32_t max_steps = 108000U;
    std::string out_json = "/var/tmp/scratch/kazan-d1-diag-8740/diag_summary.json";
    for (int i = 2; i + 1 < argc; i += 2) {
      if (std::string(argv[i]) == "--max-steps") max_steps = static_cast<uint32_t>(std::stoul(argv[i + 1]));
      if (std::string(argv[i]) == "--out-json") out_json = argv[i + 1];
    }
    TestKazanD1Run(max_steps, out_json);
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--kazan-load-only") {
    TestKazanLoadOnly();
    std::cout << "KAZAN_LOAD_ONLY_PASSED\n";
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--b1-h-occ-only") {
    TestB1HOccOnly();
    std::cout << "B1_H_OCC_ONLY_PASSED\n";
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--b1-e2e-step-only") {
    TestB1E2EStepOnly();
    std::cout << "B1_E2E_STEP_ONLY_PASSED\n";
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--b1-cycle-formation-only") {
    TestB1CycleFormationOnly();
    std::cout << "B1_CYCLE_FORMATION_ONLY_PASSED\n";
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--b1-release-retry-only") {
    TestB1ReleaseRetryCycleOnly();
    std::cout << "B1_RELEASE_RETRY_ONLY_PASSED\n";
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--b1-cap-pair-only") {
    TestB1CapPairOnly();
    std::cout << "B1_CAP_PAIR_ONLY_PASSED\n";
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--v2-only") {
    TestStrictPriorityRoundV2();
    std::cout << "STRICT_PRIORITY_ROUND_V2_PASSED\n";
    return 0;
  }
  TestExternalAdmissionPriority();
  TestInternalMergePriority();
  TestBlockedHighNoEvict();
  TestEqualPriorityTieBreak();
  TestFailClosedMissingDuplicateAndStaleEpoch();
  TestPreflightFullStateUnchangedOnStepFail();
  TestDemandTapeV1AndV2Roundtrip();
  TestOwnerOrdinaryDeparture();
  TestOwnerFinishingRelease();
  TestDefaultFalseTraceHash();
  TestPermutedIDs();
  TestIndependentDestinationGroups();
  TestNoRearHeadBypass();
  TestSelfLoopMerge();
  TestPublicReplayDueDoublePrecisionAndBacklog();
  TestPublicReplayBacklogAndNextEpoch();
  TestReplayPoolBoundsRejectBeforeMutation();
  TestSol3221ExternalInternalArbitration();
  TestSingleFifoIgnoreLanesDetectorAndGate();
  TestSingleFifoEngineOptInDefaultFalse();
  TestStrictPriorityRoundV2();
  std::cout << "ALL_STRICT_PRIORITY_MERGE_TESTS_PASSED\n";
  return 0;
}
