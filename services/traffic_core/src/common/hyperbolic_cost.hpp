#pragma once

#include "common/graph_types.hpp"
#include "common/meso_delay_physics.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace traffic::physics {

// Это калибруемая цена маршрутизации по занятости, а не модель очередей
// KinematicsSystem и не доказанная динамическая общественная чувствительность.
[[nodiscard]] inline double ComputeHyperbolicTravelTime(
    double occupancy, double free_time_sec, double visual_capacity,
    double jam_capacity, double curvature) noexcept {
    const double t0 = std::isfinite(free_time_sec) ? std::max(0.05, free_time_sec) : 0.05;
    const double c_vis = std::isfinite(visual_capacity) ? std::max(1.0, visual_capacity) : 1.0;
    const double c_jam = std::isfinite(jam_capacity) ? std::max(c_vis + 1.0, jam_capacity) : c_vis + 1.0;
    const double volume = std::isfinite(occupancy) ? std::max(0.0, occupancy) : c_jam;
    const double j = std::isfinite(curvature) ? std::max(0.05, curvature) : 0.6;
    if (volume <= c_vis) return t0;
    if (volume >= c_jam) return 8.0 * t0;
    return std::min(8.0 * t0, t0 * (1.0 + j * (volume - c_vis) / (c_jam - volume)));
}

[[nodiscard]] inline double ComputeHyperbolicPigouTax(
    double occupancy, double free_time_sec, double visual_capacity,
    double jam_capacity, double curvature) noexcept {
    const double t0 = std::isfinite(free_time_sec) ? std::max(0.05, free_time_sec) : 0.05;
    const double c_vis = std::isfinite(visual_capacity) ? std::max(1.0, visual_capacity) : 1.0;
    const double c_jam = std::isfinite(jam_capacity) ? std::max(c_vis + 1.0, jam_capacity) : c_vis + 1.0;
    const double volume = std::isfinite(occupancy) ? std::max(0.0, occupancy) : c_jam;
    const double j = std::isfinite(curvature) ? std::max(0.05, curvature) : 0.6;
    if (volume <= c_vis) return 0.0;
    const double remaining = std::max(0.0, c_jam - volume);
    const double marginal = t0 * j * (c_jam - c_vis) * volume /
        std::max(1.0e-12, remaining * remaining);
    return std::min(16.0 * t0, marginal);
}

[[nodiscard]] inline EdgeCostResult ComputeHyperbolicEdgeCost(
    float occupancy, float free_time_sec, float visual_capacity,
    float jam_capacity, float curvature) noexcept {
    const double volume = std::isfinite(occupancy) ? std::max(0.0, static_cast<double>(occupancy))
                                                : std::max(1.0, static_cast<double>(jam_capacity));
    const double tau = ComputeHyperbolicTravelTime(volume, free_time_sec, visual_capacity, jam_capacity, curvature);
    const double pigou_tax = ComputeHyperbolicPigouTax(
        volume, free_time_sec, visual_capacity, jam_capacity, curvature);
    const double marginal_cost = tau + pigou_tax;
    EdgeCostResult result{};
    result.tau_phys_sec = static_cast<float>(tau);
    result.pigou_tax_sec = static_cast<float>(pigou_tax);
    result.cost_so_sec = static_cast<float>(marginal_cost);
    result.velocity_mps = 0.0f;
    return result;
}

[[nodiscard]] inline EdgeCostResult ComputeRoutingEdgeCost(
    float occupancy, traffic::PathWeight static_time_sec,
    const traffic::ExtendedAttributes* attrs) noexcept {
    const float static_time = static_cast<float>(std::max<traffic::PathWeight>(1, static_time_sec));
    if (!attrs) {
        EdgeCostResult result{};
        result.tau_phys_sec = static_time;
        result.pigou_tax_sec = 0.0f;
        result.cost_so_sec = static_time;
        result.velocity_mps = 0.0f;
        return result;
    }
    // CSR включает время целевого сегмента и постоянный штраф манёвра.
    // Сохраняем постоянную часть и нижнюю границу ALT.
    const float t0 = std::min(static_time, std::max(0.05f, attrs->t_free_base));
    const float fixed_cost = static_time - t0;
    auto cost = ComputeHyperbolicEdgeCost(occupancy, t0, attrs->visual_capacity,
                                         attrs->jam_capacity, DavidsonJByClass(attrs->highway_class));
    cost.tau_phys_sec += fixed_cost;
    cost.cost_so_sec += fixed_cost;
    return cost;
}

// Вес CSR может включать топологический штраф. Он не продлевает
// физическое присутствие на целевом сегменте.
[[nodiscard]] inline EdgeCostResult ComputeSegmentCost(
    float occupancy, traffic::PathWeight static_time, const traffic::ExtendedAttributes* attrs) noexcept {
    if (!attrs || !std::isfinite(attrs->t_free_base) || attrs->t_free_base <= 0.0f) {
        return ComputeRoutingEdgeCost(occupancy, static_time, nullptr);
    }
    return ComputeHyperbolicEdgeCost(occupancy, attrs->t_free_base, attrs->visual_capacity,
                                     attrs->jam_capacity, DavidsonJByClass(attrs->highway_class));
}

[[nodiscard]] inline double StaticSelectionPenalty(
    traffic::PathWeight static_time, const traffic::ExtendedAttributes* attrs) noexcept {
    if (!attrs || !std::isfinite(attrs->t_free_base) || attrs->t_free_base <= 0.0f) return 0.0;
    return std::max(0.0, static_cast<double>(static_time) - std::round(attrs->t_free_base));
}

[[nodiscard]] inline bool CanExportRouteTime(double seconds) noexcept {
    return std::isfinite(seconds) && seconds >= 0.0 &&
           seconds <= std::numeric_limits<traffic::AbsoluteTime>::max();
}

[[nodiscard]] inline traffic::AbsoluteTime ExportRouteTime(double seconds) noexcept {
    return static_cast<traffic::AbsoluteTime>(std::llround(seconds));
}

[[nodiscard]] inline traffic::PathWeight RoundRoutingSeconds(double seconds) noexcept {
    if (!std::isfinite(seconds) || seconds >= static_cast<double>(traffic::INF_WEIGHT - 1))
        return traffic::INF_WEIGHT - 1;
    return static_cast<traffic::PathWeight>(std::max(1.0, std::round(seconds)));
}

[[nodiscard]] inline traffic::PathWeight AddRoutingSeconds(
    traffic::PathWeight lhs, traffic::PathWeight rhs) noexcept {
    return static_cast<traffic::PathWeight>(std::min<uint64_t>(
        static_cast<uint64_t>(lhs) + rhs, traffic::INF_WEIGHT - 1ull));
}

} // namespace traffic::physics
