#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "data_provider/agent_pool.hpp"
#include "data_provider/route_arena.hpp"
#include "data_provider/strict_fifo_geometry.hpp"
#include "router/compute/cap_buffer_policy.hpp"

namespace traffic::core {

// Общая production-точка построения физического wait-for снимка CAP.
// Validator намеренно возвращает invalid отдельно от пустого (acyclic) графа:
// повреждённый снимок никогда не разрешает admission/release/return.
class StrictCapDetector {
 public:
  using CapPolicy = traffic::router::compute::CapBufferPolicy;

  struct Snapshot {
    bool valid = false;
    std::vector<typename CapPolicy::AgentView> agents;
    std::uint32_t effective_hold_capacity = 0;
    traffic::data_provider::StrictFifoGeometry geometry;
  };

  [[nodiscard]] static bool SupportsSingleLane(
      const traffic::ExtendedAttributes *attributes, const traffic::GraphView *graph,
      std::size_t edge_count, const float *lengths = nullptr,
      bool allow_multilane_as_single_fifo = false) noexcept {
    if (!attributes || !HasCsrShape(graph, edge_count) ||
        graph->row_ptr[0] != 0 || graph->row_ptr[edge_count] != graph->edge_count)
      return false;
    for (std::size_t edge = 0; edge < edge_count; ++edge) {
      const float length = lengths ? lengths[edge] : attributes[edge].length_m;
      if ((!allow_multilane_as_single_fifo && attributes[edge].lanes > 1) ||
          !std::isfinite(length) || length < 0.1f ||
          graph->row_ptr[edge] > graph->row_ptr[edge + 1] ||
          graph->row_ptr[edge + 1] > graph->edge_count)
        return false;
    }
    for (std::size_t i = 0; i < graph->edge_count; ++i)
      if (graph->col_ind[i] >= edge_count) return false;
    return true;
  }

  [[nodiscard]] static const Snapshot& ValidateCapSnapshot(
      const traffic::data_provider::AgentPool& pool,
      const traffic::data_provider::RouteArena& routes,
      std::span<const std::uint32_t> live_volumes,
      const traffic::ExtendedAttributes* edge_attributes,
      const traffic::GraphView* graph,
      std::uint32_t hold_edge,
      std::uint32_t hold_occupancy,
      const std::vector<std::uint32_t>& cap_hold_queue,
      std::uint32_t configured_hold_capacity,
      const std::atomic<std::uint32_t>* queue_volumes = nullptr,
      const float *lengths = nullptr,
      bool single_fifo_ignore_lanes = false,
      std::span<const std::uint32_t> edge_gate_capacities = {},
      std::span<const std::uint32_t> active_agents = {},
      bool build_geometry = true) {
    using traffic::data_provider::AgentPool;
    using traffic::data_provider::AgentStatus;
    using traffic::data_provider::IsAtEdgeBoundary;
    using traffic::data_provider::EdgeBoundaryTolerance;
    static thread_local Snapshot invalid_snap;
    invalid_snap.valid = false;
    static thread_local Snapshot result;
    static thread_local std::vector<std::uint32_t> prev_touched_agents;
    result.valid = false;
    result.effective_hold_capacity = 0;
    const std::size_t n = pool.Size();
    const std::size_t edge_count = live_volumes.size();
    static const void* cached_graph = nullptr;
    static std::size_t cached_edge_count = 0;
    static bool cached_ignore_lanes = false;
    static bool cached_supports_single_lane = false;
    bool supports_ok = false;
    if (graph == cached_graph && edge_count == cached_edge_count &&
        single_fifo_ignore_lanes == cached_ignore_lanes) {
      supports_ok = cached_supports_single_lane;
    } else {
      supports_ok = SupportsSingleLane(edge_attributes, graph, edge_count, lengths, single_fifo_ignore_lanes);
      cached_graph = graph;
      cached_edge_count = edge_count;
      cached_ignore_lanes = single_fifo_ignore_lanes;
      cached_supports_single_lane = supports_ok;
    }
    if (n >= UINT32_MAX || !HasSoaShape(pool) || !HasRouteShape(pool, routes, active_agents) ||
        (single_fifo_ignore_lanes && edge_gate_capacities.size() != edge_count) ||
        !supports_ok ||
        hold_edge >= edge_count || configured_hold_capacity == 0) {
      return result;
    }
    const std::uint32_t physical_hold_capacity = single_fifo_ignore_lanes
        ? edge_gate_capacities[hold_edge]
        : std::max<std::uint32_t>(1, edge_attributes[hold_edge].jam_capacity);
    if (single_fifo_ignore_lanes && configured_hold_capacity > physical_hold_capacity) {
      return result;
    }
    result.effective_hold_capacity = std::min(configured_hold_capacity,
                                              physical_hold_capacity);
    if (result.effective_hold_capacity == 0 || hold_occupancy > result.effective_hold_capacity ||
        graph->row_ptr[hold_edge + 1] <= graph->row_ptr[hold_edge]) {
      return result;
    }

    if (result.agents.size() != n) {
      result.agents.assign(n, {});
      prev_touched_agents.clear();
    } else {
      for (std::uint32_t id : prev_touched_agents) {
        if (id < n) result.agents[id] = {};
      }
      prev_touched_agents.clear();
    }
    static thread_local std::vector<std::uint32_t> wait_gen;
    static thread_local std::vector<std::uint32_t> hold_gen;
    static thread_local std::vector<std::uint32_t> roster_counts;
    static thread_local std::vector<std::uint32_t> queue_counts;
    static thread_local std::vector<std::uint32_t> edge_gen;
    static thread_local std::vector<std::uint32_t> touched_edges;
    touched_edges.clear();
    static thread_local std::uint32_t cur_gen = 1;
    if (wait_gen.size() < n) {
      wait_gen.assign(n, 0);
      hold_gen.assign(n, 0);
    }
    if (edge_gen.size() < edge_count) {
      edge_gen.assign(edge_count, 0);
      roster_counts.assign(edge_count, 0);
      queue_counts.assign(edge_count, 0);
    }
    ++cur_gen;
    if (cur_gen == 0) {
      std::fill(wait_gen.begin(), wait_gen.end(), 0);
      std::fill(hold_gen.begin(), hold_gen.end(), 0);
      std::fill(edge_gen.begin(), edge_gen.end(), 0);
      cur_gen = 1;
    }
    const std::uint32_t g = cur_gen;

    // Exact FIFO membership and reverse positions.
    for (std::size_t position = 0; position < pool.spillback_wait_queue.size(); ++position) {
      const std::uint32_t id = pool.spillback_wait_queue[position];
      if (id >= n || wait_gen[id] == g ||
          pool.status[id] != traffic::data_provider::AgentStatus::ACTIVE_QUEUE ||
          pool.in_queue[id] == 0 ||
          pool.spillback_wait_position[id] != position) {
        static thread_local Snapshot invalid_snap;
    invalid_snap.valid = false;
    return invalid_snap;
      }
      wait_gen[id] = g;
    }

    // CAP_HOLD queue is also a bijection, not merely a one-way membership test.
    if (cap_hold_queue.size() != hold_occupancy) return invalid_snap;
    for (const std::uint32_t id : cap_hold_queue) {
      if (id >= n || hold_gen[id] == g ||
          pool.status[id] != traffic::data_provider::AgentStatus::CAP_HOLD) {
        static thread_local Snapshot invalid_snap;
    invalid_snap.valid = false;
    return invalid_snap;
      }
      hold_gen[id] = g;
    }

    auto check_agent = [&](std::size_t id) -> bool {
      prev_touched_agents.push_back(static_cast<std::uint32_t>(id));
      const auto status = pool.status[id];
      const bool is_queue = status == traffic::data_provider::AgentStatus::ACTIVE_QUEUE;
      const bool is_free = status == traffic::data_provider::AgentStatus::ACTIVE_FREE_FLOW;
      const bool is_hold = status == traffic::data_provider::AgentStatus::CAP_HOLD;
      const bool is_inactive = status == traffic::data_provider::AgentStatus::INACTIVE;
      const bool is_virtual = status == traffic::data_provider::AgentStatus::VIRTUAL_BUFFER;
      if (!(is_queue || is_free || is_hold || is_inactive || is_virtual)) return false;

      const bool has_position = pool.spillback_wait_position[id] !=
          AgentPool::kNoSpillbackWaitPosition;
      const bool geometric = pool.in_queue[id] != 0;
      if (pool.in_queue[id] > 1 || is_virtual || (is_queue && !geometric) ||
          (geometric && !is_queue && !is_free) ||
          (is_queue != (wait_gen[id] == g)) ||
          (has_position != (wait_gen[id] == g)) ||
          ((hold_gen[id] == g) != is_hold))
        return false;

      if (is_inactive) {
        result.agents[id].owns_resource = false;
        return true;
      }
      const auto edge = pool.current_edge[id];
      if (edge >= edge_count || pool.total_waypoints[id] > pool.waypoints[id].size() ||
          pool.next_waypoint_idx[id] > pool.total_waypoints[id]) return false;
      const float length = lengths ? lengths[edge] : edge_attributes[edge].length_m;
      const float inverse = pool.inv_edge_length_m[id];
      const float pos = pool.pos_meters[id];
      if (!std::isfinite(inverse) || inverse <= 0.0f ||
          std::abs(1.0f - inverse * length) > inverse * EdgeBoundaryTolerance(length) ||
          !std::isfinite(pos) || pos < 0.0f ||
          pos > (single_fifo_ignore_lanes ? length : length + EdgeBoundaryTolerance(length)) ||
          (is_queue && !IsAtEdgeBoundary(pos, length)) ||
          (is_free && geometric && IsAtEdgeBoundary(pos, length))) return false;
      if (edge_gen[edge] != g) {
        edge_gen[edge] = g;
        roster_counts[edge] = 0;
        queue_counts[edge] = 0;
        touched_edges.push_back(edge);
      }
      ++roster_counts[edge];
      if (geometric) ++queue_counts[edge];

      const auto route = routes.GetRoute(static_cast<std::uint32_t>(id));
      const std::uint32_t progress = pool.route_progress_idx[id];
      if (route.empty()) {
        if (!is_free || !pool.is_waiting_route[id] || progress != 0) return false;
      } else {
        if (progress >= route.size() ||
            (!is_hold && route[progress] != edge)) return false;
        if (is_hold && (edge != hold_edge || pool.cap_hold_edge[id] != hold_edge ||
                        pool.cap_hold_source_edge[id] != route[progress] ||
                        pool.cap_hold_route_inserted[id] != 0 || progress + 1 >= route.size()))
          return false;
      }
      auto &view = result.agents[id];
      view.queued = is_queue;
      view.current_edge = edge;
      view.owns_resource = true;
      view.cap_hold = is_hold;
      const bool has_next = progress + 1 < route.size();
      view.next_edge = has_next ? route[progress + 1] : UINT32_MAX;
      view.has_physical_transition = has_next &&
          HasCsrTransition(graph, edge_count, edge, view.next_edge);
      if ((is_queue && !has_next) || (has_next && !view.has_physical_transition))
        return false;
      return true;
    };

    if (!active_agents.empty()) {
      prev_touched_agents.assign(active_agents.begin(), active_agents.end());
      bool all_ok = true;
      const std::size_t na = active_agents.size();
      const std::uint32_t* __restrict wait_gen_ptr = wait_gen.data();
      const std::uint32_t* __restrict hold_gen_ptr = hold_gen.data();
      auto* __restrict agents_ptr = result.agents.data();
      #if 0
      #pragma omp parallel for schedule(static, 256) reduction(&&:all_ok) if(na >= 1024)
      #endif
      for (std::size_t i = 0; i < na; ++i) {
        const std::uint32_t id = active_agents[i];
        if (id >= n) { all_ok = false; continue; }
        const auto status = pool.status[id];
        const bool is_queue = status == traffic::data_provider::AgentStatus::ACTIVE_QUEUE;
        const bool is_free = status == traffic::data_provider::AgentStatus::ACTIVE_FREE_FLOW;
        const bool is_hold = status == traffic::data_provider::AgentStatus::CAP_HOLD;
        const bool is_inactive = status == traffic::data_provider::AgentStatus::INACTIVE;
        const bool is_virtual = status == traffic::data_provider::AgentStatus::VIRTUAL_BUFFER;
        if (!(is_queue || is_free || is_hold || is_inactive || is_virtual)) { all_ok = false; continue; }

        const bool has_position = pool.spillback_wait_position[id] !=
            AgentPool::kNoSpillbackWaitPosition;
        const bool geometric = pool.in_queue[id] != 0;
        if (pool.in_queue[id] > 1 || is_virtual || (is_queue && !geometric) ||
            (geometric && !is_queue && !is_free) ||
            (is_queue != (wait_gen_ptr[id] == g)) ||
            (has_position != (wait_gen_ptr[id] == g)) ||
            ((hold_gen_ptr[id] == g) != is_hold)) {
          all_ok = false; continue;
        }
        if (is_inactive) {
          agents_ptr[id].owns_resource = false;
          continue;
        }
        const auto edge = pool.current_edge[id];
        if (edge >= edge_count || pool.total_waypoints[id] > pool.waypoints[id].size() ||
            pool.next_waypoint_idx[id] > pool.total_waypoints[id]) { all_ok = false; continue; }
        const float length = lengths ? lengths[edge] : edge_attributes[edge].length_m;
        const float inverse = pool.inv_edge_length_m[id];
        const float pos = pool.pos_meters[id];
        if (!std::isfinite(inverse) || inverse <= 0.0f ||
            std::abs(1.0f - inverse * length) > inverse * EdgeBoundaryTolerance(length) ||
            !std::isfinite(pos) || pos < 0.0f ||
            pos > (single_fifo_ignore_lanes ? length : length + EdgeBoundaryTolerance(length)) ||
            (is_queue && !IsAtEdgeBoundary(pos, length)) ||
            (is_free && geometric && IsAtEdgeBoundary(pos, length))) { all_ok = false; continue; }

        const auto route = routes.GetRoute(static_cast<std::uint32_t>(id));
        const std::uint32_t progress = pool.route_progress_idx[id];
        if (route.empty()) {
          if (!is_free || !pool.is_waiting_route[id] || progress != 0) { all_ok = false; continue; }
        } else {
          if (progress >= route.size() ||
              (!is_hold && route[progress] != edge)) { all_ok = false; continue; }
          if (is_hold && (edge != hold_edge || pool.cap_hold_edge[id] != hold_edge ||
                          pool.cap_hold_source_edge[id] != route[progress] ||
                          pool.cap_hold_route_inserted[id] != 0 || progress + 1 >= route.size())) {
            all_ok = false; continue;
          }
        }
        auto &view = agents_ptr[id];
        view.queued = is_queue;
        view.current_edge = edge;
        view.owns_resource = true;
        view.cap_hold = is_hold;
        const bool has_next = progress + 1 < route.size();
        view.next_edge = has_next ? route[progress + 1] : UINT32_MAX;
        view.has_physical_transition = has_next &&
            HasCsrTransition(graph, edge_count, edge, view.next_edge);
        if ((is_queue && !has_next) || (has_next && !view.has_physical_transition)) {
          all_ok = false; continue;
        }
      }
      if (!all_ok) return invalid_snap;
      for (const std::uint32_t id : active_agents) {
        if (pool.status[id] == traffic::data_provider::AgentStatus::INACTIVE) continue;
        const std::uint32_t edge = pool.current_edge[id];
        if (edge_gen[edge] != g) {
          edge_gen[edge] = g;
          roster_counts[edge] = 0;
          queue_counts[edge] = 0;
          touched_edges.push_back(edge);
        }
        ++roster_counts[edge];
        if (pool.in_queue[id] != 0) ++queue_counts[edge];
      }
      if (build_geometry && !result.geometry.Build(pool, edge_count, active_agents)) return invalid_snap;
    } else {
      for (std::size_t id = 0; id < n; ++id) {
        if (!check_agent(id)) return invalid_snap;
      }
      if (build_geometry && !result.geometry.Build(pool, edge_count)) return invalid_snap;
    }
    if (build_geometry) {
      for (uint32_t id : pool.spillback_wait_queue)
        if (result.geometry.head[pool.current_edge[id]] != id) return invalid_snap;
    }

    // Геометрическая очередь входит в физическую занятость, но не в список CAP.
    const std::uint32_t* __restrict lv_ptr = live_volumes.data();
    if (!active_agents.empty()) {
      std::uint64_t total_live_sum = 0;
      for (std::size_t edge = 0; edge < edge_count; ++edge) {
        total_live_sum += lv_ptr[edge];
      }
      std::uint64_t total_queue_sum = 0;
      if (queue_volumes) {
        for (std::size_t edge = 0; edge < edge_count; ++edge) {
          total_queue_sum += queue_volumes[edge].load(std::memory_order_relaxed);
        }
      }
      std::uint64_t touched_rc_sum = 0;
      std::uint64_t touched_qc_sum = 0;
      for (const std::uint32_t edge : touched_edges) {
        const std::uint32_t rc = roster_counts[edge];
        const std::uint32_t qc = queue_counts[edge];
        const std::uint32_t jam = (single_fifo_ignore_lanes && edge_gate_capacities.size() == edge_count)
            ? edge_gate_capacities[edge]
            : std::max<std::uint32_t>(1, edge_attributes[edge].jam_capacity);
        if (lv_ptr[edge] > jam || rc != lv_ptr[edge]) return invalid_snap;
        if (queue_volumes && queue_volumes[edge].load(std::memory_order_relaxed) != qc) {
          return invalid_snap;
        }
        touched_rc_sum += rc;
        touched_qc_sum += qc;
      }
      if (touched_rc_sum != total_live_sum || (queue_volumes && touched_qc_sum != total_queue_sum)) {
        return invalid_snap;
      }
    } else {
      for (std::size_t edge = 0; edge < edge_count; ++edge) {
        const std::uint32_t rc = (edge_gen[edge] == g) ? roster_counts[edge] : 0U;
        const std::uint32_t qc = (edge_gen[edge] == g) ? queue_counts[edge] : 0U;
        const std::uint32_t jam = (single_fifo_ignore_lanes && edge_gate_capacities.size() == edge_count)
            ? edge_gate_capacities[edge]
            : std::max<std::uint32_t>(1, edge_attributes[edge].jam_capacity);
        if (lv_ptr[edge] > jam || rc != lv_ptr[edge]) return invalid_snap;
        if (queue_volumes && queue_volumes[edge].load(std::memory_order_relaxed) != qc) {
          return invalid_snap;
        }
      }
    }
    const bool wq_ok = CapPolicy::HasConsistentWaitQueue(
        result.agents, pool.spillback_wait_queue, pool.spillback_wait_position,
        traffic::data_provider::AgentPool::kNoSpillbackWaitPosition, active_agents);
    const bool occ_ok = !active_agents.empty() ? true : CapPolicy::HasConsistentPhysicalOccupancy(
        result.agents, live_volumes.data(), edge_count, hold_edge, hold_occupancy);
    const bool hold_ok = CapPolicy::HasConsistentCapHoldQueue(
        result.agents, cap_hold_queue, hold_edge, hold_occupancy,
        result.effective_hold_capacity);
    if (!wq_ok || !occ_ok || !hold_ok) {
      return invalid_snap;
    }
    result.valid = true;
    auto update_agent_next_full = [&](auto& agent) {
      agent.has_natural_exit = false;
      if (agent.queued) {
        const auto edge = agent.next_edge;
        const auto capacity = (single_fifo_ignore_lanes && edge_gate_capacities.size() == edge_count)
            ? edge_gate_capacities[edge]
            : std::max<std::uint32_t>(1, edge_attributes[edge].jam_capacity);
        agent.next_edge_full = edge != agent.current_edge && live_volumes[edge] >= capacity;
      }
    };
    if (!active_agents.empty()) {
      for (std::uint32_t id : active_agents) {
        if (id < result.agents.size()) update_agent_next_full(result.agents[id]);
      }
    } else {
      for (auto& agent : result.agents) {
        update_agent_next_full(agent);
      }
    }
    return result;
  }

  [[nodiscard]] static bool HasWaitForCycle(
      const traffic::data_provider::AgentPool& pool,
      const traffic::data_provider::RouteArena& routes,
      std::span<const std::uint32_t> live_volumes,
      const traffic::ExtendedAttributes* edge_attributes,
      const traffic::GraphView* graph,
      std::uint32_t hold_edge,
      std::uint32_t hold_occupancy,
      const std::vector<std::uint32_t>& cap_hold_queue,
      std::uint32_t hold_capacity,
      const std::atomic<std::uint32_t>* queue_volumes = nullptr,
      const float *lengths = nullptr,
      bool single_fifo_ignore_lanes = false,
      std::span<const std::uint32_t> edge_gate_capacities = {},
      std::span<const std::uint32_t> active_agents = {},
      bool build_geometry = true) {
    const auto snapshot = ValidateCapSnapshot(
        pool, routes, live_volumes, edge_attributes, graph, hold_edge,
        hold_occupancy, cap_hold_queue, hold_capacity, queue_volumes, lengths,
        single_fifo_ignore_lanes, edge_gate_capacities);
    return snapshot.valid &&
           CapPolicy::HasWaitForCycle(snapshot.agents, pool.spillback_wait_queue);
  }

 private:
  [[nodiscard]] static bool HasSoaShape(const traffic::data_provider::AgentPool& pool) noexcept {
    const std::size_t n = pool.Size();
    return pool.velocity_mps.size() == n && pool.inv_edge_length_m.size() == n &&
        pool.current_edge.size() == n && pool.route_progress_idx.size() == n &&
        pool.edge_enter_time_sec.size() == n && pool.waypoints.size() == n &&
        pool.total_waypoints.size() == n && pool.next_waypoint_idx.size() == n &&
        pool.status.size() == n && pool.is_waiting_route.size() == n &&
        pool.in_queue.size() == n && pool.route_epoch.size() == n &&
        pool.home_edge.size() == n && pool.work_edge.size() == n &&
        pool.population_type.size() == n && pool.schedule_offset_sec.size() == n &&
        pool.spillback_start_time_sec.size() == n &&
        pool.virtual_buffer_entry_time_sec.size() == n &&
        pool.virtual_buffer_edges_count.size() == n &&
        pool.spillback_wait_position.size() == n && pool.cap_hold_edge.size() == n &&
        pool.cap_hold_source_edge.size() == n && pool.cap_hold_route_inserted.size() == n &&
        pool.cap_hold_entry_time_sec.size() == n;
  }

  [[nodiscard]] static bool HasRouteShape(
      const traffic::data_provider::AgentPool& pool,
      const traffic::data_provider::RouteArena& routes,
      std::span<const std::uint32_t> active_agents = {}) noexcept {
    if (routes.agent_spans.size() > pool.Size()) return false;
    auto check_span = [&](std::size_t id) -> bool {
      const auto& span = routes.agent_spans[id];
      if (span.offset > routes.flat_edges.size() || span.offset > routes.flat_etas_sec.size() ||
          span.offset > routes.flat_exit_sec.size()) return false;
      const std::size_t end = static_cast<std::size_t>(span.offset) + span.length;
      const std::size_t cap_end = static_cast<std::size_t>(span.offset) + span.capacity;
      if (span.length > span.capacity || end < span.offset || cap_end < span.offset ||
          end > routes.flat_edges.size() || end > routes.flat_etas_sec.size() ||
          end > routes.flat_exit_sec.size() || cap_end > routes.flat_edges.size() ||
          cap_end > routes.flat_etas_sec.size() || cap_end > routes.flat_exit_sec.size())
        return false;
      return true;
    };
    if (routes.agent_spans.size() > 4096 && !active_agents.empty()) {
      for (const std::uint32_t id : active_agents) {
        if (id < routes.agent_spans.size() && !check_span(id)) return false;
      }
    } else {
      for (std::size_t id = 0; id < routes.agent_spans.size(); ++id) {
        if (!check_span(id)) return false;
      }
    }
    return true;
  }

  [[nodiscard]] static bool HasCsrShape(
      const traffic::GraphView* graph, std::size_t edge_count) noexcept {
    return graph && graph->row_ptr && graph->col_ind && graph->static_weights &&
           edge_count > 0 && graph->row_count == edge_count;
  }

  [[nodiscard]] static bool HasCsrTransition(
      const traffic::GraphView* graph, std::size_t edge_count,
      std::uint32_t source, std::uint32_t destination) noexcept {
    if (!HasCsrShape(graph, edge_count) || source >= edge_count ||
        destination >= edge_count ||
        destination == std::numeric_limits<std::uint32_t>::max()) return false;
    const std::uint32_t begin = graph->row_ptr[source];
    const std::uint32_t end = graph->row_ptr[source + 1];
    if (end < begin) return false;
    for (std::uint32_t i = begin; i < end; ++i)
      if (graph->col_ind[i] == destination) return true;
    return false;
  }
};

}  // namespace traffic::core
