#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "agent_pool.hpp"
#include "common/graph_types.hpp"
#include "common/hyperbolic_cost.hpp"
#include "physics_context.hpp"
#include "route_arena.hpp"
#include "router/compute/cap_buffer_policy.hpp"
#include "core/strict_cap_detector.hpp"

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

    // Strict CAP: явный отдельный контур. Никакого timeout/teleport: из
    // замкнутого wait-for ядра снимается ровно одна голова (min agent_id),
    // агент сохраняется в VIRTUAL_BUFFER, финиш в виртуальном слое запрещён.
    if (ctx.strict_cap_enabled) {
      ProcessStrictCap(dt, ctx);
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

  // --- Strict CAP: физический hold + один FIFO-head --------------------------
  // В strict режиме virtual_buffer_queue не используется: агент помещается в
  // конечный CAP-hold, сохраняя current_edge/route_progress/массу. Любой
  // переход из hold в сеть регистрируется как обычный source→destination.
  void ProcessStrictCap(float dt, const PhysicsContext &ctx) noexcept {
    (void)dt;
    if (!ctx.strict_cap_enabled) return;
    if (!ctx.live_volumes || !ctx.cap_hold_occupancy) return;
    auto snapshot = traffic::core::StrictCapDetector::ValidateCapSnapshot(
        pool_, arena_, std::span<const uint32_t>(ctx.live_volumes, ctx.edge_count),
        ctx.edge_attributes, ctx.graph_view, ctx.cap_hold_edge_id,
        *ctx.cap_hold_occupancy, pool_.cap_hold_queue, ctx.cap_hold_capacity,
        ctx.queue_volumes, ctx.edge_lengths_m, ctx.single_fifo_ignore_lanes,
        std::span<const uint32_t>(ctx.edge_gate_capacities, ctx.edge_gate_capacities_count));
    auto *trace = ctx.cap_trace_out;
    if (trace) {
      trace->sequence.clear();
      trace->wait_for_members.clear();
      trace->selected_head_id = UINT32_MAX;
      trace->source_edge_id = UINT32_MAX;
      trace->destination_edge_id = UINT32_MAX;
      trace->heads_released = 0;
      trace->fifo_admission_retries = 0;
      trace->returns = 0;
      trace->teleports = 0;
      trace->occupancy_before = ctx.cap_hold_occupancy
          ? *ctx.cap_hold_occupancy : 0;
      if (snapshot.valid) {
        for (const auto &agent : snapshot.agents)
          if (agent.owns_resource && !agent.cap_hold) ++trace->occupancy_before;
      }
      // CAP_HOLD учитывается отдельным счётчиком ровно один раз.
    }

    if (!snapshot.valid) {
      if (trace) trace->sequence.push_back(PhysicsContext::CapEvent::kCoffmanCheck);
      return;
    }
    const auto &views = snapshot.agents;
    auto &geometry = snapshot.geometry;
    const uint32_t effective_hold_capacity = snapshot.effective_hold_capacity;
    std::vector<uint32_t> cycle_members;
    std::vector<uint8_t> eligible_heads(pool_.Size(), 0);
    // Выбор физически доступного бокового hold: он должен быть связан и с
    // текущим ребром, и с тем ребром маршрута, куда агент вернётся.
    if (ctx.cap_hold_edge_id != UINT32_MAX && ctx.graph_view &&
        ctx.cap_hold_occupancy &&
        *ctx.cap_hold_occupancy < effective_hold_capacity &&
        ctx.edge_count > ctx.cap_hold_edge_id) {
       const uint32_t hold_edge = ctx.cap_hold_edge_id;
       const uint32_t hold_capacity = effective_hold_capacity;
       if (!geometry.CanEnter(pool_, hold_edge, ctx.live_volumes[hold_edge], hold_capacity)) {
         // Existing hold occupancy blocks only a new release; admission/return may continue.
       } else {
       for (uint32_t id = 0; id < pool_.Size(); ++id) {
        if (!views[id].queued) continue;
        const auto source = views[id].current_edge;
        if (source >= ctx.edge_count || source == hold_edge) continue;
        bool source_link = false;
        for (auto edge : ctx.graph_view->get_edges(source)) {
          if (edge.to == hold_edge) {
            source_link = true;
            break;
          }
        }
        if (!source_link) continue;
        const auto route = arena_.GetRoute(id);
        const uint32_t next = pool_.route_progress_idx[id] + 1;
        if (next >= route.size()) continue;
        bool return_link = false;
        for (auto edge : ctx.graph_view->get_edges(hold_edge)) {
          if (edge.to == route[next]) {
            return_link = true;
            break;
          }
        }
          if (return_link) eligible_heads[id] = 1;
        }
      }
    }
    std::optional<uint32_t> selected_head;
    const bool cycle_witness =
        traffic::router::compute::CapBufferPolicy::HasWaitForCycle(
            views, pool_.spillback_wait_queue);
    if (ctx.strict_cap_cycle_detected && cycle_witness) {
      if (ctx.priority_merge_enabled) {
        std::vector<traffic::router::compute::CapBufferPolicy::PriorityKey> prios(pool_.Size());
        bool priority_meta_ok = true;
        std::vector<uint64_t> seen_ordinals;
        for (uint32_t id = 0; id < pool_.Size(); ++id) {
          const bool is_valid =
              id < ctx.trip_priority_meta.size() && id < ctx.trip_epoch.size() &&
              ctx.trip_priority_meta[id].valid &&
              std::isfinite(ctx.trip_priority_meta[id].due_time_sec) &&
              ctx.trip_priority_meta[id].epoch >= 1 &&
              ctx.trip_priority_meta[id].epoch == ctx.trip_epoch[id];
          if (eligible_heads[id] != 0) {
            if (!is_valid) {
              priority_meta_ok = false;
              break;
            }
            const uint64_t ord = ctx.trip_priority_meta[id].demand_ordinal;
            if (std::find(seen_ordinals.begin(), seen_ordinals.end(), ord) !=
                seen_ordinals.end()) {
              priority_meta_ok = false;
              break;
            }
            seen_ordinals.push_back(ord);
          }
          if (is_valid) {
            prios[id] = {ctx.trip_priority_meta[id].priority_rank,
                         ctx.trip_priority_meta[id].due_time_sec,
                         ctx.trip_priority_meta[id].demand_ordinal, true};
          }
        }
        if (priority_meta_ok) {
          selected_head = traffic::router::compute::CapBufferPolicy::SelectFifoCycleHeadWithPriority(
              views, pool_.spillback_wait_queue, prios, &cycle_members, &eligible_heads);
        }
      }
    }
    if (trace) {
      trace->sequence.push_back(PhysicsContext::CapEvent::kCoffmanCheck);
      trace->wait_for_members = cycle_members;
    }

    bool released_this_call = false;
    if (selected_head && ctx.cap_hold_capacity > 0 &&
        ctx.cap_hold_edge_id != UINT32_MAX && ctx.graph_view &&
        ctx.cap_hold_occupancy && ctx.live_volumes &&
        *ctx.cap_hold_occupancy < effective_hold_capacity) {
      const uint32_t head = *selected_head;
      const traffic::EdgeID source = pool_.current_edge[head];
      const traffic::EdgeID hold_edge = ctx.cap_hold_edge_id;
      const auto route = arena_.GetRoute(head);
      const uint32_t next = pool_.route_progress_idx[head] + 1;
      const bool route_has_next = next < route.size();
      bool source_link = false;
      bool return_link = false;
      if (route_has_next && source < ctx.edge_count && hold_edge < ctx.edge_count) {
        for (auto edge : ctx.graph_view->get_edges(source))
          if (edge.to == hold_edge) source_link = true;
        if (next < route.size()) {
          for (auto edge : ctx.graph_view->get_edges(hold_edge))
            if (edge.to == route[next]) return_link = true;
        }
      }
      const uint32_t hold_capacity = effective_hold_capacity;
      const uint32_t hold_edge_load = ctx.live_volumes
          ? ctx.live_volumes[hold_edge] : 0;
      if (source_link && return_link &&
          (!ctx.live_volumes || ctx.live_volumes[source] > 0) &&
          hold_edge_load < hold_capacity &&
          (!ctx.cap_hold_occupancy ||
           *ctx.cap_hold_occupancy < effective_hold_capacity)) {
        if (!pool_.RemoveSpillbackWait(head)) return;
        if (pool_.in_queue[head]) {
          pool_.in_queue[head] = 0;
          if (ctx.queue_volumes) {
            const uint32_t q = ctx.queue_volumes[source].load(std::memory_order_relaxed);
            if (q > 0) ctx.queue_volumes[source].fetch_sub(1, std::memory_order_relaxed);
          }
        }
        if (ctx.live_volumes) {
          --ctx.live_volumes[source];
          ++ctx.live_volumes[hold_edge];
          if (ctx.max_volumes)
            ctx.max_volumes[hold_edge] = std::max(ctx.max_volumes[hold_edge],
                                                   ctx.live_volumes[hold_edge]);
        }
        const float hold_length = std::max(0.1f, ctx.edge_lengths_m
           ? ctx.edge_lengths_m[hold_edge]
           : (ctx.edge_attributes ? ctx.edge_attributes[hold_edge].length_m : 1.0f));
       pool_.inv_edge_length_m[head] = 1.0f / hold_length;
       pool_.edge_enter_time_sec[head] = ctx.current_time_sec;
       pool_.velocity_mps[head] = ComputeHyperbolicEdgeSpeed(hold_edge, ctx, hold_length);
       pool_.spillback_start_time_sec[head] = 0;
       pool_.status[head] = AgentStatus::CAP_HOLD;
        pool_.current_edge[head] = hold_edge;
        pool_.pos_meters[head] = 0.0f;
        pool_.cap_hold_edge[head] = hold_edge;
        pool_.cap_hold_source_edge[head] = source;
        pool_.cap_hold_route_inserted[head] = 0;
        pool_.cap_hold_entry_time_sec[head] = ctx.current_time_sec;
        pool_.cap_hold_queue.push_back(head);
        ++*ctx.cap_hold_occupancy;
        geometry.PopHead(source, head);
         geometry.Append(hold_edge, head);
        if (ctx.cap_heads_released_out) ++*ctx.cap_heads_released_out;
        released_this_call = true;
        if (trace) {
          trace->selected_head_id = head;
          trace->source_edge_id = source;
          trace->destination_edge_id = hold_edge;
          trace->heads_released = 1;
          trace->sequence.push_back(PhysicsContext::CapEvent::kHeadReleased);
        }
      }
    }

    // Повторная admission — только реальные front-only переходы и только если
    // в этом вызове реально произошёл CAP release.
    if (released_this_call) {
    if (trace) trace->sequence.push_back(PhysicsContext::CapEvent::kFifoAdmissionRetry);
    bool admitted = true;
    std::size_t guard = 0;
    while (admitted && guard < pool_.Size()) {
      admitted = false;
      const auto fifo_snapshot = pool_.spillback_wait_queue;
      for (uint32_t agent : fifo_snapshot) {
        if (agent >= pool_.Size() || pool_.status[agent] != AgentStatus::ACTIVE_QUEUE ||
            !pool_.in_queue[agent]) continue;
        const auto pos = pool_.spillback_wait_position[agent];
        if (pos == AgentPool::kNoSpillbackWaitPosition ||
            pos >= pool_.spillback_wait_queue.size() ||
            pool_.spillback_wait_queue[pos] != agent) continue;
        const auto route = arena_.GetRoute(agent);
        const uint16_t next_idx = static_cast<uint16_t>(pool_.route_progress_idx[agent] + 1);
        if (next_idx >= route.size()) continue;
        const traffic::EdgeID source = pool_.current_edge[agent];
        const traffic::EdgeID destination = route[next_idx];
        // Admission допустим только по существующей CSR-дуге и при наличии
        // физически занятого исходного ребра. Никаких частичных мутаций при
        // недействительном переходе или рассинхронизированном occupancy.
        if (!ctx.graph_view || !ctx.live_volumes || source >= ctx.edge_count ||
            destination >= ctx.edge_count || ctx.live_volumes[source] == 0) {
          continue;
        }
        bool connected = false;
        for (const auto edge : ctx.graph_view->get_edges(source)) {
          if (edge.to == destination) {
            connected = true;
            break;
          }
        }
        if (!connected) continue;
        if (ctx.single_fifo_ignore_lanes &&
            (!ctx.edge_gate_capacities || ctx.edge_gate_capacities_count != ctx.edge_count)) {
          continue;
        }
        uint32_t capacity = 1;
        if (ctx.edge_gate_capacities)
          capacity = ctx.edge_gate_capacities[destination];
        else if (ctx.edge_attributes)
          capacity = std::max<uint32_t>(1, ctx.edge_attributes[destination].jam_capacity);
        const uint32_t source_front =
            pool_.spillback_wait_position[agent] == AgentPool::kNoSpillbackWaitPosition
                ? AgentPool::kNoSpillbackWaitPosition
                : pool_.spillback_wait_position[agent];
        if (source_front != AgentPool::kNoSpillbackWaitPosition) {
          bool earlier_same_source = false;
          for (uint32_t prior = 0; prior < source_front; ++prior) {
            const uint32_t earlier = pool_.spillback_wait_queue[prior];
            if (earlier < pool_.Size() && pool_.status[earlier] == AgentStatus::ACTIVE_QUEUE &&
                pool_.current_edge[earlier] == source) {
              earlier_same_source = true;
              break;
            }
          }
          if (earlier_same_source) continue;
        }
        const uint32_t load = ctx.live_volumes[destination];
        if (geometry.head[source] != agent ||
            !geometry.CanEnter(pool_, destination, load, capacity, agent)) continue;
        if (!pool_.RemoveSpillbackWait(agent)) continue;
        --ctx.live_volumes[source];
        ++ctx.live_volumes[destination];
        if (ctx.max_volumes)
          ctx.max_volumes[destination] = std::max(ctx.max_volumes[destination],
                                                  ctx.live_volumes[destination]);
        if (ctx.queue_volumes) {
          const uint32_t q = ctx.queue_volumes[source].load(std::memory_order_relaxed);
          if (q > 0) ctx.queue_volumes[source].fetch_sub(1, std::memory_order_relaxed);
        }
        pool_.current_edge[agent] = destination;
        pool_.route_progress_idx[agent] = next_idx;
        if (pool_.next_waypoint_idx[agent] < pool_.total_waypoints[agent] &&
            destination == pool_.waypoints[agent][pool_.next_waypoint_idx[agent]]) {
          ++pool_.next_waypoint_idx[agent];
        }
        pool_.edge_enter_time_sec[agent] = ctx.current_time_sec;
        pool_.spillback_start_time_sec[agent] = 0;
        pool_.in_queue[agent] = 0;
        pool_.status[agent] = AgentStatus::ACTIVE_FREE_FLOW;
        const float length = std::max(0.1f, ctx.edge_lengths_m
            ? ctx.edge_lengths_m[destination]
            : (ctx.edge_attributes ? ctx.edge_attributes[destination].length_m : 1.0f));
        pool_.inv_edge_length_m[agent] = 1.0f / length;
        pool_.pos_meters[agent] = 0.0f;
        pool_.velocity_mps[agent] = ComputeHyperbolicEdgeSpeed(destination, ctx, length);
        geometry.PopHead(source, agent);
        geometry.Append(destination, agent);
        ++guard;
        admitted = true;
        if (trace) ++trace->fifo_admission_retries;
        break;
      }
    }
    }

    // Возврат из реального hold-ребра на следующее ребро маршрута.
    if (trace) trace->sequence.push_back(PhysicsContext::CapEvent::kReturns);
    std::size_t hold_idx = 0;
    while (hold_idx < pool_.cap_hold_queue.size()) {
      const uint32_t agent = pool_.cap_hold_queue[hold_idx];
      if (agent >= pool_.Size() || pool_.status[agent] != AgentStatus::CAP_HOLD) {
        ++hold_idx;
        continue;
      }
      const auto route = arena_.GetRoute(agent);
      const uint32_t next_idx = static_cast<uint32_t>(pool_.route_progress_idx[agent]) + 1;
      if (next_idx >= route.size()) {
        ++hold_idx;
        continue;
      }
      const traffic::EdgeID destination = route[next_idx];
      const traffic::EdgeID hold_edge = pool_.cap_hold_edge[agent];
      if (!ctx.graph_view || !ctx.edge_attributes || hold_edge >= ctx.edge_count ||
          destination >= ctx.edge_count) {
        ++hold_idx;
        continue;
      }
      const float hold_length = std::max(0.1f, ctx.edge_lengths_m
          ? ctx.edge_lengths_m[hold_edge]
          : ctx.edge_attributes[hold_edge].length_m);
      if (geometry.head[hold_edge] != agent ||
           !IsAtEdgeBoundary(pool_.pos_meters[agent], hold_length)) {
        ++hold_idx;
        continue;
      }
      bool connected_to_route = false;
      for (auto edge : ctx.graph_view->get_edges(hold_edge)) {
        if (edge.to == destination) {
          connected_to_route = true;
          break;
        }
      }
      if (!connected_to_route) {
        ++hold_idx;
        continue;
      }
      if (ctx.single_fifo_ignore_lanes &&
          (!ctx.edge_gate_capacities || ctx.edge_gate_capacities_count != ctx.edge_count)) {
        ++hold_idx;
        continue;
      }
      const uint32_t capacity = ctx.edge_gate_capacities
          ? ctx.edge_gate_capacities[destination]
          : std::max<uint32_t>(1, ctx.edge_attributes[destination].jam_capacity);
      const uint32_t load_before = ctx.live_volumes
          ? ctx.live_volumes[destination] : 0;
      if (!traffic::router::compute::CapBufferPolicy::AllowsReturnByOccupancy(load_before, capacity) ||
           !geometry.CanEnter(pool_, destination, load_before, capacity, agent)) {
        ++hold_idx;
        continue;
      }
      if (!ctx.live_volumes || ctx.live_volumes[hold_edge] == 0) {
        ++hold_idx;
        continue;
      }
      --ctx.live_volumes[hold_edge];
      ++ctx.live_volumes[destination];
      if (ctx.max_volumes)
        ctx.max_volumes[destination] = std::max(
            ctx.max_volumes[destination], ctx.live_volumes[destination]);
      pool_.status[agent] = AgentStatus::ACTIVE_FREE_FLOW;
      pool_.current_edge[agent] = destination;
      pool_.route_progress_idx[agent] = static_cast<uint16_t>(next_idx);
      auto &waypoint = pool_.next_waypoint_idx[agent];
      if (waypoint < pool_.total_waypoints[agent] && pool_.waypoints[agent][waypoint] == destination)
        ++waypoint;
      pool_.cap_hold_route_inserted[agent] = 0;
      pool_.edge_enter_time_sec[agent] = ctx.current_time_sec;
      pool_.spillback_start_time_sec[agent] = 0;
      pool_.pos_meters[agent] = 0.0f;
      pool_.in_queue[agent] = 0;
      const float length = std::max(0.1f, ctx.edge_lengths_m
          ? ctx.edge_lengths_m[destination]
          : ctx.edge_attributes[destination].length_m);
      pool_.inv_edge_length_m[agent] = 1.0f / length;
      pool_.velocity_mps[agent] = std::max(1.3f,
          ComputeHyperbolicEdgeSpeed(destination, ctx, length));
      if (ctx.cap_hold_occupancy && *ctx.cap_hold_occupancy > 0)
        --*ctx.cap_hold_occupancy;
      if (ctx.cap_returns_out) ++*ctx.cap_returns_out;
      if (trace) ++trace->returns;
      geometry.PopHead(hold_edge, agent);
      geometry.Append(destination, agent);
      pool_.cap_hold_queue.erase(pool_.cap_hold_queue.begin() + hold_idx);
    }
    if (trace) {
      trace->teleports = 0;
      trace->occupancy_after = 0;
      for (uint32_t id = 0; id < pool_.Size(); ++id)
        if (pool_.IsPhysicalDriving(id)) ++trace->occupancy_after;
      if (ctx.cap_hold_occupancy) trace->occupancy_after += *ctx.cap_hold_occupancy;
    }
  }

private:
  AgentPool &pool_;
  RouteArena &arena_;
};

} // namespace traffic::data_provider
