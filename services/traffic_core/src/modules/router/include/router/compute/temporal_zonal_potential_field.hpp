#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace traffic::router::compute {

// Временное поле для повторного использования только в синтетических тестах стоимости.
// Оно не связано с физикой движения, занятостью, равновесиями или TrafficEngine.
class TemporalZonalPotentialField {
public:
    using Node = std::uint32_t;
    using Edge = std::uint32_t;
    using Zone = std::uint16_t;
    static constexpr std::size_t kSlots = 32;
    static constexpr double kSlotWidthSeconds = 112.5;
    static constexpr Edge kInvalidEdge = std::numeric_limits<Edge>::max();
    static constexpr double kInfinity = std::numeric_limits<double>::infinity();

    struct Metadata {
        double epoch_origin_sec = 0.0;
        double forecast_start_sec = 0.0;
        double forecast_end_sec = 0.0;
        double observation_time_sec = 0.0;
        double publication_time_sec = 0.0;
        double publication_lag_seconds = 0.0;
        double dt_seconds = 5.0;
        double physics_substep_seconds = 0.1;
        double slot_width_seconds = kSlotWidthSeconds;
        std::size_t slot_count = kSlots;
        std::string dt_source = "synthetic fixture metadata";
        std::string source_kind = "synthetic_fixture";
        std::string edge_zone_mapping_version;
        std::string occupancy_units = "not_applicable_synthetic";
        std::string cost_units = "seconds";
        std::string traversal_time_units = "seconds";
        std::string uncertainty_future_demand = "not_applicable_synthetic";
        std::string uncertainty_current_occupancy_queue = "not_applicable_synthetic";
        std::string uncertainty_future_movement = "not_applicable_synthetic";
        std::string uncertainty_future_routing = "not_applicable_synthetic";
        std::string phase_mode = "none";
        std::string tail_policy = "reject";
        std::string fifo_check_mode = "sampled_left_boundary";
        bool sampled_fifo = false;
        bool approximation_limited = true;
        std::uint64_t epoch_id = 0;
        std::uint64_t sampled_fifo_violation_count = 0;
        std::uint64_t tail_rejected_transition_count = 0;
        std::uint64_t unreachable_state_count = 0;
        double max_rounding_wait_seconds = 0.0;
        double accumulated_rounding_wait_seconds = 0.0;
        double max_selected_path_rounding_wait_seconds = 0.0;
        double max_selected_path_accumulated_wait_seconds = 0.0;
        std::size_t field_bytes = 0;
        std::size_t zones = 0;
        std::size_t nodes = 0;
        std::size_t edges = 0;
    };

    struct Fixture {
        std::size_t node_count = 0;
        std::size_t zone_count = 0;
        std::vector<std::uint32_t> row_ptr;
        std::vector<Node> col_ind;
        // Массивы по слотам: [slot * edge_count + edge].
        std::vector<double> edge_cost_seconds;
        std::vector<double> traversal_time_seconds;
        std::vector<Zone> node_destination_zone;
        // Сохраняется для последующего преобразования пути; в рекуррентной формуле не используется.
        std::vector<Zone> edge_zone;
        Metadata metadata;
    };

    struct Choice {
        Edge edge = kInvalidEdge;
        double cumulative_cost_seconds = kInfinity;
        double cumulative_rounding_wait_seconds = 0.0;
        double maximum_path_rounding_wait_seconds = 0.0;
        std::uint32_t path_rounding_wait_count = 0;
    };

    explicit TemporalZonalPotentialField(Fixture fixture) {
        Build(std::move(fixture));
    }

    // valid() сообщает только об успешном построении структурно корректной synthetic фикстуры.
    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    [[nodiscard]] const Metadata& metadata() const noexcept { return metadata_; }
    [[nodiscard]] std::size_t node_count() const noexcept { return node_count_; }
    [[nodiscard]] std::size_t edge_count() const noexcept { return edge_count_; }
    [[nodiscard]] std::size_t zone_count() const noexcept { return zone_count_; }
    [[nodiscard]] std::optional<Zone> edge_zone(Edge edge) const noexcept {
        if (!valid_ || edge >= edge_zone_mapping_.size()) return std::nullopt;
        return edge_zone_mapping_[edge];
    }

    // Чтение готовой ячейки поля не выполняет поиск или пересчёт.
    [[nodiscard]] double Value(std::size_t destination, std::size_t slot, Node node) const noexcept {
        if (!valid_ || destination >= zone_count_ || slot >= kSlots || node >= node_count_)
            return kInfinity;
        return values_[Index(destination, slot, node)];
    }

    [[nodiscard]] std::optional<Choice> BestEdge(std::size_t destination,
                                                  std::size_t slot,
                                                  Node node) const noexcept {
        if (!valid_ || destination >= zone_count_ || slot >= kSlots || node >= node_count_)
            return std::nullopt;
        const std::size_t index = Index(destination, slot, node);
        if (!std::isfinite(values_[index]) || chosen_edges_[index] == kInvalidEdge)
            return std::nullopt;
        return Choice{chosen_edges_[index], values_[index], selected_wait_sum_[index],
                      selected_wait_max_[index], selected_wait_count_[index]};
    }

private:
    [[nodiscard]] std::size_t Index(std::size_t destination, std::size_t slot, Node node) const noexcept {
        return (static_cast<std::size_t>(destination) * kSlots + slot) * node_count_ + node;
    }

    void Fail(std::string message) {
        valid_ = false;
        error_ = std::move(message);
        values_.clear();
        chosen_edges_.clear();
        selected_wait_sum_.clear();
        selected_wait_max_.clear();
        selected_wait_count_.clear();
    }

    void Build(Fixture fixture) {
        valid_ = false;
        error_.clear();
        node_count_ = fixture.node_count;
        zone_count_ = fixture.zone_count;
        edge_count_ = fixture.col_ind.size();
        metadata_ = std::move(fixture.metadata);
        metadata_.zones = zone_count_;
        metadata_.nodes = node_count_;
        metadata_.edges = edge_count_;
        metadata_.field_bytes = 0;
        metadata_.sampled_fifo_violation_count = 0;
        metadata_.tail_rejected_transition_count = 0;
        metadata_.unreachable_state_count = 0;
        metadata_.max_rounding_wait_seconds = 0.0;
        metadata_.accumulated_rounding_wait_seconds = 0.0;
        metadata_.max_selected_path_rounding_wait_seconds = 0.0;
        metadata_.max_selected_path_accumulated_wait_seconds = 0.0;
        metadata_.sampled_fifo = false;
        metadata_.approximation_limited = true;

        if (metadata_.source_kind != "synthetic_fixture") {
            Fail("Только synthetic_fixture допускается в этом архитектурном компоненте");
            return;
        }
        if (metadata_.phase_mode != "none" || metadata_.tail_policy != "reject" ||
            metadata_.fifo_check_mode != "sampled_left_boundary") {
            Fail("Неподдерживаемая фазовая, хвостовая или FIFO-политика");
            return;
        }
        if (node_count_ == 0 || node_count_ > std::numeric_limits<Node>::max() ||
            zone_count_ == 0 || zone_count_ >
                static_cast<std::size_t>(std::numeric_limits<Zone>::max()) + 1) {
            Fail("Граф должен иметь узлы и представимое положительное число зон");
            return;
        }
        if (fixture.row_ptr.size() != node_count_ + 1 || fixture.row_ptr.front() != 0 ||
            fixture.row_ptr.back() != edge_count_ ||
            !std::is_sorted(fixture.row_ptr.begin(), fixture.row_ptr.end())) {
            Fail("Некорректный CSR row_ptr");
            return;
        }
        if (edge_count_ > std::numeric_limits<Edge>::max() ||
            edge_count_ > std::numeric_limits<std::size_t>::max() / kSlots ||
            zone_count_ > std::numeric_limits<std::size_t>::max() / kSlots ||
            zone_count_ * kSlots > std::numeric_limits<std::size_t>::max() / node_count_) {
            Fail("Размер synthetic графа или поля переполняет индекс");
            return;
        }
        constexpr std::size_t bytes_per_cell = sizeof(double) + sizeof(Edge) +
            2 * sizeof(double) + sizeof(std::uint32_t);
        const std::size_t field_size = zone_count_ * kSlots * node_count_;
        if (field_size > std::numeric_limits<std::size_t>::max() / bytes_per_cell) {
            Fail("Размер поля переполняет метаданные объёма памяти");
            return;
        }
        if (fixture.edge_cost_seconds.size() != kSlots * edge_count_ ||
            fixture.traversal_time_seconds.size() != kSlots * edge_count_ ||
            fixture.node_destination_zone.size() != node_count_ ||
            fixture.edge_zone.size() != edge_count_) {
            Fail("Размеры cost, traversal time или zone mapping не соответствуют графу и K=32");
            return;
        }
        if (metadata_.edge_zone_mapping_version.empty() || metadata_.dt_source.empty() ||
            metadata_.occupancy_units.empty() || metadata_.cost_units != "seconds" ||
            metadata_.traversal_time_units != "seconds") {
            Fail("Отсутствуют версия mapping или явные единицы и источник dt");
            return;
        }
        if (!std::isfinite(metadata_.epoch_origin_sec) ||
            !std::isfinite(metadata_.observation_time_sec) ||
            !std::isfinite(metadata_.publication_time_sec) ||
            std::abs(metadata_.epoch_origin_sec - metadata_.observation_time_sec) > 1.0e-9 ||
            metadata_.epoch_origin_sec < 0.0 || metadata_.observation_time_sec < 0.0 ||
            metadata_.publication_time_sec < metadata_.observation_time_sec ||
            !std::isfinite(metadata_.dt_seconds) || metadata_.dt_seconds <= 0.0 ||
            !std::isfinite(metadata_.physics_substep_seconds) ||
            metadata_.physics_substep_seconds <= 0.0) {
            Fail("Некорректные временные метаданные epoch, observation, publication или dt");
            return;
        }
        for (const auto& uncertainty : {metadata_.uncertainty_future_demand,
                                        metadata_.uncertainty_current_occupancy_queue,
                                        metadata_.uncertainty_future_movement,
                                        metadata_.uncertainty_future_routing}) {
            if (uncertainty != "not_applicable_synthetic") {
                Fail("Synthetic field uncertainty must be marked not_applicable_synthetic");
                return;
            }
        }
        if (metadata_.slot_count != kSlots ||
            std::abs(metadata_.slot_width_seconds - kSlotWidthSeconds) > 1.0e-12) {
            Fail("Metadata must declare exactly K=32 and Delta=112.5 s");
            return;
        }
        metadata_.publication_lag_seconds =
            metadata_.publication_time_sec - metadata_.observation_time_sec;
        metadata_.forecast_start_sec = metadata_.epoch_origin_sec;
        metadata_.forecast_end_sec = metadata_.epoch_origin_sec +
            static_cast<double>(kSlots) * kSlotWidthSeconds;

        for (Node node = 0; node < node_count_; ++node) {
            if (fixture.node_destination_zone[node] >= zone_count_) {
                Fail("Узел ссылается на несуществующую destination zone");
                return;
            }
            for (std::uint32_t edge = fixture.row_ptr[node]; edge < fixture.row_ptr[node + 1]; ++edge) {
                if (fixture.col_ind[edge] >= node_count_) {
                    Fail("CSR содержит successor вне графа");
                    return;
                }
            }
        }
        for (Zone zone : fixture.edge_zone) {
            if (zone >= zone_count_) {
                Fail("Edge-to-zone mapping содержит несуществующую зону");
                return;
            }
        }

        std::vector<std::uint32_t> next_slot(kSlots * edge_count_);
        std::vector<double> rounding_wait(kSlots * edge_count_);
        metadata_.sampled_fifo = true;
        for (Edge edge = 0; edge < edge_count_; ++edge) {
            double previous_arrival = -std::numeric_limits<double>::infinity();
            for (std::size_t slot = 0; slot < kSlots; ++slot) {
                const std::size_t offset = slot * edge_count_ + edge;
                const double weight = fixture.edge_cost_seconds[offset];
                const double tau = fixture.traversal_time_seconds[offset];
                if (!std::isfinite(weight) || weight < 0.0 ||
                    !std::isfinite(tau) || tau <= 0.0) {
                    Fail("Synthetic w должен быть конечным/неотрицательным, tau конечным/положительным");
                    return;
                }
                const double departure = static_cast<double>(slot) * kSlotWidthSeconds;
                const double arrival = departure + tau;
                const double next = std::ceil(arrival / kSlotWidthSeconds);
                if (!std::isfinite(next) || next <= static_cast<double>(slot) ||
                    next > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
                    Fail("ceil arrival обязан строго продвигать временной индекс");
                    return;
                }
                next_slot[offset] = static_cast<std::uint32_t>(next);
                rounding_wait[offset] = next * kSlotWidthSeconds - arrival;
                metadata_.max_rounding_wait_seconds = std::max(
                    metadata_.max_rounding_wait_seconds, rounding_wait[offset]);
                metadata_.accumulated_rounding_wait_seconds += rounding_wait[offset];
                if (next_slot[offset] >= kSlots)
                    ++metadata_.tail_rejected_transition_count;
                if (slot > 0 && arrival < previous_arrival) {
                    metadata_.sampled_fifo = false;
                    ++metadata_.sampled_fifo_violation_count;
                }
                previous_arrival = arrival;
            }
        }
        metadata_.phase_mode = "none";
        metadata_.tail_policy = "reject";
        metadata_.approximation_limited = true;

        values_.assign(field_size, kInfinity);
        chosen_edges_.assign(field_size, kInvalidEdge);
        selected_wait_sum_.assign(field_size, 0.0);
        selected_wait_max_.assign(field_size, 0.0);
        selected_wait_count_.assign(field_size, 0);
        metadata_.field_bytes = field_size * bytes_per_cell;

        // Идём в обратном порядке по k; каждое tau>0 строго повышает индекс времени.
        for (std::size_t destination = 0; destination < zone_count_; ++destination) {
            for (std::size_t slot = kSlots; slot-- > 0;) {
                for (Node node = 0; node < node_count_; ++node) {
                    const std::size_t here = Index(destination, slot, node);
                    if (fixture.node_destination_zone[node] == destination) {
                        values_[here] = 0.0;
                        continue;
                    }
                    double best = kInfinity;
                    Edge best_edge = kInvalidEdge;
                    double best_wait_sum = 0.0;
                    double best_wait_max = 0.0;
                    std::uint32_t best_wait_count = 0;
                    for (std::uint32_t edge = fixture.row_ptr[node];
                         edge < fixture.row_ptr[node + 1]; ++edge) {
                        const std::size_t edge_offset = slot * edge_count_ + edge;
                        const std::uint32_t arrival_slot = next_slot[edge_offset];
                        if (arrival_slot >= kSlots) continue;
                        const Node successor = fixture.col_ind[edge];
                        const double future = values_[Index(destination, arrival_slot, successor)];
                        if (!std::isfinite(future)) continue;
                        const double wait = rounding_wait[edge_offset];
                        const double candidate = fixture.edge_cost_seconds[edge_offset] + wait + future;
                        if (candidate < best) {
                            best = candidate;
                            best_edge = edge;
                            best_wait_sum = wait + selected_wait_sum_[Index(destination, arrival_slot, successor)];
                            best_wait_max = std::max(wait,
                                selected_wait_max_[Index(destination, arrival_slot, successor)]);
                            best_wait_count = (wait > 0.0 ? 1U : 0U) +
                                selected_wait_count_[Index(destination, arrival_slot, successor)];
                        }
                    }
                    values_[here] = best;
                    chosen_edges_[here] = best_edge;
                    selected_wait_sum_[Index(destination, slot, node)] = best_wait_sum;
                    selected_wait_max_[Index(destination, slot, node)] = best_wait_max;
                    selected_wait_count_[Index(destination, slot, node)] = best_wait_count;
                    if (std::isfinite(best)) {
                        metadata_.max_selected_path_rounding_wait_seconds = std::max(
                            metadata_.max_selected_path_rounding_wait_seconds, best_wait_max);
                        metadata_.max_selected_path_accumulated_wait_seconds = std::max(
                            metadata_.max_selected_path_accumulated_wait_seconds, best_wait_sum);
                    }
                }
            }
        }

        for (std::size_t destination = 0; destination < zone_count_; ++destination) {
            for (std::size_t slot = 0; slot < kSlots; ++slot) {
                for (Node node = 0; node < node_count_; ++node) {
                    const std::size_t state = Index(destination, slot, node);
                    if (!std::isfinite(values_[state])) ++metadata_.unreachable_state_count;
                }
            }
        }

        edge_zone_mapping_ = std::move(fixture.edge_zone);
        valid_ = true;
    }

    std::size_t node_count_ = 0;
    std::size_t edge_count_ = 0;
    std::size_t zone_count_ = 0;
    bool valid_ = false;
    std::string error_;
    Metadata metadata_;
    std::vector<Zone> edge_zone_mapping_;
    std::vector<double> values_;
    std::vector<Edge> chosen_edges_;
    std::vector<double> selected_wait_sum_;
    std::vector<double> selected_wait_max_;
    std::vector<std::uint32_t> selected_wait_count_;
};

} // namespace traffic::router::compute
