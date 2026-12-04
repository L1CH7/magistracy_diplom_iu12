#pragma once
#include <vector>
#include <limits>
#include <string>
#include <algorithm>
#include "common/graph_types.hpp"
#include "common/hyperbolic_cost.hpp"
#include "priority_queue.hpp"
#include <x86intrin.h>
#include "volume_bucket.hpp"

namespace traffic::router::compute {

/**
 * @brief Pure Dijkstra Router for monotonicity comparison with Radix Heaps.
 */
template<typename PriorityQueueType = PriorityQueue>
class DijkstraRouter {
public:
    explicit DijkstraRouter(traffic::GraphView view, traffic::NodeID max_nodes) 
        : view_(view) 
    {
        hot_states_.resize(max_nodes);
        cold_parents_.resize(max_nodes, traffic::INVALID_NODE);
        capacity_ok_ = ReserveQueue(pq_, max_nodes);
    }

    template<bool TrafficEnabled, bool ProfileEnabled>
    [[nodiscard]] traffic::RoutingResult Route(
        traffic::NodeID source, 
        traffic::NodeID target, 
        traffic::AbsoluteTime start_time = 0,
        const VolumeBucket* buckets = nullptr,
        const traffic::PenaltyScale* k_magic_array = nullptr,
        const traffic::EdgeWeight* mpr_penalty_array = nullptr,
        const traffic::ExtendedAttributes* edge_attrs = nullptr,
        const uint32_t* live_volumes = nullptr,
        uint16_t volume_scale = 1
    ) {
        traffic::RoutingResult result;
        result.path.reserve(1024);
        result.etas.reserve(1024);
        if (!capacity_ok_) {
            result.total_weight = traffic::INF_WEIGHT;
            return result;
        }
        if (source == target) {
            result.total_weight = 0;
            result.path = {source};
            result.etas = {start_time};
            return result;
        }

        traffic::CpuCycles start_cycles = 0;
        if constexpr (ProfileEnabled) start_cycles = __rdtsc();

        uint32_t unique_visited_nodes = 0;
        current_visit_id_++;
        if (current_visit_id_ == 0) {
            for (auto& state : hot_states_) state.visit_id = 0;
            current_visit_id_ = 1;
        }
        
        hot_states_[source].g_score = 0;
        hot_states_[source].physical_score = 0;
        hot_states_[source].visit_id = current_visit_id_;
        cold_parents_[source] = traffic::INVALID_NODE;
        
        pq_.clear();
        if (!PushQueue(pq_, {0, source})) {
            result.total_weight = traffic::INF_WEIGHT;
            return result;
        }

        while (!pq_.empty()) {
            auto [g_curr, u] = pq_.pop();

            if (u == target) {
                if constexpr (ProfileEnabled) unique_visited_nodes++;
                break;
            }
            const traffic::PathWeight g_u = hot_states_[u].g_score;
            if (g_curr > g_u) continue;
            if constexpr (ProfileEnabled) unique_visited_nodes++;

            _mm_prefetch(reinterpret_cast<const char*>(&view_.row_ptr[u + 1]), _MM_HINT_T0);

            for (auto edge : view_.get_edges(u)) {
                const traffic::NodeID v = edge.to;
                const traffic::PathWeight static_w = edge.w;
                traffic::PathWeight selection_w = static_w;
                traffic::PathWeight physical_w = static_w;

                if constexpr (TrafficEnabled) {
                    const uint64_t arrival64 = static_cast<uint64_t>(start_time) +
                                               hot_states_[u].physical_score;
                    const traffic::AbsoluteTime arrival_time = static_cast<traffic::AbsoluteTime>(
                        std::min<uint64_t>(arrival64, std::numeric_limits<traffic::AbsoluteTime>::max()));
                    float occupancy = 0.0f;
                    if (buckets) {
                        const uint32_t epoch = bucket_epoch(arrival_time);
                        const uint32_t next_epoch = epoch == std::numeric_limits<uint32_t>::max() ? epoch : epoch + 1;
                        const float fallback = live_volumes
                            ? static_cast<float>(live_volumes[v]) * std::max<uint16_t>(1, volume_scale) : 0.0f;
                        const float v0 = buckets[v].has_epoch(epoch)
                            ? static_cast<float>(buckets[v].load_epoch(epoch)) : fallback;
                        const float v1 = buckets[v].has_epoch(next_epoch)
                            ? buckets[v].load_epoch(next_epoch) : v0;
                        const float phase = static_cast<float>(bucket_phase_numerator(arrival_time)) /
                                            static_cast<float>(BUCKET_WIDTH_NUMERATOR);
                        occupancy = v0 + (v1 - v0) * std::clamp(phase, 0.0f, 1.0f);
                    } else if (live_volumes) {
                        occupancy = static_cast<float>(live_volumes[v]) * std::max<uint16_t>(1, volume_scale);
                    }
                    const auto costs = traffic::physics::ComputeRoutingEdgeCost(
                        occupancy, static_w, edge_attrs ? &edge_attrs[v] : nullptr);
                    selection_w = traffic::physics::RoundRoutingSeconds(costs.tau_phys_sec);
                    physical_w = traffic::physics::RoundRoutingSeconds(costs.tau_phys_sec);
                    if (mpr_penalty_array) {
                        selection_w = traffic::physics::AddRoutingSeconds(
                            selection_w, static_cast<traffic::PathWeight>(mpr_penalty_array[v]));
                    }
                }

                const traffic::PathWeight new_g = traffic::physics::AddRoutingSeconds(g_u, selection_w);
                const traffic::PathWeight new_physical = traffic::physics::AddRoutingSeconds(
                    hot_states_[u].physical_score, physical_w);
                if (hot_states_[v].visit_id != current_visit_id_ || new_g < hot_states_[v].g_score) {
                    hot_states_[v].g_score = new_g;
                    hot_states_[v].physical_score = new_physical;
                    hot_states_[v].visit_id = current_visit_id_;
                    cold_parents_[v] = u;
                    if (!PushQueue(pq_, {new_g, v})) {
                        result.total_weight = traffic::INF_WEIGHT;
                        result.path.clear();
                        result.etas.clear();
                        return result;
                    }
                }
            }
        }

        if constexpr (ProfileEnabled) {
            result.visited_nodes_count = unique_visited_nodes;
            result.route_cycles = __rdtsc() - start_cycles;
        }

        if (hot_states_[target].visit_id != current_visit_id_) {
            result.total_weight = traffic::INF_WEIGHT;
            return result;
        }

        result.total_weight = hot_states_[target].physical_score;
        traffic::NodeID curr = target;
        while (curr != traffic::INVALID_NODE) {
            result.path.push_back(curr);
            const uint64_t eta64 = static_cast<uint64_t>(start_time) + hot_states_[curr].physical_score;
            result.etas.push_back(static_cast<traffic::AbsoluteTime>(
                std::min<uint64_t>(eta64, std::numeric_limits<traffic::AbsoluteTime>::max())));
            curr = cold_parents_[curr];
        }
        std::reverse(result.path.begin(), result.path.end());
        std::reverse(result.etas.begin(), result.etas.end());
        return result;
    }

private:
    struct HotNodeState {
        traffic::PathWeight g_score  = traffic::INF_WEIGHT;
        traffic::PathWeight physical_score = traffic::INF_WEIGHT;
        traffic::PointCount visit_id = 0;
    };
    traffic::GraphView view_;
    std::vector<HotNodeState> hot_states_;
    std::vector<traffic::NodeID> cold_parents_;
    bool capacity_ok_ = false;
    PriorityQueueType pq_;
    traffic::PointCount current_visit_id_ = 0;
};

} // namespace traffic::router::compute
