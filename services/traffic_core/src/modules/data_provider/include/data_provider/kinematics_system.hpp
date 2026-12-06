#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <limits>
#include <vector>
#include <unordered_map>

#include "agent_pool.hpp"
#include "common/graph_types.hpp"
#include "common/hyperbolic_cost.hpp"
#include "deadlock_mitigation_system.hpp"
#include "physics_context.hpp"
#include "route_arena.hpp"

namespace traffic::data_provider {

/**
 * @brief Вычисляет скорость входа на ребро из общего clipped-Davidson tau.
 * Время tau совпадает с routing contract; жёсткий jam-cap проверяется отдельно
 * в ProcessTransitions.
 * @param edge_id  Ребро.
 * @param ctx      Контекст физики и текущих объёмов.
 * @param length_m Физическая длина ребра в метрах.
 * @return Скорость L/tau в м/с, либо ноль при некорректном tau.
 */
[[nodiscard]] inline float ComputeEdgeEntrySpeed(traffic::EdgeID edge_id,
                                                 const PhysicsContext &ctx,
                                                 float length_m) noexcept {
  return ComputeHyperbolicEdgeSpeed(edge_id, ctx, length_m);
}

/**
 * @brief Candidate for edge transition sorting.
 */
struct TransitionCandidate {
  uint32_t agent_idx;
  uint32_t edge_id;
  float pos;

  bool operator<(const TransitionCandidate &other) const noexcept {
    if (edge_id != other.edge_id) {
      return edge_id < other.edge_id;
    }
    return pos > other.pos; // Сортировка по убыванию позиции (для FIFO)
  }
};

/** Проверка границы ребра по остатку длины с float32-допуском. */
[[nodiscard]] inline float EdgeBoundaryTolerance(float edge_len) noexcept {
  return std::max(8.0f * std::numeric_limits<float>::epsilon() *
                      std::max(std::abs(edge_len), 1.0f),
                  1.0e-5f);
}

[[nodiscard]] inline bool IsAtEdgeBoundary(float pos,
                                            float edge_len) noexcept {
  if (!std::isfinite(edge_len) || edge_len <= 0.0f ||
      !std::isfinite(pos)) {
    return false;
  }
  return pos >= edge_len || edge_len - pos <= EdgeBoundaryTolerance(edge_len);
}

/**
 * @brief Zero-overhead simulation engine.
 * Implements hardware-optimized loops and topological transitions.
 */
class KinematicsSystem {
public:
  KinematicsSystem(AgentPool &pool, RouteArena &arena)
      : pool_(pool), arena_(arena), mitigation_system_(pool, arena) {}

  /**
   * @brief Updates position for all active agents.
   * Uses SIMD-friendly loops and precalculated inverse lengths to maximize
   * throughput.
   * @param dt Elapsed time in seconds.
   */
  void AdvanceKinematics(float dt, const PhysicsContext &ctx = {}) noexcept {
    const size_t agent_count = pool_.Size();
    if (transition_timing_.size() != agent_count) {
      transition_timing_.resize(agent_count);
    }
    for (auto &timing : transition_timing_) {
      timing.valid = false;
    }
    if (agent_count == 0) {
      return;
    }

    float *__restrict pos = pool_.pos_meters.data();
    float *__restrict vel = pool_.velocity_mps.data();
    const AgentStatus *__restrict status = pool_.status.data();
    const traffic::EdgeID *__restrict current_edges = pool_.current_edge.data();
    const float *__restrict inv_len = pool_.inv_edge_length_m.data();

    for (size_t agent_idx = 0; agent_idx < agent_count; ++agent_idx) {
      if (status[agent_idx] == AgentStatus::CAP_HOLD) {
        // Длину объездного ребра нельзя проехать мгновенно в фазе возврата.
        const float length = 1.0f / inv_len[agent_idx];
        const float speed = ComputeEdgeEntrySpeed(current_edges[agent_idx], ctx, length);
        pos[agent_idx] = std::min(length, pos[agent_idx] + dt * speed);
        vel[agent_idx] = pos[agent_idx] < length ? speed : 0.0f;
        continue;
      }
      if (status[agent_idx] == AgentStatus::INACTIVE ||
          status[agent_idx] == AgentStatus::VIRTUAL_BUFFER) {
        continue;
      }

      traffic::EdgeID current_edge = current_edges[agent_idx];
      const float edge_len = 1.0f / inv_len[agent_idx];
      const float initial_pos = pos[agent_idx];

      // 1. Вычисляем длину физической очереди на ребре в пространстве агентов
      // (Agent Space)
      uint32_t queue_size = 0;
      if (ctx.queue_volumes) {
        queue_size =
            ctx.queue_volumes[current_edge].load(std::memory_order_relaxed);
      }

      uint8_t lanes = 1;
      if (ctx.edge_attributes) {
        lanes = ctx.edge_attributes[current_edge].lanes;
        if (lanes == 0)
          lanes = 1;
      }

      float queue_length_m = static_cast<float>(queue_size) *
                             static_cast<float>(TRAFFIC_CAR_LENGTH_M) /
                             static_cast<float>(lanes);

      // 2. Виртуальная стоп-линия (хвост пробки)
      float stop_line_m = std::max(0.0f, edge_len - queue_length_m);

      // Одна clipped-Davidson tau задаёт скорость и в свободном режиме,
      // и внутри очереди. Жёсткое ограничение вместимости остаётся в переходах.
      const float edge_speed =
          ComputeEdgeEntrySpeed(current_edge, ctx, edge_len);
      float agent_speed = edge_speed;

      // 3. Кинематика (физическая скорость L/tau для обоих режимов)
      if (!pool_.in_queue[agent_idx] && pos[agent_idx] < stop_line_m - 1.0f) {
        if (pool_.status[agent_idx] == AgentStatus::ACTIVE_QUEUE &&
            (!pool_.in_queue[agent_idx] ||
             pool_.spillback_start_time_sec[agent_idx] == 0)) {
          if (pool_.in_queue[agent_idx]) {
            // Нулевое время допустимо на старте модели; место очереди
            // принадлежит агенту, поэтому только запускаем его таймер.
            pool_.spillback_start_time_sec[agent_idx] = ctx.current_time_sec;
          } else {
            // Без собственного места в очереди дедлок-таймер неприменим.
            pool_.RemoveSpillbackWait(static_cast<uint32_t>(agent_idx));
            pool_.spillback_start_time_sec[agent_idx] = 0;
            pool_.status[agent_idx] = AgentStatus::ACTIVE_FREE_FLOW;
          }
        }
        agent_speed = edge_speed;

        const float new_pos = pos[agent_idx] + agent_speed * dt;

        // Если агент доехал до хвоста пробки в этом тике, он вступает в очередь.
        if (queue_size > 0 && new_pos >= stop_line_m) {
          pos[agent_idx] = stop_line_m;
          pool_.in_queue[agent_idx] = 1;
          if (ctx.queue_volumes) {
            ctx.queue_volumes[current_edge].fetch_add(
                1, std::memory_order_relaxed);
          }
          vel[agent_idx] = edge_speed;
        } else {
          pos[agent_idx] = new_pos;
          vel[agent_idx] = agent_speed;
        }
      } else {
        agent_speed = edge_speed;
        pos[agent_idx] += agent_speed * dt;
        vel[agent_idx] = agent_speed;
      }

      if (pool_.IsPhysicalDriving(agent_idx) &&
          IsAtEdgeBoundary(pos[agent_idx], edge_len)) {
        transition_timing_[agent_idx].sort_pos = pos[agent_idx];
        const float speed_for_timing = std::max(agent_speed, 1.0e-6f);
        const float distance_to_boundary =
            std::max(0.0f, edge_len - initial_pos);
        const float raw_time_to_boundary =
            distance_to_boundary / speed_for_timing;
        const float time_to_boundary =
            std::clamp(raw_time_to_boundary, 0.0f, dt);
        transition_timing_[agent_idx].remaining_dt =
            std::max(0.0f, dt - time_to_boundary);
        transition_timing_[agent_idx].total_dt = dt;
        transition_timing_[agent_idx].valid = true;
        pos[agent_idx] = edge_len;
      }
    }

    // Возврат из буфера выполняется после физического движения: один dt не используется дважды.
    // Новые участники буфера начнут виртуальное движение со следующего шага.
    // Для strict CAP решение принимает TrafficEngine один раз в конце внешнего шага.
    if (!ctx.strict_cap_enabled) mitigation_system_.Process(dt, ctx);

    // --- COLD PATH FILTER: Identify agents crossing the edge boundary ---
    pool_.transition_queue.clear();

    thread_local std::vector<TransitionCandidate> candidates;
    if (__builtin_expect(candidates.capacity() < agent_count / 10, 0)) {
      candidates.reserve(agent_count / 10);
    }
    candidates.clear();

    for (size_t i = 0; i < agent_count; ++i) {
        if (pool_.IsPhysicalDriving(i) &&
            IsAtEdgeBoundary(pos[i], 1.0f / inv_len[i])) {
          candidates.emplace_back(TransitionCandidate{static_cast<uint32_t>(i),
                                                      current_edges[i],
                                                      transition_timing_[i].valid
                                                          ? transition_timing_[i].sort_pos
                                                          : pos[i]});
        }
    }

    if (!candidates.empty()) {
      std::sort(candidates.begin(), candidates.end());
      for (const auto &c : candidates) {
        pool_.transition_queue.push_back(c.agent_idx);
      }
    }
  }

  void ProcessStrictCap(float dt, const PhysicsContext &ctx) noexcept {
    mitigation_system_.ProcessStrictCap(dt, ctx);
  }

  /**
   * @brief Processes topological transitions for agents in the queue.
   *
   * Key fix vs previous version:
   *  - inv_edge_length_m is now updated immediately when agent enters next
   *    edge.
   *  - BPR velocity is computed ONCE at edge entry (O(transitions), not
   *    O(agents*ticks)).
   *
   * - [x] Update `kinematics_system.hpp`
   * - [x] Add `max_volumes` to `PhysicsContext` struct
   * - [x] Update peak volumes in `ProcessTransitions()` during edge hops
   *
   * @param ctx Physics context for BPR speed and geometry lookup.
   * @return Number of agents that completed their route this tick.
   */
  uint32_t ProcessTransitions(const PhysicsContext &ctx) {
    if (transition_timing_.size() != pool_.Size()) {
      transition_timing_.resize(pool_.Size());
    }
    uint32_t completed_agents = 0;
    struct SlotAvailability {
      traffic::EdgeID edge;
      uint32_t capacity;
      std::vector<float> available_at;
    };
    std::unordered_map<traffic::EdgeID, SlotAvailability> slot_states;
    // Один переход может просматривать несколько следующих рёбер; резерв
    // устраняет повторные перераспределения таблицы в горячем цикле.
    slot_states.reserve(pool_.transition_queue.size() * 2 + 16);
    auto get_slot_state = [&](traffic::EdgeID edge, uint32_t capacity,
                              uint32_t load) -> SlotAvailability & {
      auto it = slot_states.find(edge);
      if (it != slot_states.end()) return it->second;
      SlotAvailability state{edge, capacity, {}};
      if (load < capacity) {
        state.available_at.assign(capacity - load, 0.0f);
      }
      auto [inserted, ok] = slot_states.emplace(edge, std::move(state));
      (void)ok;
      return inserted->second;
    };
    if (ctx.live_volumes) {
      for (uint32_t agent_idx : pool_.transition_queue) {
        if (agent_idx >= pool_.Size() || !pool_.IsPhysicalDriving(agent_idx)) {
          continue;
        }
        const traffic::EdgeID current_edge = pool_.current_edge[agent_idx];
        uint32_t current_capacity = 1;
        if (ctx.edge_attributes) {
          current_capacity = std::max<uint32_t>(
              1, ctx.edge_attributes[current_edge].jam_capacity);
        }
        (void)get_slot_state(current_edge, current_capacity,
                             ctx.live_volumes[current_edge]);

        const auto route = arena_.GetRoute(agent_idx);
        const uint16_t first_next_idx =
            static_cast<uint16_t>(pool_.route_progress_idx[agent_idx] + 1);
        for (uint16_t route_idx = first_next_idx;
             route_idx < route.size(); ++route_idx) {
          const traffic::EdgeID route_edge = route[route_idx];
          uint32_t route_capacity = 1;
          if (ctx.edge_attributes) {
            route_capacity = std::max<uint32_t>(
                1, ctx.edge_attributes[route_edge].jam_capacity);
          }
          (void)get_slot_state(route_edge, route_capacity,
                               ctx.live_volumes[route_edge]);
        }
      }
    }
    for (uint32_t agent_idx : pool_.transition_queue) {
      bool blocked = false;
          float remaining_dt = transition_timing_[agent_idx].valid
                                   ? transition_timing_[agent_idx].remaining_dt
                                   : 0.0f;
          const float event_dt = transition_timing_[agent_idx].valid
                                     ? transition_timing_[agent_idx].total_dt
                                     : 0.0f;
      transition_timing_[agent_idx].valid = false;
      // --- Multi-hop loop ---
      // With large acceleration (dt >> edge_length/velocity), an agent can
      // overshoot multiple edges in a single tick. We drain the overshoot here
      // in one call rather than wasting N ticks on N hops at 1 hop/tick.
      while (pool_.IsPhysicalDriving(agent_idx) &&
             IsAtEdgeBoundary(
                 pool_.pos_meters[agent_idx],
                 1.0f / pool_.inv_edge_length_m[agent_idx])) {
        const float crossing_elapsed =
            std::clamp(event_dt - remaining_dt, 0.0f, event_dt);
        // Subtract the current edge length to correct the overshoot
        float edge_len = 1.0f / pool_.inv_edge_length_m[agent_idx];
        pool_.pos_meters[agent_idx] -= edge_len;
        if (pool_.pos_meters[agent_idx] < 0.0f)
          pool_.pos_meters[agent_idx] = 0.0f;

        uint16_t next_idx = ++pool_.route_progress_idx[agent_idx];
        auto route = arena_.GetRoute(agent_idx);
        traffic::EdgeID old_edge = pool_.current_edge[agent_idx];

        if (route.empty()) {
          // Агент доехал до конца стартового ребра до ответа роутера.
          // Фиксируем на конце ребра до получения пути (не деспавним!)
          pool_.route_progress_idx[agent_idx]--;
          pool_.pos_meters[agent_idx] = edge_len;
          pool_.velocity_mps[agent_idx] = 0.0f;
          blocked = true;
          break;
        }

        if (next_idx < route.size()) {
          traffic::EdgeID next_edge = route[next_idx];

          // Prefetch attributes and volumes of the subsequent edge in the route
          if (next_idx + 1 < route.size()) {
            traffic::EdgeID lookahead_edge = route[next_idx + 1];
            if (ctx.edge_attributes) {
              __builtin_prefetch(&ctx.edge_attributes[lookahead_edge], 0, 3);
            }
            if (ctx.live_volumes) {
              __builtin_prefetch(&ctx.live_volumes[lookahead_edge], 1, 3);
            }
          }

          uint32_t jam_cap_next = 1;
          uint32_t jam_cap_curr = 1;

          if (ctx.edge_attributes) {
            jam_cap_next = std::max<uint32_t>(
                1, ctx.edge_attributes[next_edge].jam_capacity);
            jam_cap_curr = std::max<uint32_t>(
                1, ctx.edge_attributes[old_edge].jam_capacity);
          }

          uint32_t load_next =
              ctx.live_volumes ? ctx.live_volumes[next_edge] : 0;
          uint32_t load_curr =
              ctx.live_volumes ? ctx.live_volumes[old_edge] : 0;
          const float crossing_elapsed =
              std::clamp(event_dt - remaining_dt, 0.0f, event_dt);
          float slot_available_at = crossing_elapsed;
          bool target_blocked = false;
          if (ctx.live_volumes) {
            auto &next_slots =
                get_slot_state(next_edge, jam_cap_next, load_next);
            std::sort(next_slots.available_at.begin(),
                      next_slots.available_at.end());
            if (next_slots.available_at.empty() ||
                next_slots.available_at.front() > event_dt) {
              target_blocked = true;
            } else {
              slot_available_at = next_slots.available_at.front();
              next_slots.available_at.erase(next_slots.available_at.begin());
            }
          } else if (load_next + 1 > jam_cap_next) {
            target_blocked = true;
          }

          // Освобождение в уже обработанном событии доступно до конца подшага.
          if (target_blocked) {
            // Блокировка перехода: следующий сегмент забит.
            // Откатываем индекс маршрута, фиксируем агента строго на конце
            // текущего ребра (без откатов назад)
            pool_.route_progress_idx[agent_idx]--;
            pool_.pos_meters[agent_idx] = edge_len; // На самой границе ребра
            pool_.velocity_mps[agent_idx] = 0.0f;   // Остановка в очереди

            // Регистрируем агента в очереди обратного распространения затора
            // (Queue Spillback)
            if (pool_.status[agent_idx] != AgentStatus::ACTIVE_QUEUE) {
              pool_.status[agent_idx] = AgentStatus::ACTIVE_QUEUE;
              pool_.spillback_start_time_sec[agent_idx] = ctx.current_time_sec;
            }
            (void)pool_.EnqueueSpillbackWait(agent_idx);
            // Прямой переход к границе может миновать геометрический вход в очередь.
            if (!pool_.in_queue[agent_idx]) {
              pool_.in_queue[agent_idx] = 1;
              if (ctx.queue_volumes) ctx.queue_volumes[old_edge].fetch_add(1, std::memory_order_relaxed);
            }

            blocked = true;
            break; // Прекращаем попытки перехода в текущем такте
          }

          const float entry_elapsed = std::max(crossing_elapsed, slot_available_at);
          remaining_dt = std::max(0.0f, event_dt - entry_elapsed);

          if (pool_.next_waypoint_idx[agent_idx] <
                  pool_.total_waypoints[agent_idx] &&
              next_edge ==
                  pool_.waypoints[agent_idx]
                                 [pool_.next_waypoint_idx[agent_idx]]) {
            pool_.next_waypoint_idx[agent_idx]++;
          }

          if (ctx.live_volumes) {
            auto &old_slots = get_slot_state(old_edge, jam_cap_curr, load_curr);
            old_slots.available_at.push_back(entry_elapsed);
            if (ctx.live_volumes[old_edge] > 0)
              ctx.live_volumes[old_edge]--;
            ctx.live_volumes[next_edge]++;
            if (ctx.max_volumes &&
                ctx.live_volumes[next_edge] > ctx.max_volumes[next_edge])
              ctx.max_volumes[next_edge] = ctx.live_volumes[next_edge];
          }
          if (ctx.queue_volumes && pool_.in_queue[agent_idx]) {
            uint32_t q_vol =
                ctx.queue_volumes[old_edge].load(std::memory_order_relaxed);
            if (q_vol > 0) {
              ctx.queue_volumes[old_edge].fetch_sub(1,
                                                    std::memory_order_relaxed);
            }
          }

          pool_.RemoveSpillbackWait(agent_idx);
          pool_.current_edge[agent_idx] = next_edge;
          pool_.edge_enter_time_sec[agent_idx] = ctx.current_time_sec;
          pool_.in_queue[agent_idx] = 0;
          pool_.spillback_start_time_sec[agent_idx] = 0;

          pool_.status[agent_idx] = AgentStatus::ACTIVE_FREE_FLOW;

          // HOT PATH: Быстрый путь (0 L3 cache-misses для 90%+ едущих машин)

          // Update geometry immediately so the while-condition re-evaluates
          // correctly
          float len =
              (ctx.edge_lengths_m) ? ctx.edge_lengths_m[next_edge] : 1.0f;
          if (len < 0.1f)
            len = 0.1f;
          pool_.inv_edge_length_m[agent_idx] = 1.0f / len;
          pool_.velocity_mps[agent_idx] =
              ComputeEdgeEntrySpeed(next_edge, ctx, len);
          const float distance_on_edge =
              pool_.velocity_mps[agent_idx] * remaining_dt;
          if (distance_on_edge < len) {
            pool_.pos_meters[agent_idx] = distance_on_edge;
            remaining_dt = 0.0f;
            break;
          }
          remaining_dt = std::max(
              0.0f, remaining_dt - len /
                  std::max(pool_.velocity_mps[agent_idx], 1.0e-6f));
          pool_.pos_meters[agent_idx] = len;
        } else {
          // End of route: despawn and update occupancy
          uint32_t jam_cap_curr = 1;
          if (ctx.edge_attributes) {
            jam_cap_curr = std::max<uint32_t>(
                1, ctx.edge_attributes[old_edge].jam_capacity);
          }
          const uint32_t load_curr =
              ctx.live_volumes ? ctx.live_volumes[old_edge] : 0;
          if (ctx.live_volumes) {
            auto &old_slots = get_slot_state(old_edge, jam_cap_curr, load_curr);
            old_slots.available_at.push_back(crossing_elapsed);
            if (ctx.live_volumes[old_edge] > 0)
              ctx.live_volumes[old_edge]--;
          }
          if (ctx.queue_volumes && pool_.in_queue[agent_idx]) {
            uint32_t q_vol =
                ctx.queue_volumes[old_edge].load(std::memory_order_relaxed);
            if (q_vol > 0) {
              ctx.queue_volumes[old_edge].fetch_sub(1,
                                                    std::memory_order_relaxed);
            }
          }

          pool_.RemoveSpillbackWait(agent_idx);
          pool_.status[agent_idx] = AgentStatus::INACTIVE;
          pool_.is_waiting_route[agent_idx] = 0;
          pool_.pos_meters[agent_idx] = 0.0f;
          pool_.in_queue[agent_idx] = 0;
          completed_agents++;
          if (ctx.completed_agents_out) {
            ctx.completed_agents_out->push_back(agent_idx);
          }
        }
      }

      // Compute static Free-Flow speed ONCE for the edge the agent will
      // actually dwell on. Intermediate edges (passed through during multi-hop)
      // are irrelevant.
      if (pool_.IsPhysicalDriving(agent_idx) && !blocked) {
        traffic::EdgeID curr_edge = pool_.current_edge[agent_idx];
        float len = (ctx.edge_lengths_m)
                        ? ctx.edge_lengths_m[curr_edge]
                        : (1.0f / pool_.inv_edge_length_m[agent_idx]);
        pool_.velocity_mps[agent_idx] =
            ComputeEdgeEntrySpeed(curr_edge, ctx, len);
      }
    }
    return completed_agents;
  }

private:
  struct TransitionTiming {
    float remaining_dt = 0.0f;
    float total_dt = 0.0f;
    float sort_pos = 0.0f;
    bool valid = false;
  };

  AgentPool &pool_;
  RouteArena &arena_;
  DeadlockMitigationSystem mitigation_system_;
  std::vector<TransitionTiming> transition_timing_;
};

} // namespace traffic::data_provider
