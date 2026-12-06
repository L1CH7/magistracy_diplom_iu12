#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace traffic::router::compute {

/**
 * Решатель временного поля Беллмана для одной цели.
 *
 * `tau[k,e]` — физическое время перехода, а `c[k,e]` — замороженная
 * стоимость выбора перехода. Они намеренно не объединяются. Массивы имеют
 * time-major раскладку `(K + 1) * E`; последний слой содержит терминальную
 * стоимость, по которой строится явно замороженный хвост.
 *
 * Решатель является standalone-компонентом: он не знает об Oracle, движке,
 * живом состоянии графа или глобальной системной оптимальности.
 */
template <typename Real = double>
class TemporalPotentialField {
public:
    using value_type = Real;
    using Index = std::uint32_t;
    static constexpr std::size_t kDefaultIntervals = 32;
    static constexpr Real kDefaultDeltaSeconds = static_cast<Real>(112.5);

    struct Options {
        std::size_t intervals = kDefaultIntervals;
        Real delta_seconds = kDefaultDeltaSeconds;
        Real tolerance = static_cast<Real>(1e-10);
        std::size_t max_iterations = 1'000'000;
    };

    struct Diagnostics {
        bool valid_input = false;
        bool solved = false;
        bool converged = false;
        bool tail_approximation = true;
        std::size_t iterations = 0;
        Real max_bellman_residual = std::numeric_limits<Real>::infinity();
        Real max_future_error_budget = Real(0);
        Real max_arithmetic_margin = Real(0);
        Real max_total_error_bound = std::numeric_limits<Real>::infinity();
    };

    TemporalPotentialField(std::size_t node_count,
                           std::span<const Index> row_ptr,
                           std::span<const Index> col_ind,
                           std::span<const Real> tau,
                           std::span<const Real> costs,
                           Options options = {})
        : node_count_(node_count), options_(options), row_ptr_(row_ptr.begin(), row_ptr.end()),
          col_ind_(col_ind.begin(), col_ind.end()), tau_(tau.begin(), tau.end()),
          costs_(costs.begin(), costs.end()) {
        ValidateInput();
    }

    [[nodiscard]] bool valid() const noexcept { return diagnostics_.valid_input; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    [[nodiscard]] std::size_t node_count() const noexcept { return node_count_; }
    [[nodiscard]] std::size_t edge_count() const noexcept { return edge_count_; }
    [[nodiscard]] std::size_t intervals() const noexcept { return options_.intervals; }
    [[nodiscard]] Real delta_seconds() const noexcept { return options_.delta_seconds; }
    [[nodiscard]] const Diagnostics& diagnostics() const noexcept { return diagnostics_; }

    // Решает поле для target. Все входные снимки остаются неизменными.
    [[nodiscard]] bool Solve(Index target) {
        ResetSolveState();
        if (!valid()) {
            return false;
        }
        if (target >= node_count_) {
            error_ = "target node is outside the graph";
            return false;
        }
        target_ = target;

        BuildTerminalTail(target);
        if (!std::isfinite(static_cast<double>(tail_[target]))) {
            error_ = "target terminal state is not finite";
            return false;
        }

        const std::size_t layers = options_.intervals + 1;
        phi_.assign(layers * node_count_, Infinity());
        finite_mask_.assign(layers * node_count_, false);
        layer_residual_.assign(options_.intervals, Infinity());
        layer_future_budget_.assign(options_.intervals, Real(0));
        layer_arithmetic_margin_.assign(options_.intervals, Real(0));
        layer_error_bound_.assign(layers, Real(0));

        for (Index u = 0; u < node_count_; ++u) {
            const std::size_t slot = options_.intervals * node_count_ + u;
            phi_[slot] = tail_[u];
            finite_mask_[slot] = std::isfinite(static_cast<double>(tail_[u]));
        }

        // Обратный проход по времени. Каждый слой с tau < Delta решается как
        // единая фиксированная точка, а не фиксированным числом проходов.
        for (std::size_t k = options_.intervals; k-- > 0;) {
            if (!SolveLayer(k)) {
                diagnostics_.solved = false;
                return false;
            }
        }

        diagnostics_.solved = true;
        diagnostics_.converged = true;
        diagnostics_.max_bellman_residual = Real(0);
        diagnostics_.max_future_error_budget = Real(0);
        diagnostics_.max_arithmetic_margin = Real(0);
        diagnostics_.max_total_error_bound = Real(0);
        for (std::size_t k = 0; k < options_.intervals; ++k) {
            diagnostics_.max_bellman_residual =
                std::max(diagnostics_.max_bellman_residual, layer_residual_[k]);
            diagnostics_.max_future_error_budget =
                std::max(diagnostics_.max_future_error_budget, layer_future_budget_[k]);
            diagnostics_.max_arithmetic_margin =
                std::max(diagnostics_.max_arithmetic_margin, layer_arithmetic_margin_[k]);
            diagnostics_.max_total_error_bound =
                std::max(diagnostics_.max_total_error_bound, layer_error_bound_[k]);
        }
        return true;
    }

    [[nodiscard]] Real Value(std::size_t layer, Index node) const noexcept {
        if (layer > options_.intervals || node >= node_count_ || phi_.empty()) {
            return Infinity();
        }
        return phi_[layer * node_count_ + node];
    }

    [[nodiscard]] bool IsFinite(std::size_t layer, Index node) const noexcept {
        if (layer > options_.intervals || node >= node_count_ || finite_mask_.empty()) {
            return false;
        }
        return finite_mask_[layer * node_count_ + node];
    }

    [[nodiscard]] Real TerminalTail(Index node) const noexcept {
        return node < tail_.size() ? tail_[node] : Infinity();
    }

    [[nodiscard]] Real BellmanResidual(std::size_t layer) const noexcept {
        return layer < layer_residual_.size() ? layer_residual_[layer] : Infinity();
    }

    [[nodiscard]] Real FutureErrorBudget(std::size_t layer) const noexcept {
        return layer < layer_future_budget_.size() ? layer_future_budget_[layer] : Infinity();
    }

    [[nodiscard]] Real ErrorBound(std::size_t layer) const noexcept {
        return layer < layer_error_bound_.size() ? layer_error_bound_[layer] : Infinity();
    }

    [[nodiscard]] Real PhysicalTime(std::size_t layer, Index edge) const noexcept {
        if (layer > options_.intervals || edge >= edge_count_ || tau_.empty()) return Infinity();
        return tau_[layer * edge_count_ + edge];
    }

    [[nodiscard]] Real SelectionCost(std::size_t layer, Index edge) const noexcept {
        if (layer > options_.intervals || edge >= edge_count_ || costs_.empty()) return Infinity();
        return costs_[layer * edge_count_ + edge];
    }

    // Выбор следующего перехода по решённому полю для произвольного времени
    // внутри горизонта. Снимок tau/c остаётся неизменным после конструктора.
    using TransitionAt = std::function<std::pair<Real, Real>(Index)>;

    [[nodiscard]] std::optional<Index> BestEdgeAt(
        Real elapsed_seconds, Index node,
        std::span<const Index> blocked_nodes = {}, const TransitionAt& transition_at = {}) const {
        if (!diagnostics_.solved || node >= node_count_ || !std::isfinite(static_cast<double>(elapsed_seconds)) ||
            elapsed_seconds < Real(0) || node == target_) {
            return std::nullopt;
        }
        const Real horizon = static_cast<Real>(options_.intervals) * options_.delta_seconds;
        std::size_t k = elapsed_seconds >= horizon
            ? options_.intervals - 1
            : std::min(options_.intervals - 1,
                       static_cast<std::size_t>(std::floor(static_cast<double>(elapsed_seconds / options_.delta_seconds))));
        const Real layer_time = static_cast<Real>(k) * options_.delta_seconds;
        const std::size_t layer = k * edge_count_;
        const Real comparison_time = elapsed_seconds;
        Real best = Infinity();
        std::optional<Index> best_edge;
        for (Index edge = row_ptr_[node]; edge < row_ptr_[node + 1]; ++edge) {
            const Index successor = col_ind_[edge];
            if (std::find(blocked_nodes.begin(), blocked_nodes.end(), successor) != blocked_nodes.end()) continue;
            if (!std::isfinite(static_cast<double>(tail_[successor]))) continue;
            const auto [travel_time, selection_cost] = transition_at
                ? transition_at(edge) : std::pair{tau_[layer + edge], costs_[layer + edge]};
            if (!std::isfinite(travel_time) || travel_time <= Real(0) ||
                !std::isfinite(selection_cost) || selection_cost < Real(0)) continue;
            const Real arrival = comparison_time + travel_time;
            Real future = Infinity();
            if (!(arrival < horizon)) {
                future = tail_[successor];
            } else {
                const Real position = arrival / options_.delta_seconds;
                std::size_t j = static_cast<std::size_t>(std::floor(static_cast<double>(position)));
                j = std::max(k, std::min(options_.intervals - 1, j));
                const Real left_time = static_cast<Real>(j) * options_.delta_seconds;
                const Real theta = std::clamp(
                    (arrival - left_time) / options_.delta_seconds, Real(0), Real(1));
                const Real left = Value(j, successor);
                const Real right = Value(j + 1, successor);
                if (std::isfinite(static_cast<double>(left)) && std::isfinite(static_cast<double>(right))) {
                    future = (Real(1) - theta) * left + theta * right;
                }
            }
            const Real candidate = selection_cost + future;
            if (std::isfinite(static_cast<double>(candidate)) && candidate < best) {
                best = candidate;
                best_edge = edge;
            }
        }
        (void)layer_time;
        return best_edge;
    }

private:
    static constexpr Real Infinity() noexcept { return std::numeric_limits<Real>::infinity(); }

    struct ReverseArc {
        Index predecessor = 0;
        Index edge = 0;
    };

    void ResetSolveState() {
        const bool input_valid = diagnostics_.valid_input;
        diagnostics_ = Diagnostics{};
        diagnostics_.valid_input = input_valid;
        diagnostics_.tail_approximation = true;
        error_.clear();
        phi_.clear();
        finite_mask_.clear();
        tail_.clear();
        layer_residual_.clear();
        layer_future_budget_.clear();
        layer_arithmetic_margin_.clear();
        layer_error_bound_.clear();
    }

    void ValidateInput() {
        diagnostics_.valid_input = false;
        if (node_count_ == 0 || node_count_ > std::numeric_limits<Index>::max()) {
            error_ = "graph must contain a representable positive number of nodes";
            return;
        }
        if (options_.intervals == 0 || options_.intervals >= std::numeric_limits<std::size_t>::max() ||
            !std::isfinite(static_cast<double>(options_.delta_seconds)) ||
            options_.delta_seconds <= Real(0) ||
            !std::isfinite(static_cast<double>(options_.tolerance)) || options_.tolerance <= Real(0) ||
            options_.max_iterations == 0) {
            error_ = "invalid temporal solver options";
            return;
        }
        const Real horizon = static_cast<Real>(options_.intervals) * options_.delta_seconds;
        if (!std::isfinite(static_cast<double>(horizon))) {
            error_ = "temporal horizon exceeds the configured numeric range";
            return;
        }
        if (row_ptr_.size() != node_count_ + 1 || row_ptr_.empty() || row_ptr_.front() != 0) {
            error_ = "row_ptr has an invalid size or origin";
            return;
        }
        edge_count_ = row_ptr_.back();
        if (edge_count_ > std::numeric_limits<Index>::max() ||
            edge_count_ > std::numeric_limits<std::size_t>::max() / (options_.intervals + 1) ||
            node_count_ > std::numeric_limits<std::size_t>::max() / (options_.intervals + 1) ||
            col_ind_.size() != edge_count_ ||
            tau_.size() != (options_.intervals + 1) * edge_count_ ||
            costs_.size() != (options_.intervals + 1) * edge_count_) {
            error_ = "graph or time-major arrays have an invalid size";
            return;
        }
        if (!std::is_sorted(row_ptr_.begin(), row_ptr_.end())) {
            error_ = "row_ptr must be sorted";
            return;
        }
        for (Index u = 0; u < node_count_; ++u) {
            if (row_ptr_[u] > row_ptr_[u + 1]) {
                error_ = "row_ptr must be nondecreasing";
                return;
            }
        }
        for (Index v : col_ind_) {
            if (v >= node_count_) {
                error_ = "edge target is outside the graph";
                return;
            }
        }
        for (Real value : tau_) {
            if (!std::isfinite(static_cast<double>(value)) || value <= Real(0)) {
                error_ = "tau must be finite and strictly positive";
                return;
            }
        }
        for (Real value : costs_) {
            if (!std::isfinite(static_cast<double>(value)) || value < Real(0)) {
                error_ = "selection costs must be finite and nonnegative";
                return;
            }
        }
        const Real minimum_resolvable_tau =
            options_.delta_seconds * static_cast<Real>(8) * std::numeric_limits<Real>::epsilon();
        for (Real value : tau_) {
            if (value < minimum_resolvable_tau) {
                error_ = "tau is too small to preserve a strict same-layer contraction";
                return;
            }
        }
        reverse_.assign(node_count_, {});
        for (Index u = 0; u < node_count_; ++u) {
            for (Index e = row_ptr_[u]; e < row_ptr_[u + 1]; ++e) {
                reverse_[col_ind_[e]].push_back({u, e});
            }
        }
        diagnostics_.valid_input = true;
    }

    void BuildTerminalTail(Index target) {
        tail_.assign(node_count_, Infinity());
        using QueueItem = std::pair<Real, Index>;
        std::priority_queue<QueueItem, std::vector<QueueItem>, std::greater<QueueItem>> queue;
        tail_[target] = Real(0);
        queue.push({Real(0), target});
        const std::size_t terminal_layer = options_.intervals * edge_count_;
        while (!queue.empty()) {
            const auto [distance, node] = queue.top();
            queue.pop();
            if (distance != tail_[node]) {
                continue;
            }
            for (const ReverseArc arc : reverse_[node]) {
                const Real weight = costs_[terminal_layer + arc.edge];
                const Real candidate = distance + weight;
                if (!std::isfinite(static_cast<double>(candidate))) {
                    continue;
                }
                if (candidate < tail_[arc.predecessor]) {
                    tail_[arc.predecessor] = candidate;
                    queue.push({candidate, arc.predecessor});
                }
            }
        }
    }

    struct OperatorResult {
        Real residual = Real(0);
        Real future_budget = Real(0);
        Real arithmetic_margin = Real(0);
        Real q = Real(0);
    };

    [[nodiscard]] OperatorResult ApplyOperator(std::size_t k,
                                                std::span<const Real> current,
                                                std::span<Real> output) const {
        std::fill(output.begin(), output.end(), Infinity());
        OperatorResult result;
        const Real now = static_cast<Real>(k) * options_.delta_seconds;
        const Real horizon = static_cast<Real>(options_.intervals) * options_.delta_seconds;
        const std::size_t cost_layer = k * edge_count_;
        const std::size_t tau_layer = k * edge_count_;
        const std::size_t next_layer = (k + 1) * node_count_;

        if (target_ >= node_count_) {
            return result;
        }
        output[target_] = Real(0);

        for (Index u = 0; u < node_count_; ++u) {
            if (u == target_ || !std::isfinite(static_cast<double>(tail_[u]))) {
                continue;
            }
            Real best = Infinity();
            Real node_future_error_bound = Real(0);
            for (Index e = row_ptr_[u]; e < row_ptr_[u + 1]; ++e) {
                const Index v = col_ind_[e];
                if (!std::isfinite(static_cast<double>(tail_[v]))) {
                    continue;
                }
                const Real tau_value = tau_[tau_layer + e];
                const Real cost_value = costs_[cost_layer + e];
                const Real arrival = now + tau_value;
                Real future = Infinity();
                Real future_error = Real(0);
                Real same_layer_alpha = Real(0);

                if (!(arrival < horizon)) {
                    // Явный frozen-terminal tail за пределами сетки.
                    future = tail_[v];
                } else {
                    const Real position = arrival / options_.delta_seconds;
                    std::size_t j = static_cast<std::size_t>(std::floor(static_cast<double>(position)));
                    if (j < k) {
                        j = k;
                    }
                    const Real left_time = static_cast<Real>(j) * options_.delta_seconds;
                    Real theta = (arrival - left_time) / options_.delta_seconds;
                    theta = std::clamp(theta, Real(0), Real(1));
                    if (j == k) {
                        same_layer_alpha = Real(1) - theta;
                        future = same_layer_alpha * current[v] +
                                 theta * phi_[next_layer + v];
                        future_error = theta * layer_error_bound_[k + 1];
                        result.q = std::max(result.q, same_layer_alpha);
                    } else {
                        const std::size_t left = j * node_count_;
                        const std::size_t right = (j + 1) * node_count_;
                        future = (Real(1) - theta) * phi_[left + v] + theta * phi_[right + v];
                        future_error = (Real(1) - theta) * layer_error_bound_[j] +
                                       theta * layer_error_bound_[j + 1];
                    }
                }
                if (!std::isfinite(static_cast<double>(future))) {
                    continue;
                }
                const Real candidate = cost_value + future;
                if (!std::isfinite(static_cast<double>(candidate))) {
                    continue;
                }
                node_future_error_bound = std::max(node_future_error_bound, future_error);
                if (candidate < best) {
                    best = candidate;
                }
                (void)same_layer_alpha;
            }
            output[u] = best;
            if (std::isfinite(static_cast<double>(best))) {
                result.future_budget = std::max(result.future_budget, node_future_error_bound);
                const Real scale = std::max(Real(1), std::abs(best));
                result.arithmetic_margin = std::max(
                    result.arithmetic_margin,
                    static_cast<Real>(32) * std::numeric_limits<Real>::epsilon() * scale);
            }
        }
        return result;
    }

    [[nodiscard]] bool SolveLayer(std::size_t k) {
        std::vector<Real> current(node_count_, Infinity());
        std::vector<Real> next(node_count_, Infinity());
        std::vector<Real> probe(node_count_, Infinity());
        for (Index u = 0; u < node_count_; ++u) {
            if (std::isfinite(static_cast<double>(tail_[u]))) {
                current[u] = Real(0);
            }
        }

        OperatorResult final_operator;
        bool converged = false;
        for (std::size_t iteration = 0; iteration < options_.max_iterations; ++iteration) {
            const OperatorResult step = ApplyOperator(k, current, next);
            current.swap(next);
            final_operator = ApplyOperator(k, current, probe);
            Real residual = Real(0);
            for (Index u = 0; u < node_count_; ++u) {
                if (std::isfinite(static_cast<double>(current[u])) &&
                    std::isfinite(static_cast<double>(probe[u]))) {
                    residual = std::max(residual, std::abs(probe[u] - current[u]));
                }
            }
            final_operator.residual = residual;
            diagnostics_.iterations += 1;
            if (residual <= options_.tolerance) {
                converged = true;
                break;
            }
            (void)step;
        }

        const Real denominator = Real(1) - final_operator.q;
        if (!(denominator > Real(0))) {
            error_ = "same-layer operator is not a strict contraction at the configured precision";
            diagnostics_.converged = false;
            return false;
        }
        const Real bound = (final_operator.residual + final_operator.arithmetic_margin +
                            final_operator.future_budget) / denominator;
        const std::size_t base = k * node_count_;
        for (Index u = 0; u < node_count_; ++u) {
            phi_[base + u] = current[u];
            finite_mask_[base + u] = std::isfinite(static_cast<double>(current[u]));
        }
        layer_residual_[k] = final_operator.residual;
        layer_future_budget_[k] = final_operator.future_budget;
        layer_arithmetic_margin_[k] = final_operator.arithmetic_margin;
        layer_error_bound_[k] = bound;
        if (!converged) {
            error_ = "same-layer Bellman fixed point did not converge within max_iterations";
            diagnostics_.converged = false;
            return false;
        }
        return true;
    }

    std::size_t node_count_ = 0;
    std::size_t edge_count_ = 0;
    Options options_{};
    std::vector<Index> row_ptr_;
    std::vector<Index> col_ind_;
    std::vector<Real> tau_;
    std::vector<Real> costs_;
    std::vector<std::vector<ReverseArc>> reverse_;

    std::vector<Real> phi_;
    std::vector<bool> finite_mask_;
    std::vector<Real> tail_;
    std::vector<Real> layer_residual_;
    std::vector<Real> layer_future_budget_;
    std::vector<Real> layer_arithmetic_margin_;
    std::vector<Real> layer_error_bound_;
    Index target_ = std::numeric_limits<Index>::max();
    Diagnostics diagnostics_{};
    std::string error_;
};

} // namespace traffic::router::compute
