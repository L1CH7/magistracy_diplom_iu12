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
  // CSR resources: e0=0, e1=1, h=2; row_ptr={0,2,4,6}, col_ind={1,2,0,2,0,1}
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
  std::vector<uint32_t> gate_caps = {
      ComputeSingleFifoGateCapacity(lengths[0]),
      ComputeSingleFifoGateCapacity(lengths[1]),
      ComputeSingleFifoGateCapacity(lengths[2]),
  };
  Check(gate_caps[0] == 1 && gate_caps[1] == 1 && gate_caps[2] == 1, "gate_caps must be {1,1,1}");

  AgentPool pool;
  pool.Allocate(2);
  RouteArena routes;
  // A id=1 route {e0,e1}, B id=0 route {e1,e0}, wait FIFO [1, 0]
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

  // 1) ValidateCapSnapshot / HasWaitForCycle: valid, SCC true, next_edge_full true, CanEnter false
  const auto snap = StrictCapDetector::ValidateCapSnapshot(
      pool, routes, live_volumes, attrs.data(), &graph, 2, hold_occ,
      pool.cap_hold_queue, 1, queue_volumes.get(), lengths.data(), true, gate_caps);
  Check(snap.valid, "Coffman snapshot must be valid");
  Check(snap.agents[0].next_edge_full && snap.agents[1].next_edge_full,
        "both agents must have next_edge_full=true");
  Check(!snap.geometry.CanEnter(pool, 1, live_volumes[1], gate_caps[1], 1),
        "A=1 CanEnter(e1) must be false");
  Check(!snap.geometry.CanEnter(pool, 0, live_volumes[0], gate_caps[0], 0),
        "B=0 CanEnter(e0) must be false");
  Check(StrictCapDetector::HasWaitForCycle(
            pool, routes, live_volumes, attrs.data(), &graph, 2, hold_occ,
            pool.cap_hold_queue, 1, queue_volumes.get(), lengths.data(), true, gate_caps),
        "HasWaitForCycle must be true for A<->B Coffman cycle");

  // 2) Short/empty gate span -> fail-closed
  const std::vector<uint32_t> short_caps = {1, 1};
  Check(!StrictCapDetector::HasWaitForCycle(
            pool, routes, live_volumes, attrs.data(), &graph, 2, hold_occ,
            pool.cap_hold_queue, 1, queue_volumes.get(), lengths.data(), true, short_caps),
        "short gate span must fail closed");
  Check(!StrictCapDetector::HasWaitForCycle(
            pool, routes, live_volumes, attrs.data(), &graph, 2, hold_occ,
            pool.cap_hold_queue, 1, queue_volumes.get(), lengths.data(), true, {}),
        "empty gate span must fail closed");

  // 3) ProcessStrictCap с single_fifo_ignore_lanes=true -> no-op (состояние неизменно, цикл остаётся)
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
  ctx.cap_hold_edge_id = 2;
  ctx.cap_hold_capacity = 1;
  ctx.cap_hold_occupancy = &hold_occ;

  DeadlockMitigationSystem mitigation(pool, routes);
  mitigation.ProcessStrictCap(0.5f, ctx);

  Check(pool.status[0] == AgentStatus::ACTIVE_QUEUE && pool.status[1] == AgentStatus::ACTIVE_QUEUE,
        "statuses must remain ACTIVE_QUEUE (no-op)");
  Check(pool.current_edge[0] == 1 && pool.current_edge[1] == 0,
        "edges must remain unchanged (no-op)");
  Check(pool.pos_meters[0] == 6.0f && pool.pos_meters[1] == 6.0f,
        "pos_meters must remain unchanged (no-op)");
  Check(pool.in_queue[0] == 1 && pool.in_queue[1] == 1,
        "in_queue must remain unchanged (no-op)");
  Check(pool.route_progress_idx[0] == 0 && pool.route_progress_idx[1] == 0,
        "route_progress_idx must remain unchanged (no-op)");
  Check(pool.spillback_wait_queue == std::vector<uint32_t>({1, 0}),
        "spillback_wait_queue must remain [1, 0] (no-op)");
  Check(pool.spillback_wait_position[1] == 0 && pool.spillback_wait_position[0] == 1,
        "spillback_wait_position must remain unchanged (no-op)");
  Check(routes.GetRoute(1).size() == 2 && routes.GetRoute(1)[0] == 0 && routes.GetRoute(1)[1] == 1,
        "route A=1 must remain unchanged (no-op)");
  Check(routes.GetRoute(0).size() == 2 && routes.GetRoute(0)[0] == 1 && routes.GetRoute(0)[1] == 0,
        "route B=0 must remain unchanged (no-op)");
  Check(pool.waypoints[1][0] == 0 && pool.waypoints[1][1] == 1 &&
        pool.waypoints[0][0] == 1 && pool.waypoints[0][1] == 0,
        "waypoints must remain unchanged (no-op)");
  Check(live_volumes == std::vector<uint32_t>({1, 1, 0}),
        "live_volumes must remain unchanged (no-op)");
  Check(max_volumes == std::vector<uint32_t>({1, 1, 0}),
        "max_volumes must remain unchanged (no-op)");
  Check(gate_caps == std::vector<uint32_t>({1, 1, 1}),
        "gate_caps must remain unchanged (no-op)");
  Check(queue_volumes[0].load() == 1 && queue_volumes[1].load() == 1 && queue_volumes[2].load() == 0,
        "queue_volumes must remain unchanged (no-op)");
  Check(hold_occ == 0 && pool.cap_hold_queue.empty(), "hold must remain empty (no-op)");
  Check(StrictCapDetector::HasWaitForCycle(
            pool, routes, live_volumes, attrs.data(), &graph, 2, hold_occ,
            pool.cap_hold_queue, 1, queue_volumes.get(), lengths.data(), true, gate_caps),
        "HasWaitForCycle must remain true after no-op ProcessStrictCap");

  std::cout << "SINGLE_FIFO_COFFMAN_TESTS_PASSED\n";
  return 0;
}
