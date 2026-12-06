#pragma once
#include <chrono>
#include <vector>
#include <limits>
#include <string>
#include <algorithm>
#include <expected>
#include "common/graph_types.hpp"
#include "common/meso_delay_physics.hpp"
#include "common/hyperbolic_cost.hpp"
#include "priority_queue.hpp"
#include "advanced_pqs.hpp"
#include "alt_heuristics.hpp"
#include <x86intrin.h>
#include "volume_bucket.hpp"


namespace traffic::router::compute {

struct TrafficCostInputs {
    const VolumeBucket* buckets = nullptr;
    const traffic::ExtendedAttributes* edge_attrs = nullptr;
    const uint32_t* live_volumes = nullptr;
    uint16_t volume_scale = 1;
    const traffic::EdgeWeight* mpr_penalty = nullptr;
};

enum class RouteError {
    InvalidTrafficInputs,
    Unreachable,
    QueueCapacity
};

static constexpr uint32_t DEFAULT_PQ_CAPACITY = 2048;
static constexpr uint32_t VALUES_PER_LANDMARK = 2; // to_L and from_L

// Конфигурация эвристики
// TRAFFIC_TOTAL_LANDMARKS определен в CMake (options.cmake)

// Weighted A* множитель: 1.15 (115 / 100). Ускоряет поиск в 3 раза ценой 15% субоптимальности.
constexpr uint32_t WA_STAR_NUM = 115;
constexpr uint32_t WA_STAR_DEN = 100;

class ALTHeuristicModule {
public:
    void set_landmarks(const traffic::EdgeWeight* ptr) { landmarks_ptr_ = ptr; }
    const traffic::EdgeWeight* get_landmark_ptr() const { return landmarks_ptr_; }

private:
    const traffic::EdgeWeight* landmarks_ptr_ = nullptr;
};

/**
 * @brief HotNodeState holds performance-critical data for the A* hot loop.
 */
struct HotNodeState {
    traffic::PathWeight g_score = traffic::INF_WEIGHT;
    double exit_sec = std::numeric_limits<double>::infinity();
    double entry_sec = 0.0;
    traffic::PathWeight h_score = 0;
    traffic::PointCount visit_id = 0;
};

template<typename PriorityQueueType = Strict8ArySoAHeap, uint32_t HeuristicWeightNum = 115, uint32_t HeuristicWeightDen = 100>
class TdAltRouter {
public:
    explicit TdAltRouter(traffic::GraphView view, traffic::NodeID max_nodes) 
        : view_(view) 
    {
        hot_states_.resize(max_nodes);
        cold_parents_.resize(max_nodes, traffic::INVALID_NODE);
        capacity_ok_ = ReserveQueue(pq_, max_nodes);
    }

    ALTHeuristicModule& get_heuristic() { return heuristic_module_; }

    template<bool ProfileEnabled = false>
    [[nodiscard]] traffic::RoutingResult RouteFreeFlow(
        traffic::NodeID source,
        traffic::NodeID target,
        double start_time = 0,
        double source_remaining_sec = -1.0,
        const traffic::ExtendedAttributes* attrs = nullptr
    ) {
        return RouteImpl<false, ProfileEnabled>(source, target, start_time,
                                               {.edge_attrs = attrs}, source_remaining_sec);
    }

    template<bool ProfileEnabled = false>
    [[nodiscard]] std::expected<traffic::RoutingResult, RouteError> RouteTraffic(
        traffic::NodeID source,
        traffic::NodeID target,
        double start_time,
        const TrafficCostInputs& inputs,
        double source_remaining_sec = -1.0
    ) {
        if (!inputs.edge_attrs || (!inputs.buckets && !inputs.live_volumes) ||
            source >= hot_states_.size() || target >= hot_states_.size()) {
            return std::unexpected(RouteError::InvalidTrafficInputs);
        }
        if (!capacity_ok_) {
            return std::unexpected(RouteError::QueueCapacity);
        }
        auto result = RouteImpl<true, ProfileEnabled>(source, target, start_time, inputs, source_remaining_sec);
        if (result.total_weight == traffic::INF_WEIGHT) {
            if (QueueOverflowed(pq_)) {
                return std::unexpected(RouteError::QueueCapacity);
            }
            return std::unexpected(RouteError::Unreachable);
        }
        return result;
    }

private:
    template<bool TrafficEnabled, bool ProfileEnabled>
    [[nodiscard]] traffic::RoutingResult RouteImpl(
        traffic::NodeID source,
        traffic::NodeID target,
        double start_time,
        const TrafficCostInputs& inputs,
        double source_remaining_sec = -1.0
    ) {
        const auto* edge_attrs = inputs.edge_attrs;
        const auto* mpr_penalty_array = inputs.mpr_penalty;
        const auto occupancy_at = [&](traffic::NodeID node, double entry) {
            if constexpr (!TrafficEnabled) return 0.0f;
            const float fallback = inputs.live_volumes
                ? static_cast<float>(inputs.live_volumes[node]) * std::max<uint16_t>(1, inputs.volume_scale)
                : 0.0f;
            if (!inputs.buckets) return fallback;
            const auto& bucket = inputs.buckets[node];
            const uint32_t epoch = bucket_epoch(entry);
            const float v0 = bucket.has_epoch(epoch) ? bucket.load_average_epoch(epoch) : fallback;
            const float v1 = bucket.has_epoch(epoch + 1) ? bucket.load_average_epoch(epoch + 1) : v0;
            const float phase = static_cast<float>((entry - bucket_start_time(epoch)) / BUCKET_WIDTH_SECONDS);
            return v0 + (v1 - v0) * std::clamp(phase, 0.0f, 1.0f);
        };
        traffic::RoutingResult result;
        if (source >= hot_states_.size() || target >= hot_states_.size() ||
            !traffic::physics::CanExportRouteTime(start_time) || !std::isfinite(source_remaining_sec)) {
            return result;
        }
        const double source_tau = source_remaining_sec >= 0.0
            ? source_remaining_sec
            : traffic::physics::ComputeSegmentCost(occupancy_at(source, start_time), 1u,
                edge_attrs ? &edge_attrs[source] : nullptr).tau_phys_sec;
        const double source_exit = start_time + source_tau;
        if (!traffic::physics::CanExportRouteTime(source_exit)) return result;
        if (source == target) {
            result.path = {source};
            result.etas = {traffic::physics::ExportRouteTime(start_time)};
            result.exits = {traffic::physics::ExportRouteTime(source_exit)};
            result.physical_finish_sec = source_exit;
            result.total_weight = result.exits.back() - result.etas.front();
            if (result.total_weight == traffic::INF_WEIGHT) return {};
            return result;
        }
        result.path.reserve(1024);
        result.etas.reserve(1024);
        result.exits.reserve(1024);

        traffic::CpuCycles start_cycles = 0;
        if constexpr (ProfileEnabled) start_cycles = __rdtsc();

        uint32_t unique_visited_nodes = 0;
        ALTHeuristic alt;
        const traffic::EdgeWeight* landmarks = heuristic_module_.get_landmark_ptr();
        const traffic::EdgeWeight* target_l_ptr = nullptr;
        __m256i target_l0 = _mm256_setzero_si256();
        __m256i target_l1 = _mm256_setzero_si256();

        if (landmarks && target != traffic::INVALID_NODE) {
            target_l_ptr = landmarks + (target * TRAFFIC_TOTAL_LANDMARKS * VALUES_PER_LANDMARK);
            target_l0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(target_l_ptr));
            target_l1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(target_l_ptr + 16));
        }

        current_visit_id_++;
        if (current_visit_id_ == 0) {
            for (auto& state : hot_states_) state.visit_id = 0;
            current_visit_id_ = 1;
        }

        traffic::PathWeight h_source = 0;
        if (target_l_ptr) {
            h_source = alt.get_heuristic_avx2(
                reinterpret_cast<const uint16_t*>(landmarks + (source * TRAFFIC_TOTAL_LANDMARKS * VALUES_PER_LANDMARK)),
                target_l0, target_l1);
            if constexpr (HeuristicWeightNum != HeuristicWeightDen) {
                h_source = static_cast<traffic::PathWeight>(
                    (static_cast<uint64_t>(h_source) * HeuristicWeightNum) / HeuristicWeightDen);
            }
        }

        hot_states_[source].g_score = 0;
        hot_states_[source].entry_sec = start_time;
        hot_states_[source].exit_sec = source_exit;
        hot_states_[source].h_score = h_source;
        hot_states_[source].visit_id = current_visit_id_;
        cold_parents_[source] = traffic::INVALID_NODE;

        pq_.clear();
        if (!PushQueue(pq_, {h_source, source})) {
            result.total_weight = traffic::INF_WEIGHT;
            result.path.clear();
            result.etas.clear();
            return result;
        }

        while (!pq_.empty()) {
            auto [f_curr, u] = pq_.pop();
            if (__builtin_expect(u == target, 0)) {
                if constexpr (ProfileEnabled) unique_visited_nodes++;
                break;
            }

            const traffic::PathWeight g_u = hot_states_[u].g_score;
            const traffic::PathWeight h_u = hot_states_[u].h_score;
            if (f_curr > traffic::physics::AddRoutingSeconds(g_u, h_u)) continue;
            if constexpr (ProfileEnabled) unique_visited_nodes++;

            _mm_prefetch(reinterpret_cast<const char*>(&view_.row_ptr[u + 1]), _MM_HINT_T0);

            const uint32_t begin = view_.row_ptr[u];
            const uint32_t end = view_.row_ptr[u + 1];
            for (uint32_t arc = begin; arc < end; ++arc) {
                const traffic::NodeID v = view_.col_ind[arc];
                const traffic::PathWeight static_w = view_.static_weights[arc];
                const auto* attrs = edge_attrs ? &edge_attrs[v] : nullptr;
                const double delay = view_.transition_delay_sec ? view_.transition_delay_sec[arc] : 0.0;
                const double entry = hot_states_[u].exit_sec + delay;
                if (!std::isfinite(delay) || delay < 0.0 || !traffic::physics::CanExportRouteTime(entry)) continue;
                const auto costs = traffic::physics::ComputeSegmentCost(occupancy_at(v, entry), static_w, attrs);
                const double exit = entry + costs.tau_phys_sec;
                if (!traffic::physics::CanExportRouteTime(exit)) continue;
                const double mpr_penalty = mpr_penalty_array ? mpr_penalty_array[v] : 0.0;
                const auto selection_w = traffic::physics::RoundRoutingSeconds(
                    delay + costs.tau_phys_sec + traffic::physics::StaticSelectionPenalty(static_w, attrs) + mpr_penalty);
                const traffic::PathWeight new_g = traffic::physics::AddRoutingSeconds(g_u, selection_w);
                if (hot_states_[v].visit_id != current_visit_id_ || new_g < hot_states_[v].g_score) {
                    traffic::PathWeight h_v = 0;
                    if (target_l_ptr) {
                        h_v = alt.get_heuristic_avx2(
                            reinterpret_cast<const uint16_t*>(landmarks +
                                (v * TRAFFIC_TOTAL_LANDMARKS * VALUES_PER_LANDMARK)), target_l0, target_l1);
                        if constexpr (HeuristicWeightNum != HeuristicWeightDen) {
                            h_v = static_cast<traffic::PathWeight>(
                                (static_cast<uint64_t>(h_v) * HeuristicWeightNum) / HeuristicWeightDen);
                        }
                    }
                    hot_states_[v].g_score = new_g;
                    hot_states_[v].entry_sec = entry;
                    hot_states_[v].exit_sec = exit;
                    hot_states_[v].h_score = h_v;
                    hot_states_[v].visit_id = current_visit_id_;
                    cold_parents_[v] = u;
                    if (!PushQueue(pq_, {traffic::physics::AddRoutingSeconds(new_g, h_v), v})) {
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

        result.physical_finish_sec = hot_states_[target].exit_sec;
        traffic::NodeID curr = target;
        while (curr != traffic::INVALID_NODE) {
            const auto& state = hot_states_[curr];
            result.path.push_back(curr);
            result.etas.push_back(traffic::physics::ExportRouteTime(state.entry_sec));
            result.exits.push_back(traffic::physics::ExportRouteTime(state.exit_sec));
            curr = cold_parents_[curr];
        }
        std::reverse(result.path.begin(), result.path.end());
        std::reverse(result.etas.begin(), result.etas.end());
        std::reverse(result.exits.begin(), result.exits.end());
        result.total_weight = result.exits.back() - result.etas.front();
        if (result.total_weight == traffic::INF_WEIGHT) return {};

        return result;
    }

public:
    [[nodiscard]] traffic::NodeID num_nodes() const noexcept { return static_cast<traffic::NodeID>(hot_states_.size()); }

private:
    traffic::GraphView view_;
    ALTHeuristicModule heuristic_module_;
    std::vector<HotNodeState> hot_states_;
    std::vector<traffic::NodeID> cold_parents_;
    PriorityQueueType pq_;
    bool capacity_ok_ = false;
    traffic::PointCount current_visit_id_ = 0;
};

} // namespace traffic::router::compute
