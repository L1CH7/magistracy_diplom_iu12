#pragma once
// ============================================================================
// Strict SO mode (stage 5) — ИЗОЛИРОВАННЫЙ модуль, опциональный. Часть 1/3.
//
// StrictSoConfig — флаг включения режима и параметры.
// SplitFlowPolicy — расщепление потока на diverge-узлах: доля p_A =
//   numerator/denominator; детерминированный выбор ветки Брезенхемом по
//   счётчику узла: branch A iff round((k+1)*p) > round(k*p) — низкодисперсный,
//   реализованная доля сходится к p ровно на каждом блоке из denominator машин.
//
// НИ ОДИН существующий production-файл не изменён. При
// StrictSoConfig::enabled == false (дефолт) модуль пассивен, текущее поведение
// (TemporalZonePolicy + time_to_teleport=3.0) сохранено байт-в-байт.
// ============================================================================

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>

namespace traffic::router::compute {

// --------------------------- Конфиг-флаг режима ----------------------------
struct StrictSoConfig {
    // false (дефолт) => модуль полностью пассивен, поведение прежнее.
    bool enabled = false;
    bool single_fifo_ignore_lanes = false;
    bool strict_priority_round_v2 = false;

    enum class BufferMode : std::uint8_t { kFree = 0, kPenalty = 1, kCap = 2 };

    // Дефолт по этапу 4в: CAP — на ациклических сетях идентичен OFF (0 лишних
    // телепортов), на циклах точечно снимает дедлок по Коффману.
    BufferMode buffer_mode = BufferMode::kCap;
    double buffer_penalty_alpha = 4.0;  // штраф PENALTY: ceil(2*tau)*alpha

    // --- Производительность поля (требование «Казань 1%») ---
    // Обновление MSA-поля асинхронное: не чаще чем раз в N кадров
    // (дефолт 10 кадров; при кадре 5 с — раз в ~50 c модельного времени).
    std::uint32_t msa_update_every_frames = 10;
    // Порог изменения потока: если суммарное изменение загрузок входящих рёбер
    // diverge-узла < порога — пересчёт этого узла пропускается (кэш доли).
    double msa_flow_change_threshold = 0.05;  // доля от вместимости ребра
    // Квантование долей: K долей узла.
    std::uint32_t msa_split_denominator = 8;
    // Застревание: M итераций без изменения J -> резервная сетка (этап 4б).
    std::uint32_t msa_stall_patience = 5;
};

// ------------------------- 1. SplitFlowPolicy ------------------------------
class SplitFlowPolicy {
public:
    using NodeId = std::uint32_t;

    // Установить долю p_A = numerator/denominator (numerator<=denominator).
    // Счётчик узла сбрасывается: новая доля = новый детерминированный поток.
    void SetSplit(NodeId node, std::uint32_t numerator, std::uint32_t denominator) {
        NodeSplit &s = state_[node];
        s.denominator = denominator == 0 ? 1u : denominator;
        s.numerator = std::min(numerator, s.denominator);
        s.counter = 0;
    }

    void ResetCounters() {
        for (auto &kv : state_) kv.second.counter = 0;
    }

    // Детерминированный выбор ветки при входе машины на узел (Брезенхем):
    // вернёт 0 (ветка A) iff round((k+1)*p) > round(k*p); иначе 1 (ветка B).
    // Для узлов степени > 2 доля относится к паре {ordinal 0, остальные};
    // выбор среди остальных остаётся за базовой TemporalZonePolicy.
    [[nodiscard]] std::uint8_t ChooseBranch(NodeId node) {
        NodeSplit &s = state_[node];
        if (s.denominator == 0) s.denominator = 1;
        const double p = static_cast<double>(s.numerator) /
                         static_cast<double>(s.denominator);
        const double prev = std::floor(static_cast<double>(s.counter) * p + 0.5);
        const double cur = std::floor(static_cast<double>(s.counter + 1) * p + 0.5);
        ++s.counter;
        return cur > prev ? std::uint8_t{0} : std::uint8_t{1};
    }

    [[nodiscard]] std::uint64_t Counter(NodeId node) const {
        auto it = state_.find(node);
        return it == state_.end() ? 0u : it->second.counter;
    }

private:
    struct NodeSplit {
        std::uint32_t numerator = 0;
        std::uint32_t denominator = 1;
        std::uint64_t counter = 0;
    };
    std::map<NodeId, NodeSplit> state_;  // детерминированный порядок обхода
};

} // namespace traffic::router::compute
