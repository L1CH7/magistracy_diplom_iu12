#pragma once

#include <atomic>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "common/graph_types.hpp"

namespace traffic::data_provider
{

/**
 * @brief Легковесный контекст вычислений кинематики и физики заторов.
 * Все указатели являются невладеющими.
 */
struct PhysicsContext
{
    enum class CapEvent : uint8_t {
        kOrdinaryTransitions,
        kReleaseAndEntry,
        kCoffmanCheck,
        kHeadReleased,
        kFifoAdmissionRetry,
        kReturns
    };
    struct CapTrace {
        std::vector<CapEvent> sequence;
        std::vector<uint32_t> wait_for_members;
        uint32_t selected_head_id = UINT32_MAX;
        uint32_t source_edge_id = UINT32_MAX;
        uint32_t destination_edge_id = UINT32_MAX;
        uint64_t heads_released = 0;
        uint64_t fifo_admission_retries = 0;
        uint64_t returns = 0;
        uint64_t teleports = 0;
        uint64_t occupancy_before = 0;
        uint64_t occupancy_after = 0;
    };

    // Live physical occupancy data (updated during transitions)
    uint32_t * live_volumes = nullptr;
    uint32_t * max_volumes = nullptr;
    std::atomic< uint32_t > * queue_volumes = nullptr;
    const traffic::PenaltyScale * k_magic = nullptr;

    // Static edge weights from the CSR graph (w_i = free-flow travel time in seconds).
    const traffic::EdgeWeight * static_weights = nullptr;
    const traffic::GraphView * graph_view = nullptr;
    uint32_t edge_count = 0;
    const uint32_t * edge_gate_capacities = nullptr;
    size_t edge_gate_capacities_count = 0;
    double * lane_credit = nullptr;
    double * lane_credit_last_time = nullptr;
    double lane_credit_now = 0.0;
    bool single_fifo_ignore_lanes = false;

    // Precomputed per-edge physical lengths in meters, indexed by EdgeID.
    const float * edge_lengths_m = nullptr;

    // Pointer to mmap'd ExtendedAttributes array
    const ExtendedAttributes * edge_attributes = nullptr;

    uint32_t current_time_sec = 0;
    uint16_t asf = 1;
    std::vector< uint32_t > * completed_agents_out = nullptr;

    // Параметры подсистемы противодействия заторам и дедлокам
    bool deadlock_mitigation_enabled = true;
    uint8_t deadlock_mitigation_mode = 0; // 0: sumo_virtual_buffer, 1: cs_despawn_target, 2: cs_despawn_home
    float time_to_teleport_sec = 300.0f;
    float min_virtual_speed_mps = 2.0f;
    float meso_jam_threshold_pct = 0.70f;
    uint64_t * teleported_jam_count_out = nullptr;
    // Strict CAP: explicit cycle release is distinct from teleport/despawn.
    bool strict_cap_enabled = false;
    bool strict_cap_cycle_detected = false;
    uint64_t * cap_heads_released_out = nullptr;
    uint64_t * cap_returns_out = nullptr;
    CapTrace * cap_trace_out = nullptr;
    // Явная конечная вместимость физического CAP-hold. Ноль означает,
    // что production-интеграция не предоставила hold-ресурс и strict CAP
    // обязан завершиться без release, а не имитировать телепорт.
    uint32_t cap_hold_capacity = 0;
    uint32_t cap_hold_edge_id = UINT32_MAX;
    uint32_t * cap_hold_occupancy = nullptr;

    struct TripPriorityMeta {
        uint32_t priority_rank = 0;
        double due_time_sec = 0.0;
        uint64_t demand_ordinal = 0;
        uint32_t epoch = 0;
        bool valid = false;
    };
    bool priority_merge_enabled = false;
    std::span<const TripPriorityMeta> trip_priority_meta;
    std::span<const uint32_t> trip_epoch;
    const std::vector<uint32_t>* active_agents = nullptr;
};

} // namespace traffic::data_provider
