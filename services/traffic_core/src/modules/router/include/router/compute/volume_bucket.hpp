#pragma once

#include "common/graph_types.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace traffic::router::compute {

// Временная ось прогноза: ровно 32 слота на час, ширина каждого слота 112.5 с.
// TRAFFIC_SLOT_SEC оставлен только для старых целочисленных потребителей; все
// новые расчёты границ и фаз используют рациональную ширину ниже.
inline constexpr uint32_t NUM_BUCKETS = TRAFFIC_NUM_BUCKETS;
inline constexpr uint32_t BUCKETS_PER_HOUR = TRAFFIC_BUCKETS_PER_HOUR;
inline constexpr uint32_t BUCKET_WIDTH_NUMERATOR = TRAFFIC_SLOT_WIDTH_TENTHS_SEC;
inline constexpr uint32_t BUCKET_WIDTH_DENOMINATOR = 10;
inline constexpr double BUCKET_WIDTH_SECONDS =
    static_cast<double>(BUCKET_WIDTH_NUMERATOR) / BUCKET_WIDTH_DENOMINATOR;
inline constexpr uint32_t BUCKET_INTERVAL_SEC = TRAFFIC_SLOT_SEC;


static_assert(NUM_BUCKETS >= BUCKETS_PER_HOUR,
              "forecast horizon must contain at least one hour");
static_assert(BUCKET_WIDTH_NUMERATOR > 0, "forecast slot width must be positive");

[[nodiscard]] inline uint32_t bucket_epoch(double time_sec) noexcept {
    if (!std::isfinite(time_sec) || time_sec <= 0.0) return 0;
    return static_cast<uint32_t>(std::floor(time_sec / BUCKET_WIDTH_SECONDS));
}

[[nodiscard]] inline uint32_t bucket_epoch(traffic::AbsoluteTime time_sec) noexcept {
    return bucket_epoch(static_cast<double>(time_sec));
}

[[nodiscard]] inline uint32_t bucket_epoch_end(traffic::AbsoluteTime time_sec) noexcept {
    const uint64_t scaled = static_cast<uint64_t>(time_sec) * BUCKET_WIDTH_DENOMINATOR;
    return static_cast<uint32_t>((scaled + BUCKET_WIDTH_NUMERATOR - 1) /
                                 BUCKET_WIDTH_NUMERATOR);
}

[[nodiscard]] inline uint32_t bucket_phase_numerator(traffic::AbsoluteTime time_sec) noexcept {
    return static_cast<uint32_t>((static_cast<uint64_t>(time_sec) * BUCKET_WIDTH_DENOMINATOR) %
                                 BUCKET_WIDTH_NUMERATOR);
}

[[nodiscard]] inline double bucket_start_time(uint32_t epoch) noexcept {
    return static_cast<double>(epoch) * BUCKET_WIDTH_SECONDS;
}

/**
 * Снимок средней загрузки одного ребра по временной оси.
 *
 * `states` содержит тег абсолютной эпохи и среднюю occupancy в формате
 * fixed-point (1/1024 автомобиля). Массив `volumes` сохранён для старых
 * маршрутизаторов и содержит округлённое значение; новые потребители должны
 * использовать `load_volume`, чтобы не терять дробную часть vehicle-seconds.
 */
struct VolumeBucket {
    static constexpr uint64_t kInvalidState = UINT64_MAX;
    std::atomic<uint64_t> states[NUM_BUCKETS];
    std::atomic<uint32_t> volumes[NUM_BUCKETS];

    VolumeBucket() noexcept {
        clear();
    }

    VolumeBucket(const VolumeBucket& other) noexcept {
        for (uint32_t i = 0; i < NUM_BUCKETS; ++i) {
            states[i].store(other.states[i].load(std::memory_order_acquire),
                            std::memory_order_relaxed);
            volumes[i].store(other.volumes[i].load(std::memory_order_acquire),
                             std::memory_order_relaxed);
        }
    }

    VolumeBucket& operator=(const VolumeBucket& other) noexcept {
        if (this != &other) {
            for (uint32_t i = 0; i < NUM_BUCKETS; ++i) {
                states[i].store(other.states[i].load(std::memory_order_acquire),
                                std::memory_order_relaxed);
                volumes[i].store(other.volumes[i].load(std::memory_order_acquire),
                                 std::memory_order_relaxed);
            }
        }
        return *this;
    }

    void clear() noexcept {
        for (uint32_t i = 0; i < NUM_BUCKETS; ++i) {
            states[i].store(kInvalidState, std::memory_order_relaxed);
            volumes[i].store(0, std::memory_order_relaxed);
        }
    }

    void store_epoch_average(uint32_t epoch, float occupancy) noexcept {
        if (!std::isfinite(occupancy) || occupancy < 0.0f) return;
        const uint32_t bits = std::bit_cast<uint32_t>(occupancy);
        const uint64_t state = (static_cast<uint64_t>(epoch) << 32) | bits;
        states[epoch % NUM_BUCKETS].store(state, std::memory_order_release);
        volumes[epoch % NUM_BUCKETS].store(
            static_cast<uint32_t>(std::llround(occupancy)), std::memory_order_release);
    }

    void store_epoch(uint32_t epoch, uint32_t count) noexcept {
        store_epoch_average(epoch, static_cast<float>(count));
    }

    [[nodiscard]] float load_average_epoch(uint32_t epoch) const noexcept {
        const uint64_t state = states[epoch % NUM_BUCKETS].load(std::memory_order_acquire);
        if (state == kInvalidState || static_cast<uint32_t>(state >> 32) != epoch)
            return 0.0f;
        return static_cast<float>(std::bit_cast<float>(static_cast<uint32_t>(state)));
    }

    // Целочисленный совместимый интерфейс старых маршрутизаторов.
    [[nodiscard]] float load_epoch(uint32_t epoch) const noexcept {
        return load_average_epoch(epoch);
    }

    [[nodiscard]] float load_volume(traffic::AbsoluteTime time_sec) const noexcept {
        return load_average_epoch(bucket_epoch(time_sec));
    }

    [[nodiscard]] bool has_epoch(uint32_t epoch) const noexcept {
        const uint64_t state = states[epoch % NUM_BUCKETS].load(std::memory_order_acquire);
        return state != kInvalidState && static_cast<uint32_t>(state >> 32) == epoch;
    }

    bool add_epoch(uint32_t epoch, uint32_t count) noexcept {
        if (count == 0) return true;
        // Legacy mutation is used only by compatibility booking tests. Forecast
        // publication is detached and uses store_epoch_average, so it cannot
        // interleave with this read-modify-write path under RouterManager lock.
        const float next = load_average_epoch(epoch) + static_cast<float>(count);
        store_epoch_average(epoch, next);
        return true;
    }

    bool sub_epoch(uint32_t epoch, uint32_t count) noexcept {
        if (count == 0) return true;
        const float old = load_average_epoch(epoch);
        if (old + 1.0e-6f < static_cast<float>(count)) return false;
        store_epoch_average(epoch, std::max(0.0f, old - static_cast<float>(count)));
        return true;
    }

    bool add_interval(traffic::AbsoluteTime entry, traffic::AbsoluteTime exit,
                      uint32_t count, uint32_t first_epoch, uint32_t epoch_count) noexcept {
        if (exit <= entry) return false;
        const uint32_t begin = bucket_epoch(entry);
        const uint32_t end = bucket_epoch_end(exit);
        for (uint32_t epoch = begin; epoch < end; ++epoch) {
            if (epoch < first_epoch || static_cast<uint64_t>(epoch) >=
                    static_cast<uint64_t>(first_epoch) + epoch_count) continue;
            const double left = std::max(bucket_start_time(epoch), static_cast<double>(entry));
            const double right = std::min(bucket_start_time(epoch + 1), static_cast<double>(exit));
            const double overlap = std::max(0.0, right - left);
            const float contribution = static_cast<float>(overlap / BUCKET_WIDTH_SECONDS) * count;
            if (contribution > 0.0f) store_epoch_average(epoch,
                load_average_epoch(epoch) + contribution);
        }
        return true;
    }

    bool sub_interval(traffic::AbsoluteTime entry, traffic::AbsoluteTime exit,
                      uint32_t count, uint32_t first_epoch, uint32_t epoch_count) noexcept {
        if (exit <= entry) return false;
        const uint32_t begin = bucket_epoch(entry);
        const uint32_t end = bucket_epoch_end(exit);
        for (uint32_t epoch = begin; epoch < end; ++epoch) {
            if (epoch < first_epoch || static_cast<uint64_t>(epoch) >=
                    static_cast<uint64_t>(first_epoch) + epoch_count) continue;
            const double left = std::max(bucket_start_time(epoch), static_cast<double>(entry));
            const double right = std::min(bucket_start_time(epoch + 1), static_cast<double>(exit));
            const double overlap = std::max(0.0, right - left);
            const float contribution = static_cast<float>(overlap / BUCKET_WIDTH_SECONDS) * count;
            if (contribution > 0.0f &&
                !sub_epoch(epoch, static_cast<uint32_t>(std::ceil(contribution - 1.0e-6f))))
                return false;
        }
        return true;
    }
};

} // namespace traffic::router::compute
