#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <queue>
#include <span>
#include <string>
#include <vector>

namespace traffic::router::compute {

class TemporalZonePolicy {
public:
    using Node = std::uint32_t;
    using Edge = std::uint32_t;
    using Zone = std::uint16_t;
    static constexpr std::size_t kSlots = 32;
    static constexpr double kSlotWidthSeconds = 112.5;
    static constexpr std::uint8_t kInvalidOrdinal = 0xFF;

    enum class LookupStatus : std::uint8_t {
        TemporalHit,
        PreForecastFallback,
        OutOfHorizon,
        InvalidField,
        TerminalZone,
        NoPolicy
    };

    struct StepResult {
        LookupStatus status = LookupStatus::InvalidField;
        Edge edge = std::numeric_limits<Edge>::max();
        Node next_node = std::numeric_limits<Node>::max();
        std::size_t next_policy_slot = kSlots;
        double physical_time_seconds = 0.0;
        double selection_cost_seconds = 0.0;
        double rounding_wait_seconds = 0.0;
    };

    struct Transition {
        double selection_cost_seconds = 0.0;
        double physical_time_seconds = 0.0;
    };

    struct Diagnostics {
        std::uint64_t evaluated_transitions = 0;
        std::uint64_t tail_rejected_transitions = 0;
        std::uint64_t unreachable_states = 0;
        std::uint64_t fifo_violations = 0;
        double max_bellman_residual = 0.0;
        bool phase_quantized_approximation = true;
        std::size_t policy_bytes = 0;
    };

    using TransitionProvider = std::function<Transition(std::size_t, Edge)>;
    enum class Storage { R14, F2 };

    // Одна таблица на неизменяемое поколение, общая для всех его зон.
    struct SharedTransitions {
        std::size_t arcs = 0;
        std::vector<float> tau;
        std::vector<double> cost;

        void Build(std::size_t count, const TransitionProvider& provider) {
            arcs = count;
            tau.resize(kSlots * arcs);
            cost.resize(kSlots * arcs);
            for (std::size_t k = 0; k < kSlots; ++k) {
                for (Edge edge = 0; edge < arcs; ++edge) {
                    const auto x = provider(k, edge);
                    const auto i = k * arcs + edge;
                    tau[i] = static_cast<float>(x.physical_time_seconds);
                    cost[i] = x.selection_cost_seconds;
                }
            }
        }

        [[nodiscard]] std::size_t bytes() const noexcept {
            return tau.size() * sizeof(float) + cost.size() * sizeof(double);
        }
    };

    explicit TemporalZonePolicy(Storage storage = Storage::R14) noexcept : storage_(storage) {}
    [[nodiscard]] Storage storage() const noexcept { return storage_; }

    bool Build(std::size_t node_count,
               std::span<const Edge> row_ptr,
               std::span<const Node> col_ind,
               std::span<const Zone> node_zone,
               Zone destination_zone,
               double forecast_start_seconds,
               const TransitionProvider& transition_provider) {
        valid_ = false;
        error_.clear();
        policy_.clear();
        physical_time_.clear();
        selection_cost_.clear();
        next_policy_slot_.clear();
        node_count_ = 0;
        destination_zone_ = 0;
        forecast_start_seconds_ = 0.0;
        diagnostics_ = {};
        if (node_count == 0 || node_count > std::numeric_limits<Node>::max() ||
            node_count == std::numeric_limits<std::size_t>::max() ||
            row_ptr.size() != node_count + 1 || node_zone.size() != node_count ||
            row_ptr.empty() || row_ptr.front() != 0 || row_ptr.back() != col_ind.size() ||
            !std::is_sorted(row_ptr.begin(), row_ptr.end())) return Fail("Некорректные размеры или CSR");
        if (!std::isfinite(forecast_start_seconds) || forecast_start_seconds < 0.0 ||
            !IsGridAligned(forecast_start_seconds) || !transition_provider)
            return Fail("F должно быть выровнено по абсолютной сетке Delta=112.5 с");
        if (node_count > std::numeric_limits<std::size_t>::max() / kSlots ||
            node_count * kSlots > std::numeric_limits<std::size_t>::max() / sizeof(double))
            return Fail("Размер временного рабочего поля переполняет индекс");

        std::size_t max_degree = 0;
        bool destination_present = false;
        for (Node node = 0; node < node_count; ++node) {
            max_degree = std::max(max_degree,
                static_cast<std::size_t>(row_ptr[node + 1] - row_ptr[node]));
            destination_present = destination_present || node_zone[node] == destination_zone;
            for (Edge edge = row_ptr[node]; edge < row_ptr[node + 1]; ++edge)
                if (col_ind[edge] >= node_count) return Fail("CSR содержит successor вне графа");
        }
        if (!destination_present) return Fail("В графе отсутствует целевая зона");
        if (max_degree > 255) return Fail("Степень узла не помещается в локальный 8-битный ordinal");

        const std::size_t states = node_count * kSlots;
        std::vector<double> values(states, std::numeric_limits<double>::infinity());
        std::vector<std::uint8_t> next_slots(states, static_cast<std::uint8_t>(kSlots));
        policy_.assign(states, kInvalidOrdinal);
        const bool r14 = storage_ == Storage::R14;
        if (r14) {
            physical_time_.assign(states, 0.0);
            selection_cost_.assign(states, 0.0);
        }
        diagnostics_.policy_bytes = states * (2 * sizeof(std::uint8_t) +
            (r14 ? sizeof(float) + sizeof(double) : 0));

        for (std::size_t slot = 0; slot < kSlots; ++slot) {
            for (Edge edge = 0; edge < col_ind.size(); ++edge) {
                const long double tau = transition_provider(slot, edge).physical_time_seconds;
                if (!std::isfinite(tau) || tau <= 0.0L) continue;
                const long double departure = static_cast<long double>(slot) * kSlotWidthSeconds;
                const long double arrival = departure + tau;
                if (slot + 1 < kSlots) {
                    const long double next_tau = transition_provider(slot + 1, edge).physical_time_seconds;
                    if (std::isfinite(next_tau) && next_tau > 0.0L &&
                        tau > static_cast<long double>(kSlotWidthSeconds) + next_tau)
                        ++diagnostics_.fifo_violations;
                }
            }
        }
        // Межслойные переходы образуют уже вычисленные граничные значения. Переходы,
        // остающиеся внутри слоя, замыкаются положительно-взвешенным Дейкстрой.
        std::vector<std::uint32_t> reverse_rows(node_count + 1, 0);
        for (Node node = 0; node < node_count; ++node)
            for (Edge edge = row_ptr[node]; edge < row_ptr[node + 1]; ++edge)
                ++reverse_rows[col_ind[edge] + 1];
        for (Node node = 0; node < node_count; ++node)
            reverse_rows[node + 1] += reverse_rows[node];
        std::vector<Edge> reverse_edges(col_ind.size());
        auto reverse_cursor = reverse_rows;
        for (Node node = 0; node < node_count; ++node)
            for (Edge edge = row_ptr[node]; edge < row_ptr[node + 1]; ++edge)
                reverse_edges[reverse_cursor[col_ind[edge]]++] = edge;
        std::vector<Node> edge_sources(col_ind.size());
        for (Node node = 0; node < node_count; ++node)
            for (Edge edge = row_ptr[node]; edge < row_ptr[node + 1]; ++edge)
                edge_sources[edge] = node;
        for (std::size_t slot = kSlots; slot-- > 0;) {
            const std::size_t base_state = slot * node_count;
            std::vector<double> distance(node_count, std::numeric_limits<double>::infinity());
            std::vector<std::uint8_t> chosen(node_count, kInvalidOrdinal);
            std::vector<std::uint8_t> chosen_slots(node_count, static_cast<std::uint8_t>(kSlots));
            std::vector<double> chosen_tau(node_count, 0.0);
            using QueueEntry = std::pair<double, Node>;
            std::priority_queue<QueueEntry, std::vector<QueueEntry>, std::greater<QueueEntry>> queue;
            for (Node node = 0; node < node_count; ++node) {
                if (node_zone[node] == destination_zone) {
                    distance[node] = 0.0;
                    queue.emplace(0.0, node);
                }
            }
            for (Node source = 0; source < node_count; ++source) {
                for (Edge edge = row_ptr[source]; edge < row_ptr[source + 1]; ++edge) {
                    const Transition transition = transition_provider(slot, edge);
                    ++diagnostics_.evaluated_transitions;
                    if (!std::isfinite(transition.selection_cost_seconds) ||
                        transition.selection_cost_seconds <= 0.0 ||
                        !std::isfinite(transition.physical_time_seconds) ||
                        transition.physical_time_seconds <= 0.0)
                        return Fail("Стоимость должна быть конечной и положительной, tau конечен и положителен");
                    const auto successor_slot = BuildSuccessorSlot(slot, transition.physical_time_seconds);
                    if (successor_slot == kSlots) {
                        ++diagnostics_.tail_rejected_transitions;
                        continue;
                    }
                    const Node successor = col_ind[edge];
                    if (successor_slot > slot) {
                        const double future = values[successor_slot * node_count + successor];
                        if (std::isfinite(future)) {
                            const double candidate = transition.selection_cost_seconds + future;
                            if (candidate < distance[source] ||
                                (candidate == distance[source] &&
                                 static_cast<std::uint8_t>(edge - row_ptr[source]) < chosen[source])) {
                                distance[source] = candidate;
                                chosen[source] = static_cast<std::uint8_t>(edge - row_ptr[source]);
                                chosen_slots[source] = static_cast<std::uint8_t>(successor_slot);
                                chosen_tau[source] = transition.physical_time_seconds;
                                queue.emplace(candidate, source);
                            }
                        }
                    }
                }
            }
            while (!queue.empty()) {
                const auto [current_distance, node] = queue.top();
                queue.pop();
                if (current_distance != distance[node]) continue;
                for (std::uint32_t index = reverse_rows[node]; index < reverse_rows[node + 1]; ++index) {
                    const Edge edge = reverse_edges[index];
                    const Node source = edge_sources[edge];
                    const Transition transition = transition_provider(slot, edge);
                    if (BuildSuccessorSlot(slot, transition.physical_time_seconds) != slot) continue;
                    const double candidate = current_distance + transition.selection_cost_seconds;
                    const auto ordinal = static_cast<std::uint8_t>(edge - row_ptr[source]);
                    if (candidate < distance[source] ||
                        (candidate == distance[source] && ordinal < chosen[source])) {
                        distance[source] = candidate;
                        chosen[source] = ordinal;
                        chosen_slots[source] = static_cast<std::uint8_t>(slot);
                        chosen_tau[source] = transition.physical_time_seconds;
                        queue.emplace(candidate, source);
                    }
                }
            }
            for (Node node = 0; node < node_count; ++node) {
                const std::size_t state = base_state + node;
                values[state] = distance[node];
                policy_[state] = chosen[node];
                next_slots[state] = chosen_slots[node];
                if (r14) physical_time_[state] = chosen_tau[node];
                if (!std::isfinite(distance[node])) ++diagnostics_.unreachable_states;
                if (chosen[node] != kInvalidOrdinal) {
                    const Edge edge = row_ptr[node] + chosen[node];
                    const Transition transition = transition_provider(slot, edge);
                    if (r14) selection_cost_[state] = transition.selection_cost_seconds;
                    const Node successor = col_ind[edge];
                    const std::size_t successor_slot = chosen_slots[node];
                    const double future = successor_slot == slot
                        ? distance[successor]
                        : values[successor_slot * node_count + successor];
                    if (std::isfinite(future)) {
                        const double residual = std::abs(distance[node] -
                            transition.selection_cost_seconds - future);
                        diagnostics_.max_bellman_residual = std::max(
                            diagnostics_.max_bellman_residual, residual);
                    }
                }
            }
        }
        next_policy_slot_ = std::move(next_slots);
        node_count_ = node_count;
        destination_zone_ = destination_zone;
        forecast_start_seconds_ = forecast_start_seconds;
        valid_ = true;
        return true;
    }

    [[nodiscard]] StepResult Step(std::size_t policy_slot,
                                  Node node,
                                  std::span<const Edge> row_ptr,
                                  std::span<const Node> col_ind,
                                  std::span<const Zone> node_zone,
                                  Zone destination_zone,
                                  const SharedTransitions* shared = nullptr) const {
        StepResult result;
        if (!valid_ || policy_slot >= kSlots || node >= node_count_ ||
            row_ptr.size() != node_count_ + 1 || col_ind.size() != row_ptr.back() ||
            node_zone.size() != node_count_) return result;
        if (node_zone[node] == destination_zone) {
            result.status = LookupStatus::TerminalZone;
            return result;
        }
        const std::size_t state = policy_slot * node_count_ + node;
        const std::uint8_t ordinal = policy_[state];
        if (ordinal == kInvalidOrdinal || ordinal >= row_ptr[node + 1] - row_ptr[node]) {
            result.status = LookupStatus::NoPolicy;
            return result;
        }
        const Edge edge = row_ptr[node] + ordinal;
        if (edge >= col_ind.size()) return result;
        double physical_time;
        double selection_cost;
        if (storage_ == Storage::F2) {
            if (!shared || shared->arcs != col_ind.size() ||
                shared->tau.size() != kSlots * shared->arcs ||
                shared->cost.size() != kSlots * shared->arcs) return result;
            const auto i = policy_slot * shared->arcs + edge;
            physical_time = shared->tau[i];
            selection_cost = shared->cost[i];
        } else {
            physical_time = physical_time_[state];
            selection_cost = selection_cost_[state];
        }
        if (!std::isfinite(physical_time) || physical_time <= 0.0) return result;
        const std::size_t next_slot = next_policy_slot_[state];
        if (next_slot >= kSlots) {
            result.status = LookupStatus::OutOfHorizon;
            return result;
        }
        result.status = LookupStatus::TemporalHit;
        result.edge = edge;
        result.next_node = col_ind[edge];
        result.next_policy_slot = next_slot;
        result.physical_time_seconds = physical_time;
        result.selection_cost_seconds = selection_cost;
        const double arrival_relative = policy_slot * kSlotWidthSeconds + physical_time;
        result.rounding_wait_seconds = std::max(0.0, next_slot * kSlotWidthSeconds - arrival_relative);
        return result;
    }

    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    [[nodiscard]] const Diagnostics& diagnostics() const noexcept { return diagnostics_; }
    [[nodiscard]] std::size_t node_count() const noexcept { return node_count_; }
    [[nodiscard]] Zone destination_zone() const noexcept { return destination_zone_; }
    [[nodiscard]] double forecast_start_seconds() const noexcept { return forecast_start_seconds_; }
    [[nodiscard]] static LookupStatus Lookup(double absolute_time_seconds,
                                              double forecast_start_seconds) noexcept {
        if (!std::isfinite(absolute_time_seconds) || !std::isfinite(forecast_start_seconds) ||
            forecast_start_seconds < 0.0 || !IsGridAligned(forecast_start_seconds))
            return LookupStatus::InvalidField;
        if (absolute_time_seconds < forecast_start_seconds) return LookupStatus::PreForecastFallback;
        if (absolute_time_seconds >= ForecastEnd(forecast_start_seconds)) return LookupStatus::OutOfHorizon;
        return LookupStatus::TemporalHit;
    }

    [[nodiscard]] static std::size_t Slot(double absolute_time_seconds,
                                          double forecast_start_seconds) noexcept {
        if (Lookup(absolute_time_seconds, forecast_start_seconds) != LookupStatus::TemporalHit)
            return kSlots;
        return static_cast<std::size_t>(std::floor(
            (absolute_time_seconds - forecast_start_seconds) / kSlotWidthSeconds));
    }

    [[nodiscard]] static bool IsGridAligned(double seconds) noexcept {
        if (!std::isfinite(seconds) || seconds < 0.0) return false;
        const double epoch = seconds / kSlotWidthSeconds;
        const double tolerance = 1.0e-9 * std::max(1.0, std::abs(epoch));
        return std::abs(epoch - std::round(epoch)) <= tolerance;
    }

    [[nodiscard]] static double ForecastEnd(double start) noexcept {
        return start + kSlots * kSlotWidthSeconds;
    }

private:
    // Оба обхода строителя используют точные пороги длительности, не сумму kΔ+τ.
    // В запросах по-прежнему выбирается слой по фактическому накопленному времени.
    [[nodiscard]] static std::size_t BuildSuccessorSlot(std::size_t slot, double tau) noexcept {
        if (tau < kSlotWidthSeconds) return slot;
        const auto remaining = kSlots - slot;
        if (tau >= remaining * kSlotWidthSeconds) return kSlots;
        // Для K=32 и Δ=112,5 все целочисленные кратные пороги точны в double.
        std::size_t lo = 1, hi = remaining;
        while (hi - lo > 1) {
            const auto mid = lo + (hi - lo) / 2;
            if (tau < mid * kSlotWidthSeconds) hi = mid;
            else lo = mid;
        }
        return slot + lo;
    }

    bool Fail(std::string message) {
        valid_ = false;
        error_ = std::move(message);
        policy_.clear();
        physical_time_.clear();
        selection_cost_.clear();
        next_policy_slot_.clear();
        diagnostics_.policy_bytes = 0;
        return false;
    }

    const Storage storage_;
    std::size_t node_count_ = 0;
    Zone destination_zone_ = 0;
    double forecast_start_seconds_ = 0.0;
    bool valid_ = false;
    std::string error_;
    Diagnostics diagnostics_;
    std::vector<float> physical_time_;
    std::vector<double> selection_cost_;
    std::vector<std::uint8_t> next_policy_slot_;
    std::vector<std::uint8_t> policy_;
};

} // namespace traffic::router::compute
