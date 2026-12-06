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
  };

  [[nodiscard]] static Snapshot ValidateCapSnapshot(
      const traffic::data_provider::AgentPool& pool,
      const traffic::data_provider::RouteArena& routes,
      std::span<const std::uint32_t> live_volumes,
      const traffic::ExtendedAttributes* edge_attributes,
      const traffic::GraphView* graph,
      std::uint32_t hold_edge,
      std::uint32_t hold_occupancy,
      const std::vector<std::uint32_t>& cap_hold_queue,
      std::uint32_t configured_hold_capacity,
      const std::atomic<std::uint32_t>* queue_volumes = nullptr) {
    Snapshot result;
    const std::size_t n = pool.Size();
    const std::size_t edge_count = live_volumes.size();
    if (!HasSoaShape(pool) || edge_count == 0 || !graph ||
        !edge_attributes || !HasCsrShape(graph, edge_count) ||
        hold_edge == std::numeric_limits<std::uint32_t>::max() ||
        hold_edge >= edge_count || configured_hold_capacity == 0 ||
        live_volumes.empty()) {
      return result;
    }
    const std::uint32_t physical_hold_capacity = std::max<std::uint32_t>(
        1, edge_attributes[hold_edge].jam_capacity);
    result.effective_hold_capacity = std::min(configured_hold_capacity,
                                              physical_hold_capacity);
    if (result.effective_hold_capacity == 0 || hold_occupancy > result.effective_hold_capacity ||
        graph->row_ptr[hold_edge + 1] <= graph->row_ptr[hold_edge]) {
      return result;
    }

    result.agents.assign(n, {});
    std::vector<std::uint8_t> wait_membership(n, 0);
    std::vector<std::uint32_t> roster_counts(edge_count, 0);
    std::vector<std::uint32_t> queue_counts(edge_count, 0);
    std::vector<std::uint8_t> hold_membership(n, 0);

    // Exact FIFO membership and reverse positions.
    for (std::size_t position = 0; position < pool.spillback_wait_queue.size(); ++position) {
      const std::uint32_t id = pool.spillback_wait_queue[position];
      if (id >= n || wait_membership[id] ||
          pool.status[id] != traffic::data_provider::AgentStatus::ACTIVE_QUEUE ||
          pool.in_queue[id] == 0 ||
          pool.spillback_wait_position[id] != position) {
        return Snapshot{};
      }
      wait_membership[id] = 1;
    }

    // CAP_HOLD queue is also a bijection, not merely a one-way membership test.
    if (cap_hold_queue.size() != hold_occupancy) return Snapshot{};
    for (const std::uint32_t id : cap_hold_queue) {
      if (id >= n || hold_membership[id] ||
          pool.status[id] != traffic::data_provider::AgentStatus::CAP_HOLD) {
        return Snapshot{};
      }
      hold_membership[id] = 1;
    }

    for (std::size_t id = 0; id < n; ++id) {
      const auto status = pool.status[id];
      const bool is_queue = status == traffic::data_provider::AgentStatus::ACTIVE_QUEUE;
      const bool is_free = status == traffic::data_provider::AgentStatus::ACTIVE_FREE_FLOW;
      const bool is_hold = status == traffic::data_provider::AgentStatus::CAP_HOLD;
      const bool is_inactive = status == traffic::data_provider::AgentStatus::INACTIVE;
      const bool is_virtual = status == traffic::data_provider::AgentStatus::VIRTUAL_BUFFER;
      if (!(is_queue || is_free || is_hold || is_inactive || is_virtual)) return Snapshot{};

      const bool has_position = pool.spillback_wait_position[id] !=
          traffic::data_provider::AgentPool::kNoSpillbackWaitPosition;
      if ((is_queue != (pool.in_queue[id] != 0)) ||
          (is_queue != (wait_membership[id] != 0)) ||
          (has_position != (wait_membership[id] != 0)) ||
          ((!is_queue) && (pool.in_queue[id] != 0 || has_position)) ||
          (is_hold && (pool.in_queue[id] != 0 || has_position)) ||
          (hold_membership[id] != static_cast<std::uint8_t>(is_hold))) {
        return Snapshot{};
      }

      const bool owns_resource = is_queue || is_free || is_hold;
      const std::uint32_t edge = pool.current_edge[id];
      if (owns_resource && edge >= edge_count) return Snapshot{};
      if (owns_resource && live_volumes[edge] >= 0) ++roster_counts[edge];
      if (is_queue) ++queue_counts[edge];

      if (owns_resource && routes.agent_spans.size() <= id) return Snapshot{};
      const auto route = owns_resource
          ? routes.GetRoute(static_cast<std::uint32_t>(id)) : std::span<const traffic::EdgeID>{};
      const std::uint32_t progress = pool.route_progress_idx[id];
      if (owns_resource && progress >= route.size()) return Snapshot{};
      const std::uint32_t route_edge = owns_resource ? route[progress]
          : std::numeric_limits<std::uint32_t>::max();
      if ((is_queue || is_free) && route_edge != edge) return Snapshot{};
      if (is_hold && (edge != hold_edge || pool.cap_hold_edge[id] != hold_edge ||
                      pool.cap_hold_source_edge[id] != route_edge)) {
        return Snapshot{};
      }
      if (is_hold && pool.cap_hold_route_inserted[id] != 0) return Snapshot{};

      auto& view = result.agents[id];
      view.queued = is_queue;
      view.current_edge = edge;
      view.owns_resource = owns_resource;
      view.cap_hold = is_hold;
      view.next_edge = (owns_resource && progress + 1 < route.size())
          ? route[progress + 1]
          : std::numeric_limits<std::uint32_t>::max();
      view.has_physical_transition = HasCsrTransition(graph, edge_count, edge, view.next_edge);
    }

    // Every live vehicle must be represented exactly once and cannot exceed jam capacity.
    for (std::size_t edge = 0; edge < edge_count; ++edge) {
      const std::uint32_t jam = std::max<std::uint32_t>(1, edge_attributes[edge].jam_capacity);
      if (live_volumes[edge] > jam || roster_counts[edge] != live_volumes[edge]) return Snapshot{};
      if (queue_volumes && queue_volumes[edge].load(std::memory_order_relaxed) != queue_counts[edge])
        return Snapshot{};
    }
    if (!CapPolicy::HasConsistentWaitQueue(
            result.agents, pool.spillback_wait_queue, pool.spillback_wait_position,
            traffic::data_provider::AgentPool::kNoSpillbackWaitPosition) ||
        !CapPolicy::HasConsistentPhysicalOccupancy(
            result.agents, live_volumes.data(), edge_count, hold_edge, hold_occupancy) ||
        !CapPolicy::HasConsistentCapHoldQueue(
            result.agents, cap_hold_queue, hold_edge, hold_occupancy,
            result.effective_hold_capacity)) {
      return Snapshot{};
    }
    result.valid = true;
    for (auto& agent : result.agents) {
      // Natural exit is intentionally not inferred from a holder count. Without
      // an explicit legal-exit predicate, fail closed and keep the edge blocked.
      agent.has_natural_exit = false;
      if (agent.queued && agent.next_edge < edge_count) {
        const std::uint32_t capacity = std::max<std::uint32_t>(
            1, edge_attributes[agent.next_edge].jam_capacity);
        agent.next_edge_full = live_volumes[agent.next_edge] >= capacity;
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
      const std::atomic<std::uint32_t>* queue_volumes = nullptr) {
    const auto snapshot = ValidateCapSnapshot(
        pool, routes, live_volumes, edge_attributes, graph, hold_edge,
        hold_occupancy, cap_hold_queue, hold_capacity, queue_volumes);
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
      const traffic::data_provider::RouteArena& routes) noexcept {
    if (routes.agent_spans.size() > pool.Size()) return false;
    for (std::size_t id = 0; id < routes.agent_spans.size(); ++id) {
      const auto& span = routes.agent_spans[id];
      if (span.offset > routes.flat_edges.size() || span.offset > routes.flat_etas_sec.size() ||
          span.offset > routes.flat_exit_sec.size()) return false;
      const std::size_t end = static_cast<std::size_t>(span.offset) + span.length;
      const std::size_t cap_end = static_cast<std::size_t>(span.offset) + span.capacity;
      if (end < span.offset || cap_end < span.offset ||
          end > routes.flat_edges.size() || end > routes.flat_etas_sec.size() ||
          end > routes.flat_exit_sec.size() || cap_end > routes.flat_edges.size() ||
          cap_end > routes.flat_etas_sec.size() || cap_end > routes.flat_exit_sec.size())
        return false;
    }
    return true;
  }

  [[nodiscard]] static bool HasCsrShape(
      const traffic::GraphView* graph, std::size_t edge_count) noexcept {
    return graph && graph->row_ptr && graph->col_ind && graph->static_weights &&
           edge_count > 0 && graph->row_count >= edge_count;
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
