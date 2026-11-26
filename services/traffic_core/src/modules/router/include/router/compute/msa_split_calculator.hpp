#pragma once
// ============================================================================
// Strict SO mode (stage 5) — Часть 2/3: MSA-калькулятор расщепления.
//
// Замкнутый цикл «политика -> индуцированный поток -> обратная связь»:
//   снимок потоков -> эмпирические издержки ветвей -> SO-цель по обратным
//   издержкам -> MSA-шаг 1/k -> квантование в 1/denominator доли узла.
//
// ПРОИЗВОДИТЕЛЬНОСТЬ (Казань 1%):
//   a) обновление асинхронное: OnFrame() реально пересчитывает только когда
//      frame % cfg.msa_update_every_frames == 0 (дефолт 10 кадров) И суммарное
//      изменение загрузок рёбер >= cfg.msa_flow_change_threshold;
//   b) инкрементальность: пересчитываются только diverge-узлы, чьи входящие
//      рёбра изменились сверх порога; остальные — кэш доли без пересчёта;
//   c) дешёвый мониторинг: число фактических пересчётов и суммарное время
//      пересчёта поля копятся в Monitoring и читаются без синхронизации
//      (вызывается из потока симуляции).
// Застревание: J не меняется M итераций, а квантованная доля не достигла цели
// -> резервная полная сетка долей (вывод этапа 4б: сетка 1/K достигает J*).
// ============================================================================

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

#include "router/compute/split_flow_policy.hpp"

namespace traffic::router::compute {

class MsaSplitCalculator {
public:
    // Снимок входящих рёбер одного diverge-узла (загрузки в машинах/ячейках).
    struct NodeFlow {
        double branch_cost_a = 1.0;  // эмпирическое время через ветку A
        double branch_cost_b = 1.0;  // эмпирическое время через ветку B
        double occupancy_delta = 0.0;  // |Δ загрузок входящих рёбер| с прошлого обновления
    };

    struct NodeState {
        double p = 1.0;  // старт: доля текущей однозначной политики (p_A=1)
        double last_J = std::numeric_limits<double>::infinity();
        double best_J = std::numeric_limits<double>::infinity();
        std::uint32_t best_numerator = 1;
        std::uint32_t iteration = 1;
        std::uint32_t stall_count = 0;
        bool grid_fallback = false;
        std::uint32_t grid_cursor_ = 0;
    };

    struct Update {
        std::uint32_t numerator = 0;
        std::uint32_t denominator = 1;
        bool grid_fallback = false;
        bool updated = false;       // false => узел взят из кэша/вне окна
        bool cache_hit = false;     // true => порог потока не превысан, кэш
    };

    // Дешёвый мониторинг пересчётов (п. 2c): читать из отчёта/лога.
    struct Monitoring {
        std::uint64_t frames_seen = 0;
        std::uint64_t recompute_count = 0;      // фактические пересчёты узлов
        std::uint64_t skipped_threshold = 0;    // пропущено по порогу потока
        std::uint64_t skipped_period = 0;       // пропущено по периоду
        double total_recompute_seconds = 0.0;   // суммарное время пересчёта
    };

    explicit MsaSplitCalculator(std::size_t diverge_node_count = 0) {
        nodes_.resize(diverge_node_count);
    }

    [[nodiscard]] const Monitoring &monitoring() const noexcept { return mon_; }

    // Один кадр симуляции. flows[i] — снимок i-го diverge-узла;
    // observed_J — суммарный критерий за окно (0, если ещё не измерен).
    // Возвращает обновлённые доли по каждому узлу (в порядке flows).
    std::vector<Update> OnFrame(const StrictSoConfig &cfg, std::uint64_t frame,
                                const std::vector<NodeFlow> &flows,
                                double observed_J) {
        ++mon_.frames_seen;
        std::vector<Update> out(flows.size());
        const bool period_hit = (frame % cfg.msa_update_every_frames) == 0;
        if (!period_hit) {
            mon_.skipped_period += flows.size();
            for (std::size_t i = 0; i < flows.size(); ++i)
                out[i] = CacheUpdate(cfg, nodes_[i]);
            return out;
        }
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < flows.size(); ++i) {
            // Инкрементальность: узел пересчитывается только если его входящие
            // рёбра изменились сверх порога.
            if (flows[i].occupancy_delta < cfg.msa_flow_change_threshold) {
                ++mon_.skipped_threshold;
                out[i] = CacheUpdate(cfg, nodes_[i]);
                continue;
            }
            out[i] = RecomputeNode(cfg, nodes_[i], flows[i], observed_J);
            ++mon_.recompute_count;
        }
        const auto t1 = std::chrono::steady_clock::now();
        mon_.total_recompute_seconds +=
            std::chrono::duration<double>(t1 - t0).count();
        return out;
    }

private:
    static Update CacheUpdate(const StrictSoConfig &cfg, const NodeState &st) {
        const std::uint32_t num = std::min<std::uint32_t>(
            static_cast<std::uint32_t>(std::lround(st.p * cfg.msa_split_denominator)),
            cfg.msa_split_denominator);
        return {num, cfg.msa_split_denominator, st.grid_fallback, false, true};
    }

    Update RecomputeNode(const StrictSoConfig &cfg, NodeState &st,
                         const NodeFlow &f, double observed_J) {
        if (observed_J > 0.0 && observed_J < st.best_J) {
            st.best_J = observed_J;
            st.best_numerator = std::min<std::uint32_t>(
                static_cast<std::uint32_t>(std::lround(st.p * cfg.msa_split_denominator)),
                cfg.msa_split_denominator);
        }

        const bool stuck = std::abs(observed_J - st.last_J) < 1e-9;
        st.stall_count = stuck ? st.stall_count + 1 : 0;
        st.last_J = observed_J;

        // SO-цель по обратным эмпирическим издержкам ветвей:
        // p_A* = (1/c_A) / ((1/c_A)+(1/c_B)) — дорогое плечо разгружается.
        const double cA = std::max(f.branch_cost_a, 1e-6);
        const double cB = std::max(f.branch_cost_b, 1e-6);
        const double target = (1.0 / cA) / (1.0 / cA + 1.0 / cB);

        // MSA-шаг 1/iteration.
        const double step = 1.0 / static_cast<double>(st.iteration);
        st.p = std::clamp(st.p + (target - st.p) * step, 0.0, 1.0);
        ++st.iteration;

        const std::uint32_t num = std::min<std::uint32_t>(
            static_cast<std::uint32_t>(std::lround(st.p * cfg.msa_split_denominator)),
            cfg.msa_split_denominator);

        // Застревание -> резервная полная сетка долей (этап 4б).
        const double quantized = static_cast<double>(num) / cfg.msa_split_denominator;
        if (st.stall_count >= cfg.msa_stall_patience &&
            std::abs(quantized - target) > 0.25 / cfg.msa_split_denominator)
            st.grid_fallback = true;

        if (st.grid_fallback) {
            st.grid_cursor_ = (st.grid_cursor_ + 1) % (cfg.msa_split_denominator + 1);
            return {st.grid_cursor_, cfg.msa_split_denominator, true, true, false};
        }
        return {num, cfg.msa_split_denominator, false, true, false};
        // NOTE: с den=8 цель 0.5 представима точно (num=4), fallback не нужен —
        // триггер возможен только когда квантование цели даёт ошибку >= 0.5/den.
    }

    std::vector<NodeState> nodes_;
    Monitoring mon_;
};

} // namespace traffic::router::compute
