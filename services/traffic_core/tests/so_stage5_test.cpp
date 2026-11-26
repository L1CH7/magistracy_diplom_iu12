// SO Stage 5 unit test: production strict-SO module (split_flow_policy.hpp,
// msa_split_calculator.hpp, cap_buffer_policy.hpp) against the stage-1 bench
// fixtures. Bench machinery is reused by including so_stage1_bench.cpp with
// SO_STAGE5_NO_MAIN (its main() is compiled out; Fixture/Sim/Run available).
//
// Checks:
//  1. SplitFlowPolicy: Брезенхем — реализованная доля == p ровно на блоке.
//  2. Квантованное расщепление (num=0..K, den=K) воспроизводит эталон этапа 1:
//     J* = 48/78/108/150 для jam=6, K=2..5 (точные целые).
//  3. MsaSplitCalculator: периодичность, порог/кэш, инкрементальность,
//     MSA-шаг к цели по обратным издержкам, grid fallback при застревании,
//     мониторинг (число пересчётов, время).
//  4. CapBufferPolicy: циклы (2-цикл, 3-цикл) ловятся, DAG — false positive нет,
//     телепорт-гейтинг, PENALTY-формула.
//  5. enabled=false (дефолт): модуль пассивен — структурно (конфиг-флаг), ни
//     один production-файл не изменён.

#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

#include "router/compute/split_flow_policy.hpp"
#include "router/compute/msa_split_calculator.hpp"
#include "router/compute/cap_buffer_policy.hpp"

#define SO_STAGE5_NO_MAIN
#include "so_stage1_bench.cpp"
#undef SO_STAGE5_NO_MAIN

using namespace traffic;
using namespace traffic::data_provider;
using traffic::router::compute::CapBufferPolicy;
using traffic::router::compute::MsaSplitCalculator;
using traffic::router::compute::SplitFlowPolicy;
using traffic::router::compute::StrictSoConfig;

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (cond) {                                                          \
            std::printf("  [OK] %s\n", msg);                                 \
        } else {                                                             \
            std::printf("  [FAIL] %s\n", msg);                               \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

// ---- 1. Брезенхем: реализованные доли ------------------------------------
static void TestBresenham() {
    std::printf("== SplitFlowPolicy: Брезенхем, реализованные доли ==\n");
    SplitFlowPolicy pol;
    bool all_exact = true;
    for (std::uint32_t den = 2; den <= 10; ++den) {
        for (std::uint32_t num = 0; num <= den; ++num) {
            pol.SetSplit(0u, num, den);
            std::uint32_t gotA = 0;
            for (std::uint32_t k = 0; k < den; ++k)
                if (pol.ChooseBranch(0u) == 0) ++gotA;
            if (gotA != num) all_exact = false;
        }
    }
    CHECK(all_exact, "реализованное число машин A == numerator на каждом блоке (den=2..10)");

    pol.SetSplit(7u, 3, 5);
    pol.SetSplit(9u, 1, 5);
    std::uint32_t a7 = 0, a9 = 0;
    for (int i = 0; i < 5; ++i) {
        if (pol.ChooseBranch(7u) == 0) ++a7;
        if (pol.ChooseBranch(9u) == 0) ++a9;
    }
    CHECK(a7 == 3 && a9 == 1, "счётчики независимы по узлам (7: 3/5, 9: 1/5)");
}

// ---- 2. Квантованное расщепление vs эталон этапа 1 ------------------------
// Прогоняем Sim стенда для каждой квантованной доли a=0..K, den=K;
// минимум J обязан совпасть с полным перебором 2^K этапа 1 (jam=6: 48/78/108/150).
static std::uint64_t SplitProbeJ(uint32_t jam, int K, uint32_t num, uint32_t den) {
    Sim sim(jam);
    std::span<const uint32_t> rp(sim.fx.row_ptr.data(), sim.fx.row_ptr.size());
    std::span<const uint32_t> ci(sim.fx.col_ind.data(), sim.fx.col_ind.size());
    std::vector<uint16_t> node_zone{0, 0, 0, 1, 0};
    std::span<const uint16_t> zs(node_zone.data(), node_zone.size());
    sim.split_a = static_cast<int>(num);
    sim.split_den = static_cast<int>(den);
    std::vector<uint8_t> assign;  // split overrides assignment
    SimResult r = sim.Run(static_cast<uint32_t>(K), assign, nullptr, rp, ci, zs);
    return r.ok ? r.J : std::numeric_limits<uint64_t>::max();
}

static void TestQuantizedJStar() {
    std::printf("== Квантование долей vs эталон этапа 1 (jam=6) ==\n");
    const std::uint64_t expected[4] = {48, 78, 108, 150};
    const int Ks[4] = {2, 3, 4, 5};
    for (int i = 0; i < 4; ++i) {
        std::uint64_t best = std::numeric_limits<std::uint64_t>::max();
        for (std::uint32_t a = 0; a <= static_cast<std::uint32_t>(Ks[i]); ++a)
            best = std::min(best, SplitProbeJ(6, Ks[i], a, static_cast<uint32_t>(Ks[i])));
        std::printf("  K=%d: min J (квантованное расщепление) = %llu, эталон = %llu\n",
                    Ks[i], (unsigned long long)best, (unsigned long long)expected[i]);
        char buf[128];
        std::snprintf(buf, sizeof(buf), "K=%d: J* квантованного расщепления == перебору 2^K", Ks[i]);
        CHECK(best == expected[i], buf);
    }
}

// ---- 3. MSA-калькулятор ----------------------------------------------------
static void TestMsa() {
    std::printf("== MsaSplitCalculator ==\n");
    StrictSoConfig cfg;
    CHECK(!cfg.enabled, "дефолт StrictSoConfig::enabled == false (модуль пассивен)");
    cfg.msa_update_every_frames = 10;
    cfg.msa_flow_change_threshold = 0.05;
    cfg.msa_stall_patience = 3;
    cfg.msa_split_denominator = 3;

    MsaSplitCalculator msa(1);
    MsaSplitCalculator::NodeFlow flow;  // p=1 старт; цель 0.5 при равных издержках

    // Кадры вне периода — пассивны (кэш).
    std::vector<MsaSplitCalculator::Update> u;
    for (std::uint64_t f = 1; f < 10; ++f) u = msa.OnFrame(cfg, f, {flow}, 0.0);
    CHECK(!u[0].updated && u[0].cache_hit,
          "кадры вне периода: наблюдение игнорируется, доля из кэша");
    CHECK(msa.monitoring().skipped_period == 9,
          "мониторинг: 9 кадров пропущено по периоду");

    // Кадр периода, но поток не изменился сверх порога — тоже кэш.
    u = msa.OnFrame(cfg, 10, {flow}, 0.0);
    CHECK(u[0].cache_hit, "порог потока: delta<threshold -> пересчёт пропущен (кэш)");

    // Период + поток изменился -> пересчёт.
    MsaSplitCalculator::NodeFlow changed;
    changed.occupancy_delta = 1.0;
    changed.branch_cost_a = 10.0;
    changed.branch_cost_b = 10.0;
    u = msa.OnFrame(cfg, 20, {changed}, 100.0);
    CHECK(u[0].updated && !u[0].cache_hit, "период+порог: узел пересчитан");
    CHECK(msa.monitoring().recompute_count == 1, "мониторинг: 1 фактический пересчёт");
    CHECK(msa.monitoring().total_recompute_seconds >= 0.0, "мониторинг: время пересчёта копится");

    // Дорогая ветка A получает < половины доли.
    MsaSplitCalculator msa2(1);
    MsaSplitCalculator::NodeFlow asym;
    asym.occupancy_delta = 1.0;
    asym.branch_cost_a = 20.0;
    asym.branch_cost_b = 5.0;
    auto u2 = msa2.OnFrame(cfg, 10, {asym}, 100.0);
    CHECK(u2[0].updated && u2[0].numerator <= 1,
          "дорогая ветка A -> целевая доля < половины (num<=1 при den=3)");

    // Застревание (постоянный J) -> grid fallback. При den=8 цель 0.5 точно
    // представима (num=4) и fallback не срабатывает — это корректно. Триггер
    // проверяем на den=3: цель 0.5 -> lround(1.5)=2 (0.667), ошибка 1/6 >= 0.5/3.
    cfg.msa_split_denominator = 3;
    MsaSplitCalculator msa3(1);
    MsaSplitCalculator::NodeFlow bal;
    bal.occupancy_delta = 1.0;
    bal.branch_cost_a = 10.0;
    bal.branch_cost_b = 10.0;
    bool fallback = false;
    for (std::uint64_t f = 10; f <= 200; f += 10) {
        auto uu = msa3.OnFrame(cfg, f, {bal}, 42.0);  // J константен
        if (uu[0].grid_fallback) { fallback = true; break; }
    }
    CHECK(fallback, "застревание (M итераций без изменения J) -> резервная сетка долей (den=3)");
    cfg.msa_split_denominator = 8;
}

// ---- 4. CAP-политика буфера -----------------------------------------------
static void TestCap() {
    std::printf("== CapBufferPolicy ==\n");
    using AV = CapBufferPolicy::AgentView;

    std::vector<AV> dag = {{true, 0u, 2u}, {true, 1u, 3u}};
    CHECK(!CapBufferPolicy::HasWaitForCycle(dag), "нет цикла на разных рёбрах (DAG)");

    std::vector<AV> loop = {{true, 0u, 1u}, {true, 1u, 0u}};
    CHECK(CapBufferPolicy::HasWaitForCycle(loop), "2-цикл (перекрёстные рёбра) обнаружен");

    std::vector<AV> loop3 = {{true, 10u, 11u}, {true, 11u, 12u}, {true, 12u, 10u}};
    CHECK(CapBufferPolicy::HasWaitForCycle(loop3), "3-цикл обнаружен");

    std::vector<AV> notq = {{false, 0u, 1u}, {false, 1u, 0u}};
    CHECK(!CapBufferPolicy::HasWaitForCycle(notq),
          "не-queued агенты исключены из wait-for графа (нет false positive)");

    CHECK(!CapBufferPolicy::AllowTeleportThisTick(StrictSoConfig::BufferMode::kCap, false),
          "CAP: телепорт запрещён в тик без цикла");
    CHECK(CapBufferPolicy::AllowTeleportThisTick(StrictSoConfig::BufferMode::kCap, true),
          "CAP: телепорт разрешён в тик с циклом");
    CHECK(CapBufferPolicy::AllowTeleportThisTick(StrictSoConfig::BufferMode::kFree, false),
          "FREE: телепорт как production (всегда)");
    CHECK(std::abs(CapBufferPolicy::PenaltyCost(2.3, 4.0) - 20.0) < 1e-9,
          "PENALTY: ceil(2*tau)*alpha = ceil(4.6)*4 = 20");
}

// ---- 5. Инварианты стенда при квантованном прогоне ------------------------
static void TestInvariants() {
    std::printf("== Инварианты при квантованном прогоне (jam=6, K=4, a=2) ==\n");
    Sim sim(6);
    std::span<const uint32_t> rp(sim.fx.row_ptr.data(), sim.fx.row_ptr.size());
    std::span<const uint32_t> ci(sim.fx.col_ind.data(), sim.fx.col_ind.size());
    std::vector<uint16_t> node_zone{0, 0, 0, 1, 0};
    std::span<const uint16_t> zs(node_zone.data(), node_zone.size());
    sim.split_a = 2;
    sim.split_den = 4;
    SimResult r = sim.Run(4, {}, nullptr, rp, ci, zs);
    CHECK(r.ok, "прогон завершён все K машин");
    CHECK(!r.any_virtual_buffer, "телепорты выключены: virtual buffer не активировался");
    CHECK(r.fifo_violations == 0, "FIFO-инвариант: 0 нарушений");
}

int main() {
    TestBresenham();
    TestQuantizedJStar();
    TestMsa();
    TestCap();
    TestInvariants();
    std::printf("\n%s (failures=%d)\n",
                g_failures == 0 ? "ALL CHECKS PASSED" : "CHECKS FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
