#pragma once

#include "common/graph_types.hpp"
#include "router/compute/types.hpp"
#include "router/compute/volume_bucket.hpp"
#include "router/compute/temporal_potential_field.hpp"
#include "router/compute/temporal_zone_policy.hpp"
#include "router/compute/advanced_pqs.hpp"
#include "router/compute/alt_heuristics.hpp"
#include "common/hyperbolic_cost.hpp"
#include <vector>
#include <algorithm>
#include <fstream>
#include <filesystem>
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <optional>
#include <limits>
#include <span>
#include <string>
#include <unordered_map>
#include <omp.h>
#include <atomic>
#include <x86intrin.h>

namespace traffic::router::compute {

enum class OracleCostMode {
    SystemOptimal,
    UserEquilibrium
};

struct TemporalRouteDiagnostics {
    bool valid = false;
    bool has_time_axis = false;
    bool approximation = true;
    bool tail_approximation = true;
    OracleCostMode cost_mode = OracleCostMode::SystemOptimal;
    uint32_t intervals = 0;
    double delta_seconds = 0.0;
    double forecast_start_seconds = 0.0;
    double forecast_end_seconds = 0.0;
    double total_exposure_vehicle_seconds = 0.0;
    double total_selection_cost_seconds = 0.0;
    double total_physical_time_seconds = 0.0;
    double total_user_equilibrium_cost_seconds = 0.0;
    double total_system_optimal_fd_cost_seconds = 0.0;
    std::vector<double> selected_slot_exposure_seconds;
    double max_bellman_residual = std::numeric_limits<double>::infinity();
    double max_error_bound = std::numeric_limits<double>::infinity();
    std::string limitation_reason;
};

struct TemporalRouteResult {
    traffic::RoutingResult route;
    TemporalRouteDiagnostics diagnostics;
};

enum class TemporalPolicyStatus {
    Hit,
    PreForecastFallback,
    ZoneCoverageMiss,
    StaleGeneration,
    InvalidSnapshot,
    OutOfHorizon,
    FifoViolation,
    NoPolicy,
    TargetUnreachable,
    PortalReached,
    HitWithSpatialSuffix
};

[[nodiscard]] inline TemporalZonePolicy::Transition ComputeTemporalPolicyTransition(
    double occupancy, uint32_t static_weight,
    const traffic::ExtendedAttributes* attrs, OracleCostMode mode) noexcept {
    const double base = std::max<uint32_t>(1, static_weight);
    if (!attrs) return {base, base};

    const double free_time = std::max(0.05, static_cast<double>(attrs->t_free_base));
    const double visual = std::max(1.0, static_cast<double>(attrs->visual_capacity));
    const double jam = std::max(visual + 1.0, static_cast<double>(attrs->jam_capacity));
    const double curvature = traffic::physics::DavidsonJByClass(attrs->highway_class);
    const double tau = traffic::physics::ComputeHyperbolicTravelTime(
        occupancy, free_time, visual, jam, curvature);
    const double fixed_penalty = traffic::physics::StaticSelectionPenalty(static_weight, attrs);
    double selection = tau + fixed_penalty;
    if (mode == OracleCostMode::SystemOptimal) {
        selection += traffic::physics::ComputeHyperbolicPigouTax(
            occupancy, free_time, visual, jam, curvature);
    }
    return {selection, tau};
}

struct TemporalPolicyGeneration {
    std::uint64_t id = 0;
    std::uint32_t first_epoch = 0;
    double observation_time_seconds = 0.0;
    double publication_time_seconds = 0.0;
    std::uint64_t snapshot_revision = 0;
    std::shared_ptr<const std::vector<VolumeBucket>> snapshot_buckets;
    // Штатный владелец — snapshot_buckets; прямой вызов обязан сохранять этот буфер неизменным.
    const VolumeBucket* built_from_buckets = nullptr;
    std::uint64_t graph_identity = 0;
    std::uint64_t cost_config_identity = 0;
    std::size_t bucket_count = 0;
    OracleCostMode cost_mode = OracleCostMode::SystemOptimal;
    std::unordered_map<std::uint16_t, std::shared_ptr<const TemporalZonePolicy>> policies;
    std::shared_ptr<const TemporalZonePolicy::SharedTransitions> f2_transitions;
    std::uint64_t build_transitions = 0;
    std::uint64_t fifo_violations = 0;
    double max_bellman_residual = 0.0;
    double build_wall_time_ms = 0.0;
};

struct TemporalPolicyRouteResult {
    TemporalPolicyStatus status = TemporalPolicyStatus::InvalidSnapshot;
    traffic::RoutingResult route;
    std::uint64_t generation_id = 0;
    double selected_rounding_wait_seconds = 0.0;
    std::uint64_t f2_steps = 0;
};

/**
 * @brief Маршрутизатор по текущему зональному полю потенциалов, без временной оси прогноза.
 * Надбавки SO являются эвристическими; оптимальность динамической сети не доказана.
 * Реализует теоретические принципы оракула распределения потоков:
 * 1. Многопоточное построение глобального поля потенциалов до 512 зон Вороного через обратную Дейкстру
 *    на предвыделенных 8-арных SIMD-кучах с весами системного оптимума (гипербола Дэвидсона + налог Пигу + барьер емкости).
 * 2. Мгновенная ациклическая трассировка глобального коридора по градиенту потенциала до целевой зоны (O(L), 2-5 мкс)
 *    с двухшаговым просмотром вперед (2-step lookahead) и строгим разделением системной цены и физического ETA.
 * 3. Локальная направленная доводка последней мили внутри целевой зоны (1 из 512 зон) на базе Strict8ArySoALazyHeap и AVX2 ALT.
 */
class OracleFieldRouter {
public:
    OracleFieldRouter() = default;

    bool Init(const std::string& data_dir,
              traffic::GraphView fwd_view,
              traffic::PointCount num_nodes,
              const uint16_t* landmarks_ptr = nullptr,
              const traffic::ExtendedAttributes* edge_attrs = nullptr) {
        is_initialized_ = false;
        if (num_nodes == 0 || !fwd_view.row_ptr || !fwd_view.col_ind || !fwd_view.static_weights) return false;
        fwd_view_ = fwd_view;
        if (fwd_view_.row_count == 0) fwd_view_.row_count = num_nodes;
        num_nodes_ = num_nodes;
        landmarks_ptr_ = landmarks_ptr;
        edge_attrs_ = edge_attrs;

        // 1. Загрузка обратного графа csr_rev.bin
        std::string rev_path = data_dir + "/csr_rev.bin";
        std::ifstream f_rev(rev_path, std::ios::binary);
        if (!f_rev) {
            std::cerr << "[OracleFieldRouter] Ошибка: не найден " << rev_path << std::endl;
            return false;
        }
        uint32_t rev_nodes = 0, rev_edges = 0;
        f_rev.read(reinterpret_cast<char*>(&rev_nodes), 4);
        f_rev.read(reinterpret_cast<char*>(&rev_edges), 4);
        const auto exact_size = [](const std::string& path, uint64_t expected) {
            std::error_code error;
            const auto size = std::filesystem::file_size(path, error);
            return !error && size == expected;
        };
        const uint64_t expected_reverse_bytes = 8ull + (static_cast<uint64_t>(rev_nodes) + 1) * 4ull +
            static_cast<uint64_t>(rev_edges) * 6ull;
        if (!f_rev || rev_nodes != num_nodes_ || !exact_size(rev_path, expected_reverse_bytes)) {
            std::cerr << "[OracleFieldRouter] Некорректный размер или заголовок обратного CSR" << std::endl;
            return false;
        }

        rev_row_ptr_.resize(rev_nodes + 1);
        rev_col_ind_.resize(rev_edges);
        rev_weights_.resize(rev_edges);
        f_rev.read(reinterpret_cast<char*>(rev_row_ptr_.data()), (rev_nodes + 1) * 4);
        f_rev.read(reinterpret_cast<char*>(rev_col_ind_.data()), rev_edges * 4);
        f_rev.read(reinterpret_cast<char*>(rev_weights_.data()), static_cast<uint64_t>(rev_edges) * 2);
        if (!f_rev || rev_row_ptr_.front() != 0 || rev_row_ptr_.back() != rev_edges ||
            !std::is_sorted(rev_row_ptr_.begin(), rev_row_ptr_.end()) ||
            std::any_of(rev_col_ind_.begin(), rev_col_ind_.end(),
                [this](uint32_t node) { return node >= num_nodes_; })) {
            std::cerr << "[OracleFieldRouter] Некорректные индексы обратного CSR" << std::endl;
            return false;
        }

        // 2. Загрузка топологических меток зон Вороного
        std::string zl_path = data_dir + "/zone_labels.bin";
        std::ifstream f_zl(zl_path, std::ios::binary);
        if (!f_zl) {
            std::cerr << "[OracleFieldRouter] Ошибка: не найден " << zl_path << std::endl;
            return false;
        }
        if (!exact_size(zl_path, static_cast<uint64_t>(num_nodes_) * 2)) return false;
        zone_labels_.resize(num_nodes_);
        f_zl.read(reinterpret_cast<char*>(zone_labels_.data()), static_cast<uint64_t>(num_nodes_) * 2);
        if (!f_zl || std::any_of(zone_labels_.begin(), zone_labels_.end(), [this](uint16_t zone) {
                return zone != 0xFFFF && zone >= num_zones_;
            })) return false;

        // 3. Загрузка центроидов зон (хабов)
        std::string hn_path = data_dir + "/hub_nodes.bin";
        std::ifstream f_hn(hn_path, std::ios::binary);
        if (!f_hn) {
            std::cerr << "[OracleFieldRouter] Ошибка: не найден " << hn_path << std::endl;
            return false;
        }
        if (!exact_size(hn_path, static_cast<uint64_t>(num_zones_) * 4)) return false;
        hub_nodes_.resize(num_zones_);
        f_hn.read(reinterpret_cast<char*>(hub_nodes_.data()), static_cast<uint64_t>(num_zones_) * 4);
        if (!f_hn || std::any_of(hub_nodes_.begin(), hub_nodes_.end(),
                [this](uint32_t hub) { return hub >= num_nodes_; })) return false;

        // 4. Выделение памяти под тензор потенциалов 512 x N и буфер надбавок системного оптимума
        phi_.assign(static_cast<size_t>(num_zones_) * num_nodes_, 0xFFFF);
        edge_so_add_.assign(rev_edges, 0);
        field_ema_vol_.clear();

        // 5. Первоначальный расчет поля потенциалов
        UpdatePotentialField();
        if (phi_.empty()) return false;

        is_initialized_ = true;
        std::cout << "[OracleFieldRouter] Инициализация успешно завершена (" << num_zones_ << " зон, " << num_nodes_ << " ребер)." << std::endl;
        return true;
    }

    void SetCostMode(OracleCostMode mode) noexcept { cost_mode_ = mode; }
    [[nodiscard]] OracleCostMode GetCostMode() const noexcept { return cost_mode_; }

    void SetLandmarks(const uint16_t* landmarks_ptr) noexcept { landmarks_ptr_ = landmarks_ptr; }
    void SetEdgeAttributes(const traffic::ExtendedAttributes* edge_attrs) noexcept { edge_attrs_ = edge_attrs; }
    void SetLiveVolumes(const uint32_t* live_volumes, uint16_t asf = 1) noexcept {
        live_volumes_ = live_volumes;
        asf_ = (asf > 0) ? asf : 1;
    }

    void SetSingleFifoCapacities(const uint32_t* caps, size_t n, bool enabled) noexcept {
        single_fifo_caps_ = caps;
        single_fifo_caps_n_ = n;
        single_fifo_cost_enabled_ = enabled;
    }

    [[nodiscard]] inline std::pair<double, double> ComputeSingleFifoEdgeCosts(
        float occupancy, uint32_t base_time, uint32_t edge_id) const noexcept {
        const double G = (single_fifo_caps_ && edge_id < single_fifo_caps_n_)
            ? std::max(1.0, static_cast<double>(single_fifo_caps_[edge_id])) : 1.0;
        const double c_jam_eff = (G <= 1.0) ? 1.5 : G;
        const double c_vis_eff = (G <= 1.0) ? 0.5 : std::max(0.5, 0.35 * G);
        const double occ = std::max(0.0, static_cast<double>(occupancy));
        const double rho = occ / G;
        const double denom = std::max(0.25, c_jam_eff - std::min(occ, c_jam_eff * 0.92));
        double tau = static_cast<double>(base_time) * (1.0 + 0.15 * (occ / c_vis_eff) + 0.15 * occ / denom);
        if (rho >= 0.5) tau += 2.0 * occ;
        double so = tau;
        if (rho >= 0.5) so += 4.0 * occ;
        if (rho >= 0.85 || occ >= G) so += 90.0;
        return {std::min(3600.0, tau), std::min(3600.0, so)};
    }

    /**
     * @brief Пакетный или полный пересчет поля потенциалов оракула с учетом динамических нагрузок Дэвидсона и налога Пигу.
     * Выносит расчет весов системного оптимума из внутреннего цикла Дейкстры (ускорение в ~10 раз).
     */
    void UpdatePotentialFieldChunk(int start_zone,
                                   int zone_count,
                                   const VolumeBucket* buckets = nullptr,
                                   const PenaltyScale* k_magic = nullptr,
                                   uint32_t current_sim_time = 0)
    {
        (void)k_magic;
        if (num_nodes_ == 0) return;
        start_zone = std::max(0, start_zone);
        int end_zone = std::min(num_zones_, start_zone + zone_count);
        if (start_zone >= end_zone) return;

        if (edge_so_add_.size() != rev_col_ind_.size()) {
            edge_so_add_.assign(rev_col_ind_.size(), 0);
        }
        const auto* attrs = edge_attrs_;
        const uint16_t asf = asf_;
        const uint32_t epoch = bucket_epoch(static_cast<traffic::AbsoluteTime>(current_sim_time));
        for (uint32_t node = 0; node < num_nodes_; ++node) {
            const uint32_t begin = rev_row_ptr_[node];
            const uint32_t end = rev_row_ptr_[node + 1];
            for (uint32_t edge = begin; edge < end; ++edge) {
                const uint32_t base_time = std::max<uint32_t>(1, rev_weights_[edge]);
                float occupancy = 0.0f;
                if (buckets && buckets[node].has_epoch(epoch)) {
                    occupancy = buckets[node].load_volume(
                        static_cast<traffic::AbsoluteTime>(current_sim_time));
                } else if (live_volumes_) {
                    occupancy = static_cast<float>(live_volumes_[node]) * asf;
                }
                double tau_sec = 0.0, so_sec = 0.0;
                if (single_fifo_cost_enabled_ && single_fifo_caps_ != nullptr) {
                    auto [t, s] = ComputeSingleFifoEdgeCosts(occupancy, base_time, node);
                    tau_sec = t; so_sec = s;
                } else {
                    const auto costs = traffic::physics::ComputeRoutingEdgeCost(
                        occupancy, base_time, attrs ? &attrs[node] : nullptr);
                    tau_sec = costs.tau_phys_sec;
                    so_sec = costs.cost_so_sec;
                }
                const uint32_t selected = traffic::physics::RoundRoutingSeconds(
                    cost_mode_ == OracleCostMode::SystemOptimal ? so_sec : tau_sec);
                edge_so_add_[edge] = selected > base_time ? selected - base_time : 0;
            }
        }

        std::atomic<int> completed_zones{0};
        constexpr int kMaxOracleFieldBuildThreads = 8;
        const int openmp_threads = std::min(std::max(1, omp_get_max_threads()),
                                            kMaxOracleFieldBuildThreads);
        std::atomic<bool> heap_overflow{false};
        // Ограничиваем число одновременно живых thread-local рабочих буферов.
        // Меньшее пользовательское значение OpenMP сохраняется.
        #pragma omp parallel num_threads(openmp_threads)
        {
            static thread_local Strict8ArySoALazyHeap pq;
            static thread_local std::vector<uint32_t> dist;
            static thread_local std::vector<uint32_t> visit_tag;
            static thread_local uint32_t current_tag = 0;

            if (dist.size() < num_nodes_) {
                if (!pq.reserve(num_nodes_ * 2)) {
                    heap_overflow.store(true, std::memory_order_relaxed);
                }
                dist.assign(num_nodes_, 0xFFFFFFFF);
                visit_tag.assign(num_nodes_, 0);
            }

            #pragma omp for schedule(dynamic, 4)
            for (int z = start_zone; z < end_zone; ++z) {
                if (heap_overflow.load(std::memory_order_relaxed)) continue;
                uint32_t target_hub = hub_nodes_[z];
                uint16_t* __restrict zone_phi = &phi_[static_cast<size_t>(z) * num_nodes_];

                std::fill(zone_phi, zone_phi + num_nodes_, 0xFFFF);
                current_tag++;
                if (current_tag == 0) {
                    std::fill(visit_tag.begin(), visit_tag.end(), 0);
                    current_tag = 1;
                }

                dist[target_hub] = 0;
                visit_tag[target_hub] = current_tag;
                zone_phi[target_hub] = 0;
                pq.clear();
                if (!pq.push({0, target_hub})) heap_overflow.store(true, std::memory_order_relaxed);

                while (!pq.empty()) {
                    auto [d, u] = pq.pop();
                    if (d > dist[u]) continue;

                    uint32_t edge_start = rev_row_ptr_[u];
                    uint32_t edge_end = rev_row_ptr_[u + 1];

                    for (uint32_t e = edge_start; e < edge_end; ++e) {
                        uint32_t pred = rev_col_ind_[e];
                        uint32_t base_w = std::max<uint32_t>(1, rev_weights_[e]);
                        uint32_t w = base_w + edge_so_add_[e];

                        uint32_t new_d = d + w;
                        if (visit_tag[pred] != current_tag || new_d < dist[pred]) {
                            visit_tag[pred] = current_tag;
                            dist[pred] = new_d;
                            zone_phi[pred] = static_cast<uint16_t>(std::min<uint32_t>(new_d, 0xFFFE));
                            if (!pq.push({new_d, pred})) {
                                heap_overflow.store(true, std::memory_order_relaxed);
                                continue;
                            }
                        }
                    }
                }
                const int completed = completed_zones.fetch_add(1, std::memory_order_relaxed) + 1;
                if (completed % 32 == 0 || completed == end_zone - start_zone) {
                    #pragma omp critical(oracle_progress)
                    std::cout << "[oracle-field] зоны=" << completed << "/" << end_zone - start_zone << std::endl;
                }
            }
        }
        if (heap_overflow.load(std::memory_order_relaxed)) {
            std::cerr << "[oracle-field] Ошибка: переполнение локальной очереди Дейкстры" << std::endl;
            phi_.clear();
            is_initialized_ = false;
            return;
        }
    }

    void UpdatePotentialField(const VolumeBucket* buckets = nullptr,
                              const PenaltyScale* k_magic = nullptr,
                              uint32_t current_sim_time = 0)
    {
        UpdatePotentialFieldChunk(0, num_zones_, buckets, k_magic, current_sim_time);
    }

    /**
     * @brief Вычисляет пару {real_travel_time, so_cost} для перехода на ребро v в момент arr_time.
     * Строго разделяет физическое время проезда (для ETA и корзинок) и системную стоимость Пигу (для выбора пути).
     */
    template<bool TrafficEnabled>
    [[nodiscard]] inline std::pair<double, uint32_t> ComputeEdgeCosts(
        uint32_t v,
        uint32_t base_w,
        double entry,
        const VolumeBucket* buckets,
        const traffic::PenaltyScale* /*k_magic*/
    ) const noexcept {
        float occupancy = 0.0f;
        if constexpr (TrafficEnabled) {
            const auto epoch = bucket_epoch(entry);
            if (buckets && buckets[v].has_epoch(epoch)) {
                occupancy = buckets[v].load_average_epoch(epoch);
            } else if (live_volumes_) {
                occupancy = static_cast<float>(live_volumes_[v]) * std::max<uint16_t>(1, asf_);
            }
        }
        const auto* attrs = edge_attrs_ ? &edge_attrs_[v] : nullptr;
        double tau_sec = 0.0, so_sec = 0.0;
        if (single_fifo_cost_enabled_ && single_fifo_caps_ != nullptr) {
            auto [t, s] = ComputeSingleFifoEdgeCosts(occupancy, base_w, v);
            tau_sec = t; so_sec = s;
        } else {
            const auto costs = traffic::physics::ComputeSegmentCost(occupancy, base_w, attrs);
            tau_sec = costs.tau_phys_sec;
            so_sec = costs.cost_so_sec;
        }
        const double selection = (TrafficEnabled && cost_mode_ == OracleCostMode::SystemOptimal
            ? so_sec : tau_sec) + traffic::physics::StaticSelectionPenalty(base_w, attrs);
        return {tau_sec, traffic::physics::RoundRoutingSeconds(selection)};
    }

    /**
     * @brief Маршрутизация по полю потенциалов (Межзонная трассировка по полю + внутризонный поиск в 1 из 512 зон)
     * @tparam UseAltInZone Если false — в целевой зоне (1/512 графа) используется чистая Дейкстра без чтения массива маяков ALT.
     */
    template<bool TrafficEnabled = true, bool ProfileEnabled = false, bool UseAltInZone = false>
    [[nodiscard]] traffic::RoutingResult Route(
        traffic::NodeID source,
        traffic::NodeID target,
        double start_time = 0,
        const VolumeBucket* buckets = nullptr,
        const traffic::PenaltyScale* k_magic = nullptr,
        uint32_t* out_field_steps = nullptr,
        uint32_t* out_zone_nodes = nullptr,
        double source_remaining_sec = -1.0
    ) {
        return RouteImpl<TrafficEnabled, ProfileEnabled, UseAltInZone, false>(
            source, target, start_time, buckets, k_magic, out_field_steps, out_zone_nodes, source_remaining_sec);
    }

private:
    [[nodiscard]] std::optional<traffic::physics::EdgeCostResult> PinnedSuffixCost(
        uint32_t v, uint32_t base, double entry, const VolumeBucket* buckets,
        double window_start, double window_end) const noexcept {
        if (!traffic::physics::CanExportRouteTime(entry) ||
            entry < window_start || entry >= window_end) return std::nullopt;
        const auto epoch = bucket_epoch(entry);
        if (!buckets[v].has_epoch(epoch)) return std::nullopt;
        const auto cost = traffic::physics::ComputeSegmentCost(buckets[v].load_average_epoch(epoch),
            base, edge_attrs_ ? &edge_attrs_[v] : nullptr);
        if (!std::isfinite(cost.tau_phys_sec) || cost.tau_phys_sec <= 0.0f ||
            !std::isfinite(cost.cost_so_sec)) return std::nullopt;
        return cost;
    }

    struct PinnedSuffixWindow {
        double start, end;
        OracleCostMode mode;
    };

    [[nodiscard]] double TransitionDelay(uint32_t arc) const noexcept {
        return fwd_view_.transition_delay_sec ? fwd_view_.transition_delay_sec[arc] : 0.0;
    }

    template<bool TrafficEnabled, bool ProfileEnabled, bool UseAltInZone, bool PinnedSuffix>
    [[nodiscard]] traffic::RoutingResult RouteImpl(
        traffic::NodeID source, traffic::NodeID target, double start_time,
        const VolumeBucket* buckets, const traffic::PenaltyScale* k_magic,
        uint32_t* out_field_steps, uint32_t* out_zone_nodes,
        double source_remaining_sec, const PinnedSuffixWindow* window = nullptr) {
        using traffic::physics::CanExportRouteTime;
        using traffic::physics::ExportRouteTime;
        traffic::RoutingResult result;
        if (!is_initialized_ || source >= num_nodes_ || target >= num_nodes_ ||
            !CanExportRouteTime(start_time) || !std::isfinite(source_remaining_sec)) return result;
        const double source_tau = source_remaining_sec >= 0.0 ? source_remaining_sec :
            ComputeEdgeCosts<TrafficEnabled>(source, 1u, start_time, buckets, k_magic).first;
        double current_time = start_time + source_tau;
        if (!CanExportRouteTime(current_time)) return result;
        if constexpr (PinnedSuffix) {
            static_assert(TrafficEnabled && !UseAltInZone);
            if (!buckets || !window || start_time < window->start || current_time >= window->end) return result;
        }
        if (source == target) {
            result.path = {source};
            result.etas = {ExportRouteTime(start_time)};
            result.exits = {ExportRouteTime(current_time)};
            result.physical_finish_sec = current_time;
            result.total_weight = result.exits.back() - result.etas.front();
            if (result.total_weight == traffic::INF_WEIGHT) return {};
            return result;
        }
        result.path.reserve(256);
        result.etas.reserve(256);
        result.exits.reserve(256);

        traffic::CpuCycles start_cycles = 0;
        if constexpr (ProfileEnabled) start_cycles = __rdtsc();

        uint16_t target_zone = zone_labels_[target];
        // Непокрытые компоненты возвращаются вызывающему коду для явного поиска ALT.
        if (target_zone >= num_zones_) {
            result.total_weight = traffic::INF_WEIGHT;
            return result;
        }
        const uint16_t* zone_phi = nullptr;
        if constexpr (PinnedSuffix) {
            if (zone_labels_[source] != target_zone) return result;
        } else {
            zone_phi = &phi_[static_cast<size_t>(target_zone) * num_nodes_];
            // Проверка связности по пространственному потенциалу.
            if (zone_phi[source] >= 0xFFFE) return result;
        }

        uint32_t curr = source;
        result.path.push_back(curr);
        result.etas.push_back(ExportRouteTime(start_time));
        result.exits.push_back(ExportRouteTime(current_time));

        bool reached_target_zone = (zone_labels_[curr] == target_zone);
        uint32_t steps = 0;
        uint32_t visited_nodes = 0;

        // Thread-local буфер посещенных узлов для гарантии ацикличности
        thread_local std::vector<uint32_t> path_visit_tag;
        thread_local uint32_t current_path_tag = 0;
        if (path_visit_tag.size() < num_nodes_) {
            path_visit_tag.assign(num_nodes_, 0);
        }
        current_path_tag++;
        if (current_path_tag == 0) {
            path_visit_tag.assign(num_nodes_, 0);
            current_path_tag = 1;
        }
        path_visit_tag[curr] = current_path_tag;

        // =====================================================================
        // ФАЗА 1: Межзонная трассировка коридора по градиенту поля потенциалов
        // (O(L) шагов, 0 операций с кучей, строгий спуск по потенциалу + 2-шаговый локальный обзор)
        // =====================================================================
        if constexpr (!PinnedSuffix) while (!reached_target_zone && curr != target && steps < 500) {
            uint16_t curr_phi = zone_phi[curr];
            // Если мы уже вплотную приблизились к целевой зоне, передаем управление внутризонному поиску
            if (curr_phi <= 25) {
                reached_target_zone = true;
                break;
            }

            uint32_t edge_start = fwd_view_.row_ptr[curr];
            uint32_t edge_end = fwd_view_.row_ptr[curr + 1];
            if (edge_start == edge_end) break;

            uint32_t best_next = traffic::INVALID_NODE;
            uint32_t best_score = 0xFFFFFFFF;
            double best_entry = 0.0;
            double best_exit = 0.0;

            for (uint32_t e = edge_start; e < edge_end; ++e) {
                uint32_t nxt = fwd_view_.col_ind[e];
                if (path_visit_tag[nxt] == current_path_tag) continue;

                uint16_t p1 = zone_phi[nxt];
                if (p1 >= 0xFFFE) continue;

                uint16_t w1 = fwd_view_.static_weights[e];
                const double delay1 = TransitionDelay(e);
                const double entry1 = current_time + delay1;
                if (delay1 < 0.0 || !CanExportRouteTime(entry1)) continue;
                auto [real_t1, so_c1] = ComputeEdgeCosts<TrafficEnabled>(nxt, w1, entry1, buckets, k_magic);
                const double exit1 = entry1 + real_t1;
                if (!CanExportRouteTime(exit1)) continue;
                so_c1 = traffic::physics::AddRoutingSeconds(so_c1, ExportRouteTime(delay1));

                if (nxt == target || zone_labels_[nxt] == target_zone) {
                    uint32_t score = so_c1 + p1;
                    if (score < best_score) {
                        best_score = score;
                        best_next = nxt;
                        best_entry = entry1;
                        best_exit = exit1;
                    }
                    continue;
                }

                // Двухшаговый просмотр вперед (2-step lookahead): исключает заход в тупики и заблокированные развязки
                uint32_t e2_start = fwd_view_.row_ptr[nxt];
                uint32_t e2_end = fwd_view_.row_ptr[nxt + 1];
                uint32_t best_step2_cost = 0xFFFFFFFF;
                uint16_t min_p2 = 0xFFFF;

                for (uint32_t e2 = e2_start; e2 < e2_end; ++e2) {
                    uint32_t nxt2 = fwd_view_.col_ind[e2];
                    if (nxt2 == curr || path_visit_tag[nxt2] == current_path_tag) continue;
                    uint16_t p2 = zone_phi[nxt2];
                    if (p2 >= 0xFFFE) continue;

                    uint16_t w2 = fwd_view_.static_weights[e2];
                    const double delay2 = TransitionDelay(e2);
                    const double entry2 = exit1 + delay2;
                    if (delay2 < 0.0 || !CanExportRouteTime(entry2)) continue;
                    const auto cost2 = ComputeEdgeCosts<TrafficEnabled>(nxt2, w2, entry2, buckets, k_magic);
                    if (!CanExportRouteTime(entry2 + cost2.first)) continue;
                    uint32_t c2 = traffic::physics::AddRoutingSeconds(cost2.second,
                        traffic::physics::AddRoutingSeconds(p2, ExportRouteTime(delay2)));
                    if (c2 < best_step2_cost) {
                        best_step2_cost = c2;
                        min_p2 = p2;
                    }
                }

                if (best_step2_cost == 0xFFFFFFFF) continue;

                // Условие строгого продвижения по градиенту поля к целевой зоне (ацикличность Беллмана)
                if (p1 > curr_phi && min_p2 >= curr_phi) continue;

                const uint32_t total_score = traffic::physics::AddRoutingSeconds(so_c1, best_step2_cost);
                if (total_score < best_score) {
                    best_score = total_score;
                    best_next = nxt;
                    best_entry = entry1;
                    best_exit = exit1;
                }
            }

            if (best_next == traffic::INVALID_NODE) {
                // Если все соседи ведут против градиента (локальный карман), переходим к точному поиску Фазы 2
                break;
            }

            steps++;
            curr = best_next;
            path_visit_tag[curr] = current_path_tag;
            current_time = best_exit;
            result.path.push_back(curr);
            result.etas.push_back(ExportRouteTime(best_entry));
            result.exits.push_back(ExportRouteTime(best_exit));

            if (curr == target || zone_labels_[curr] == target_zone) {
                reached_target_zone = true;
                break;
            }
        }

        // =====================================================================
        // ФАЗА 2: Внутризонная доводка до точного узла target (Strict8ArySoALazyHeap + AVX2 ALT)
        // Запускается внутри целевой зоны (или при выходе из локального кармана)
        // =====================================================================
        if (curr != target) {
            struct LocalNodeState {
                uint32_t g_so = 0xFFFFFFFF;
                double entry = 0.0;
                double exit = 0.0;
                uint32_t h_val = 0;
                uint32_t visit_id = 0;
                uint32_t parent = traffic::INVALID_NODE;
            };

            thread_local std::vector<LocalNodeState> local_states;
            thread_local Strict8ArySoALazyHeap local_pq;
            thread_local uint32_t local_visit_id = 0;

            if (local_states.size() < num_nodes_) {
                local_states.resize(num_nodes_);
            }
            if (!local_pq.reserve(num_nodes_ * 2)) {
                result.total_weight = traffic::INF_WEIGHT;
                return result;
            }

            local_visit_id++;
            if (local_visit_id == 0) {
                for (auto& st : local_states) st.visit_id = 0;
                local_visit_id = 1;
            }

            ALTHeuristic alt;
            const uint16_t* target_l_ptr = nullptr;
            __m256i target_l0 = _mm256_setzero_si256();
            __m256i target_l1 = _mm256_setzero_si256();

            if constexpr (UseAltInZone) {
                if (landmarks_ptr_ && target != traffic::INVALID_NODE) {
                    target_l_ptr = landmarks_ptr_ + (target * TRAFFIC_TOTAL_LANDMARKS * 2);
                    target_l0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(target_l_ptr));
                    target_l1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(target_l_ptr + 16));
                }
            }

            uint32_t h_start = 0;
            if constexpr (UseAltInZone) {
                if (target_l_ptr) {
                    h_start = alt.get_heuristic_avx2(
                        landmarks_ptr_ + (curr * TRAFFIC_TOTAL_LANDMARKS * 2),
                        target_l0, target_l1
                    );
                    h_start = (h_start * 115) / 100;
                }
            }

            local_states[curr].g_so = 0;
            local_states[curr].entry = current_time;
            local_states[curr].exit = current_time;
            local_states[curr].h_val = h_start;
            local_states[curr].visit_id = local_visit_id;
            local_states[curr].parent = traffic::INVALID_NODE;

            local_pq.clear();
            if (!local_pq.push({h_start, curr})) {
                result.total_weight = traffic::INF_WEIGHT;
                return result;
            }

            bool local_found = false;

            while (!local_pq.empty()) {
                auto [f_curr, u] = local_pq.pop();

                if (__builtin_expect(u == target, 0)) {
                    local_found = true;
                    if constexpr (ProfileEnabled) visited_nodes++;
                    break;
                }

                const auto& st_u = local_states[u];
                if (f_curr > traffic::physics::AddRoutingSeconds(st_u.g_so, st_u.h_val)) continue;
                if constexpr (ProfileEnabled) visited_nodes++;

                const uint32_t g_so_u = st_u.g_so;
                const double exit_u = st_u.exit;

                uint32_t edge_start = fwd_view_.row_ptr[u];
                uint32_t edge_end = fwd_view_.row_ptr[u + 1];

                for (uint32_t e = edge_start; e < edge_end; ++e) {
                    uint32_t v = fwd_view_.col_ind[e];
                    // Избегаем возврата на уже пройденный в Фазе 1 хвост маршрута
                    if (v != target && path_visit_tag[v] == current_path_tag && v != curr) continue;

                    const double delay = TransitionDelay(e);
                    const double entry = exit_u + delay;
                    if (delay < 0.0 || !CanExportRouteTime(entry)) continue;
                    const uint32_t base_w = fwd_view_.static_weights[e];
                    double real_step;
                    uint32_t so_step;
                    if constexpr (PinnedSuffix) {
                        const auto cost = PinnedSuffixCost(v, base_w, entry, buckets, window->start, window->end);
                        if (!cost) continue;
                        real_step = cost->tau_phys_sec;
                        const auto* attrs = edge_attrs_ ? &edge_attrs_[v] : nullptr;
                        so_step = traffic::physics::RoundRoutingSeconds(delay +
                            (window->mode == OracleCostMode::SystemOptimal ? cost->cost_so_sec : cost->tau_phys_sec) +
                            traffic::physics::StaticSelectionPenalty(base_w, attrs));
                    } else {
                        const auto cost = ComputeEdgeCosts<TrafficEnabled>(v, base_w, entry, buckets, k_magic);
                        real_step = cost.first;
                        so_step = traffic::physics::AddRoutingSeconds(cost.second, ExportRouteTime(delay));
                    }
                    const double exit = entry + real_step;
                    if (!CanExportRouteTime(exit)) continue;
                    if constexpr (PinnedSuffix) if (exit >= window->end) continue;
                    const uint32_t new_g_so = traffic::physics::AddRoutingSeconds(g_so_u, so_step);
                    auto& st_v = local_states[v];

                    if (st_v.visit_id != local_visit_id || new_g_so < st_v.g_so) {
                        uint32_t h_v = 0;
                        if constexpr (UseAltInZone) {
                            if (target_l_ptr) {
                                h_v = alt.get_heuristic_avx2(
                                    landmarks_ptr_ + (v * TRAFFIC_TOTAL_LANDMARKS * 2),
                                    target_l0, target_l1
                                );
                                h_v = (h_v * 115) / 100;
                            }
                        } else if constexpr (!PinnedSuffix) {
                            // Внутри малой зоны (или при доводке) легкая направляющая от самого поля потенциалов (0 промахов кэша L1!)
                            if (zone_labels_[v] != target_zone && zone_phi[v] < 0xFFFE) {
                                h_v = zone_phi[v];
                            }
                        }
                        st_v.g_so = new_g_so;
                        st_v.entry = entry;
                        st_v.exit = exit;
                        st_v.h_val = h_v;
                        st_v.visit_id = local_visit_id;
                        st_v.parent = u;
                        if (!local_pq.push({traffic::physics::AddRoutingSeconds(new_g_so, h_v), v})) {
                            result.total_weight = traffic::INF_WEIGHT;
                            return result;
                        }
                    }
                }
            }

            if (local_found) {
                std::vector<uint32_t> local_nodes;
                local_nodes.reserve(64);
                uint32_t trace = target;
                while (trace != curr && trace != traffic::INVALID_NODE) {
                    local_nodes.push_back(trace);
                    trace = local_states[trace].parent;
                }
                std::reverse(local_nodes.begin(), local_nodes.end());

                for (uint32_t node : local_nodes) {
                    result.path.push_back(node);
                    const auto& state = local_states[node];
                    result.etas.push_back(ExportRouteTime(state.entry));
                    result.exits.push_back(ExportRouteTime(state.exit));
                }
                current_time = local_states[target].exit;
            }
        }

        if (result.path.empty() || result.path.back() != target) {
            result.total_weight = traffic::INF_WEIGHT;
            return result;
        }

        result.physical_finish_sec = current_time;
        result.total_weight = result.exits.back() - result.etas.front();
        if (result.total_weight == traffic::INF_WEIGHT) return {};
        if (out_field_steps) *out_field_steps = steps;
        if (out_zone_nodes) *out_zone_nodes = visited_nodes;
        if constexpr (ProfileEnabled) {
            result.visited_nodes_count = visited_nodes + steps;
            result.route_cycles = __rdtsc() - start_cycles;
        }

        return result;
    }

public:
    [[nodiscard]] bool BuildTemporalPolicyZone(
        TemporalPolicyGeneration& generation,
        std::uint64_t generation_id,
        uint16_t destination_zone,
        uint32_t first_epoch,
        double observation_time_seconds,
        double publication_time_seconds,
        std::uint64_t snapshot_revision,
        std::uint64_t graph_identity,
        std::uint64_t cost_config_identity,
        const VolumeBucket* buckets,
        std::size_t bucket_count,
        bool reference_r14 = false) const {
        const bool use_f2 = cost_mode_ == OracleCostMode::SystemOptimal && !reference_r14;
        if (!is_initialized_ || !buckets || bucket_count != num_nodes_ || snapshot_revision == 0 ||
            graph_identity == 0 || cost_config_identity == 0 ||
            destination_zone >= num_zones_ || publication_time_seconds < observation_time_seconds ||
            first_epoch > std::numeric_limits<uint32_t>::max() - TemporalZonePolicy::kSlots) {
            return false;
        }
        if (generation.snapshot_buckets &&
            (generation.snapshot_buckets->data() != buckets || generation.snapshot_buckets->size() != bucket_count))
            return false;
        if (!generation.policies.empty() &&
            (generation.first_epoch != first_epoch ||
             generation.observation_time_seconds != observation_time_seconds ||
             generation.publication_time_seconds != publication_time_seconds ||
             generation.snapshot_revision != snapshot_revision ||
             generation.graph_identity != graph_identity ||
             generation.cost_config_identity != cost_config_identity ||
             generation.built_from_buckets != buckets || generation.bucket_count != bucket_count ||
             generation.cost_mode != cost_mode_ || bool(generation.f2_transitions) != use_f2)) {
            return false;
        }
        if (generation.policies.contains(destination_zone)) return false;
        const double forecast_start = bucket_start_time(first_epoch);
        if (!TemporalZonePolicy::IsGridAligned(forecast_start)) return false;
        const std::size_t edges = fwd_view_.row_ptr[num_nodes_];
        for (uint32_t node = 0; node < num_nodes_; ++node)
            for (uint32_t k = 0; k < TemporalZonePolicy::kSlots; ++k)
                if (!buckets[node].has_epoch(first_epoch + k)) return false;
        TemporalZonePolicy::TransitionProvider provider = [&buckets, first_epoch, this](
            std::size_t slot, uint32_t edge) {
            const double departure = bucket_start_time(first_epoch + static_cast<uint32_t>(slot));
            const auto node = fwd_view_.col_ind[edge];
            const double delay = TransitionDelay(edge);
            if (!std::isfinite(delay) || delay < 0.0) return TemporalZonePolicy::Transition{};
            const auto last_epoch = first_epoch + static_cast<uint32_t>(TemporalZonePolicy::kSlots - 1);
            // Переход за горизонт отвергает сама политика по его длительности;
            // для оценки перехода читаем только метки закреплённого прогноза.
            const auto epoch = bucket_epoch(std::min(departure + delay, bucket_start_time(last_epoch)));
            if (!buckets[node].has_epoch(epoch)) return TemporalZonePolicy::Transition{};
            auto transition = ComputeTemporalPolicyTransition(
                buckets[node].load_average_epoch(epoch), fwd_view_.static_weights[edge],
                edge_attrs_ ? &edge_attrs_[node] : nullptr, cost_mode_);
            transition.selection_cost_seconds += delay;
            transition.physical_time_seconds += delay;
            return transition;
        };

        const auto build_started = std::chrono::steady_clock::now();
        auto shared = generation.f2_transitions;
        if (use_f2 && !shared) {
            auto table = std::make_shared<TemporalZonePolicy::SharedTransitions>();
            table->Build(edges, provider);
            shared = std::move(table);
        }
        auto policy = std::make_shared<TemporalZonePolicy>(use_f2 ? TemporalZonePolicy::Storage::F2
                                                                : TemporalZonePolicy::Storage::R14);
        if (!policy->Build(num_nodes_,
                           std::span<const uint32_t>(fwd_view_.row_ptr, num_nodes_ + 1),
                           std::span<const uint32_t>(fwd_view_.col_ind, edges),
                           zone_labels_, destination_zone, forecast_start, provider)) {
            return false;
        }
        generation.id = generation_id;
        generation.first_epoch = first_epoch;
        generation.observation_time_seconds = observation_time_seconds;
        generation.publication_time_seconds = publication_time_seconds;
        generation.snapshot_revision = snapshot_revision;
        generation.built_from_buckets = buckets;
        generation.graph_identity = graph_identity;
        generation.cost_config_identity = cost_config_identity;
        generation.bucket_count = bucket_count;
        generation.cost_mode = cost_mode_;
        generation.build_transitions = policy->diagnostics().evaluated_transitions;
        generation.fifo_violations = policy->diagnostics().fifo_violations;
        generation.max_bellman_residual = policy->diagnostics().max_bellman_residual;
        generation.build_wall_time_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - build_started).count();
        generation.f2_transitions = std::move(shared);
        generation.policies[destination_zone] = std::move(policy);
        return true;
    }

    [[nodiscard]] TemporalPolicyRouteResult RouteTemporalPolicy(
        const TemporalPolicyGeneration& generation,
        traffic::NodeID source,
        traffic::NodeID target,
        double start_time,
        const VolumeBucket* current_buckets,
        std::size_t current_bucket_count,
        std::uint64_t current_snapshot_revision,
        double source_remaining_sec = -1.0) {
        using traffic::physics::CanExportRouteTime;
        using traffic::physics::ExportRouteTime;
        TemporalPolicyRouteResult output;
        output.generation_id = generation.id;
        if (!is_initialized_ || source >= num_nodes_ || target >= num_nodes_ ||
            !current_buckets || current_bucket_count != num_nodes_) {
            output.status = TemporalPolicyStatus::InvalidSnapshot;
            return output;
        }
        if (generation.snapshot_revision != current_snapshot_revision ||
            generation.built_from_buckets != current_buckets || generation.bucket_count != current_bucket_count ||
            (generation.snapshot_buckets && (generation.snapshot_buckets->data() != current_buckets ||
                                            generation.snapshot_buckets->size() != current_bucket_count))) {
            output.status = TemporalPolicyStatus::StaleGeneration;
            return output;
        }
        if (generation.fifo_violations > 0) {
            output.status = TemporalPolicyStatus::FifoViolation;
            return output;
        }
        if (generation.cost_mode != cost_mode_) {
            output.status = TemporalPolicyStatus::StaleGeneration;
            return output;
        }
        const double forecast_start = bucket_start_time(generation.first_epoch);
        const double forecast_end = TemporalZonePolicy::ForecastEnd(forecast_start);
        if (!CanExportRouteTime(start_time) || !std::isfinite(source_remaining_sec)) {
            output.status = TemporalPolicyStatus::InvalidSnapshot;
            return output;
        }
        const auto initial_status = TemporalZonePolicy::Lookup(start_time, forecast_start);
        if (initial_status == TemporalZonePolicy::LookupStatus::PreForecastFallback) {
            output.status = TemporalPolicyStatus::PreForecastFallback;
            return output;
        }
        if (initial_status != TemporalZonePolicy::LookupStatus::TemporalHit) {
            output.status = TemporalPolicyStatus::OutOfHorizon;
            return output;
        }
        double source_tau = source_remaining_sec;
        if (source_tau < 0.0) {
            const auto costs = PinnedSuffixCost(source, 1u, start_time, current_buckets, forecast_start, forecast_end);
            if (!costs) {
                output.status = TemporalPolicyStatus::InvalidSnapshot;
                return output;
            }
            source_tau = costs->tau_phys_sec;
        }
        double physical_exit = start_time + source_tau;
        if (!CanExportRouteTime(physical_exit) || physical_exit >= forecast_end) {
            output.status = TemporalPolicyStatus::OutOfHorizon;
            return output;
        }
        const auto finish = [&](TemporalPolicyStatus status) {
            output.route.physical_finish_sec = physical_exit;
            output.route.total_weight = output.route.exits.back() - output.route.etas.front();
            output.status = status;
        };
        if (source == target) {
            output.route.path = {source};
            output.route.etas = {ExportRouteTime(start_time)};
            output.route.exits = {ExportRouteTime(physical_exit)};
            finish(TemporalPolicyStatus::Hit);
            return output;
        }
        const uint16_t target_zone = zone_labels_[target];
        const auto policy_it = generation.policies.find(target_zone);
        if (target_zone >= num_zones_ || policy_it == generation.policies.end() ||
            !policy_it->second || !policy_it->second->valid()) {
            output.status = TemporalPolicyStatus::ZoneCoverageMiss;
            return output;
        }
        const auto& policy = *policy_it->second;
        output.route.path = {source};
        output.route.etas = {ExportRouteTime(start_time)};
        output.route.exits = {ExportRouteTime(physical_exit)};

        const std::size_t edges = fwd_view_.row_ptr[num_nodes_];
        traffic::NodeID current = source;
        for (std::size_t steps = 0; steps < 500; ++steps) {
            if (current == target) {
                finish(TemporalPolicyStatus::Hit);
                return output;
            }
            if (zone_labels_[current] == target_zone) {
                // Сегмент стыка уже пройден; поиск начинается с его точного выхода.
                const PinnedSuffixWindow window{forecast_start, forecast_end, generation.cost_mode};
                auto suffix = RouteImpl<true, false, false, true>(
                    current, target, physical_exit, generation.built_from_buckets,
                    nullptr, nullptr, nullptr, 0.0, &window);
                if (suffix.total_weight == traffic::INF_WEIGHT || suffix.path.empty() ||
                    suffix.path.front() != current || suffix.path.back() != target) {
                    output.status = TemporalPolicyStatus::TargetUnreachable;
                    output.route = {};
                    return output;
                }
                output.route.path.insert(output.route.path.end(), suffix.path.begin() + 1, suffix.path.end());
                output.route.etas.insert(output.route.etas.end(), suffix.etas.begin() + 1, suffix.etas.end());
                output.route.exits.insert(output.route.exits.end(), suffix.exits.begin() + 1, suffix.exits.end());
                physical_exit = suffix.physical_finish_sec;
                finish(TemporalPolicyStatus::HitWithSpatialSuffix);
                return output;
            }
            const auto policy_slot = TemporalZonePolicy::Slot(physical_exit, forecast_start);
            const auto step = policy.Step(
                policy_slot, current,
                std::span<const uint32_t>(fwd_view_.row_ptr, num_nodes_ + 1),
                std::span<const uint32_t>(fwd_view_.col_ind, edges),
                zone_labels_, target_zone, generation.f2_transitions.get());
            if (step.status == TemporalZonePolicy::LookupStatus::NoPolicy) {
                output.status = TemporalPolicyStatus::NoPolicy;
                output.route = {};
                return output;
            }
            if (step.status == TemporalZonePolicy::LookupStatus::OutOfHorizon) {
                output.status = TemporalPolicyStatus::OutOfHorizon;
                output.route = {};
                return output;
            }
            if (step.status != TemporalZonePolicy::LookupStatus::TemporalHit) {
                output.status = TemporalPolicyStatus::InvalidSnapshot;
                output.route = {};
                return output;
            }
            if (policy.storage() == TemporalZonePolicy::Storage::F2) ++output.f2_steps;
            const double delay = TransitionDelay(step.edge);
            const double entry = physical_exit + delay;
            const auto cost = PinnedSuffixCost(step.next_node, fwd_view_.static_weights[step.edge],
                entry, current_buckets, forecast_start, forecast_end);
            if (delay < 0.0 || !cost) {
                output.status = TemporalPolicyStatus::OutOfHorizon;
                output.route = {};
                return output;
            }
            physical_exit = entry + cost->tau_phys_sec;
            if (!CanExportRouteTime(physical_exit) || physical_exit >= forecast_end) {
                output.status = TemporalPolicyStatus::OutOfHorizon;
                output.route = {};
                return output;
            }
            output.route.path.push_back(step.next_node);
            output.route.etas.push_back(ExportRouteTime(entry));
            output.route.exits.push_back(ExportRouteTime(physical_exit));
            current = step.next_node;
            output.selected_rounding_wait_seconds += step.rounding_wait_seconds;
        }
        output.status = TemporalPolicyStatus::NoPolicy;
        output.route = {};
        return output;
    }

    [[nodiscard]] bool IsInitialized() const noexcept { return is_initialized_; }
    [[nodiscard]] uint16_t GetZoneForNode(traffic::NodeID node) const noexcept {
        return node < zone_labels_.size() ? zone_labels_[node] : std::numeric_limits<uint16_t>::max();
    }
    [[nodiscard]] int GetNumZones() const noexcept { return num_zones_; }
    [[nodiscard]] bool HasTimeAxis() const noexcept { return false; }

    /**
     * Опциональный временной маршрут по одному замороженному прогнозному
     * снимку. Обычный Route() намеренно остаётся spatial-only API.
     *
     * Стоимость выбора c и физическое tau разделены. SO использует конечную
     * разность J(n+1)-J(n) для frozen-path exposure в каждом слоте; это
     * локальный маршрутный суррогат, а не сертификат глобального DSO.
     */
    [[nodiscard]] TemporalRouteResult RouteTemporal(
        traffic::NodeID source,
        traffic::NodeID target,
        traffic::AbsoluteTime start_time,
        const VolumeBucket* buckets,
        const traffic::PenaltyScale* k_magic = nullptr) const {
        (void)k_magic;
        TemporalRouteResult output;
        auto& diag = output.diagnostics;
        diag.cost_mode = cost_mode_;
        diag.has_time_axis = true;
        diag.intervals = static_cast<uint32_t>(TemporalPotentialField<double>::kDefaultIntervals);
        diag.delta_seconds = static_cast<double>(TemporalPotentialField<double>::kDefaultDeltaSeconds);
        diag.forecast_start_seconds = std::ceil(static_cast<double>(start_time) / diag.delta_seconds) * diag.delta_seconds;
        diag.forecast_end_seconds = diag.forecast_start_seconds +
            diag.intervals * diag.delta_seconds;
        if (!is_initialized_ || !buckets || source >= num_nodes_ || target >= num_nodes_) {
            diag.limitation_reason = "router, forecast snapshot or endpoint is invalid";
            return output;
        }
        diag.limitation_reason = "time-dependent RouteTemporal is a standalone approximation; its slot clock is absolute and is not a production contract";
        const double source_tau = ComputeEdgeCosts<true>(source, 1u, start_time, buckets, nullptr).first;
        if (!traffic::physics::CanExportRouteTime(start_time + source_tau)) {
            diag.limitation_reason = "Время выхода с исходного сегмента не представимо";
            return output;
        }
        if (source == target) {
            output.route.path = {source};
            output.route.etas = {start_time};
            output.route.physical_finish_sec = start_time + source_tau;
            output.route.exits = {traffic::physics::ExportRouteTime(output.route.physical_finish_sec)};
            output.route.total_weight = output.route.exits.back() - start_time;
            diag.total_physical_time_seconds = source_tau;
            diag.valid = true;
            diag.max_bellman_residual = 0.0;
            diag.max_error_bound = 0.0;
            return output;
        }

        const std::size_t edges = fwd_view_.row_ptr[num_nodes_];
        std::vector<TemporalPotentialField<double>::Index> rows(num_nodes_ + 1);
        std::vector<TemporalPotentialField<double>::Index> cols(edges);
        for (traffic::NodeID u = 0; u < num_nodes_; ++u) rows[u] = fwd_view_.row_ptr[u];
        rows[num_nodes_] = fwd_view_.row_ptr[num_nodes_];
        for (std::size_t e = 0; e < edges; ++e) cols[e] = fwd_view_.col_ind[e];
        const std::size_t layers = diag.intervals + 1;
        std::vector<double> tau(layers * edges, 0.0);
        std::vector<double> costs(layers * edges, 0.0);
        std::vector<double> occupancy(layers * edges, 0.0);
        std::vector<double> exposure(layers * edges, 0.0);
        diag.selected_slot_exposure_seconds.assign(diag.intervals, 0.0);
        const auto occupancy_at = [&](uint32_t node, double absolute_time) {
            // За горизонтом самостоятельный решатель использует замороженный хвост.
            const auto epoch = bucket_epoch(std::min(absolute_time, diag.forecast_end_seconds));
            return buckets[node].has_epoch(epoch) ? buckets[node].load_average_epoch(epoch) : 0.0f;
        };
        const auto transition_at = [&](uint32_t edge, double departure) {
            const uint32_t node = fwd_view_.col_ind[edge];
            const double delay = TransitionDelay(edge);
            const auto* attrs = edge_attrs_ ? &edge_attrs_[node] : nullptr;
            const auto physical = traffic::physics::ComputeSegmentCost(
                occupancy_at(node, departure + delay), fwd_view_.static_weights[edge], attrs);
            const double penalty = traffic::physics::StaticSelectionPenalty(fwd_view_.static_weights[edge], attrs);
            return std::pair{physical.tau_phys_sec + delay,
                delay + penalty + (cost_mode_ == OracleCostMode::SystemOptimal
                    ? physical.cost_so_sec : physical.tau_phys_sec)};
        };
        for (std::size_t e = 0; e < edges; ++e) {
            const double delay = TransitionDelay(static_cast<uint32_t>(e));
            if (!std::isfinite(delay) || delay < 0.0) {
                diag.limitation_reason = "Недопустимая физическая задержка перехода";
                return output;
            }
            for (std::size_t k = 0; k < layers; ++k) {
                const double slot_begin = diag.forecast_start_seconds + k * diag.delta_seconds;
                occupancy[k * edges + e] = occupancy_at(fwd_view_.col_ind[e], slot_begin);
                const auto [travel_time, selection_cost] = transition_at(static_cast<uint32_t>(e), slot_begin);
                tau[k * edges + e] = travel_time;
                costs[k * edges + e] = selection_cost;
            }
        }
        TemporalPotentialField<double> temporal(
            num_nodes_, rows, cols, tau, costs,
            TemporalPotentialField<double>::Options{diag.intervals, diag.delta_seconds, 1.0e-9, 100000});
        if (!temporal.valid() || !temporal.Solve(target)) {
            diag.limitation_reason = temporal.error();
            return output;
        }
        diag.max_bellman_residual = temporal.diagnostics().max_bellman_residual;
        diag.max_error_bound = temporal.diagnostics().max_total_error_bound;
        diag.tail_approximation = temporal.diagnostics().tail_approximation;
        double elapsed = source_tau;
        diag.total_physical_time_seconds = source_tau;
        double route_selection_cost = 0.0;
        traffic::NodeID current = source;
        output.route.path = {current};
        output.route.etas = {start_time};
        output.route.exits = {traffic::physics::ExportRouteTime(start_time + elapsed)};
        std::vector<traffic::NodeID> visited{current};
        for (std::size_t step = 0; step < 500 && current != target; ++step) {
            const double departure = start_time + elapsed;
            const double relative_departure = std::max(0.0, departure - diag.forecast_start_seconds);
            const auto edge = temporal.BestEdgeAt(relative_departure, current, visited,
                [&](uint32_t arc) { return transition_at(arc, departure); });
            if (!edge) {
                diag.limitation_reason = "temporal field has no finite admissible next transition";
                output.route = {};
                output.route.total_weight = traffic::INF_WEIGHT;
                return output;
            }
            const traffic::NodeID next = fwd_view_.col_ind[*edge];
            const auto [physical_tau, selection_cost] = transition_at(*edge, departure);
            route_selection_cost += selection_cost;
            // Физический шаг уже включает задержку; отделяем E от X без её повторного учёта.
            const double begin = elapsed + TransitionDelay(*edge);
            elapsed += physical_tau;
            const double end = elapsed;
            if (!traffic::physics::CanExportRouteTime(start_time + end)) {
                diag.limitation_reason = "Время выезда не представимо";
                output.route = {};
                return output;
            }
            diag.total_physical_time_seconds += physical_tau;
            for (std::size_t k = 0; k < diag.intervals; ++k) {
                const double left = std::max(begin, diag.forecast_start_seconds - start_time + k * diag.delta_seconds);
                const double right = std::min(end, diag.forecast_start_seconds - start_time + (k + 1) * diag.delta_seconds);
                const double overlap = std::max(0.0, right - left);
                exposure[k * edges + *edge] += overlap;
                diag.selected_slot_exposure_seconds[k] += overlap;
            }
            current = next;
            visited.push_back(current);
            output.route.path.push_back(current);
            output.route.etas.push_back(traffic::physics::ExportRouteTime(start_time + begin));
            output.route.exits.push_back(traffic::physics::ExportRouteTime(start_time + end));
        }
        if (current != target) {
            diag.limitation_reason = "temporal route exceeded admissible path steps";
            output.route = {};
            output.route.total_weight = traffic::INF_WEIGHT;
            return output;
        }
        for (std::size_t k = 0; k < diag.intervals; ++k) {
            for (std::size_t e = 0; e < edges; ++e) {
                if (exposure[k * edges + e] <= 0.0) continue;
                const double n = occupancy[k * edges + e];
                const auto attr = edge_attrs_ ? edge_attrs_[fwd_view_.col_ind[e]] : traffic::ExtendedAttributes{};
                const double free_time = edge_attrs_ ? std::max(0.05, static_cast<double>(attr.t_free_base)) :
                    std::max(1u, static_cast<uint32_t>(fwd_view_.static_weights[e]));
                const double visual = edge_attrs_ ? std::max(1.0, static_cast<double>(attr.visual_capacity)) : 1.0;
                const double jam = edge_attrs_ ? std::max(visual + 1.0, static_cast<double>(attr.jam_capacity)) : visual + 1.0;
                const double curvature = edge_attrs_ ? traffic::physics::DavidsonJByClass(attr.highway_class) : 0.6;
                const double tau_n = traffic::physics::ComputeHyperbolicTravelTime(n, free_time, visual, jam, curvature);
                const double tau_next = traffic::physics::ComputeHyperbolicTravelTime(n + 1.0, free_time, visual, jam, curvature);
                const double fd_j = tau_next + n * (tau_next - tau_n);
                const double slot_fraction = exposure[k * edges + e] / diag.delta_seconds;
                diag.total_exposure_vehicle_seconds += exposure[k * edges + e] * n;
                diag.total_user_equilibrium_cost_seconds += slot_fraction * tau_n;
                diag.total_system_optimal_fd_cost_seconds += slot_fraction * fd_j;
            }
        }
        diag.total_selection_cost_seconds = route_selection_cost;
        output.route.physical_finish_sec = start_time + elapsed;
        output.route.total_weight = output.route.exits.back() - output.route.etas.front();
        diag.valid = true;
        diag.approximation = true;
        diag.limitation_reason = "frozen-path occupancy surrogate; not a global DSO certificate";
        return output;
    }

    [[nodiscard]] uint16_t GetPotential(uint16_t zone, traffic::NodeID node) const noexcept {
        if (zone >= num_zones_ || node >= num_nodes_ || phi_.empty()) return 0xFFFF;
        return phi_[static_cast<size_t>(zone) * num_nodes_ + node];
    }


    struct SystemOptimumStats {
        double poa_ratio = 1.0;          // Цена анархии (TTT_UE / TTT_SO) на нагруженных ребрах
        double pigou_share_pct = 0.0;    // Доля налога Пигу в предельных издержках (%)
        double corridor_so_cv_pct = 0.0; // Коэффициент вариации предельных издержек Пигу между коридорами (%)
        uint32_t congested_edges = 0;    // Число нагруженных ребер
    };

    [[nodiscard]] SystemOptimumStats ComputeSystemOptimumStats(const traffic::PenaltyScale* k_magic) const noexcept {
        SystemOptimumStats st;
        if (!live_volumes_ || !k_magic || num_nodes_ == 0) return st;

        double sum_ue_cost = 0.0;
        double sum_so_cost = 0.0;
        double sum_pigou_tax = 0.0;
        uint32_t cong_cnt = 0;

        for (uint32_t u = 0; u < num_nodes_; ++u) {
            uint32_t v_live = live_volumes_[u] * asf_;
            if (v_live == 0) continue;
            uint32_t base_w = edge_attrs_ ? std::max<uint32_t>(1, static_cast<uint32_t>(edge_attrs_[u].t_free_base)) : 5u;
            double ue_edge = static_cast<double>(base_w);
            double so_edge = static_cast<double>(base_w);
            if (edge_attrs_) {
                const auto& a = edge_attrs_[u];
                const float j_val = traffic::physics::DavidsonJByClass(a.highway_class);
                ue_edge = static_cast<double>(traffic::physics::ComputeHyperbolicTravelTime(
                    static_cast<float>(v_live), static_cast<float>(base_w),
                    a.visual_capacity, a.jam_capacity, j_val));
                if (cost_mode_ == OracleCostMode::SystemOptimal) {
                    so_edge = static_cast<double>(traffic::physics::ComputeHyperbolicEdgeCost(
                        static_cast<float>(v_live), static_cast<float>(base_w),
                        a.visual_capacity, a.jam_capacity, j_val).cost_so_sec);
                } else {
                    so_edge = ue_edge;
                }
            }
            if (ue_edge > static_cast<double>(base_w) + 1e-3) cong_cnt++;
            double pigou = std::max(0.0, so_edge - ue_edge);

            sum_ue_cost += v_live * ue_edge;
            sum_so_cost += v_live * so_edge;
            sum_pigou_tax += v_live * pigou;
        }
        st.congested_edges = cong_cnt;
        if (sum_so_cost > 0.0) {
            st.pigou_share_pct = (sum_pigou_tax / sum_so_cost) * 100.0;
        }
        return st;
    }

private:
    traffic::GraphView fwd_view_{};
    traffic::PointCount num_nodes_{ 0 };
    int num_zones_{ 512 };

    const uint16_t* landmarks_ptr_{ nullptr };
    const traffic::ExtendedAttributes* edge_attrs_{ nullptr };
    const uint32_t* live_volumes_{ nullptr };
    const uint32_t* single_fifo_caps_{ nullptr };
    size_t single_fifo_caps_n_{ 0 };
    bool single_fifo_cost_enabled_{ false };
    uint16_t asf_{ 1 };

    std::vector<uint32_t> rev_row_ptr_;
    std::vector<uint32_t> rev_col_ind_;
    std::vector<uint16_t> rev_weights_;

    std::vector<uint16_t> zone_labels_;
    std::vector<uint32_t> hub_nodes_;

    std::vector<uint16_t> phi_; // 512 * num_nodes_
    std::vector<uint32_t> edge_so_add_; // Надбавка SO/UE на каждую дугу обратного CSR
    std::vector<float> field_ema_vol_;  // Сглаженная нагрузка ребер, управляемая напрямую полем
    OracleCostMode cost_mode_{OracleCostMode::SystemOptimal};
    bool is_initialized_{ false };
};

} // namespace traffic::router::compute
