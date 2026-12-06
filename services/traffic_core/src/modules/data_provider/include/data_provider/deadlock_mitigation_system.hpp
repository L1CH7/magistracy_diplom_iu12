#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "agent_pool.hpp"
#include "common/graph_types.hpp"
#include "common/hyperbolic_cost.hpp"
#include "physics_context.hpp"
#include "route_arena.hpp"

namespace traffic::data_provider {

/**
 * @brief Вычисляет скорость ребра из общего clipped-Davidson времени tau.
 *
 * Для времени движения используется `ComputeHyperbolicTravelTime` с t_free_base
 * и фактической нагрузкой. Постоянный штраф манёвра CSR не является скоростью
 * сегмента. Жёсткая проверка jam_capacity выполняется отдельно в переходах.
 */
[[nodiscard]] inline float ComputeHyperbolicEdgeSpeed(
    traffic::EdgeID edge_id, const PhysicsContext &ctx, float length_m) noexcept {
  const float safe_length =
      (std::isfinite(length_m) && length_m >= 0.1f) ? length_m : 0.1f;
  const auto *attrs = ctx.edge_attributes ? &ctx.edge_attributes[edge_id] : nullptr;

  float free_time_sec = 0.0f;
  if (attrs && std::isfinite(attrs->t_free_base) && attrs->t_free_base > 0.0f) {
    free_time_sec = attrs->t_free_base;
  } else {
    free_time_sec = safe_length / 15.0f;
  }

  float occupancy = 0.0f;
  if (ctx.live_volumes) {
    occupancy = static_cast<float>(ctx.live_volumes[edge_id]) *
                static_cast<float>(std::max<uint16_t>(1, ctx.asf));
  }

  float tau = free_time_sec;
  if (attrs) {
    tau = static_cast<float>(traffic::physics::ComputeHyperbolicTravelTime(
        occupancy, free_time_sec, attrs->visual_capacity, attrs->jam_capacity,
        traffic::physics::DavidsonJByClass(attrs->highway_class)));
  }
  if (!std::isfinite(tau) || tau <= 0.0f) {
    return 0.0f;
  }
  const float speed = safe_length / tau;
  return (std::isfinite(speed) && speed > 0.0f) ? speed : 0.0f;
}

/**
 * @brief Подсистема противодействия заторам и дедлокам (Deadlock & Queue
 * Mitigation System). Инкапсулирует обработку виртуального буфера SUMO и
 * игрового деспавна Cities Skylines.
 */
class DeadlockMitigationSystem {
public:
  DeadlockMitigationSystem(AgentPool &pool, RouteArena &arena)
      : pool_(pool), arena_(arena) {}

  /**
   * @brief Обработка агентов в виртуальном буфере SUMO и очереди ожидания
   * заторов.
   * @param dt Шаг времени физики [сек].
   * @param ctx Контекст физических вычислений.
   */
  void Process(float dt, const PhysicsContext &ctx) noexcept {
    if (!ctx.deadlock_mitigation_enabled) {
      return;
    }

    // 1. Процессинг агентов в виртуальном буфере SUMO
    size_t vb_idx = 0;
    while (vb_idx < pool_.virtual_buffer_queue.size()) {
      uint32_t agent_idx = pool_.virtual_buffer_queue[vb_idx];

      if (pool_.status[agent_idx] != AgentStatus::VIRTUAL_BUFFER) {
        pool_.virtual_buffer_queue[vb_idx] = pool_.virtual_buffer_queue.back();
        pool_.virtual_buffer_queue.pop_back();
        continue;
      }

      traffic::EdgeID curr_edge = pool_.current_edge[agent_idx];
      const float curr_len = (ctx.edge_lengths_m)
                                   ? ctx.edge_lengths_m[curr_edge]
                                   : (1.0f / pool_.inv_edge_length_m[agent_idx]);
      float v_virt = ComputeHyperbolicEdgeSpeed(curr_edge, ctx, curr_len);
      pool_.velocity_mps[agent_idx] = v_virt;
      pool_.pos_meters[agent_idx] += v_virt * dt;

      float edge_len = 1.0f / pool_.inv_edge_length_m[agent_idx];
      if (pool_.pos_meters[agent_idx] >= edge_len) {
        auto route = arena_.GetRoute(agent_idx);
        uint16_t next_idx = pool_.route_progress_idx[agent_idx] + 1;

        if (route.empty()) {
          pool_.pos_meters[agent_idx] = edge_len;
          vb_idx++;
          continue;
        }

        if (next_idx < route.size()) {
          traffic::EdgeID next_edge = route[next_idx];
          uint32_t jam_cap_next = 1;
          if (ctx.edge_attributes) {
            jam_cap_next = std::max<uint32_t>(
                1, ctx.edge_attributes[next_edge].jam_capacity);
          }
          uint32_t load_next =
              ctx.live_volumes ? ctx.live_volumes[next_edge] : 0;
          float load_ratio_next = static_cast<float>(load_next + 1) /
                                  static_cast<float>(jam_cap_next);

          // Проверяем по стандарту SUMO MESO: дорога рассосалась ниже порога
          // затора (meso_jam_threshold_pct)?
          if (load_ratio_next <= ctx.meso_jam_threshold_pct) {
            // Ребро рассосалось! Агент возвращается из виртуального буфера на
            // физическое ребро
            // Старое ребро уже освобождено при входе в буфер; повторное списание запрещено.
            pool_.status[agent_idx] = AgentStatus::ACTIVE_FREE_FLOW;
            pool_.in_queue[agent_idx] = 0;
            pool_.spillback_start_time_sec[agent_idx] = 0;
            pool_.route_progress_idx[agent_idx] = next_idx;
            pool_.current_edge[agent_idx] = next_edge;
            pool_.pos_meters[agent_idx] = 0.0f;
            pool_.edge_enter_time_sec[agent_idx] = ctx.current_time_sec;
            pool_.virtual_buffer_edges_count[agent_idx]++;

            const float next_len = std::max(0.1f, ctx.edge_lengths_m
                ? ctx.edge_lengths_m[next_edge]
                : (ctx.edge_attributes ? ctx.edge_attributes[next_edge].length_m : edge_len));
            pool_.inv_edge_length_m[agent_idx] = 1.0f / next_len;
            pool_.velocity_mps[agent_idx] =
                ComputeHyperbolicEdgeSpeed(next_edge, ctx, next_len);
            if (pool_.next_waypoint_idx[agent_idx] < pool_.total_waypoints[agent_idx] &&
                next_edge == pool_.waypoints[agent_idx][pool_.next_waypoint_idx[agent_idx]]) {
              ++pool_.next_waypoint_idx[agent_idx];
            }
            if (ctx.live_volumes) {
              ++ctx.live_volumes[next_edge];
              if (ctx.max_volumes) {
                ctx.max_volumes[next_edge] = std::max(ctx.max_volumes[next_edge], ctx.live_volumes[next_edge]);
              }
            }

            pool_.virtual_buffer_queue[vb_idx] =
                pool_.virtual_buffer_queue.back();
            pool_.virtual_buffer_queue.pop_back();
            continue;
          } else {
            // Физическое ребро забито, но агент НАХОДИТСЯ В ВИРТУАЛЬНОМ БУФЕРЕ
            // SUMO! Агент переходит на следующее ребро в виртуальном режиме
            // (1.3 м/с)
            pool_.route_progress_idx[agent_idx] = next_idx;
            pool_.current_edge[agent_idx] = next_edge;
            pool_.pos_meters[agent_idx] = 0.0f;
            pool_.edge_enter_time_sec[agent_idx] = ctx.current_time_sec;
            pool_.virtual_buffer_edges_count[agent_idx]++;
            if (pool_.next_waypoint_idx[agent_idx] < pool_.total_waypoints[agent_idx] &&
                next_edge == pool_.waypoints[agent_idx][pool_.next_waypoint_idx[agent_idx]]) {
              ++pool_.next_waypoint_idx[agent_idx];
            }

            float next_len =
                (ctx.edge_lengths_m) ? ctx.edge_lengths_m[next_edge] : 100.0f;
            if (next_len < 1.0f)
              next_len = 1.0f;
            pool_.inv_edge_length_m[agent_idx] = 1.0f / next_len;
          }
        } else {
          // Финиш маршрута в виртуальном буфере
          pool_.status[agent_idx] = AgentStatus::INACTIVE;
          pool_.is_waiting_route[agent_idx] = 0;
          pool_.in_queue[agent_idx] = 0;
          pool_.velocity_mps[agent_idx] = 0.0f;
          pool_.pos_meters[agent_idx] = 0.0f;
          pool_.virtual_buffer_edges_count[agent_idx]++;
          if (ctx.completed_agents_out) {
            ctx.completed_agents_out->push_back(agent_idx);
          }
          pool_.virtual_buffer_queue[vb_idx] =
              pool_.virtual_buffer_queue.back();
          pool_.virtual_buffer_queue.pop_back();
          continue;
        }
      }
      vb_idx++;
    }

    // 2. Процессинг застрявших агентов в очереди spillback_wait_queue
    size_t sb_idx = 0;
    while (sb_idx < pool_.spillback_wait_queue.size()) {
      uint32_t agent_idx = pool_.spillback_wait_queue[sb_idx];

      if (pool_.status[agent_idx] != AgentStatus::ACTIVE_QUEUE) {
        (void)pool_.RemoveSpillbackWait(agent_idx);
        continue;
      }

      uint32_t wait_time =
          ctx.current_time_sec - pool_.spillback_start_time_sec[agent_idx];
      if (static_cast<float>(wait_time) >= ctx.time_to_teleport_sec) {
        // Порог простоя превышен! Снимаем машину с застрявшего ребра
        traffic::EdgeID curr_edge = pool_.current_edge[agent_idx];

        // Освобождаем счётчик физической очереди — агент уходит с ребра.
        if (pool_.in_queue[agent_idx]) {
          pool_.in_queue[agent_idx] = 0;
          if (ctx.queue_volumes) {
            uint32_t q =
                ctx.queue_volumes[curr_edge].load(std::memory_order_relaxed);
            if (q > 0)
              ctx.queue_volumes[curr_edge].fetch_sub(1,
                                                     std::memory_order_relaxed);
          }
        }

        if (ctx.live_volumes && ctx.live_volumes[curr_edge] > 0) {
          ctx.live_volumes[curr_edge]--; // Освобождаем место, разрывая
                                         // замкнутое кольцо
        }
        if (ctx.teleported_jam_count_out) {
          (*ctx.teleported_jam_count_out)++;
        }

        if (ctx.deadlock_mitigation_mode == 0) // SUMO Virtual Buffer
        {
          pool_.status[agent_idx] = AgentStatus::VIRTUAL_BUFFER;
          pool_.virtual_buffer_entry_time_sec[agent_idx] = ctx.current_time_sec;
          pool_.virtual_buffer_edges_count[agent_idx] = 0;
          pool_.virtual_buffer_queue.push_back(agent_idx);
        } else // Cities Skylines Despawn
        {
          pool_.status[agent_idx] = AgentStatus::INACTIVE;
          pool_.pos_meters[agent_idx] = 0.0f;
          pool_.is_waiting_route[agent_idx] = 0;
          if (ctx.completed_agents_out) {
            ctx.completed_agents_out->push_back(agent_idx);
          }
        }

        (void)pool_.RemoveSpillbackWait(agent_idx);
        continue;
      }
      sb_idx++;
    }
  }

private:
  AgentPool &pool_;
  RouteArena &arena_;
};

} // namespace traffic::data_provider
