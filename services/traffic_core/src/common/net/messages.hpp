#pragma once

#include <array>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "common/graph_types.hpp"

namespace traffic::common::net {

static constexpr uint32_t MAX_ROUTE_PATH = TRAFFIC_MAX_ROUTE_PATH;

[[nodiscard]] constexpr bool IsRoutePathAdmissible(size_t path_size,
                                                   size_t eta_size) noexcept {
  return path_size > 0 && path_size <= MAX_ROUTE_PATH && path_size == eta_size;
}

[[nodiscard]] inline bool AreRouteTimesAdmissible(
    std::span<const traffic::AbsoluteTime> entries,
    std::span<const traffic::AbsoluteTime> exits) noexcept {
  if (entries.size() != exits.size()) return false;
  for (size_t i = 0; i < entries.size(); ++i) {
    if (exits[i] < entries[i] || (i > 0 && entries[i] < exits[i - 1])) return false;
  }
  return true;
}

// Маршрут — последовательность NodeID, включая начало и конец. В формате
// графа binary_dumper.cpp каждая плотная вершина соответствует одному eb_node
// (физическому сегменту): один и тот же ram_nodes_ после упорядочивания
// сериализуется в attributes.bin и geometry_flat.bin, а его плотные ID
// используются как концы дуг CSR. Поэтому путь индексирует физический сегмент
// тождественным ID вершины; CSR E — число переходов, а не число сегментов.
// Проверка физического домена ниже закрывает некорректные/несогласованные дампы.
[[nodiscard]] inline bool IsNodeInclusiveRouteAdmissible(
    std::span<const traffic::NodeID> path,
    traffic::NodeID source,
    traffic::NodeID target,
    size_t physical_edge_count,
    size_t eta_count,
    bool response_success = true) noexcept {
  if (!response_success || !IsRoutePathAdmissible(path.size(), eta_count) ||
      path.front() != source || path.back() != target) {
    return false;
  }
  const size_t max_size = std::numeric_limits<size_t>::max();
  if (path.size() > max_size / (sizeof(traffic::NodeID) + sizeof(traffic::EdgeWeight))) return false;
  const size_t row_count = static_cast<size_t>(physical_edge_count) + 1;
  if (row_count > (max_size - 2 * sizeof(uint32_t)) / sizeof(traffic::EdgeID)) return false;
  return std::all_of(path.begin(), path.end(),
                     [physical_edge_count](traffic::NodeID id) {
                       return static_cast<size_t>(id) < physical_edge_count;
                     });
}


/**
 * @brief Zero-overhead request for path computation.
 */
struct RouteRequest {
  uint32_t agent_id = 0;
  uint32_t epoch = 0;
  uint32_t trip_epoch = 0;
  uint64_t demand_ordinal = 0;
  std::array<traffic::EdgeID, 16> waypoints{};
  uint8_t num_waypoints = 0;
  uint16_t asf = 1;
  uint32_t current_time_sec = 0;
  traffic::EdgeID snapshot_current_edge = traffic::INVALID_NODE;
  uint16_t snapshot_route_progress_idx = 0;
  uint8_t snapshot_next_waypoint_idx = 0;
  uint32_t snapshot_edge_enter_time_sec = 0;
  float snapshot_position_m = 0.0f;
  float snapshot_velocity_mps = 0.0f;
  double snapshot_query_time_sec = 0.0;
  double source_remaining_sec = -1.0;
};

/**
 * @brief Response from Router containing computed path and projected arrival
 * times (ETAs). Must be Trivially Copyable for high-performance memcpy-based
 * transport.
 */
struct RouteResponse {
  uint32_t agent_id;
  uint32_t epoch;
  uint32_t trip_epoch;
  uint64_t demand_ordinal;
  uint16_t path_len;
  uint16_t eta_len;
  uint16_t exit_len;
  bool success;

  std::array<traffic::EdgeID, MAX_ROUTE_PATH> path;
  std::array<uint32_t, MAX_ROUTE_PATH> edge_etas_sec;
  std::array<uint32_t, MAX_ROUTE_PATH> edge_exits_sec;

  // Profiling metrics (only active when enabled)
  uint32_t visited_nodes_count;
  uint64_t route_cycles;
};

} // namespace traffic::common::net
