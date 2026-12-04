#include <bit>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "router/control/router_manager.hpp"

using namespace traffic::router::compute;
using namespace traffic::router::control;

static void Require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static bool Same(double a, double b) {
    return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b);
}

int main(int argc, char** argv) try {
    Require(argc == 2, "Ожидается каталог подписанного графа");
    RouterManager router;
    router.SetOracleCostMode(OracleCostMode::SystemOptimal);
    Require(router.LoadGraphs(argv[1]).has_value() && router.IsUsingOracle(), "Oracle не загружен");
    const auto n = router.num_nodes();
    const auto view = router.get_view();
    const auto m = view.row_ptr[n];
    Require(n == 1587 && m == 4370 && router.get_kmagic_ptr(), "Неверный состав графа Казани");
    auto* oracle = router.GetOracleRouter();
    std::vector<std::uint16_t> zones(n);
    std::vector<bool> covered(512, false);
    for (traffic::NodeID i = 0; i < n; ++i) {
        zones[i] = oracle->GetZoneForNode(i);
        Require(zones[i] < 512, "Сегмент вне зоны");
        covered[zones[i]] = true;
    }
    Require(std::all_of(covered.begin(), covered.end(), [](bool value) { return value; }), "Неполное покрытие зон");
    std::cout << "[1/4] Граф Казани: 1587 сегментов, 4370 манёвров, 512 зон\n" << std::flush;

    std::vector<ForecastEdge> edges;
    const auto* attrs = router.get_edge_attributes_ptr();
    Require(attrs != nullptr, "Нет физических атрибутов");
    for (traffic::NodeID i = 0; i < n; ++i) {
        const auto& a = attrs[i];
        edges.push_back({a.length_m, a.t_free_base, static_cast<float>(router.get_edge_capacity(i)),
                         static_cast<float>(router.get_edge_physical_capacity(i)), 0.0f,
                         traffic::physics::DavidsonJByClass(a.highway_class)});
    }
    auto* volume = router.get_volume_manager();
    constexpr double observation = 1.0;
    auto raw = volume->BuildForecast({}, edges, observation);
    Require(raw.diagnostics.valid && raw.diagnostics.forecast_start_sec == 112.5 &&
            router.PublishForecast(std::move(raw)), "Прогноз с будущей границей не опубликован");
    const auto pinned = volume->snapshot();
    const auto& d = pinned.diagnostics;
    const auto bucket_data = pinned.buckets->data();
    const auto bucket_count = pinned.buckets->size();

    traffic::NodeID source = traffic::INVALID_NODE, target = traffic::INVALID_NODE;
    for (traffic::NodeID node = 0; node < n && source == traffic::INVALID_NODE; ++node) {
        for (std::uint32_t edge = view.row_ptr[node]; edge < view.row_ptr[node + 1]; ++edge) {
            if (zones[node] != zones[view.col_ind[edge]]) {
                source = node;
                target = view.col_ind[edge];
                break;
            }
        }
    }
    Require(source != target && source < n && target < n, "Нет межзонального манёвра");
    const auto zone = zones[target];
    router.RequestTemporalPolicyZone(zone);
    Require(!router.ServiceTemporalPolicyMaintenance(observation) && router.GetAcceptedTemporalRevision() == 0,
            "Будущий прогноз был принят преждевременно");
    const auto start = d.forecast_start_sec;
    Require(router.ServiceTemporalPolicyMaintenance(start) &&
            router.GetAcceptedTemporalRevision() == pinned.revision &&
            router.GetTemporalPolicyGenerationId() != 0 && router.GetTemporalPublishedGenerations() == 1,
            "Не принято поколение на границе закреплённого прогноза");
    Require(router.GetTemporalF2ZonesBuilt() == 1 && router.GetTemporalF2SharedBytes() == 12u * 32u * m,
            "Не подтверждён размер общей таблицы F2");
    std::cout << "[2/4] Окно принято на " << start << ", ревизия " << pinned.revision << '\n' << std::flush;

    TemporalPolicyGeneration r14, f2;
    for (auto* gen : {&r14, &f2}) {
        gen->snapshot_buckets = pinned.buckets;
        Require(oracle->BuildTemporalPolicyZone(*gen, 42, zone, d.first_epoch, d.observation_time_sec,
                    d.publication_time_sec, pinned.revision, 1, 1, bucket_data, bucket_count, gen == &r14),
                "Не построена эталонная или уплотнённая зона");
        Require(gen->fifo_violations == 0, "Нарушение FIFO в направленном опыте");
    }
    const auto& a = *r14.policies.at(zone);
    const auto& b = *f2.policies.at(zone);
    Require(!r14.f2_transitions && f2.f2_transitions &&
            a.diagnostics().policy_bytes == 14u * 32u * n && b.diagnostics().policy_bytes == 2u * 32u * n,
            "Не подтверждён размер зональных значений");
    const auto table = f2.f2_transitions;
    Require(oracle->BuildTemporalPolicyZone(f2, 42, zones[source], d.first_epoch, d.observation_time_sec,
                d.publication_time_sec, pinned.revision, 1, 1, bucket_data, bucket_count) &&
            f2.f2_transitions == table, "Вторая зона не переиспользовала таблицу поколения");
    const std::span rows(view.row_ptr, n + 1), cols(view.col_ind, m);
    std::uint64_t hits = 0;
    for (std::size_t k = 0; k < TemporalZonePolicy::kSlots; ++k) {
        for (traffic::NodeID i = 0; i < n; ++i) {
            const auto x = a.Step(k, i, rows, cols, zones, zone);
            const auto y = b.Step(k, i, rows, cols, zones, zone, table.get());
            Require(x.status == y.status && x.edge == y.edge && x.next_node == y.next_node &&
                    x.next_policy_slot == y.next_policy_slot && Same(x.physical_time_seconds, y.physical_time_seconds) &&
                    Same(x.selection_cost_seconds, y.selection_cost_seconds) && Same(x.rounding_wait_seconds, y.rounding_wait_seconds),
                    "Зональный шаг F2 не совпал побитно с R14");
            hits += x.status == TemporalZonePolicy::LookupStatus::TemporalHit;
        }
    }
    Require(hits != 0, "Не было успешных зональных шагов");
    std::cout << "[3/4] Побитно совпали " << 32 * n << " шагов, успешных " << hits << '\n' << std::flush;

    auto x = oracle->RouteTemporalPolicy(r14, source, target, start, bucket_data, bucket_count, pinned.revision);
    auto y = oracle->RouteTemporalPolicy(f2, source, target, start, bucket_data, bucket_count, pinned.revision);
    Require(x.status == y.status && (y.status == TemporalPolicyStatus::Hit || y.status == TemporalPolicyStatus::HitWithSpatialSuffix) &&
            x.f2_steps == 0 && y.f2_steps > 0 && x.route.path == y.route.path && x.route.etas == y.route.etas &&
            x.route.exits == y.route.exits && Same(x.route.physical_finish_sec, y.route.physical_finish_sec) &&
            x.route.total_weight == y.route.total_weight && y.route.path.size() > 1 &&
            y.route.path.front() == source && y.route.path.back() == target,
            "Межзональный маршрут/ETA или статус R14 и F2 различаются");
    const auto live = router.Route(source, target, start);
    Require(live && live->path == y.route.path && live->etas == y.route.etas && live->exits == y.route.exits &&
            router.GetTemporalF2RouteHits() == 1 && router.GetTemporalF2Steps() == y.f2_steps &&
            router.GetTemporalRouteHits() == 1 && router.GetTemporalRouteFallbacks() == 0 && router.GetAltRouteCalls() == 0,
            "Штатный RouterManager не использовал уплотнённую политику");
    std::cout << "[4/4] Маршрут " << source << " → " << target << ", сегментов " << live->path.size()
              << ", шагов F2 " << y.f2_steps << ", время прибытия " << live->physical_finish_sec << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
