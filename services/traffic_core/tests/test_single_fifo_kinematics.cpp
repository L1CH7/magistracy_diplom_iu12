#include "common/graph_types.hpp"
#include "core/strict_cap_detector.hpp"
#include "data_provider/agent_pool.hpp"
#include "data_provider/kinematics_system.hpp"
#include "data_provider/physics_context.hpp"
#include "data_provider/route_arena.hpp"
#include "data_provider/strict_fifo_geometry.hpp"

#include <algorithm>
#include <array>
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

void SetupAgent(AgentPool &pool, RouteArena &routes, uint32_t id, EdgeID edge,
                float pos, float len, const std::vector<EdgeID> &path,
                uint16_t progress_idx) {
  pool.status[id] = AgentStatus::ACTIVE_FREE_FLOW;
  pool.current_edge[id] = edge;
  pool.pos_meters[id] = pos;
  pool.inv_edge_length_m[id] = 1.0f / len;
  pool.velocity_mps[id] = 10.0f;
  pool.route_progress_idx[id] = progress_idx;
  pool.total_waypoints[id] = 2;
  pool.next_waypoint_idx[id] = 1;
  pool.waypoints[id][0] = path.front();
  pool.waypoints[id][1] = path.back();

  std::vector<uint32_t> etas(path.size());
  std::vector<uint32_t> exits(path.size());
  for (size_t i = 0; i < path.size(); ++i) {
    etas[i] = static_cast<uint32_t>(i);
    exits[i] = static_cast<uint32_t>(i + 1);
  }
  routes.UpdateRoute(id, path, etas, exits);
  const auto stored = routes.GetRoute(id);
  Check(stored.size() == path.size() &&
            std::equal(stored.begin(), stored.end(), path.begin()),
        "SetupAgent route must equal path");
}

} // namespace

int main() {
  // 1) Маленький directed GraphView (2 ребра: e0 -> e1), e1: length=6m (G=1), lanes=2, J0=4 > G=1
  std::vector<uint32_t> row_ptr = {0, 1, 1};
  std::vector<uint32_t> col_ind = {1};
  std::vector<EdgeWeight> weights = {1};
  GraphView graph{};
  graph.row_ptr = row_ptr.data();
  graph.col_ind = col_ind.data();
  graph.static_weights = weights.data();
  graph.row_count = 2;
  graph.edge_count = 1;

  std::vector<ExtendedAttributes> attrs(2);
  attrs[0].length_m = 10.0f;
  attrs[0].t_free_base = 1.0f;
  attrs[0].speed_kmh = 36.0f;
  attrs[0].lanes = 1;
  attrs[0].jam_capacity = 2;
  attrs[0].visual_capacity = 2;

  attrs[1].length_m = 6.0f;
  attrs[1].t_free_base = 1.0f;
  attrs[1].speed_kmh = 36.0f;
  attrs[1].lanes = 2;
  attrs[1].jam_capacity = 4; // J0=4 > G(6m)=1
  attrs[1].visual_capacity = 2;

  std::vector<float> lengths = {10.0f, 6.0f};
  std::vector<uint32_t> gate_caps = {
      ComputeSingleFifoGateCapacity(lengths[0]),
      ComputeSingleFifoGateCapacity(lengths[1]),
  };
  Check(gate_caps[0] == 2 && gate_caps[1] == 1, "gate_caps must be {2, 1}");

  AgentPool pool;
  pool.Allocate(2);
  RouteArena routes;
  // Агент 0 уже занимает e1 (pos=0, live=1 == G(6m)), агент 1 на границе e0 хочет перейти на e1
  SetupAgent(pool, routes, 0, 1, 0.0f, 6.0f, {0, 1}, 1);
  SetupAgent(pool, routes, 1, 0, 10.0f, 10.0f, {0, 1}, 0);

  std::vector<uint32_t> live_volumes = {1, 1};
  std::vector<uint32_t> max_volumes = {1, 1};
  std::unique_ptr<std::atomic<uint32_t>[]> queue_volumes(new std::atomic<uint32_t>[2]);
  queue_volumes[0].store(0);
  queue_volumes[1].store(0);
  uint32_t hold_occ = 0;

  PhysicsContext ctx{};
  ctx.current_time_sec = 1;
  ctx.asf = 1;
  ctx.live_volumes = live_volumes.data();
  ctx.max_volumes = max_volumes.data();
  ctx.queue_volumes = queue_volumes.get();
  ctx.static_weights = weights.data();
  ctx.graph_view = &graph;
  ctx.edge_count = 2;
  ctx.edge_attributes = attrs.data();
  ctx.edge_lengths_m = lengths.data();
  ctx.edge_gate_capacities = gate_caps.data();
  ctx.edge_gate_capacities_count = gate_caps.size();
  ctx.single_fifo_ignore_lanes = true;
  ctx.strict_cap_enabled = true;
  ctx.cap_hold_edge_id = 0;
  ctx.cap_hold_capacity = 1;
  ctx.cap_hold_occupancy = &hold_occ;

  // 2) Реальный переход через AdvanceKinematics + ProcessTransitions
  KinematicsSystem kin(pool, routes);
  Check(kin.AdvanceKinematics(0.5f, ctx), "AdvanceKinematics must succeed");
  Check(kin.ProcessTransitions(ctx) != KinematicsSystem::kInvalidStrictTransition,
        "ProcessTransitions must not return kInvalidStrictTransition");

  // Агент 1 должен быть отклонён по G(6m)=1 (несмотря на J0=4) и остаться на e0 в ACTIVE_QUEUE
  Check(pool.current_edge[1] == 0, "agent 1 must be blocked from entering full e1 (G=1 < J0=4)");
  Check(pool.status[1] == AgentStatus::ACTIVE_QUEUE, "blocked agent 1 must enter ACTIVE_QUEUE");
  Check(live_volumes[1] == 1, "e1 live_volume must remain 1");

  // 3) Snapshot валиден для согласованного физического состояния с точным gate span
  const auto snap_ok = StrictCapDetector::ValidateCapSnapshot(
      pool, routes, live_volumes, attrs.data(), &graph, 0, hold_occ,
      pool.cap_hold_queue, 1, queue_volumes.get(), lengths.data(), true, gate_caps);
  Check(snap_ok.valid, "ValidateCapSnapshot must be valid for consistent state with exact gate span");

  // 4) Fail-closed при short/missing gate span
  const std::vector<uint32_t> short_caps = {2};
  const auto snap_short = StrictCapDetector::ValidateCapSnapshot(
      pool, routes, live_volumes, attrs.data(), &graph, 0, hold_occ,
      pool.cap_hold_queue, 1, queue_volumes.get(), lengths.data(), true, short_caps);
  Check(!snap_short.valid, "ValidateCapSnapshot must fail closed on short gate span");

  const auto snap_empty = StrictCapDetector::ValidateCapSnapshot(
      pool, routes, live_volumes, attrs.data(), &graph, 0, hold_occ,
      pool.cap_hold_queue, 1, queue_volumes.get(), lengths.data(), true, {});
  Check(!snap_empty.valid, "ValidateCapSnapshot must fail closed on missing gate span");

  // 5) Отрицательный gap (две машины на e0 ближе 7м) -> invalid snapshot
  pool.in_queue[0] = 0;
  pool.in_queue[1] = 0;
  pool.spillback_wait_queue.clear();
  pool.spillback_wait_position[0] = AgentPool::kNoSpillbackWaitPosition;
  pool.spillback_wait_position[1] = AgentPool::kNoSpillbackWaitPosition;
  queue_volumes[0].store(0);
  queue_volumes[1].store(0);

  pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;
  pool.current_edge[0] = 0;
  pool.route_progress_idx[0] = 0;
  pool.pos_meters[0] = 5.0f;
  pool.inv_edge_length_m[0] = 0.1f;

  pool.status[1] = AgentStatus::ACTIVE_FREE_FLOW;
  pool.current_edge[1] = 0;
  pool.route_progress_idx[1] = 0;
  pool.pos_meters[1] = 2.0f; // gap = 3.0m < 7.0m
  pool.inv_edge_length_m[1] = 0.1f;

  live_volumes[0] = 2;
  live_volumes[1] = 0;
  const auto snap_bad_gap = StrictCapDetector::ValidateCapSnapshot(
      pool, routes, live_volumes, attrs.data(), &graph, 0, hold_occ,
      pool.cap_hold_queue, 1, queue_volumes.get(), lengths.data(), true, gate_caps);
  Check(!snap_bad_gap.valid, "ValidateCapSnapshot must reject negative/insufficient FIFO gap");

  std::cout << "SINGLE_FIFO_KINEMATICS_TESTS_PASSED\n";
  return 0;
}
