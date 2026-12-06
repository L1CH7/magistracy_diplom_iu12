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

  // Перед Build проверены размеры полей, ID рёбер и конечность координат.
  [[nodiscard]] bool Build(const AgentPool &pool, std::size_t edge_count) {
    head.assign(edge_count, kNone);
    tail.assign(edge_count, kNone);
    next.assign(pool.Size(), kNone);
    touched_edges_.clear();
    std::vector<uint32_t> owners;
    for (uint32_t id = 0; id < pool.Size(); ++id) {
      if (pool.IsPhysicalDriving(id) || pool.status[id] == AgentStatus::CAP_HOLD)
        owners.push_back(id);
    }
    std::sort(owners.begin(), owners.end(), [&](uint32_t a, uint32_t b) {
      if (pool.current_edge[a] != pool.current_edge[b])
        return pool.current_edge[a] < pool.current_edge[b];
      return pool.pos_meters[a] > pool.pos_meters[b];
    });
    for (uint32_t id : owners) {
      const auto edge = pool.current_edge[id];
      const auto leader = tail[edge];
      if (leader == kNone) touched_edges_.push_back(edge);
      if (leader != kNone &&
          static_cast<double>(pool.pos_meters[leader]) - pool.pos_meters[id] < kGap)
        return false;
      Append(edge, id);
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
    owners_buf_.clear();
    for (uint32_t id : active_agents) {
      next[id] = kNone;
      if (pool.IsPhysicalDriving(id) || pool.status[id] == AgentStatus::CAP_HOLD)
        owners_buf_.push_back(id);
    }
    std::sort(owners_buf_.begin(), owners_buf_.end(), [&](uint32_t a, uint32_t b) {
      if (pool.current_edge[a] != pool.current_edge[b])
        return pool.current_edge[a] < pool.current_edge[b];
      return pool.pos_meters[a] > pool.pos_meters[b];
    });
    for (uint32_t id : owners_buf_) {
      const auto edge = pool.current_edge[id];
      const auto leader = tail[edge];
      if (leader == kNone) touched_edges_.push_back(edge);
      if (leader == kNone) touched_edges_.push_back(edge);
      if (leader != kNone &&
          static_cast<double>(pool.pos_meters[leader]) - pool.pos_meters[id] < kGap)
        return false;
      Append(edge, id);
    }
    return true;
  }

  [[nodiscard]] static float Behind(float leader_pos) noexcept {
    const double exact = static_cast<double>(leader_pos) - kGap;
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
    return rear == kNone || (same_edge && rear == departing) || pool.pos_meters[rear] >= kGap;
  }

  void PopHead(EdgeID edge, uint32_t id) noexcept {
    head[edge] = next[id];
    next[id] = kNone;
    if (head[edge] == kNone) tail[edge] = kNone;
  }

  void Append(EdgeID edge, uint32_t id) noexcept {
    if (tail[edge] == kNone) head[edge] = id;
    else next[tail[edge]] = id;
    tail[edge] = id;
  }
};

} // namespace traffic::data_provider
