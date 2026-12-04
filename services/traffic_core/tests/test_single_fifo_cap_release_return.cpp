#include "common/graph_types.hpp"
#include "core/strict_cap_detector.hpp"
#include "data_provider/agent_pool.hpp"
#include "data_provider/deadlock_mitigation_system.hpp"
#include "data_provider/physics_context.hpp"
#include "data_provider/route_arena.hpp"
#include "data_provider/strict_fifo_geometry.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace traffic;
using namespace traffic::core;
using namespace traffic::data_provider;

namespace {

void Check(bool cond, const std::string &msg) {
  if (!cond) throw std::runtime_error("CHECK FAILED: " + msg);
}

void SetupQueuedAgent(AgentPool &pool, RouteArena &routes, uint32_t id,
                      EdgeID cur_edge, const std::vector<EdgeID> &path) {
  pool.status[id] = AgentStatus::ACTIVE_QUEUE;
  pool.current_edge[id] = cur_edge;
  pool.pos_meters[id] = 6.0f;
  pool.inv_edge_length_m[id] = 1.0f / 6.0f;
  pool.velocity_mps[id] = 0.0f;
  pool.in_queue[id] = 1;
  pool.route_progress_idx[id] = 0;
  pool.total_waypoints[id] = 2;
  pool.next_waypoint_idx[id] = 1;
  pool.waypoints[id][0] = path.front();
  pool.waypoints[id][1] = path.back();

  std::vector<uint32_t> etas = {0, 1};
  std::vector<uint32_t> exits = {1, 2};
  routes.UpdateRoute(id, path, etas, exits);
  const auto stored = routes.GetRoute(id);
  Check(stored.size() == path.size() &&
            std::equal(stored.begin(), stored.end(), path.begin()),
        "SetupQueuedAgent route must equal path");
}

} // namespace

int main() {
  std::vector<uint32_t> row_ptr = {0, 2, 4, 6};
  std::vector<uint32_t> col_ind = {1, 2, 0, 2, 0, 1};
  std::vector<EdgeWeight> weights(6, 1);
  GraphView graph{};
  graph.row_ptr = row_ptr.data();
  graph.col_ind = col_ind.data();
  graph.static_weights = weights.data();
  graph.row_count = 3;
  graph.edge_count = 6;

  std::vector<ExtendedAttributes> attrs(3);
  for (auto &a : attrs) {
    a.length_m = 6.0f;
    a.t_free_base = 1.0f;
    a.speed_kmh = 36.0f;
    a.lanes = 2;
    a.jam_capacity = 4;
    a.visual_capacity = 2;
  }

  std::vector<float> lengths = {6.0f, 6.0f, 6.0f};
  std::vector<uint32_t> gate_caps = {1, 1, 1};

  AgentPool pool;
  pool.Allocate(2);
  RouteArena routes;
  // High A (id=1, P=100) на e0->e1, Low B (id=0, P=1) на e1->e0
  SetupQueuedAgent(pool, routes, 1, 0, {0, 1});
  SetupQueuedAgent(pool, routes, 0, 1, {1, 0});
  Check(pool.EnqueueSpillbackWait(1), "enqueue A=1");
  Check(pool.EnqueueSpillbackWait(0), "enqueue B=0");

  std::vector<uint32_t> live_volumes = {1, 1, 0};
  std::vector<uint32_t> max_volumes = {1, 1, 0};
  std::unique_ptr<std::atomic<uint32_t>[]> queue_volumes(new std::atomic<uint32_t>[3]);
  queue_volumes[0].store(1);
  queue_volumes[1].store(1);
  queue_volumes[2].store(0);
  uint32_t hold_occ = 0;
  uint64_t heads_released = 0;
  uint64_t returns = 0;
  uint64_t teleports = 0;

  std::vector<PhysicsContext::TripPriorityMeta> prio_meta(2);
  prio_meta[0] = {1, 0.0, 20, 1, true};   // Low B
  prio_meta[1] = {100, 0.0, 10, 1, true}; // High A
  std::vector<uint32_t> epochs = {1, 1};

  PhysicsContext ctx{};
  ctx.current_time_sec = 1;
  ctx.asf = 1;
  ctx.live_volumes = live_volumes.data();
  ctx.max_volumes = max_volumes.data();
  ctx.queue_volumes = queue_volumes.get();
  ctx.static_weights = weights.data();
  ctx.graph_view = &graph;
  ctx.edge_count = 3;
  ctx.edge_attributes = attrs.data();
  ctx.edge_lengths_m = lengths.data();
  ctx.edge_gate_capacities = gate_caps.data();
  ctx.edge_gate_capacities_count = gate_caps.size();
  ctx.single_fifo_ignore_lanes = true;
  ctx.strict_cap_enabled = true;
  ctx.strict_cap_cycle_detected = true;
  ctx.priority_merge_enabled = true;
  ctx.trip_priority_meta = prio_meta;
  ctx.trip_epoch = epochs;
  ctx.cap_hold_edge_id = 2;
  ctx.cap_hold_capacity = 1;
  ctx.cap_hold_occupancy = &hold_occ;
  ctx.cap_heads_released_out = &heads_released;
  ctx.cap_returns_out = &returns;
  ctx.teleported_jam_count_out = &teleports;

  PhysicsContext::CapTrace trace;
  ctx.cap_trace_out = &trace;

  DeadlockMitigationSystem mitigation(pool, routes);
  Check(pool.Size() == 2, "closed tiny case must have exactly 2 agents");
  const uint32_t route_epoch0 = pool.route_epoch[0];
  const uint32_t route_epoch1 = pool.route_epoch[1];

  // 0a) Отрицательная проверка: при priority_merge_enabled=false release запрещён (fail-closed)
  ctx.priority_merge_enabled = false;
  mitigation.ProcessStrictCap(0.5f, ctx);
  Check(heads_released == 0 && hold_occ == 0 &&
            pool.status[0] == AgentStatus::ACTIVE_QUEUE &&
            pool.status[1] == AgentStatus::ACTIVE_QUEUE,
        "no release when priority_merge_enabled is false");

  // 0b) Отрицательная проверка: при strict_cap_cycle_detected=false нет release и нет FifoAdmissionRetry
  ctx.priority_merge_enabled = true;
  ctx.strict_cap_cycle_detected = false;
  mitigation.ProcessStrictCap(0.5f, ctx);
  Check(heads_released == 0 && hold_occ == 0 &&
            pool.status[0] == AgentStatus::ACTIVE_QUEUE &&
            pool.status[1] == AgentStatus::ACTIVE_QUEUE,
        "no release and no retry when strict_cap_cycle_detected is false");

  // 0c) Отрицательная проверка: при strict_cap_enabled=false ProcessStrictCap — полный no-op
  ctx.strict_cap_cycle_detected = true;
  ctx.strict_cap_enabled = false;
  mitigation.ProcessStrictCap(0.5f, ctx);
  Check(heads_released == 0 && hold_occ == 0 &&
            pool.status[0] == AgentStatus::ACTIVE_QUEUE &&
            pool.status[1] == AgentStatus::ACTIVE_QUEUE,
        "no-op when strict_cap_enabled is false");

  ctx.strict_cap_enabled = true;
  mitigation.ProcessStrictCap(0.5f, ctx);

  // 1) Low B ушёл в CAP_HOLD (h=2), High A допущен на e1
  Check(heads_released == 1 && teleports == 0, "exactly 1 head released, 0 teleports");
  Check(trace.selected_head_id == 0 && trace.heads_released == 1 &&
            trace.fifo_admission_retries == 1 && trace.returns == 0,
        "trace must record selected=0, heads_released=1, fifo_admission_retries=1, returns=0");
  Check(max_volumes == std::vector<uint32_t>({1, 1, 1}),
        "max_volumes must be {1, 1, 1} after release");
  Check(pool.status[0] == AgentStatus::CAP_HOLD && pool.current_edge[0] == 2,
        "low-P B=0 must be in CAP_HOLD on h=2");
  Check(hold_occ == 1 && pool.cap_hold_queue == std::vector<uint32_t>({0}),
        "hold_occ=1 and cap_hold_queue={0}");
  Check(pool.current_edge[1] == 1 && pool.status[1] == AgentStatus::ACTIVE_FREE_FLOW,
        "high-P A=1 must advance onto e1 in ACTIVE_FREE_FLOW");
  Check(live_volumes[0] == 0 && live_volumes[1] == 1 && live_volumes[2] == 1,
        "live_volumes must be {0, 1, 1}");
  Check(epochs[0] == 1 && epochs[1] == 1 &&
            prio_meta[0].priority_rank == 1 && prio_meta[0].due_time_sec == 0.0 &&
            prio_meta[0].demand_ordinal == 20 && prio_meta[0].epoch == 1 && prio_meta[0].valid &&
            prio_meta[1].priority_rank == 100 && prio_meta[1].due_time_sec == 0.0 &&
            prio_meta[1].demand_ordinal == 10 && prio_meta[1].epoch == 1 && prio_meta[1].valid,
        "epochs and all priority fields must be preserved");
  Check(pool.route_progress_idx[0] == 0 && pool.route_progress_idx[1] == 1,
        "route_progress_idx preserved on release and incremented for admitted A");
  Check(pool.route_epoch[0] == route_epoch0 && pool.route_epoch[1] == route_epoch1,
        "route_epoch preserved on release");
  Check(pool.spillback_wait_queue.empty() &&
            pool.spillback_wait_position[0] == AgentPool::kNoSpillbackWaitPosition &&
            pool.spillback_wait_position[1] == AgentPool::kNoSpillbackWaitPosition,
        "spillback_wait_queue and reverse positions cleared after release+retry");
  Check(pool.cap_hold_source_edge[0] == 1 && pool.cap_hold_edge[0] == 2 &&
            pool.cap_hold_route_inserted[0] == 0 &&
            pool.cap_hold_entry_time_sec[0] == static_cast<float>(ctx.current_time_sec),
        "cap_hold metadata exact after release");
  Check(queue_volumes[0].load() == 0 && queue_volumes[1].load() == 0 && queue_volumes[2].load() == 0,
        "queue_volumes must be {0, 0, 0} after release+retry");
  {
    StrictFifoGeometry geom_rel;
    Check(geom_rel.Build(pool, 3) &&
              geom_rel.head[0] == StrictFifoGeometry::kNone &&
              geom_rel.head[1] == 1u && geom_rel.head[2] == 0u,
          "post-release StrictFifoGeometry heads must be e0=none, e1=A, h=B");
  }
  {
    const auto r0 = routes.GetRoute(0);
    const auto r1 = routes.GetRoute(1);
    Check(r0.size() == 2 && r0[0] == 1 && r0[1] == 0, "route 0 content unchanged");
    Check(r1.size() == 2 && r1[0] == 0 && r1[1] == 1, "route 1 content unchanged");
  }

  // 2) B не возвращается до boundary (pos=0.0f на h=2)
  ctx.strict_cap_cycle_detected = false;
  pool.pos_meters[0] = 0.0f;
  mitigation.ProcessStrictCap(0.5f, ctx);
  Check(pool.status[0] == AgentStatus::CAP_HOLD && hold_occ == 1 && returns == 0,
        "B must not return before reaching boundary on h=2");
  Check(trace.fifo_admission_retries == 0 && trace.returns == 0,
        "pre-boundary trace must have fifo_admission_retries=0, returns=0");

  // 3) B достигает boundary (pos=6.0f на h=2) при свободном e0 -> возвращается на e0, SCC исчезает
  pool.pos_meters[0] = 6.0f;
  mitigation.ProcessStrictCap(0.5f, ctx);
  Check(returns == 1 && hold_occ == 0 && pool.cap_hold_queue.empty(),
        "B must return from CAP_HOLD");
  Check(trace.fifo_admission_retries == 0 && trace.returns == 1,
        "post-boundary trace must have fifo_admission_retries=0, returns=1");
  Check(max_volumes == std::vector<uint32_t>({1, 1, 1}),
        "max_volumes must be {1, 1, 1} after return");
  Check(pool.current_edge[0] == 0 && pool.status[0] == AgentStatus::ACTIVE_FREE_FLOW,
        "B must be back on e0 in ACTIVE_FREE_FLOW");
  Check(pool.route_progress_idx[0] == 1 && pool.pos_meters[0] == 0.0f && pool.in_queue[0] == 0,
        "route_progress_idx[0]==1, pos_meters[0]==0, in_queue[0]==0 on return");
  Check(live_volumes == std::vector<uint32_t>({1, 1, 0}),
        "live_volumes must be {1, 1, 0} after return");
  Check(queue_volumes[0].load() == 0 && queue_volumes[1].load() == 0 && queue_volumes[2].load() == 0,
        "queue_volumes must be {0, 0, 0} after return");
  Check(pool.route_epoch[0] == route_epoch0 && pool.route_epoch[1] == route_epoch1,
        "route_epoch preserved on return");
  {
    StrictFifoGeometry geom_ret;
    Check(geom_ret.Build(pool, 3) &&
              geom_ret.head[0] == 0u && geom_ret.head[1] == 1u &&
              geom_ret.head[2] == StrictFifoGeometry::kNone,
          "post-return StrictFifoGeometry heads must be e0=B, e1=A, h=none");
  }
  Check(!StrictCapDetector::HasWaitForCycle(
            pool, routes, live_volumes, attrs.data(), &graph, 2, hold_occ,
            pool.cap_hold_queue, 1, queue_volumes.get(), lengths.data(), true, gate_caps),
        "HasWaitForCycle must be false after resolution");

  std::cout << "SINGLE_FIFO_CAP_RELEASE_RETURN_PASSED\n";
  return 0;
}
