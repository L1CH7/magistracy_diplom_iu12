#pragma once

#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "common/net/messages.hpp"
#include "common/net/typed_endpoint.hpp"
#include "data_provider/agent_pool.hpp"
#include "data_provider/route_arena.hpp"

namespace traffic::decision_engine {

/**
 * @brief Management-by-Requirement (MPR) Engine.
 * Monitors agent progress and requests rerouting if significant delays are
 * detected. Designed for hardware-aligned zero-allocation hot cycles.
 */
class MprEngine {
public:
  explicit MprEngine() {
    // Pre-reserve buffers to avoid allocations in the hot loop
    stuck_indices_.reserve(1024);
  }

  /**
   * @brief Main MPR tick. Processes incoming routes and identifies agents
   * needing rerouting.
   * @param current_time_sec Simulation time.
   * @param pool Agent properties.
   * @param arena Route and ETA storage.
   * @param out_requests Buffer to fill with new reroute requests.
   */
  void Tick(uint32_t current_time_sec, data_provider::AgentPool &pool,
            data_provider::RouteArena &arena,
            std::vector<traffic::common::net::RouteRequest> &out_requests,
            int reroute_tokens, std::span<uint8_t> excluded = {},
            std::span<const uint16_t> excluded_progress = {}) {
    // === PHASE 1: Hot Path Scan for delayed agents (AVX2-friendly) ===
    stuck_indices_.clear();
    const size_t agent_count = pool.Size();

    if (stuck_indices_.capacity() < agent_count) {
      stuck_indices_.reserve(agent_count);
    }

    if (last_route_request_time_.size() < agent_count) {
      last_route_request_time_.resize(agent_count, 0.0f);
    }
    if (last_route_request_edge_.size() < agent_count) {
      last_route_request_edge_.resize(agent_count, 0xFFFFFFFF);
    }

    const uint8_t *__restrict waiting = pool.is_waiting_route.data();
    const uint32_t *__restrict enter_times = pool.edge_enter_time_sec.data();
    const uint16_t *__restrict progress_idxs = pool.route_progress_idx.data();

    int tokens_left = reroute_tokens;

#pragma GCC ivdep
    for (size_t i = 0; i < agent_count; ++i) {
      // Only driving agents on physical road (exclude INACTIVE and VIRTUAL_BUFFER)
      if (i < excluded.size() && excluded[i]) {
        if (i < excluded_progress.size() && progress_idxs[i] == excluded_progress[i]) continue;
        excluded[i] = 0;
      }
      if (pool.IsPhysicalDriving(i))
      {
        // If agent is ALREADY waiting in the router queue, do not duplicate/flood
        // Исчерпанную эпоху не переиспользуем: агент сохраняет текущий маршрут.
        if (waiting[i] == 1 || pool.route_epoch[i] == std::numeric_limits<uint32_t>::max())
        {
          continue;
        }

        if (current_time_sec < enter_times[i]) continue;
        const uint32_t elapsed = current_time_sec - enter_times[i];

        const auto etas = arena.GetEtas(static_cast<uint32_t>(i));
        const auto exits = arena.GetExits(static_cast<uint32_t>(i));
        if (static_cast<size_t>(progress_idxs[i]) + 1 >= etas.size() || exits.size() != etas.size())
          continue;

        const uint32_t expected_duration = std::max(1u, exits[progress_idxs[i]] - etas[progress_idxs[i]]);
        const uint64_t allowed_time =
            (static_cast<uint64_t>(expected_duration) * TRAFFIC_MPR_TOLERANCE_NUM) /
            TRAFFIC_MPR_TOLERANCE_DEN;
            
        if (elapsed > allowed_time) {
          // Anti-Flood Cooldown: at least 60 sim-seconds between reroute requests on the same edge
          if (static_cast<float>(current_time_sec) - last_route_request_time_[i] >= 60.0f) {
            if (tokens_left > 0) {
              stuck_indices_.push_back(static_cast<uint32_t>(i));
              last_route_request_time_[i] = static_cast<float>(current_time_sec);
              last_route_request_edge_[i] = pool.current_edge[i];
              tokens_left--;
            }
          }
        }
      }
    }

    // === PHASE 2: Prepare reroute requests ===
    for (uint32_t idx : stuck_indices_) {
      pool.is_waiting_route[idx] = 1;
      pool.route_epoch[idx]++;
      
      last_route_request_edge_[idx] = pool.current_edge[idx];

      auto req = Snapshot(pool, idx, current_time_sec, pool.route_epoch[idx]);
      if (req.num_waypoints != 0) out_requests.push_back(req);
      else pool.is_waiting_route[idx] = 0;
    }
  }

  [[nodiscard]] static traffic::common::net::RouteRequest Snapshot(
      const data_provider::AgentPool& pool, uint32_t idx, double time_sec, uint32_t epoch) {
    traffic::common::net::RouteRequest req;
    req.agent_id = idx;
    req.epoch = epoch;
    req.current_time_sec = static_cast<uint32_t>(time_sec);
    req.snapshot_query_time_sec = time_sec;
    req.snapshot_current_edge = pool.current_edge[idx];
    req.snapshot_route_progress_idx = pool.route_progress_idx[idx];
    req.snapshot_next_waypoint_idx = pool.next_waypoint_idx[idx];
    req.snapshot_edge_enter_time_sec = pool.edge_enter_time_sec[idx];
    req.snapshot_position_m = pool.pos_meters[idx];
    req.snapshot_velocity_mps = pool.velocity_mps[idx];
    const auto count = pool.total_waypoints[idx];
    if (count == 0 || count > pool.waypoints[idx].size() || req.snapshot_next_waypoint_idx > count ||
        static_cast<size_t>(count - req.snapshot_next_waypoint_idx) >= req.waypoints.size()) return req;
    req.waypoints[req.num_waypoints++] = req.snapshot_current_edge;
    for (uint8_t w = req.snapshot_next_waypoint_idx; w < count; ++w)
      req.waypoints[req.num_waypoints++] = pool.waypoints[idx][w];
    return req;
  }

private:
  // Reusable buffers to maintain Zero-Allocation status in the hot cycle
  std::vector<uint32_t> stuck_indices_;
  std::vector<float> last_route_request_time_;
  std::vector<uint32_t> last_route_request_edge_;
};

} // namespace traffic::decision_engine
