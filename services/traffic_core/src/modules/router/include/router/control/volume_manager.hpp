#pragma once

#include "common/hyperbolic_cost.hpp"
#include "router/compute/volume_bucket.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <memory>

namespace traffic::router::control {

struct ForecastVehicle {
    uint32_t agent_id = 0;
    traffic::EdgeID current_edge = traffic::INVALID_NODE;
    double position_m = 0.0;
    double velocity_mps = 0.0;
    bool in_queue = false;
    std::span<const traffic::EdgeID> remaining_path;
};

struct ForecastEdge {
    float length_m = 0.0f;
    float free_time_sec = 0.0f;
    float visual_capacity = 1.0f;
    float jam_capacity = 1.0f;
    float frozen_occupancy = 0.0f;
    float curvature = 0.6f;
};

struct ForecastDiagnostics {
    bool valid = false;
    bool limited = false;
    bool approximation = true;
    bool grid_aligned = true;
    std::string coverage_mode = "grid_aligned_frozen_path";
    uint32_t first_epoch = 0;
    uint32_t slot_count = traffic::router::compute::NUM_BUCKETS;
    double slot_width_sec = traffic::router::compute::BUCKET_WIDTH_SECONDS;
    double snapshot_time_sec = 0.0;
    double observation_time_sec = 0.0;
    double publication_time_sec = 0.0;
    double publication_lag_sec = 0.0;
    double forecast_start_sec = 0.0;
    double forecast_end_sec = 0.0;
    double build_wall_time_ms = 0.0;
    double total_vehicle_seconds = 0.0;
    double expected_vehicle_seconds = 0.0;
    double conservation_error = 0.0;
    uint64_t completed_vehicle_count = 0;
    std::string invalid_reason;
    std::string limitation_reason;
};

struct ForecastSnapshot {
    std::vector<traffic::router::compute::VolumeBucket> buckets;
    ForecastDiagnostics diagnostics;
};

struct ImmutableForecastSnapshot {
    std::shared_ptr<const std::vector<traffic::router::compute::VolumeBucket>> buckets;
    ForecastDiagnostics diagnostics;
    uint64_t revision = 0;
};

class VolumeManager {
public:
    using ForecastSnapshot = traffic::router::control::ForecastSnapshot;
    using Snapshot = ForecastSnapshot;
    using ImmutableSnapshot = traffic::router::control::ImmutableForecastSnapshot;

    explicit VolumeManager(traffic::PointCount num_edges)
        : buckets_(std::make_shared<const std::vector<traffic::router::compute::VolumeBucket>>(
              static_cast<size_t>(num_edges))) {}

    [[nodiscard]] const traffic::router::compute::VolumeBucket* data() const noexcept {
        return buckets_->data();
    }
    [[nodiscard]] size_t size() const noexcept { return buckets_->size(); }
    [[nodiscard]] uint64_t revision() const noexcept { return revision_; }
    [[nodiscard]] ImmutableSnapshot snapshot() const {
        return {buckets_, diagnostics_, revision_};
    }

    /**
     * Проекция физических машин по текущему замороженному пути.
     * Текущий остаток пути использует измеренную позицию и скорость; далее
     * время проезда фиксируется по физической occupancy исходного снимка.
     * Это не динамическое поле Phi[k] и не прогноз освобождения затора.
     * Все очереди, неизвестные задержки и нарушения вместимости отвергаются.
     * Окно начинается на ceil(now/112.5), поэтому не содержит выдуманной истории.
     */
    [[nodiscard]] ForecastSnapshot BuildForecast(
        std::span<const ForecastVehicle> vehicles,
        std::span<const ForecastEdge> edges,
        double now_seconds) const {
        using namespace traffic::router::compute;
        const auto build_started = std::chrono::steady_clock::now();
        ForecastSnapshot snapshot;
        auto& diag = snapshot.diagnostics;
        diag.snapshot_time_sec = now_seconds;
        diag.observation_time_sec = now_seconds;
        diag.publication_time_sec = now_seconds;
        diag.publication_lag_sec = 0.0;
        auto finish = [&snapshot, build_started]() {
            snapshot.diagnostics.build_wall_time_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - build_started).count();
            return std::move(snapshot);
        };
        auto reject = [&snapshot, &finish](const char* reason) {
            snapshot.buckets.clear();
            snapshot.diagnostics.valid = false;
            snapshot.diagnostics.limited = false;
            snapshot.diagnostics.invalid_reason = reason;
            return finish();
        };
        if (!std::isfinite(now_seconds) || now_seconds < 0.0 || edges.size() != buckets_->size())
            return reject("Некорректное время или размер физического снимка");
        const double first_epoch = std::ceil(now_seconds / BUCKET_WIDTH_SECONDS);
        if (first_epoch > std::numeric_limits<uint32_t>::max() - NUM_BUCKETS)
            return reject("Переполнение абсолютной эпохи прогноза");
        diag.first_epoch = static_cast<uint32_t>(first_epoch);
        diag.forecast_start_sec = bucket_start_time(diag.first_epoch);
        diag.forecast_end_sec = bucket_start_time(diag.first_epoch + NUM_BUCKETS);

        std::vector<double> frozen_times(edges.size());
        for (size_t e = 0; e < edges.size(); ++e) {
            const auto& edge = edges[e];
            if (!std::isfinite(edge.length_m) || edge.length_m <= 0.0f ||
                !std::isfinite(edge.free_time_sec) || edge.free_time_sec <= 0.0f ||
                !std::isfinite(edge.visual_capacity) || edge.visual_capacity < 1.0f ||
                !std::isfinite(edge.jam_capacity) || edge.jam_capacity < 1.0f ||
                !std::isfinite(edge.frozen_occupancy) || edge.frozen_occupancy < 0.0f ||
                !std::isfinite(edge.curvature) || edge.curvature <= 0.0f)
                return reject("Некорректные физические параметры ребра");
            frozen_times[e] = traffic::physics::ComputeHyperbolicTravelTime(
                edge.frozen_occupancy, edge.free_time_sec, edge.visual_capacity,
                edge.jam_capacity, edge.curvature);
            if (!std::isfinite(frozen_times[e]) || frozen_times[e] <= 0.0)
                return reject("Неизвестное время проезда ребра");
        }
        std::vector<uint32_t> live_counts(edges.size(), 0);
        std::vector<uint32_t> agent_ids;
        bool has_queued_vehicle = false;
        agent_ids.reserve(vehicles.size());
        for (const auto& vehicle : vehicles) {
            if (vehicle.current_edge >= edges.size() || vehicle.remaining_path.empty() ||
                vehicle.remaining_path.front() != vehicle.current_edge ||
                !std::isfinite(vehicle.position_m) || vehicle.position_m < 0.0 ||
                vehicle.position_m > edges[vehicle.current_edge].length_m ||
                !std::isfinite(vehicle.velocity_mps) || vehicle.velocity_mps < 0.0 ||
                (!vehicle.in_queue && vehicle.velocity_mps <= 0.0))
                return reject("Неизвестное время проезда или неверное положение машины");
            for (const auto edge : vehicle.remaining_path)
                if (edge >= edges.size()) return reject("Неизвестное ребро в замороженном пути");
            has_queued_vehicle = has_queued_vehicle || vehicle.in_queue;
            ++live_counts[vehicle.current_edge];
            agent_ids.push_back(vehicle.agent_id);
        }
        std::sort(agent_ids.begin(), agent_ids.end());
        if (std::adjacent_find(agent_ids.begin(), agent_ids.end()) != agent_ids.end())
            return reject("Одна машина включена в физический снимок несколько раз");
        for (size_t e = 0; e < edges.size(); ++e) {
            if (std::abs(static_cast<double>(live_counts[e]) - edges[e].frozen_occupancy) > 1.0e-6)
                return reject("Физические машины не согласованы с живой occupancy");
            if (live_counts[e] > edges[e].jam_capacity + 1.0e-6)
                return reject("Исходная физическая occupancy превышает jam capacity");
        }

        struct Interval { traffic::EdgeID edge; double begin; double end; };
        std::vector<Interval> intervals;
        std::vector<double> edge_exposure(edges.size(), 0.0);
        double expected_exposure = 0.0;
        for (const auto& vehicle : vehicles) {
            double time = now_seconds;
            if (vehicle.in_queue) {
                // Для стоящей машины неизвестно время освобождения ребра.
                // Консервативно удерживаем её на нём до конца горизонта и не
                // выдумываем продвижение по последующим сегментам маршрута.
                const double physical_end = diag.forecast_end_sec;
                intervals.push_back({vehicle.current_edge, now_seconds, physical_end});
                const double clipped_begin = std::max(now_seconds, diag.forecast_start_sec);
                if (physical_end > clipped_begin)
                    edge_exposure[vehicle.current_edge] += physical_end - clipped_begin;
                expected_exposure += std::max(0.0, physical_end -
                    std::max(now_seconds, diag.forecast_start_sec));
                continue;
            }
            for (size_t i = 0; i < vehicle.remaining_path.size() && time < diag.forecast_end_sec; ++i) {
                const auto edge = vehicle.remaining_path[i];
                const double duration = i == 0
                    ? (static_cast<double>(edges[edge].length_m) - vehicle.position_m) /
                        vehicle.velocity_mps
                    : frozen_times[edge];
                if (!std::isfinite(duration) || duration < 0.0 || (i != 0 && duration == 0.0))
                    return reject("Неверная длительность физического пребывания");
                const double exit = time + duration;
                if (!std::isfinite(exit) || (duration > 0.0 && exit <= time))
                    return reject("Невозможно продвинуть абсолютное время проекции");
                if (exit > time) {
                    // Вместимость проверяется и в непокрытом префиксе до начала
                    // полного слота; иначе ранний затор исчез бы из проекции.
                    const double physical_end = std::min(exit, diag.forecast_end_sec);
                    if (physical_end > time)
                        intervals.push_back({edge, time, physical_end});
                    const double clipped_begin = std::max(time, diag.forecast_start_sec);
                    const double clipped_end = std::min(exit, diag.forecast_end_sec);
                    if (clipped_end > clipped_begin)
                        edge_exposure[edge] += clipped_end - clipped_begin;
                }
                time = exit;
                if (i + 1 == vehicle.remaining_path.size() && time <= diag.forecast_end_sec)
                    ++diag.completed_vehicle_count;
            }
            expected_exposure += std::max(0.0, std::min(time, diag.forecast_end_sec) -
                std::max(now_seconds, diag.forecast_start_sec));
        }

        // Выпуск за пределы frozen path проверяем по физической вместимости
        // на каждом ребре, затем сравниваем с числом фактических машин в снимке.
        for (size_t edge = 0; edge < edges.size(); ++edge) {
            if (edge_exposure[edge] > 0.0 && edge_exposure[edge] >
                    static_cast<double>(edges[edge].jam_capacity) *
                    (diag.forecast_end_sec - diag.forecast_start_sec))
                return reject("Суммарное пребывание превышает jam capacity");
        }

        struct Event { traffic::EdgeID edge; double time; int32_t change; };
        std::vector<Event> events;
        events.reserve(intervals.size() * 2);
        for (const auto& interval : intervals) {
            events.push_back({interval.edge, interval.begin, 1});
            events.push_back({interval.edge, interval.end, -1});
        }
        std::sort(events.begin(), events.end(), [](const Event& lhs, const Event& rhs) {
            if (lhs.edge != rhs.edge) return lhs.edge < rhs.edge;
            if (lhs.time != rhs.time) return lhs.time < rhs.time;
            return lhs.change < rhs.change; // [въезд, выезд): выезд раньше нового въезда.
        });
        traffic::EdgeID current_edge = traffic::INVALID_NODE;
        int64_t occupancy = 0;
        for (size_t i = 0; i < events.size();) {
            const auto edge = events[i].edge;
            if (edge != current_edge) {
                current_edge = edge;
                occupancy = 0;
            }
            const double time = events[i].time;
            int64_t delta = 0;
            while (i < events.size() && events[i].edge == edge &&
                   std::abs(events[i].time - time) <= 1.0e-9) {
                delta += events[i].change;
                ++i;
            }
            occupancy += delta;
            if (occupancy < 0 || occupancy > edges[edge].jam_capacity + 1.0e-6)
                return reject("Проекция требует немоделируемой задержки downstream spillback");
        }

        std::vector<double> vehicle_seconds(edges.size() * NUM_BUCKETS, 0.0);
        auto add_vehicle_seconds = [&](traffic::EdgeID edge, double from, double until) {
            const uint32_t first = std::max(diag.first_epoch, bucket_epoch(from));
            const uint32_t last = std::min(diag.first_epoch + NUM_BUCKETS,
                static_cast<uint32_t>(std::ceil(until / BUCKET_WIDTH_SECONDS - 1.0e-12)));
            for (uint32_t epoch = first; epoch < last; ++epoch) {
                const double overlap = std::max(0.0,
                    std::min(until, bucket_start_time(epoch + 1)) -
                    std::max(from, bucket_start_time(epoch)));
                vehicle_seconds[static_cast<size_t>(edge) * NUM_BUCKETS +
                                (epoch - diag.first_epoch)] += overlap;
            }
        };
        for (const auto& interval : intervals)
            add_vehicle_seconds(interval.edge, interval.begin, interval.end);
        snapshot.buckets.resize(edges.size());
        double integrated = 0.0;
        for (size_t e = 0; e < edges.size(); ++e) {
            for (uint32_t k = 0; k < NUM_BUCKETS; ++k) {
                const double seconds = vehicle_seconds[e * NUM_BUCKETS + k];
                integrated += seconds;
                snapshot.buckets[e].store_epoch_average(diag.first_epoch + k,
                    static_cast<float>(seconds / BUCKET_WIDTH_SECONDS));
            }
        }
        diag.total_vehicle_seconds = integrated;
        diag.expected_vehicle_seconds = expected_exposure;
        diag.conservation_error = integrated - expected_exposure;
        if (std::abs(diag.conservation_error) > std::max(1.0e-7, expected_exposure * 1.0e-10))
            return reject("Нарушен баланс vehicle-seconds внутри проекции");
        diag.valid = true;
        diag.limited = true;
        if (has_queued_vehicle)
            diag.limitation_reason = "Очередь удержана на текущем ребре до конца горизонта; дальнейшая динамика не моделируется";
        else
            diag.limitation_reason = "Проекция заморожена по текущему пути и occupancy; будущие взаимодействия не моделируются";
        return finish();
    }

    // Вызывается только под исключительной блокировкой RouterManager.
    bool Publish(ForecastSnapshot&& snapshot) {
        if (!snapshot.diagnostics.valid ||
            snapshot.diagnostics.slot_count != traffic::router::compute::NUM_BUCKETS ||
            snapshot.diagnostics.slot_width_sec != traffic::router::compute::BUCKET_WIDTH_SECONDS ||
            snapshot.buckets.size() != buckets_->size()) return false;
        auto published = std::make_shared<const std::vector<traffic::router::compute::VolumeBucket>>(
            std::move(snapshot.buckets));
        buckets_ = std::move(published);
        diagnostics_ = std::move(snapshot.diagnostics);
        ++revision_;
        return true;
    }

    [[nodiscard]] ForecastDiagnostics diagnostics() const { return diagnostics_; }

    // Совместимость старых тестов: интервалы из ETA не служат прогнозом движка.
    void book_route(std::span<const traffic::EdgeID> path,
                    std::span<const traffic::AbsoluteTime> etas,
                    traffic::VolumeCount count = 1) noexcept {
        if (path.size() != etas.size()) return;
        auto updated = std::make_shared<std::vector<traffic::router::compute::VolumeBucket>>(*buckets_);
        for (size_t i = 0; i < path.size(); ++i) {
            if (path[i] >= updated->size()) continue;
            const auto end = i + 1 < etas.size() ? etas[i + 1] : etas[i] + 1;
            (*updated)[path[i]].add_interval(etas[i], end, count, 0,
                traffic::router::compute::NUM_BUCKETS);
        }
        buckets_ = std::move(updated);
        ++revision_;
    }
    void unbook_route(std::span<const traffic::EdgeID> path,
                      std::span<const traffic::AbsoluteTime> etas,
                      traffic::VolumeCount count = 1) noexcept {
        if (path.size() != etas.size()) return;
        auto updated = std::make_shared<std::vector<traffic::router::compute::VolumeBucket>>(*buckets_);
        for (size_t i = 0; i < path.size(); ++i) {
            if (path[i] >= updated->size()) continue;
            const auto end = i + 1 < etas.size() ? etas[i + 1] : etas[i] + 1;
            (*updated)[path[i]].sub_interval(etas[i], end, count, 0,
                traffic::router::compute::NUM_BUCKETS);
        }
        buckets_ = std::move(updated);
        ++revision_;
    }
    void advance_time(traffic::AbsoluteTime, traffic::AbsoluteTime) noexcept {}
    void set_current_time(traffic::AbsoluteTime) noexcept {}
    void Invalidate(const std::string& reason) {
        auto cleared = std::make_shared<std::vector<traffic::router::compute::VolumeBucket>>(buckets_->size());
        buckets_ = std::move(cleared);
        diagnostics_ = {};
        diagnostics_.invalid_reason = reason;
        diagnostics_.limited = true;
        ++revision_;
    }
    void Clear() noexcept {
        auto cleared = std::make_shared<std::vector<traffic::router::compute::VolumeBucket>>(buckets_->size());
        buckets_ = std::move(cleared);
        diagnostics_ = {};
        ++revision_;
    }

private:
    std::shared_ptr<const std::vector<traffic::router::compute::VolumeBucket>> buckets_;
    ForecastDiagnostics diagnostics_;
    uint64_t revision_ = 0;
};

} // namespace traffic::router::control
