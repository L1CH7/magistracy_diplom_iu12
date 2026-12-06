#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "agent_pool.hpp"

namespace traffic::data_provider {

[[nodiscard]] inline uint32_t ComputeSingleFifoGateCapacity(float length_m) noexcept {
  const double len = std::isfinite(length_m) ? std::max(0.0, static_cast<double>(length_m)) : 0.0;
  return 1u + static_cast<uint32_t>(std::floor(len / static_cast<double>(TRAFFIC_CAR_LENGTH_M)));
}

[[nodiscard]] inline float EdgeBoundaryTolerance(float length) noexcept {
  return std::max(8.0f * std::numeric_limits<float>::epsilon() *
                      std::max(std::abs(length), 1.0f),
                  1.0e-5f);
}

[[nodiscard]] inline bool IsAtEdgeBoundary(float pos, float length) noexcept {
  return std::isfinite(pos) && std::isfinite(length) && length > 0.0f &&
         length - pos <= EdgeBoundaryTolerance(length);
}

// Порядок физических владельцев на начало фазы. Меняется только удалением
// головы и добавлением в конец; движение не переставляет владельцев.
// CAP_HOLD тоже физический владелец. На ребре короче машины допустим один
// владелец: положительный зазор для второго въезда на нулевую отметку недостижим.
struct StrictFifoGeometry {
  static constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();
  static constexpr float kGap = static_cast<float>(TRAFFIC_CAR_LENGTH_M);
  static_assert(kGap > 0.0f);
  std::vector<uint32_t> head, tail, next;
  std::vector<uint32_t> touched_edges_;
  std::vector<uint32_t> owners_buf_;
  const ExtendedAttributes *edge_attrs_ = nullptr;
  static inline const ExtendedAttributes *g_lane_edge_attrs = nullptr;

  static void SetLaneEdgeAttrs(const ExtendedAttributes *attrs) noexcept {
    g_lane_edge_attrs = attrs;
  }

  [[nodiscard]] static bool LanePhysicsEnabled() noexcept {
    static const bool enabled = []() {
      const char *env = std::getenv("TRAFFIC_LANE_PHYSICS");
      return env && std::atoi(env) != 0;
    }();
    return enabled;
  }

  [[nodiscard]] float EdgeGap(EdgeID edge) const noexcept {
    const ExtendedAttributes *attrs = edge_attrs_ ? edge_attrs_ : g_lane_edge_attrs;
    if (LanePhysicsEnabled() && attrs != nullptr) {
      const uint32_t lanes = std::max<uint32_t>(1u, attrs[edge].lanes);
      return kGap / static_cast<float>(lanes);
    }
    return kGap;
  }

  // Перед Build проверены размеры полей, ID рёбер и конечность координат.
  [[nodiscard]] bool Build(const AgentPool &pool, std::size_t edge_count,
                           const ExtendedAttributes *edge_attrs = nullptr) {
    edge_attrs_ = edge_attrs;
    if (head.size() != edge_count) {
      head.assign(edge_count, kNone);
      tail.assign(edge_count, kNone);
      touched_edges_.clear();
    } else {
      for (uint32_t e : touched_edges_) {
        head[e] = kNone;
        tail[e] = kNone;
      }
      touched_edges_.clear();
    }
    if (next.size() < pool.Size()) {
      next.resize(pool.Size(), kNone);
    }
    for (uint32_t id = 0; id < pool.Size(); ++id) {
      if (!pool.IsPhysicalDriving(id) && pool.status[id] != AgentStatus::CAP_HOLD)
        continue;
      const auto edge = pool.current_edge[id];
      const float pos = pool.pos_meters[id];
      const float gap = EdgeGap(edge);
      uint32_t prev = kNone;
      uint32_t cur = head[edge];
      while (cur != kNone && pool.pos_meters[cur] >= pos) {
        prev = cur;
        cur = next[cur];
      }
      if (prev != kNone && static_cast<double>(pool.pos_meters[prev]) - pos < gap)
        return false;
      if (cur != kNone && static_cast<double>(pos) - pool.pos_meters[cur] < gap)
        return false;
      next[id] = cur;
      if (prev == kNone) {
        head[edge] = id;
        if (cur == kNone) {
          touched_edges_.push_back(edge);
        }
      } else {
        next[prev] = id;
      }
      if (cur == kNone) {
        tail[edge] = id;
      }
    }
    return true;
  }

  [[nodiscard]] bool Build(const AgentPool &pool, std::size_t edge_count,
                           std::span<const uint32_t> active_agents) {
    if (head.size() != edge_count) {
      head.assign(edge_count, kNone);
      tail.assign(edge_count, kNone);
      touched_edges_.clear();
    } else {
      for (uint32_t e : touched_edges_) {
        head[e] = kNone;
        tail[e] = kNone;
      }
      touched_edges_.clear();
    }
    if (next.size() < pool.Size()) next.resize(pool.Size(), kNone);
    for (uint32_t id : active_agents) {
      next[id] = kNone;
      if (!(pool.IsPhysicalDriving(id) || pool.status[id] == AgentStatus::CAP_HOLD)) continue;
      const auto edge = pool.current_edge[id];
      const float pos = pool.pos_meters[id];
      if (head[edge] == kNone) {
        touched_edges_.push_back(edge);
        head[edge] = id;
        tail[edge] = id;
      } else if (pos <= pool.pos_meters[tail[edge]]) {
        next[tail[edge]] = id;
        tail[edge] = id;
      } else if (pos > pool.pos_meters[head[edge]]) {
        next[id] = head[edge];
        head[edge] = id;
      } else {
        uint32_t prev = head[edge];
        uint32_t cur = next[prev];
        while (cur != kNone && pos <= pool.pos_meters[cur]) {
          prev = cur;
          cur = next[cur];
        }
        next[id] = cur;
        next[prev] = id;
      }
    }
    for (uint32_t edge : touched_edges_) {
      const float gap = EdgeGap(edge);
      uint32_t leader = head[edge];
      uint32_t cur = next[leader];
      while (cur != kNone) {
        if (static_cast<double>(pool.pos_meters[leader]) - pool.pos_meters[cur] < gap)
          return false;
        leader = cur;
        cur = next[cur];
      }
    }
    return true;
  }

  [[nodiscard]] static float Behind(float leader_pos, float gap = kGap) noexcept {
    const double exact = static_cast<double>(leader_pos) - static_cast<double>(gap);
    const float rounded = static_cast<float>(exact);
    return rounded > exact ? std::nextafter(rounded, -std::numeric_limits<float>::infinity())
                           : rounded;
  }

  [[nodiscard]] bool CanEnter(const AgentPool &pool, EdgeID edge, uint32_t load,
                             uint32_t capacity, uint32_t departing = kNone) const noexcept {
    if (edge >= head.size()) return false;
    const bool same_edge = departing != kNone && head[edge] == departing;
    if ((same_edge && load == 0) || load - static_cast<uint32_t>(same_edge) >= capacity)
      return false;
    const uint32_t rear = tail[edge];
    return rear == kNone || (same_edge && rear == departing) || pool.pos_meters[rear] >= EdgeGap(edge);
  }

  void PopHead(EdgeID edge, uint32_t id) noexcept {
    head[edge] = next[id];
    next[id] = kNone;
    if (head[edge] == kNone) tail[edge] = kNone;
  }

  void Append(EdgeID edge, uint32_t id) noexcept {
    if (tail[edge] == kNone) {
      touched_edges_.push_back(edge);
      head[edge] = id;
    } else {
      next[tail[edge]] = id;
    }
    tail[edge] = id;
  }
};

} // namespace traffic::data_provider
