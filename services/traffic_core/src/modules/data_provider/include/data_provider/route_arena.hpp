#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "common/graph_types.hpp"

namespace traffic::data_provider
{

/**
 * @brief Global flat buffer for agent routes.
 * Avoids individual std::vector allocations per agent to maximize cache locality.
 */
struct RouteArena
{
    struct Span
    {
        uint32_t offset;
        uint16_t length;
        uint16_t capacity;
    };

    std::vector< traffic::EdgeID > flat_edges;
    std::vector< uint32_t > flat_etas_sec; // Время въезда на ребро
    std::vector< uint32_t > flat_exit_sec; // Прогнозируемое время выезда с ребра
    std::vector< Span > agent_spans;

    /**
     * @brief Retrieves a read-only view of an agent's current route.
     * @param agent_id Unique identifier of the agent.
     * @return std::span of EdgeIDs.
     */
    [[nodiscard]] std::span< const traffic::EdgeID > GetRoute( uint32_t agent_id ) const
    {
        if( agent_id >= agent_spans.size() )
        {
            return {};
        }

        const Span & span = agent_spans[ agent_id ];
        return { flat_edges.data() + span.offset, span.length };
    }

    [[nodiscard]] std::span< const uint32_t > GetEtas( uint32_t agent_id ) const
    {
        if( agent_id >= agent_spans.size() ) return {};
        const Span & span = agent_spans[ agent_id ];
        return { flat_etas_sec.data() + span.offset, span.length };
    }

    [[nodiscard]] std::span< const uint32_t > GetExits( uint32_t agent_id ) const
    {
        if( agent_id >= agent_spans.size() ) return {};
        const Span & span = agent_spans[ agent_id ];
        return { flat_exit_sec.data() + span.offset, span.length };
    }

    void ShiftTimes( uint32_t agent_id, uint32_t shift_sec )
    {
        if( agent_id >= agent_spans.size() || shift_sec == 0 ) return;
        const Span & span = agent_spans[ agent_id ];
        for( size_t i = 0; i < span.length; ++i ) {
            flat_etas_sec[ span.offset + i ] += shift_sec;
            flat_exit_sec[ span.offset + i ] += shift_sec;
        }
    }

    /**
     * @brief Сохраняет путь и расчётные границы пребывания на рёбрах.
     */
    [[nodiscard]] bool InsertTransitEdge(uint32_t agent_id, uint16_t route_index,
                                         traffic::EdgeID edge,
                                         uint32_t travel_time_sec)
    {
        const auto old_path = GetRoute(agent_id);
        const auto old_etas = GetEtas(agent_id);
        const auto old_exits = GetExits(agent_id);
        if (agent_id >= agent_spans.size() || old_path.empty() ||
            old_path.size() != old_etas.size() || old_path.size() != old_exits.size() ||
            route_index == 0 || route_index > old_path.size() ||
            old_path.size() >= std::numeric_limits<uint16_t>::max() ||
            travel_time_sec == 0) return false;
        std::vector<traffic::EdgeID> path(old_path.begin(), old_path.end());
        std::vector<uint32_t> etas(old_etas.begin(), old_etas.end());
        std::vector<uint32_t> exits(old_exits.begin(), old_exits.end());
        const uint32_t entry = exits[route_index - 1];
        const uint64_t next_entry = route_index < etas.size() ? etas[route_index] : entry;
        const uint64_t delay64 = std::max<uint64_t>(travel_time_sec,
            next_entry > entry ? next_entry - entry : 0);
        if (delay64 > UINT32_MAX || entry > UINT32_MAX - delay64) return false;
        const uint32_t delay = static_cast<uint32_t>(delay64);
        path.insert(path.begin() + route_index, edge);
        etas.insert(etas.begin() + route_index, entry);
        exits.insert(exits.begin() + route_index, entry + delay);
        for (size_t i = route_index + 1; i < etas.size(); ++i) {
            if (etas[i] > UINT32_MAX - delay || exits[i] > UINT32_MAX - delay)
                return false;
            etas[i] += delay;
            exits[i] += delay;
        }
        UpdateRoute(agent_id, path, etas, exits);
        return GetRoute(agent_id).size() == path.size();
    }

    void UpdateRoute( uint32_t agent_id,
                      std::span< const traffic::EdgeID > new_path,
                      std::span< const uint32_t > new_etas,
                      std::span< const uint32_t > new_exits )
    {
        if( new_path.size() != new_etas.size() || new_path.size() != new_exits.size() ) return;
        for (size_t i = 0; i < new_path.size(); ++i)
            if (new_exits[i] < new_etas[i] || (i + 1 < new_path.size() && new_etas[i + 1] < new_exits[i])) return;
        if( agent_id >= agent_spans.size() ) agent_spans.resize( agent_id + 1, { 0, 0, 0 } );
        Span & span = agent_spans[ agent_id ];

        if( new_path.size() <= span.capacity ) {
            std::copy( new_path.begin(), new_path.end(), flat_edges.begin() + span.offset );
            std::copy( new_etas.begin(), new_etas.end(), flat_etas_sec.begin() + span.offset );
            std::copy( new_exits.begin(), new_exits.end(), flat_exit_sec.begin() + span.offset );
            span.length = static_cast< uint16_t >( new_path.size() );
        } else {
            span.offset = static_cast< uint32_t >( flat_edges.size() );
            span.capacity = static_cast< uint16_t >( new_path.size() );
            span.length = static_cast< uint16_t >( new_path.size() );
            flat_edges.insert( flat_edges.end(), new_path.begin(), new_path.end() );
            flat_etas_sec.insert( flat_etas_sec.end(), new_etas.begin(), new_etas.end() );
            flat_exit_sec.insert( flat_exit_sec.end(), new_exits.begin(), new_exits.end() );
        }
    }

    void UpdateRoute( uint32_t agent_id,
                      std::span< const traffic::EdgeID > new_path,
                      std::span< const uint32_t > new_etas )
    {
        // Совместимость со старыми тестовыми фикстурами без записанных выходов.
        // Рабочий код передаёт оба массива явно.
        std::vector<uint32_t> exits(new_etas.begin(), new_etas.end());
        for (size_t i = 1; i < new_etas.size(); ++i) exits[i - 1] = new_etas[i];
        if (!exits.empty() && exits.back() < UINT32_MAX) ++exits.back();
        UpdateRoute(agent_id, new_path, new_etas, exits);
    }
};

} // namespace traffic::data_provider
