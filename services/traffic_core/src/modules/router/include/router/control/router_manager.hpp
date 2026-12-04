#pragma once

#include "common/graph_types.hpp"
#include "router/compute/td_alt_router.hpp"
#include "router/compute/oracle_field_router.hpp"
#include "router/control/graph_loader.hpp"
#include "router/control/volume_manager.hpp"
#include "router/compute/temporal_zone_policy.hpp"
#include "common/mmap_region.hpp"
#include "common/spatial_grid.hpp"
#include <string>
#include <expected>
#include <memory>
#include <cstdint>
#include <cstring>
#include <vector>
#include <format>
#include <chrono>
#include <atomic>
#include <shared_mutex>
#include <mutex>
#include <set>
#include <optional>
#include <limits>
#include "../compute/advanced_pqs.hpp"

namespace traffic::router::control {

class RouterManager {
public:
    RouterManager();
    ~RouterManager();

    // Disable copy/move for safety with refs
    RouterManager(const RouterManager&) = delete;
    RouterManager& operator=(const RouterManager&) = delete;

    std::expected<void, std::string> LoadGraphs(const std::string& data_dir);
    
    // =========================================================================
    // 1. БАЗОВЫЙ МЕТОД: 2 точки по NodeID (Собственно вызов TdAltRouter)
    // =========================================================================
    template<bool TrafficEnabled = true, bool ProfileEnabled = false>
    std::expected<traffic::RoutingResult, std::string> Route(
        traffic::NodeID start_node,
        traffic::NodeID target_node,
        double start_time = 0,
        double source_remaining_sec = -1.0
    ) {
        if (!mapped_graph_.csr_region) return std::unexpected<std::string>(std::string("Graphs not loaded"));
        if (start_node == traffic::INVALID_NODE || target_node == traffic::INVALID_NODE) {
            return std::unexpected<std::string>(std::string("Invalid NodeID provided"));
        }

        const uint8_t* csr_ptr = static_cast<const uint8_t*>(mapped_graph_.csr_region->data());
        traffic::PointCount num_nodes;
        std::memcpy(&num_nodes, csr_ptr, sizeof(num_nodes));

        if (start_node >= num_nodes || target_node >= num_nodes) {
            return std::unexpected<std::string>(std::format("Node out of bounds: max {}", num_nodes));
        }

        std::shared_lock field_lock(oracle_field_mutex_);
        if constexpr (TrafficEnabled) {
            if (use_oracle_ && oracle_router_ && oracle_router_->IsInitialized()) {
                temporal_route_calls_.fetch_add(1, std::memory_order_relaxed);
                if (temporal_policy_generation_ && accepted_temporal_snapshot_ &&
                    accepted_temporal_snapshot_->buckets &&
                    static_cast<double>(start_time) >= compute::bucket_start_time(temporal_policy_generation_->first_epoch) &&
                    static_cast<double>(start_time) < compute::TemporalZonePolicy::ForecastEnd(
                        compute::bucket_start_time(temporal_policy_generation_->first_epoch))) {
                    auto temporal = oracle_router_->RouteTemporalPolicy(
                        *temporal_policy_generation_, start_node, target_node, start_time,
                        accepted_temporal_snapshot_->buckets->data(),
                        accepted_temporal_snapshot_->buckets->size(),
                        accepted_temporal_snapshot_->revision, source_remaining_sec);
                    if (temporal.status == compute::TemporalPolicyStatus::Hit ||
                        temporal.status == compute::TemporalPolicyStatus::HitWithSpatialSuffix) {
                        if (temporal.f2_steps != 0) {
                            temporal_f2_route_hits_.fetch_add(1, std::memory_order_relaxed);
                            temporal_f2_steps_.fetch_add(temporal.f2_steps, std::memory_order_relaxed);
                        }
                        temporal_route_hits_.fetch_add(1, std::memory_order_relaxed);
                        oracle_route_calls_.fetch_add(1, std::memory_order_relaxed);
                        return temporal.route;
                    }
                }
                QueueUncoveredTemporalZone(oracle_router_->GetZoneForNode(target_node));
                temporal_route_fallbacks_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (use_oracle_ && oracle_router_ && oracle_router_->IsInitialized()) {
            const auto* buckets = volume_manager_ ? volume_manager_->data() : nullptr;
            const auto* k_magic_ptr = mapped_graph_.kmagic_region ?
                static_cast<const traffic::PenaltyScale*>(mapped_graph_.kmagic_region->data()) : nullptr;
            oracle_route_calls_.fetch_add(1, std::memory_order_relaxed);
            auto result = oracle_router_->Route<TrafficEnabled, ProfileEnabled>(
                start_node, target_node, start_time, buckets, k_magic_ptr, nullptr, nullptr, source_remaining_sec);
            if (result.total_weight != traffic::INF_WEIGHT) {
                return result;
            }
            // Фоллбэк на TD-ALT ниже использует тот же неизменяемый снимок.
        }

        alt_route_calls_.fetch_add(1, std::memory_order_relaxed);
        // Thread-local изоляция A* для конкурентных запросов
        thread_local std::unique_ptr<compute::TdAltRouter<>> tl_router = nullptr;
        if (!tl_router) {
            tl_router = std::make_unique<compute::TdAltRouter<>>(mapped_graph_.view, num_nodes);
            if (mapped_graph_.landmarks_region) {
                tl_router->get_heuristic().set_landmarks(static_cast<const uint16_t*>(mapped_graph_.landmarks_region->data()));
            }
        }
        
        if constexpr (TrafficEnabled) {
            const compute::TrafficCostInputs cost_inputs{
                volume_manager_ ? volume_manager_->data() : nullptr,
                get_edge_attributes_ptr(),
                oracle_live_snapshot_.empty() ? nullptr : oracle_live_snapshot_.data(),
                oracle_asf_,
                nullptr
            };
            auto result = tl_router->RouteTraffic<ProfileEnabled>(
                start_node, target_node, start_time, cost_inputs, source_remaining_sec);
            if (!result) {
                if (result.error() == compute::RouteError::QueueCapacity) {
                    return std::unexpected<std::string>(
                        std::format("Route queue capacity exceeded between {} and {}", start_node, target_node));
                }
                if (result.error() == compute::RouteError::Unreachable) {
                    return std::unexpected<std::string>(
                        std::format("Route disconnected between {} and {}", start_node, target_node));
                }
                return std::unexpected<std::string>("Invalid traffic cost inputs");
            }
            return *result;
        } else {
            auto result = tl_router->RouteFreeFlow<ProfileEnabled>(
                start_node, target_node, start_time, source_remaining_sec, get_edge_attributes_ptr());
            if (result.total_weight == traffic::INF_WEIGHT) {
                return std::unexpected<std::string>(
                    std::format("Route disconnected between {} and {}", start_node, target_node));
            }
            return result;
        }
    }

    // =========================================================================
    // 2. ПЕРЕГРУЗКА: 2 точки по Координатам (Lat/Lon)
    // =========================================================================
    template<bool TrafficEnabled = true, bool ProfileEnabled = false>
    std::expected<traffic::RoutingResult, std::string> Route(
        float lon1, float lat1, float lon2, float lat2, 
        traffic::AbsoluteTime start_time = 0
    ) {
        if (!spatial_grid_) return std::unexpected<std::string>(std::string("Spatial grid not loaded"));

        auto start_pt = spatial_grid_->MapToEdge(lon1, lat1);
        auto target_pt = spatial_grid_->MapToEdge(lon2, lat2);

        if (start_pt.edge_id == traffic::INVALID_NODE) return std::unexpected<std::string>(std::format("Start coord ({}, {}) not found on graph", lon1, lat1));
        if (target_pt.edge_id == traffic::INVALID_NODE) return std::unexpected<std::string>(std::format("Target coord ({}, {}) not found on graph", lon2, lat2));

        return Route<TrafficEnabled, ProfileEnabled>(start_pt.edge_id, target_pt.edge_id, start_time);
    }

    // =========================================================================
    // 3. ПЕРЕГРУЗКА: Multipoint по массиву NodeID
    // =========================================================================
    template<bool TrafficEnabled = true, bool ProfileEnabled = false>
    std::expected<traffic::RoutingResult, std::string> Route(
        const std::vector<traffic::NodeID>& waypoints,
        double start_time = 0,
        double source_remaining_sec = -1.0
    ) {
        if (waypoints.empty()) return std::unexpected<std::string>(std::string("Waypoints array is empty"));
        const size_t first_target = waypoints.size() > 1 ? 1 : 0;
        auto first = Route<TrafficEnabled, ProfileEnabled>(waypoints[0], waypoints[first_target],
                                                          start_time, source_remaining_sec);
        if (!first) return first;
        auto total = std::move(*first);
        for (size_t i = 2; i < waypoints.size(); ++i) {
            // Стык уже пройден; точное время выхода остаётся дробным до поиска.
            auto next = Route<TrafficEnabled, ProfileEnabled>(waypoints[i - 1], waypoints[i],
                                                             total.physical_finish_sec, 0.0);
            if (!next) return std::unexpected(std::format("Multipoint segment [{}] failed: {}", i - 1, next.error()));
            total.path.insert(total.path.end(), next->path.begin() + 1, next->path.end());
            total.etas.insert(total.etas.end(), next->etas.begin() + 1, next->etas.end());
            total.exits.insert(total.exits.end(), next->exits.begin() + 1, next->exits.end());
            total.physical_finish_sec = next->physical_finish_sec;
            total.visited_nodes_count += next->visited_nodes_count;
            total.route_cycles += next->route_cycles;
        }
        total.total_weight = total.exits.back() - total.etas.front();
        if (total.total_weight == traffic::INF_WEIGHT) return std::unexpected("Multipoint duration exceeds the supported range");
        return total;
    }

    // =========================================================================
    // 4. ПЕРЕГРУЗКА: Multipoint по массиву Координат (Lat/Lon)
    // =========================================================================
    template<bool TrafficEnabled = true, bool ProfileEnabled = false>
    std::expected<traffic::RoutingResult, std::string> Route(
        const std::vector<std::pair<float, float>>& coords, 
        traffic::AbsoluteTime start_time = 0
    ) {
        if (!spatial_grid_) return std::unexpected<std::string>(std::string("Spatial grid not loaded"));
        if (coords.empty()) return std::unexpected<std::string>(std::string("Coordinate array is empty"));

        std::vector<traffic::NodeID> waypoints;
        waypoints.reserve(coords.size());

        for (size_t i = 0; i < coords.size(); ++i) {
            auto wp = spatial_grid_->MapToEdge(coords[i].first, coords[i].second);
            if (wp.edge_id == traffic::INVALID_NODE) {
                return std::unexpected<std::string>(std::format("Failed to map coordinate index {} ({}, {})", i, coords[i].first, coords[i].second));
            }
            waypoints.push_back(wp.edge_id);
        }

        return Route<TrafficEnabled, ProfileEnabled>(waypoints, start_time);
    }

    const uint16_t* get_landmarks_ptr() const {
        return (mapped_graph_.landmarks_region) ? 
            static_cast<const uint16_t*>(mapped_graph_.landmarks_region->data()) : nullptr;
    }

    const traffic::PenaltyScale* get_kmagic_ptr() const {
        return (mapped_graph_.kmagic_region) ? 
            static_cast<const traffic::PenaltyScale*>(mapped_graph_.kmagic_region->data()) : nullptr;
    }
    const traffic::GraphView& get_view() const { return mapped_graph_.view; }

    const common::GeometryStore* get_geometry_store() const { return mapped_graph_.geometry_store.get(); }

    int64_t get_osm_id(traffic::NodeID edge_id) const {
        if (!mapped_graph_.osm_ids_region || edge_id >= num_nodes()) return -1;
        return static_cast<const int64_t*>(mapped_graph_.osm_ids_region->data())[edge_id];
    }

    [[nodiscard]] const ExtendedAttributes* get_edge_attributes(traffic::NodeID edge_id) const noexcept {
        const auto* attrs = get_edge_attributes_ptr();
        return attrs && edge_id < num_nodes() ? attrs + edge_id : nullptr;
    }

    [[nodiscard]] const ExtendedAttributes* get_edge_attributes_ptr() const noexcept {
        constexpr size_t HEADER_SIZE = 2 * sizeof(uint32_t);
        if (!mapped_graph_.attributes_region) return nullptr;
        // Заголовок и размер массива сегментов проверены в MappedGraph::load.
        return reinterpret_cast<const ExtendedAttributes*>(
            static_cast<const uint8_t*>(mapped_graph_.attributes_region->data()) + HEADER_SIZE);
    }

    uint8_t get_edge_lanes(traffic::NodeID edge_id) const noexcept {
#ifndef TRAFFIC_DEFAULT_LANES
#  define TRAFFIC_DEFAULT_LANES 1
#endif
        const auto* attrs = get_edge_attributes(edge_id);
        if (!attrs) return TRAFFIC_DEFAULT_LANES;
        return attrs->lanes == 0 ? static_cast<uint8_t>(TRAFFIC_DEFAULT_LANES) : attrs->lanes;
    }

    [[nodiscard]] uint32_t get_edge_physical_capacity(traffic::NodeID edge_id) const noexcept {
        const auto* attrs = get_edge_attributes(edge_id);
        return attrs ? attrs->jam_capacity : 1u;
    }
    /**
     * @brief Вернуть вместимость ребра (кол-во машин) по запечённым lanes, length_m и speed_kmh.
     */
    [[nodiscard]] uint32_t get_edge_capacity(traffic::NodeID edge_id) const noexcept {
        const auto* attrs = get_edge_attributes(edge_id);
        return attrs ? attrs->visual_capacity : 1u;
    }

    // Helpers for benchmarking
    // Helpers for benchmarking
    traffic::PointCount num_nodes() const noexcept;
    traffic::EdgeID num_edges() const noexcept { return mapped_graph_.geometry_store ? mapped_graph_.geometry_store->num_edges() : 0; }
    
    // Returns coords of the first point of the given edge
    std::pair<float, float> get_edge_coords(traffic::EdgeID edge_id) const noexcept {
        if (!mapped_graph_.geometry_store) return {0.0f, 0.0f};
        auto geom = mapped_graph_.geometry_store->get_geometry(edge_id);
        if (geom.points.empty()) return {0.0f, 0.0f};
        return {geom.points[0].x, geom.points[0].y};
    }

    // Получить длину ребра для физики Симулятора
    [[nodiscard]] inline float get_edge_length(traffic::NodeID edge_id) const noexcept {
        if (!mapped_graph_.geometry_store) return 0.0f;
        auto geom = mapped_graph_.geometry_store->get_geometry(edge_id);
        if (geom.points.empty()) return 0.0f;
        return geom.accum_lens.back();
    }
    
    // Прямой доступ к менеджеру корзинок для Симулятора
    traffic::router::control::VolumeManager* get_volume_manager() noexcept { return volume_manager_.get(); }

    /**
     * @brief Построить кэш центроидов рёбер из SpatialGrid (однократно при старте).
     * @return unordered_map<EdgeID, pair<lon, lat>>
     */
    [[nodiscard]] std::unordered_map<traffic::EdgeID, std::pair<float, float>>
    BuildEdgeCentroidCache() const noexcept
    {
        if ( spatial_grid_ ) return spatial_grid_->BuildEdgeCentroidCache();
        return {};
    }

    static constexpr uint32_t kOracleFieldUpdateIntervalSec = 120;
    using OracleCostMode = compute::OracleCostMode;

    // Настройки можно задать до LoadGraphs: они применяются к созданному оракулу.
    void SetUseOracle(bool enabled) noexcept { use_oracle_ = enabled; }
    void SetOracleCostMode(OracleCostMode mode) {
        std::unique_lock field_lock(oracle_field_mutex_);
        if (pending_oracle_cost_mode_ == mode) return;
        pending_oracle_cost_mode_ = mode;
        ResetTemporalPolicies(/*preserve_demand=*/true);
        rejected_temporal_epoch_.reset();
        if (oracle_router_) oracle_router_->SetCostMode(mode);
    }
    [[nodiscard]] OracleCostMode GetOracleCostMode() const noexcept {
        std::shared_lock field_lock(oracle_field_mutex_);
        return oracle_router_ ? oracle_router_->GetCostMode() : pending_oracle_cost_mode_;
    }
    [[nodiscard]] uint64_t GetOracleFieldUpdateCount() const noexcept {
        return oracle_field_update_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t GetOracleFieldUpdateTimeUs() const noexcept {
        return oracle_field_update_time_us_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t GetOracleLastUpdateTimeUs() const noexcept {
        return oracle_field_last_update_us_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t GetOracleRouteCalls() const noexcept { return oracle_route_calls_.load(); }
    [[nodiscard]] uint64_t GetAltRouteCalls() const noexcept { return alt_route_calls_.load(); }
    [[nodiscard]] uint64_t GetTemporalRouteCalls() const noexcept { return temporal_route_calls_.load(); }
    [[nodiscard]] uint64_t GetTemporalRouteHits() const noexcept { return temporal_route_hits_.load(); }
    [[nodiscard]] uint64_t GetTemporalRouteFallbacks() const noexcept { return temporal_route_fallbacks_.load(); }
    [[nodiscard]] uint64_t GetTemporalPolicyBuildCount() const noexcept { return temporal_policy_build_count_.load(); }
    [[nodiscard]] uint64_t GetTemporalPolicyBuildTimeUs() const noexcept { return temporal_policy_build_time_us_.load(); }
    [[nodiscard]] uint64_t GetTemporalPublishedGenerations() const noexcept { return temporal_published_generations_.load(); }
    [[nodiscard]] uint64_t GetTemporalF2ZonesBuilt() const noexcept { return temporal_f2_zones_built_.load(); }
    [[nodiscard]] uint64_t GetTemporalF2RouteHits() const noexcept { return temporal_f2_route_hits_.load(); }
    [[nodiscard]] uint64_t GetTemporalF2Steps() const noexcept { return temporal_f2_steps_.load(); }
    [[nodiscard]] std::size_t GetTemporalF2SharedBytes() const {
        std::shared_lock lock(oracle_field_mutex_);
        if (!temporal_policy_generation_ || !temporal_policy_generation_->f2_transitions) return 0;
        return temporal_policy_generation_->f2_transitions->bytes();
    }
    [[nodiscard]] bool IsUsingOracle() const noexcept { return use_oracle_ && oracle_router_ && oracle_router_->IsInitialized(); }
    [[nodiscard]] compute::OracleFieldRouter* GetOracleRouter() noexcept { return oracle_router_.get(); }

    [[nodiscard]] traffic::router::compute::TemporalPolicyRouteResult RouteTemporalPolicy(
        traffic::NodeID source, traffic::NodeID target, traffic::AbsoluteTime start_time) const {
        std::shared_lock field_lock(oracle_field_mutex_);
        if (!oracle_router_ || !temporal_policy_generation_ || !accepted_temporal_snapshot_ ||
            !accepted_temporal_snapshot_->buckets) return {};
        return oracle_router_->RouteTemporalPolicy(
            *temporal_policy_generation_, source, target, start_time,
            accepted_temporal_snapshot_->buckets->data(),
            accepted_temporal_snapshot_->buckets->size(), accepted_temporal_snapshot_->revision);
    }

     [[nodiscard]] bool raw_newer_pending() const noexcept {
         return latest_raw_revision_.load(std::memory_order_relaxed) > accepted_generation_revision_.load(std::memory_order_relaxed);
     }
     [[nodiscard]] uint64_t GetTemporalGenerationAgeSlots(traffic::AbsoluteTime now) const {
         std::shared_lock lock(oracle_field_mutex_);
         if (!temporal_policy_generation_) return 0;
         const auto start = compute::bucket_start_time(temporal_policy_generation_->first_epoch);
         if (now <= start) return 0;
         return static_cast<uint64_t>((static_cast<double>(now) - start) /
                                      compute::TemporalZonePolicy::kSlotWidthSeconds);
     }

    bool ServiceTemporalPolicyMaintenance(double sim_now) {
        std::unique_lock field_lock(oracle_field_mutex_);
        if (!IsUsingOracle() || oracle_asf_ != 1 || !std::isfinite(sim_now) || sim_now < 0.0)
            return false;
        if (temporal_batch_ && sim_now >= TemporalWindowEnd(temporal_batch_->snapshot->diagnostics.first_epoch))
            RejectTemporalBatch("Истекло окно закреплённого прогноза");
        if (!temporal_batch_) {
            if (!latest_temporal_snapshot_) return false;
            const auto& raw = *latest_temporal_snapshot_;
            if (rejected_temporal_epoch_ && raw.diagnostics.first_epoch <= *rejected_temporal_epoch_)
                return false;
            const bool expired = temporal_policy_generation_ &&
                sim_now >= TemporalWindowEnd(temporal_policy_generation_->first_epoch);
            std::set<uint16_t> zones;
            {
                std::lock_guard queue_lock(temporal_maintenance_mutex_);
                if (pending_temporal_zones_.empty() && !expired) return false;
                zones = pending_temporal_zones_;
            }
            if (temporal_policy_generation_)
                for (const auto& [zone, policy] : temporal_policy_generation_->policies)
                    zones.insert(zone);
            if (zones.empty()) return false;
            temporal_batch_.emplace();
            temporal_batch_->snapshot = latest_temporal_snapshot_;
            temporal_batch_->zones.assign(zones.begin(), zones.end());
            if (!raw.diagnostics.valid || !raw.buckets || raw.buckets->size() != num_nodes() ||
                sim_now >= TemporalWindowEnd(raw.diagnostics.first_epoch)) {
                RejectTemporalBatch("Последний прогноз непригоден или просрочен");
                return false;
            }
            temporal_batch_->generation = std::make_shared<compute::TemporalPolicyGeneration>();
            temporal_batch_->generation->id = next_temporal_generation_id_++;
        }

        auto& batch = *temporal_batch_;
        const auto& pinned = *batch.snapshot;
        const auto& d = pinned.diagnostics;
        auto& generation = *batch.generation;
        if (batch.built < batch.zones.size()) {
            const auto start = std::chrono::steady_clock::now();
            const auto graph = reinterpret_cast<std::uintptr_t>(mapped_graph_.csr_region->data()) | 1ull;
            const uint64_t config =
                (static_cast<uint64_t>(static_cast<uint8_t>(oracle_router_->GetCostMode())) << 56) ^
                (static_cast<uint64_t>(oracle_asf_) << 48) ^
                (static_cast<uint64_t>(d.slot_count) << 40) ^
                (static_cast<uint64_t>(d.slot_width_sec * 10.0) << 32) ^
                (static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(get_edge_attributes_ptr())) | 1ull);
            if (!oracle_router_->BuildTemporalPolicyZone(generation, generation.id, batch.zones[batch.built],
                    d.first_epoch, d.observation_time_sec, d.publication_time_sec, pinned.revision,
                    graph, config, pinned.buckets->data(), pinned.buckets->size())) {
                RejectTemporalBatch("Не удалось построить зону закреплённой партии");
                return false;
            }
            if (generation.fifo_violations != 0) {
                RejectTemporalBatch("Нарушение FIFO при построении зоны закреплённой партии");
                return false;
            }
            ++batch.built;
            temporal_policy_build_count_.fetch_add(1, std::memory_order_relaxed);
            if (generation.f2_transitions) temporal_f2_zones_built_.fetch_add(1, std::memory_order_relaxed);
            temporal_policy_build_time_us_.fetch_add(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start).count(), std::memory_order_relaxed);
        }
        if (batch.built != batch.zones.size() || sim_now < compute::bucket_start_time(d.first_epoch))
            return false;

        // Только целый комплект виден запросам; более свежий raw его не заменяет.
        generation.snapshot_buckets = pinned.buckets;
        accepted_generation_revision_.store(pinned.revision, std::memory_order_relaxed);
        accepted_temporal_snapshot_ = batch.snapshot;
        temporal_policy_generation_ = std::move(batch.generation);
        temporal_published_generations_.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard queue_lock(temporal_maintenance_mutex_);
            for (const auto zone : batch.zones) pending_temporal_zones_.erase(zone);
        }
        temporal_batch_.reset();
        return true;
    }

    void RequestTemporalPolicyZone(uint16_t zone) {
        std::shared_lock field_lock(oracle_field_mutex_);
        QueueUncoveredTemporalZone(zone);
    }

    bool BuildTemporalPolicyZone(uint16_t destination_zone, double sim_now) {
        RequestTemporalPolicyZone(destination_zone);
        return ServiceTemporalPolicyMaintenance(sim_now);
    }

    [[nodiscard]] uint64_t GetAcceptedTemporalRevision() const {
        std::shared_lock field_lock(oracle_field_mutex_);
        return accepted_temporal_snapshot_ ? accepted_temporal_snapshot_->revision : 0;
    }

    [[nodiscard]] uint64_t GetTemporalPolicyGenerationId() const noexcept {
        std::shared_lock field_lock(oracle_field_mutex_);
        return temporal_policy_generation_ ? temporal_policy_generation_->id : 0;
    }

    bool PublishForecast(traffic::router::control::VolumeManager::ForecastSnapshot&& snapshot) {
        std::unique_lock field_lock(oracle_field_mutex_);
        // Прогноз и live fallback используют физические автомобили. При ASF != 1
        // fallback масштабируется отдельно, поэтому смешивать эти единицы нельзя.
        if (oracle_asf_ != 1) return false;
        if (!volume_manager_ || !volume_manager_->Publish(std::move(snapshot))) return false;
        auto pinned = std::make_shared<const VolumeManager::ImmutableSnapshot>(volume_manager_->snapshot());
        latest_raw_revision_.store(pinned->revision, std::memory_order_relaxed);
        latest_temporal_snapshot_ = std::move(pinned);
        return true;
    }

    void InvalidateForecast(const std::string& reason) {
        std::unique_lock field_lock(oracle_field_mutex_);
        InvalidateForecastLocked(reason);
    }

    void ClearForecast() {
        std::unique_lock field_lock(oracle_field_mutex_);
        if (volume_manager_) volume_manager_->Clear();
        ResetTemporalPolicies(/*preserve_demand=*/false);
        latest_temporal_snapshot_.reset();
        latest_raw_revision_.store(0, std::memory_order_relaxed);
        rejected_temporal_epoch_.reset();
    }

    [[nodiscard]] traffic::router::control::ForecastDiagnostics GetForecastDiagnostics() const {
        std::shared_lock field_lock(oracle_field_mutex_);
        return volume_manager_ ? volume_manager_->diagnostics() : traffic::router::control::ForecastDiagnostics{};
    }

    void SetLiveVolumes(const uint32_t* live_volumes, uint16_t asf = 1) {
        std::unique_lock field_lock(oracle_field_mutex_);
        const uint16_t normalized_asf = asf > 0 ? asf : 1;
        if (volume_manager_ && normalized_asf != oracle_asf_) {
            InvalidateForecastLocked("Изменился ASF: опубликованный forecast очищен");
            rejected_temporal_epoch_.reset();
        }
        live_volumes_source_ = live_volumes;
        oracle_asf_ = normalized_asf;
        SnapshotLiveVolumes();
    }

    void UpdateOracleField(uint32_t current_sim_time = 0) {
        if (!use_oracle_ || !oracle_router_ || !oracle_router_->IsInitialized()) return;
        std::unique_lock field_lock(oracle_field_mutex_);
        SnapshotLiveVolumes();
        const auto start = std::chrono::steady_clock::now();
        oracle_router_->UpdatePotentialField(nullptr, get_kmagic_ptr(), current_sim_time);
        RecordOracleFieldUpdate(start);
    }

    void UpdateOracleFieldChunk(int start_zone, int zone_count, uint32_t current_sim_time = 0) {
        if (!use_oracle_ || !oracle_router_ || !oracle_router_->IsInitialized() || zone_count <= 0 || start_zone < 0) return;
        std::unique_lock field_lock(oracle_field_mutex_);
        SnapshotLiveVolumes();
        const auto start = std::chrono::steady_clock::now();
        oracle_router_->UpdatePotentialFieldChunk(start_zone, zone_count, nullptr, get_kmagic_ptr(), current_sim_time);
        RecordOracleFieldUpdate(start);
    }

private:
    struct TemporalBatch {
        std::shared_ptr<const VolumeManager::ImmutableSnapshot> snapshot;
        std::shared_ptr<compute::TemporalPolicyGeneration> generation;
        std::vector<uint16_t> zones;
        std::size_t built = 0;
    };

    static double TemporalWindowEnd(uint32_t first_epoch) noexcept {
        return compute::TemporalZonePolicy::ForecastEnd(compute::bucket_start_time(first_epoch));
    }

    // Порядок захвата: сначала поле (разделяемо или исключительно), затем очередь.
    void QueueUncoveredTemporalZone(uint16_t zone) {
        if (!oracle_router_ || zone >= oracle_router_->GetNumZones() ||
            (temporal_policy_generation_ && temporal_policy_generation_->policies.contains(zone))) return;
        std::lock_guard queue_lock(temporal_maintenance_mutex_);
        pending_temporal_zones_.insert(zone);
    }

    void RejectTemporalBatch(const char* reason) {
        const auto& snapshot = *temporal_batch_->snapshot;
        rejected_temporal_epoch_ = snapshot.diagnostics.first_epoch;
        {
            std::lock_guard queue_lock(temporal_maintenance_mutex_);
            pending_temporal_zones_.insert(temporal_batch_->zones.begin(), temporal_batch_->zones.end());
        }
        std::cerr << "[temporal-policy] ревизия=" << snapshot.revision << ": " << reason << '\n';
        temporal_batch_.reset();
    }

    void ResetTemporalPolicies(bool preserve_demand) {
        std::lock_guard queue_lock(temporal_maintenance_mutex_);
        if (preserve_demand) {
            if (temporal_batch_)
                pending_temporal_zones_.insert(temporal_batch_->zones.begin(), temporal_batch_->zones.end());
            if (temporal_policy_generation_)
                for (const auto& [zone, policy] : temporal_policy_generation_->policies)
                    pending_temporal_zones_.insert(zone);
        } else {
            pending_temporal_zones_.clear();
        }
        temporal_batch_.reset();
        temporal_policy_generation_.reset();
        accepted_temporal_snapshot_.reset();
        accepted_generation_revision_.store(0, std::memory_order_relaxed);
    }

    void InvalidateForecastLocked(const std::string& reason) {
        if (volume_manager_) volume_manager_->Invalidate(reason);
        ResetTemporalPolicies(/*preserve_demand=*/true);
        latest_temporal_snapshot_.reset();
        latest_raw_revision_.store(0, std::memory_order_relaxed);
    }

    void SnapshotLiveVolumes() {
        // Этот метод вызывается только потоком симуляции под исключительной блокировкой поля.
        // Поиски читают неизменяемый снимок вместо изменяемого физикой массива.
        oracle_live_snapshot_.resize(static_cast<size_t>(num_nodes()));
        if (live_volumes_source_) {
            std::copy_n(live_volumes_source_, oracle_live_snapshot_.size(), oracle_live_snapshot_.data());
        } else {
            std::fill(oracle_live_snapshot_.begin(), oracle_live_snapshot_.end(), 0);
        }
        if (oracle_router_) oracle_router_->SetLiveVolumes(oracle_live_snapshot_.data(), oracle_asf_);
    }

    void RecordOracleFieldUpdate(std::chrono::steady_clock::time_point start) noexcept {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count();
        oracle_field_last_update_us_.store(static_cast<uint64_t>(elapsed), std::memory_order_relaxed);
        oracle_field_update_time_us_.fetch_add(static_cast<uint64_t>(elapsed), std::memory_order_relaxed);
        oracle_field_update_count_.fetch_add(1, std::memory_order_relaxed);
    }

    // Вычисляет длину ребра в метрах на основе его реальной геометрии
    float CalculateEdgeLength(traffic::EdgeID edge_id) const;
    // Оценивает время проезда по ребру (для вычисления смещений)
    float CalculateEdgeTime(traffic::EdgeID edge_id) const;

    MappedGraph mapped_graph_;
    std::unique_ptr<traffic::common::SpatialGrid> spatial_grid_;
    std::unique_ptr<traffic::router::control::VolumeManager> volume_manager_;
    std::unique_ptr<compute::OracleFieldRouter> oracle_router_;
    std::shared_ptr<const compute::TemporalPolicyGeneration> temporal_policy_generation_;
    std::shared_ptr<const VolumeManager::ImmutableSnapshot> accepted_temporal_snapshot_;
    std::shared_ptr<const VolumeManager::ImmutableSnapshot> latest_temporal_snapshot_;
    std::optional<TemporalBatch> temporal_batch_;
    std::optional<uint32_t> rejected_temporal_epoch_;
    std::mutex temporal_maintenance_mutex_;
    std::set<uint16_t> pending_temporal_zones_;
    std::uint16_t temporal_zone_count_ = 0;
    std::atomic<uint64_t> latest_raw_revision_{0};
    std::atomic<uint64_t> accepted_generation_revision_{0};
    uint64_t next_temporal_generation_id_ = 1;
    bool use_oracle_{ true };
    OracleCostMode pending_oracle_cost_mode_{OracleCostMode::SystemOptimal};
    const uint32_t* live_volumes_source_{nullptr};
    uint16_t oracle_asf_{1};
    std::vector<uint32_t> oracle_live_snapshot_;
    mutable std::shared_mutex oracle_field_mutex_;
    std::atomic<uint64_t> oracle_route_calls_{0};
    std::atomic<uint64_t> alt_route_calls_{0};
    std::atomic<uint64_t> temporal_route_calls_{0};
    std::atomic<uint64_t> temporal_route_hits_{0};
    std::atomic<uint64_t> temporal_route_fallbacks_{0};
    std::atomic<uint64_t> temporal_policy_build_count_{0};
    std::atomic<uint64_t> temporal_policy_build_time_us_{0};
    std::atomic<uint64_t> temporal_published_generations_{0};
    std::atomic<uint64_t> temporal_f2_zones_built_{0};
    std::atomic<uint64_t> temporal_f2_route_hits_{0};
    std::atomic<uint64_t> temporal_f2_steps_{0};
    std::atomic<uint64_t> oracle_field_update_count_{0};
    std::atomic<uint64_t> oracle_field_update_time_us_{0};
    std::atomic<uint64_t> oracle_field_last_update_us_{0};
};

} // namespace traffic::router::control
