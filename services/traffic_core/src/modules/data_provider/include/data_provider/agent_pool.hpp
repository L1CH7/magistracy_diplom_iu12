#pragma once

#include <vector>
#include <cstdint>
#include <limits>

#include "common/graph_types.hpp"

namespace traffic::data_provider
{

/**
 * @brief Перечисление всех взаимоисключающих статусов жизненного цикла агента.
 */
enum class AgentStatus : uint8_t
{
    INACTIVE = 0,            // Агент не активен (еще не выехал из дома или финишировал)
    ACTIVE_FREE_FLOW = 1,    // Активен в свободной физической дорожной сети
    ACTIVE_QUEUE = 2,        // Стоит на конце ребра в хвосте очереди затора (0 м/с)
    VIRTUAL_BUFFER = 3,      // Виртуальный буфер SUMO (legacy-режим)
    CAP_HOLD = 4             // Конечный физический CAP-буфер (hold)
};

/**
 * @brief Strict SoA (Structure of Arrays) container for agent properties.
 * Designed to maximize L1 cache hits and SIMD throughput.
 * Data is partitioned by access frequency: Hot (kinematics), Warm (state), and Cold.
 */
struct AgentPool
{
    // === Hot Data (Accessed in every tick for every agent) ===
    std::vector< float > pos_meters;            // Distance traveled along current edge [m]
    std::vector< float > velocity_mps;          // Speed [m/s]
    std::vector< float > inv_edge_length_m;     // 1.0f / length. Precalculated to replace divisions.

    // === Warm/Cold Data (Accessed during edge transitions or M-PR checks) ===
    std::vector< traffic::EdgeID > current_edge; // Edge we are currently on
    std::vector< uint16_t > route_progress_idx;  // Index in agent's own RouteSpan
    std::vector< uint32_t > edge_enter_time_sec; // Arrival time to current edge
    std::vector< std::array< traffic::EdgeID, 16 > > waypoints;
    std::vector< uint8_t > total_waypoints;
    std::vector< uint8_t > next_waypoint_idx; // Индекс точки, к которой агент едет сейчас
    std::vector< AgentStatus > status;        // Строго типизированный вектор статусов (INACTIVE, ACTIVE_FREE_FLOW, ACTIVE_QUEUE, VIRTUAL_BUFFER)
    std::vector< uint8_t > is_waiting_route;   // true if agent has an active reroute request
    std::vector< uint8_t > in_queue;           // Место в физической очереди; в строгом режиме не равнозначно членству в списке CAP.
    std::vector< uint32_t > route_epoch;       // Current routing epoch to filter stale responses

    // === Поля населения и связности поездок (Zero-Teleportation Home/Work) ===
    std::vector< traffic::EdgeID > home_edge;    // Исходное ребро дома (для Commuters)
    std::vector< traffic::EdgeID > work_edge;    // Исходное ребро работы (для Commuters)
    std::vector< uint8_t > population_type;      // Тип населения (0: Commuter, 1: Commercial, 2: PublicTransport, 3: Random)
    std::vector< float > schedule_offset_sec;    // Гауссово смещение индивидуального расписания выезда

    // === Подсистема очереди заторов и виртуального буфера (Queue Spillback & SUMO Buffer) ===
    std::vector< uint32_t > spillback_start_time_sec; // Симуляционное время попадания в очередь (0 м/с)
    std::vector< uint32_t > virtual_buffer_entry_time_sec; // Время входа в виртуальный буфер (сек)
    std::vector< uint16_t > virtual_buffer_edges_count;    // Количество ребер, пройденных в буфере
    std::vector< uint32_t > spillback_wait_queue;     // Компактный вектор индексов агентов, стоящих в хвосте очереди
    std::vector< uint32_t > spillback_wait_position;  // Позиция в компактном векторе или kNoSpillbackWaitPosition
    static constexpr uint32_t kNoSpillbackWaitPosition =
        std::numeric_limits<uint32_t>::max();
    std::vector< uint32_t > virtual_buffer_queue;    // Компактный вектор legacy-буфера
    std::vector< uint32_t > cap_hold_queue;          // Компактный конечный физический CAP-hold
    std::vector< traffic::EdgeID > cap_hold_edge;    // Физическое ребро CAP-hold
    std::vector< traffic::EdgeID > cap_hold_source_edge; // Исходное ребро до CAP-hold
    std::vector< uint8_t > cap_hold_route_inserted; // Совместимость: strict CAP не вставляет фиктивное ребро
    std::vector< uint32_t > cap_hold_entry_time_sec; // Время перемещения в отдельное конечное место ожидания

    [[nodiscard]] bool EnqueueSpillbackWait(uint32_t agent_idx)
    {
        if (agent_idx >= spillback_wait_position.size() ||
            spillback_wait_position[agent_idx] != kNoSpillbackWaitPosition) {
            return false;
        }
        spillback_wait_position[agent_idx] =
            static_cast<uint32_t>(spillback_wait_queue.size());
        spillback_wait_queue.push_back(agent_idx);
        return true;
    }

    [[nodiscard]] bool RemoveSpillbackWait(uint32_t agent_idx) noexcept
    {
        if (agent_idx >= spillback_wait_position.size()) return false;
        const uint32_t position = spillback_wait_position[agent_idx];
        if (position == kNoSpillbackWaitPosition ||
            position >= spillback_wait_queue.size() ||
            spillback_wait_queue[position] != agent_idx) {
            return false;
        }
        // Strict CAP relies on a real FIFO order. Keep the remaining entries
        // stable instead of swap-removing the selected head.
        spillback_wait_queue.erase(spillback_wait_queue.begin() + position);
        spillback_wait_position[agent_idx] = kNoSpillbackWaitPosition;
        for (uint32_t i = position; i < spillback_wait_queue.size(); ++i)
            spillback_wait_position[spillback_wait_queue[i]] = i;
        return true;
    }

    // === Buffer for agents finishing their current edge ===
    std::vector< uint32_t > transition_queue;

    /**
     * @brief Проверяет, активен ли агент (едет по дороге, в дедлоке или в виртуальном буфере).
     */
    [[nodiscard]] bool IsActive( size_t idx ) const noexcept
    {
        return status[idx] != AgentStatus::INACTIVE;
    }

    /**
     * @brief Проверяет, находится ли агент в физическом дорожном потоке.
     */
    [[nodiscard]] bool IsDriving( size_t idx ) const noexcept
    {
        return status[idx] == AgentStatus::ACTIVE_FREE_FLOW ||
               status[idx] == AgentStatus::ACTIVE_QUEUE ||
               status[idx] == AgentStatus::VIRTUAL_BUFFER ||
               status[idx] == AgentStatus::CAP_HOLD;
    }

    /**
     * @brief Проверяет физическое присутствие на дорожном ребре, исключая виртуальный буфер.
     */
    [[nodiscard]] bool IsPhysicalDriving( size_t idx ) const noexcept
    {
        return status[idx] == AgentStatus::ACTIVE_FREE_FLOW ||
               status[idx] == AgentStatus::ACTIVE_QUEUE;
    }

    /**
     * @brief Резервирует и масштабирует все SoA векторы одновременно.
     * @param capacity Исходное количество агентов.
     */
    void Allocate( size_t capacity )
    {
        pos_meters.assign( capacity, 0.0f );
        velocity_mps.assign( capacity, 0.0f );
        inv_edge_length_m.assign( capacity, 0.0f );

        current_edge.assign( capacity, 0 );
        route_progress_idx.assign( capacity, 0 );
        edge_enter_time_sec.assign( capacity, 0 );
        waypoints.resize( capacity );
        total_waypoints.assign( capacity, 0 );
        next_waypoint_idx.assign( capacity, 0 );
        status.assign( capacity, AgentStatus::INACTIVE );
        is_waiting_route.assign( capacity, 0 );
        in_queue.assign( capacity, 0 );
        route_epoch.assign( capacity, 0 );

        home_edge.assign( capacity, 0 );
        work_edge.assign( capacity, 0 );
        population_type.assign( capacity, 0 );
        schedule_offset_sec.assign( capacity, 0.0f );

        spillback_start_time_sec.assign( capacity, 0 );
        virtual_buffer_entry_time_sec.assign( capacity, 0 );
        virtual_buffer_edges_count.assign( capacity, 0 );
        spillback_wait_queue.clear();
        spillback_wait_position.assign(capacity, kNoSpillbackWaitPosition);
        virtual_buffer_queue.clear();
        cap_hold_queue.clear();
        cap_hold_edge.assign(capacity, 0);
        cap_hold_source_edge.assign(capacity, 0);
        cap_hold_route_inserted.assign(capacity, 0);
        cap_hold_entry_time_sec.assign(capacity, 0);
        spillback_wait_queue.reserve( capacity / 5 );
        virtual_buffer_queue.reserve( capacity / 10 );

        // Повторное выделение пула не должно сохранять записи прошлого запуска.
        transition_queue.clear();
        transition_queue.reserve( capacity / 10 );
    }

    /**
     * @brief Returns the number of currently allocated agent slots.
     */
    [[nodiscard]] size_t Size() const noexcept
    {
        return pos_meters.size();
    }
};

} // namespace traffic::data_provider
