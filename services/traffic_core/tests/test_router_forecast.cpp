#include "router/control/router_manager.hpp"

#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using traffic::EdgeID;
using traffic::router::control::ForecastEdge;
using traffic::router::control::ForecastSnapshot;
using traffic::router::control::ForecastVehicle;
using traffic::router::control::RouterManager;
using traffic::router::compute::OracleCostMode;

void Require(bool value, const std::string& message) {
    if (!value) throw std::runtime_error(message);
}

ForecastSnapshot MakeForecast(RouterManager& manager, double now,
                              bool queue = false,
                              double current_edge_duration_sec = 1.0) {
    // Искусственные машины завершают текущий путь за заданное время. Короткая
    // проекция проверяет valid-zero bucket, длинная занимает полный слот.
    std::vector<ForecastEdge> edges(manager.num_nodes());
    for (EdgeID edge = 0; edge < edges.size(); ++edge) {
        const auto* attrs = manager.get_edge_attributes(edge);
        Require(attrs != nullptr, "Нет атрибутов искусственного графа");
        edges[edge] = {attrs->length_m, attrs->t_free_base,
                       static_cast<float>(attrs->visual_capacity),
                       static_cast<float>(attrs->jam_capacity),
                       edge == 1 ? 170.0f : 0.0f,
                       traffic::physics::DavidsonJByClass(attrs->highway_class)};
    }
    const std::array<EdgeID, 1> path{1};
    std::vector<ForecastVehicle> vehicles;
    vehicles.reserve(170);
    const double speed = edges[1].length_m / current_edge_duration_sec;
    for (uint32_t id = 0; id < 170; ++id)
        vehicles.push_back({id, 1, 0.0, speed, queue, path});
    return manager.get_volume_manager()->BuildForecast(vehicles, edges, now);
}

void CheckRoute(RouterManager& manager, traffic::AbsoluteTime time,
                const std::vector<EdgeID>& expected, const char* description) {
    auto result = manager.Route<true, true>(EdgeID{0}, EdgeID{3}, time);
    Require(result.has_value(), result ? "" : result.error());
    Require(result->path == expected, description);
    Require(result->etas.size() == expected.size() && result->etas.front() == time,
            "Реальный путь должен содержать согласованные ETA");
}

std::vector<uint16_t> Potentials(RouterManager& manager) {
    const auto* oracle = manager.GetOracleRouter();
    Require(oracle != nullptr, "Oracle должен быть загружен из искусственного набора");
    std::vector<uint16_t> values;
    for (int zone = 0; zone < oracle->GetNumZones(); ++zone)
        for (EdgeID edge = 0; edge < manager.num_nodes(); ++edge)
            values.push_back(oracle->GetPotential(static_cast<uint16_t>(zone), edge));
    return values;
}

void TestActualRoutePath(RouterManager& manager, bool use_oracle) {
    manager.SetUseOracle(use_oracle);
    manager.SetOracleCostMode(OracleCostMode::UserEquilibrium);
    const std::array<uint32_t, 4> live{0, 170, 0, 0};
    manager.SetLiveVolumes(live.data(), 1);
    manager.InvalidateForecast("Начало интеграционного сценария");
    manager.UpdateOracleField(113);
    const uint64_t alt_before = manager.GetAltRouteCalls();
    const uint64_t oracle_before = manager.GetOracleRouteCalls();
    CheckRoute(manager, 113, {0, 2, 3}, "Live загрузка должна направить путь во второй коридор");

    auto forecast = MakeForecast(manager, 10.0);
        Require(forecast.diagnostics.valid && forecast.diagnostics.limited,
                "Проекция физического снимка должна быть valid+limited");
        Require(forecast.diagnostics.grid_aligned && forecast.diagnostics.slot_count > 0 &&
                    forecast.diagnostics.forecast_end_sec > forecast.diagnostics.forecast_start_sec,
                "Forecast diagnostics должны описывать grid-aligned покрытие");
        const auto field_updates_before_publish = manager.GetOracleFieldUpdateCount();
        Require(manager.PublishForecast(std::move(forecast)), "RouterManager должен публиковать valid forecast");
        Require(manager.GetOracleFieldUpdateCount() == field_updates_before_publish,
                "PublishForecast не должен самовольно пересчитывать пространственное поле");
        Require(manager.get_volume_manager()->data()[1].has_epoch(1) &&
                    manager.get_volume_manager()->data()[1].load_epoch(1) == 0.0f,
                "Будущая нулевая загрузка должна иметь валидный тег эпохи");
        if (use_oracle) {
            const uint64_t route_hits_before = manager.GetTemporalRouteHits();
            const uint64_t route_fallbacks_before = manager.GetTemporalRouteFallbacks();
            Require(manager.GetTemporalPolicyGenerationId() == 0,
                    "До обслуживания зоны generation ещё не существует");
            Require(manager.Route<true, true>(EdgeID{0}, EdgeID{3}, 113).has_value(),
                    "Cold miss должен немедленно перейти к spatial fallback");
            Require(manager.GetTemporalRouteHits() == route_hits_before &&
                        manager.GetTemporalRouteFallbacks() == route_fallbacks_before + 1,
                    "Cold route должен учитывать fallback без синхронного построения зоны");
            Require(manager.ServiceTemporalPolicyMaintenance(113),
                    "Бounded maintenance должен построить запрошенную целевую зону");
            const uint64_t generation_id = manager.GetTemporalPolicyGenerationId();
            Require(generation_id != 0, "Принятая temporal generation должна иметь ID");
            Require(manager.Route<true, true>(EdgeID{0}, EdgeID{3}, 113).has_value(),
                    "Обычный маршрут должен отработать после обслуживания политики");
            Require(manager.GetTemporalRouteHits() == route_hits_before + 1,
                    "Обычный RouterManager::Route должен попасть в принятую temporal policy");
            auto next_forecast = MakeForecast(manager, 10.0);
            Require(manager.PublishForecast(std::move(next_forecast)),
                    "Новое raw окно должно заменить только latest snapshot");
            Require(manager.GetTemporalPolicyGenerationId() == generation_id &&
                        manager.RouteTemporalPolicy(0, 3, 113).status !=
                            traffic::router::compute::TemporalPolicyStatus::StaleGeneration,
                    "Raw publish не должен мутировать или инвалидировать принятый pinned generation");
        }
    CheckRoute(manager, 113, {0, 1, 3}, "Route должен читать опубликованный valid-zero bucket вместо live");
    CheckRoute(manager, 4000, {0, 2, 3}, "Вне окна Route обязан использовать live fallback");

    auto queued = MakeForecast(manager, 10.0, true);
    Require(queued.diagnostics.valid && queued.diagnostics.limited,
            "Queue on a single edge must publish a limited conservative forecast");
    Require(manager.PublishForecast(std::move(queued)),
            "A non-overcapacity queue projection must publish");
    manager.InvalidateForecast("Очередь стала неопределённой");
    Require(!manager.get_volume_manager()->data()[1].has_epoch(1),
            "Invalidation должна удалять старые теги эпох");
    CheckRoute(manager, 113, {0, 2, 3}, "После invalidation Route обязан вернуться к live fallback");
    const auto diagnostics = manager.GetForecastDiagnostics();
    Require(!diagnostics.valid && !diagnostics.invalid_reason.empty(),
            "Причина invalidation должна сохраняться в RouterManager diagnostics");
    if (use_oracle) {
        Require(manager.GetOracleRouteCalls() == oracle_before + 6 &&
                    manager.GetAltRouteCalls() == alt_before,
                "Oracle сценарий должен исполняться самим Oracle без скрытого ALT fallback");
    } else {
        Require(manager.GetAltRouteCalls() == alt_before + 4 &&
                    manager.GetOracleRouteCalls() == oracle_before,
                "ALT сценарий должен исполнять реальный ALT call path");
    }
    std::cout << "[router-forecast] режим=" << (use_oracle ? "Oracle" : "TD-ALT")
              << " current=OK stale=OK invalidation=OK" << std::endl;
}

void TestLiveOnlyPotentialField(RouterManager& manager) {
    manager.SetUseOracle(true);
    manager.SetOracleCostMode(OracleCostMode::UserEquilibrium);
    const std::array<uint32_t, 4> zero{};
    const std::array<uint32_t, 4> live{0, 170, 0, 0};
    manager.InvalidateForecast("Проверка независимости Phi от прогноза");
    manager.SetLiveVolumes(zero.data(), 1);
    manager.UpdateOracleField(113);
    const auto zero_potential = Potentials(manager);
    manager.SetLiveVolumes(live.data(), 1);
    manager.UpdateOracleField(113);
    const auto live_potential = Potentials(manager);
    Require(zero_potential != live_potential,
            "Контрольная проверка: Phi должен реагировать на физическую live нагрузку");
    auto forecast = MakeForecast(manager, 10.0);
    Require(manager.PublishForecast(std::move(forecast)), "Нет публикации для проверки Phi");
    manager.UpdateOracleField(113);
    Require(Potentials(manager) == live_potential,
            "Полный пересчёт Phi не должен сохранять будущие forecast bucket значения");
    manager.UpdateOracleFieldChunk(0, manager.GetOracleRouter()->GetNumZones(), 113);
    Require(Potentials(manager) == live_potential,
            "Частичный пересчёт Phi также должен использовать только live");
    manager.InvalidateForecast("Прогноз стал некорректен");
    Require(Potentials(manager) == live_potential,
            "Invalidation не должна оставлять в Phi прогноз: Phi изначально live-only");
    CheckRoute(manager, 113, {0, 2, 3}, "После invalidation Oracle должен использовать live cost и live Phi");
    std::cout << "[router-forecast] live-only Phi полный/частичный=OK" << std::endl;
}

void TestAsfGate(RouterManager& manager) {
    const std::array<uint32_t, 4> live{0, 170, 0, 0};
    manager.InvalidateForecast("Проверка единиц ASF");
    manager.SetLiveVolumes(live.data(), 2);
    auto incompatible = MakeForecast(manager, 10.0);
    Require(incompatible.diagnostics.valid, "Физическая проекция сама по себе корректна");
    Require(!manager.PublishForecast(std::move(incompatible)),
            "ASF != 1 должен запрещать смешение физических и масштабированных единиц");
    Require(!manager.get_volume_manager()->data()[1].has_epoch(1),
            "Отклонённая ASF публикация не должна создавать forecast epoch");
    manager.SetLiveVolumes(live.data(), 1);
    auto compatible = MakeForecast(manager, 10.0);
    Require(manager.PublishForecast(std::move(compatible)), "ASF == 1 должен разрешать публикацию");
    std::cout << "[router-forecast] ASF gate=OK" << std::endl;
}

ForecastSnapshot MakeBatchForecast(RouterManager& manager, double now,
                                   uint32_t load_0, uint32_t load_1) {
    const std::array<uint32_t, 4> loads{load_0, load_1, 0, 0};
    const std::array<std::array<EdgeID, 1>, 2> queued_paths{{{0}, {1}}};
    std::array<ForecastEdge, 4> edges{};
    std::vector<ForecastVehicle> vehicles;
    for (EdgeID v = 0; v < edges.size(); ++v) {
        const auto& attr = *manager.get_edge_attributes(v);
        edges[v] = {attr.length_m, attr.t_free_base, static_cast<float>(attr.visual_capacity),
                    static_cast<float>(attr.jam_capacity), static_cast<float>(loads[v]),
                    traffic::physics::DavidsonJByClass(attr.highway_class)};
        for (uint32_t i = 0; i < loads[v]; ++i)
            vehicles.push_back({static_cast<uint32_t>(vehicles.size()), v, 0.0, 0.0, true, queued_paths[v]});
    }
    auto snapshot = manager.get_volume_manager()->BuildForecast(vehicles, edges, now);
    Require(snapshot.diagnostics.valid, "Некорректный снимок партии: " + snapshot.diagnostics.invalid_reason);
    return snapshot;
}

uint64_t PublishBatchForecast(RouterManager& manager, double now, uint32_t load_0, uint32_t load_1) {
    Require(manager.PublishForecast(MakeBatchForecast(manager, now, load_0, load_1)),
            "Прогноз для партии не опубликован");
    return manager.get_volume_manager()->revision();
}

struct TemporalCounts {
    uint64_t calls, hits, fallbacks;
};

TemporalCounts ReadCounts(const RouterManager& manager) {
    return {manager.GetTemporalRouteCalls(), manager.GetTemporalRouteHits(), manager.GetTemporalRouteFallbacks()};
}

traffic::RoutingResult CheckBatchRoute(RouterManager& manager, EdgeID source, EdgeID target,
                                      traffic::AbsoluteTime time, bool hit) {
    const auto before = ReadCounts(manager);
    auto result = manager.Route<true, true>(source, target, time);
    Require(result.has_value(), result ? "" : result.error());
    const auto after = ReadCounts(manager);
    Require(after.calls == before.calls + 1 && after.hits == before.hits + (hit ? 1 : 0) &&
                after.fallbacks == before.fallbacks + (hit ? 0 : 1),
            "Каждый запрос должен дать ровно одно temporal попадание или подстановку");
    return std::move(*result);
}

void CheckPinnedContents(RouterManager& manager, traffic::AbsoluteTime time,
                         bool loaded_0, bool loaded_1) {
    const auto forward = CheckBatchRoute(manager, 0, 3, time, true);
    const auto reverse = CheckBatchRoute(manager, 3, 0, time, true);
    const auto suffix = CheckBatchRoute(manager, 3, 1, time, true);
    Require(forward.path == (loaded_1 ? std::vector<EdgeID>{0, 2, 3} : std::vector<EdgeID>{0, 1, 3}),
            "Путь зоны 1 обязан зависеть от закреплённой нагрузки на 1");
    const auto first_duration = loaded_0 ? 152u : 40u;
    const auto last_duration = loaded_1 ? 152u : 40u;
    Require(reverse.path == std::vector<EdgeID>{3, 0} &&
                reverse.etas == std::vector<traffic::AbsoluteTime>{time, time + first_duration},
            "Временной префикс зоны 0 обязан читать закреплённую нагрузку на 0");
    Require(suffix.path == std::vector<EdgeID>{3, 0, 1} &&
                suffix.etas == std::vector<traffic::AbsoluteTime>{time, time + first_duration,
                                                                 time + first_duration + last_duration},
            "Пространственный суффикс внутри окна обязан читать корзинки своего поколения");
    Require(manager.RouteTemporalPolicy(3, 1, time).status ==
                traffic::router::compute::TemporalPolicyStatus::HitWithSpatialSuffix,
            "Контроль суффикса должен действительно пройти через пространственную доводку");
}

void TestTemporalBatchLifecycle(RouterManager& manager) {
    manager.SetUseOracle(true);
    manager.SetOracleCostMode(OracleCostMode::UserEquilibrium);
    manager.ClearForecast();
    const auto counts = ReadCounts(manager);
    const auto builds = manager.GetTemporalPolicyBuildCount();
    (void)CheckBatchRoute(manager, 0, 3, 0, false);
    (void)CheckBatchRoute(manager, 3, 0, 0, false);
    const auto s1 = PublishBatchForecast(manager, 0.0, 0, 170);
    Require(!manager.ServiceTemporalPolicyMaintenance(0.0) && manager.GetTemporalPolicyGenerationId() == 0 &&
                manager.GetTemporalPolicyBuildCount() == builds + 1,
            "Часть партии не должна быть видна маршрутам");
    (void)PublishBatchForecast(manager, 0.0, 170, 0);
    (void)PublishBatchForecast(manager, 0.0, 0, 0);
    Require(manager.ServiceTemporalPolicyMaintenance(0.0) && manager.GetAcceptedTemporalRevision() == s1 &&
                manager.GetTemporalPolicyBuildCount() == builds + 2 && manager.raw_newer_pending(),
            "Две сборки должны принять обе зоны на S1 независимо от новых публикаций");
    CheckPinnedContents(manager, 0, false, true);
    Require(!manager.ServiceTemporalPolicyMaintenance(0.0) && manager.GetTemporalPolicyBuildCount() == builds + 2,
            "Новый прогноз сам по себе не должен инициировать пересчёт валидного покрытия");
    (void)CheckBatchRoute(manager, 0, 3, 3600, false);
    const auto after = ReadCounts(manager);
    Require(after.calls - counts.calls == 6 && after.hits - counts.hits == 3 &&
                after.fallbacks - counts.fallbacks == 3,
            "Знаменатель включает холодные и выходящие за окно запросы");

    manager.ClearForecast();
    const auto initial = PublishBatchForecast(manager, 0, 0, 0);
    manager.RequestTemporalPolicyZone(1);
    Require(manager.ServiceTemporalPolicyMaintenance(0) && manager.GetAcceptedTemporalRevision() == initial,
            "Не удалось подготовить действующую одну зону");
    const auto old_id = manager.GetTemporalPolicyGenerationId();
    const auto next = PublishBatchForecast(manager, 10, 170, 0);
    manager.RequestTemporalPolicyZone(0);
    const auto next_builds = manager.GetTemporalPolicyBuildCount();
    Require(!manager.ServiceTemporalPolicyMaintenance(10), "Одна зона второй партии не должна публиковаться");
    (void)PublishBatchForecast(manager, 11, 0, 170);
    Require(!manager.ServiceTemporalPolicyMaintenance(11) && manager.GetTemporalPolicyGenerationId() == old_id &&
                manager.GetTemporalPolicyBuildCount() == next_builds + 2,
            "Готовая партия будущего окна не должна вытеснять действующую");
    Require(CheckBatchRoute(manager, 0, 3, 11, true).path == std::vector<EdgeID>{0, 1, 3},
            "Старая зона потеряна при ожидании начала нового окна");
    (void)CheckBatchRoute(manager, 3, 0, 11, false);
    (void)PublishBatchForecast(manager, 112.5, 0, 170);
    Require(manager.ServiceTemporalPolicyMaintenance(112.5) && manager.GetAcceptedTemporalRevision() == next &&
                manager.GetTemporalPolicyGenerationId() != old_id &&
                manager.GetTemporalPolicyBuildCount() == next_builds + 2,
            "Будущая партия должна стать видимой с начала слота без повторной сборки");
    CheckPinnedContents(manager, 113, true, false);
    std::cout << "[router-forecast] конечная партия и закрепление ревизии=OK" << std::endl;
}

void TestTemporalBatchRecovery(RouterManager& manager) {
    manager.ClearForecast();
    const auto request_both = [&] {
        manager.RequestTemporalPolicyZone(0);
        manager.RequestTemporalPolicyZone(1);
    };
    const auto finish_both = [&](double now, uint64_t revision) {
        const auto builds = manager.GetTemporalPolicyBuildCount();
        Require(!manager.ServiceTemporalPolicyMaintenance(now) && manager.GetAcceptedTemporalRevision() == 0 &&
                    manager.GetTemporalPolicyBuildCount() == builds + 1,
                "После восстановления нужно построить обе зоны, а не остаток прежней партии");
        Require(manager.ServiceTemporalPolicyMaintenance(now) && manager.GetAcceptedTemporalRevision() == revision &&
                    manager.GetTemporalPolicyBuildCount() == builds + 2,
                "Восстановление не приняло обе запрошенные зоны");
    };

    request_both();
    (void)PublishBatchForecast(manager, 0, 0, 0);
    Require(!manager.ServiceTemporalPolicyMaintenance(0), "Просрочиваемая партия не должна успеть приняться");
    const auto expired_builds = manager.GetTemporalPolicyBuildCount();
    Require(!manager.ServiceTemporalPolicyMaintenance(3600) && manager.GetAcceptedTemporalRevision() == 0 &&
                manager.GetTemporalPolicyBuildCount() == expired_builds,
            "На исключительной границе не публиковать и не перестраивать истёкшую ревизию");
    finish_both(3600, PublishBatchForecast(manager, 3600, 0, 0));
    CheckPinnedContents(manager, 3600, false, false);

    manager.InvalidateForecast("Проверка сохранения зоны при недействительном снимке");
    Require(manager.GetAcceptedTemporalRevision() == 0 && !manager.raw_newer_pending(),
            "Инвалидация должна снимать все опубликованные временные ссылки");
    const auto rev = PublishBatchForecast(manager, 3600, 0, 0);
    finish_both(3600, rev);
    manager.SetOracleCostMode(OracleCostMode::SystemOptimal);
    Require(manager.GetAcceptedTemporalRevision() == 0 && manager.raw_newer_pending(),
            "Смена режима должна снять старые матрицы, не стирая годный raw");
    finish_both(3600, rev);
    (void)CheckBatchRoute(manager, 0, 3, 3600, true);
    (void)CheckBatchRoute(manager, 3, 0, 3600, true);

    manager.ClearForecast();
    request_both();
    auto non_fifo = MakeBatchForecast(manager, 0, 0, 180);
    non_fifo.buckets[1].store_epoch_average(1, 0.0f);
    Require(manager.PublishForecast(std::move(non_fifo)), "Не опубликован снимок для проверки FIFO");
    Require(!manager.ServiceTemporalPolicyMaintenance(0) && manager.GetAcceptedTemporalRevision() == 0,
            "Партия с нарушением FIFO не должна быть принята");
    const auto refused_builds = manager.GetTemporalPolicyBuildCount();
    (void)PublishBatchForecast(manager, 0, 0, 0);
    Require(!manager.ServiceTemporalPolicyMaintenance(0) && manager.GetTemporalPolicyBuildCount() == refused_builds,
            "Новые ревизии того же слота не должны зациклить отклонённую сборку");
    finish_both(112.5, PublishBatchForecast(manager, 112.5, 0, 0));

    manager.ClearForecast();
    const auto cleared_builds = manager.GetTemporalPolicyBuildCount();
    (void)PublishBatchForecast(manager, 0, 0, 0);
    Require(!manager.ServiceTemporalPolicyMaintenance(0) && manager.GetAcceptedTemporalRevision() == 0 &&
                manager.GetTemporalPolicyBuildCount() == cleared_builds,
            "Полный сброс должен очистить спрос, а не только матрицы");
    std::cout << "[router-forecast] просрочка, отказ, смена режима и сброс=OK" << std::endl;
}

void TestPinnedSuffix(RouterManager& manager) {
    using traffic::router::compute::TemporalPolicyGeneration;
    using traffic::router::compute::TemporalPolicyStatus;
    manager.ClearForecast();
    manager.SetOracleCostMode(OracleCostMode::UserEquilibrium);
    auto* oracle = manager.GetOracleRouter();
    const std::array<uint32_t, 4> empty{}, live{170, 170, 0, 0};
    manager.SetLiveVolumes(empty.data(), 1);
    manager.UpdateOracleField(0);
    const auto phi_before = Potentials(manager);
    const auto ordinary_before = oracle->Route<true, false>(1, 2, 0);
    const auto revision = PublishBatchForecast(manager, 0, 0, 0);
    manager.RequestTemporalPolicyZone(0);
    Require(manager.ServiceTemporalPolicyMaintenance(0) && manager.GetAcceptedTemporalRevision() == revision,
            "Не принят снимок для проверки остатка");
    const auto pinned = manager.get_volume_manager()->snapshot();
    const auto suffix_before = CheckBatchRoute(manager, 1, 2, 0, true);
    Require(suffix_before.path == std::vector<EdgeID>{1, 3, 0, 2} &&
                suffix_before.etas == std::vector<traffic::AbsoluteTime>{0, 40, 80, 130},
            "В контрольном запросе не получен ожидаемый остаток");

    manager.SetLiveVolumes(live.data(), 1);
    manager.UpdateOracleField(0);
    const auto phi_after = Potentials(manager);
    const auto ordinary_after = oracle->Route<true, false>(1, 2, 0);
    Require(phi_before[1] != phi_after[1] && ordinary_before.path == ordinary_after.path &&
                ordinary_before.path == suffix_before.path && ordinary_before.etas != ordinary_after.etas,
            "Контроль должен изменить потенциал зоны 0 и живые ETA обычного поиска");
    const auto latest = PublishBatchForecast(manager, 0, 170, 0);
    const auto suffix_after = CheckBatchRoute(manager, 1, 2, 0, true);
    Require(latest != revision && manager.GetAcceptedTemporalRevision() == revision &&
                suffix_after.path == suffix_before.path && suffix_after.etas == suffix_before.etas &&
                suffix_after.total_weight == suffix_before.total_weight,
            "Живые данные, пространственное поле или новая ревизия изменили закреплённый остаток");

    TemporalPolicyGeneration direct;
    direct.snapshot_buckets = pinned.buckets;
    Require(oracle->BuildTemporalPolicyZone(direct, 1, 0, 0, 0, 0, revision, 1, 1,
                pinned.buckets->data(), pinned.buckets->size()), "Не построен контроль идентичности буфера");
    const auto raw = manager.get_volume_manager()->snapshot();
    const auto wrong = oracle->RouteTemporalPolicy(direct, 1, 2, 0,
        raw.buckets->data(), raw.buckets->size(), revision); // Число то же, данные другие.
    Require(wrong.status == TemporalPolicyStatus::StaleGeneration && wrong.route.path.empty(),
            "Нельзя использовать чужие корзинки с тем же числом ревизии");

    constexpr traffic::AbsoluteTime end = 3600;
    const auto inside = CheckBatchRoute(manager, 3, 1, end - 81, true);
    Require(inside.path == std::vector<EdgeID>{3, 0, 1} &&
                inside.etas == std::vector<traffic::AbsoluteTime>{3519, 3559, 3599},
            "Прибытие за секунду до конца допустимо");
    const auto check_fallback = [&](traffic::AbsoluteTime departure, traffic::AbsoluteTime prefix_duration) {
        const auto rejected = manager.RouteTemporalPolicy(3, 1, departure);
        Require(rejected.status != TemporalPolicyStatus::Hit &&
                    rejected.status != TemporalPolicyStatus::HitWithSpatialSuffix && rejected.route.path.empty() &&
                    rejected.route.etas.empty(), "Отказ не должен возвращать частичный префикс");
        const auto expected = oracle->Route<true, false>(3, 1, departure,
            manager.get_volume_manager()->data(), manager.get_kmagic_ptr());
        const auto alt = manager.GetAltRouteCalls();
        const auto result = CheckBatchRoute(manager, 3, 1, departure, false);
        Require(expected.total_weight != traffic::INF_WEIGHT && result.path == expected.path &&
                    result.etas == expected.etas && result.total_weight == expected.total_weight &&
                    result.etas.size() == 3 && result.etas[1] != departure + prefix_duration &&
                    manager.GetAltRouteCalls() == alt,
                "Подстановка должна построить всё OD заново обычным пространственным поиском");
    };
    for (const auto departure : {end - 80, end - 79}) {
        const auto epoch = traffic::router::compute::bucket_epoch(departure + 40u);
        Require(pinned.buckets->at(1).has_epoch(epoch) && departure + 40 < end && departure + 80 >= end,
                "Пограничный переход должен начинаться с годным тегом внутри окна");
        check_fallback(departure, 40);
    }

    manager.ClearForecast();
    auto fractional = MakeBatchForecast(manager, 0, 0, 0);
    for (uint32_t slot = 0; slot < fractional.diagnostics.slot_count; ++slot)
        fractional.buckets[0].store_epoch_average(slot, 101.25f);
    const auto transition = traffic::router::compute::ComputeTemporalPolicyTransition(
        101.25, 40, manager.get_edge_attributes(0), OracleCostMode::UserEquilibrium);
    const auto departure = end - 41;
    const double entry = departure + static_cast<float>(transition.physical_time_seconds);
    Require(entry < end && std::llround(entry) == end,
            "Контроль должен попадать внутрь окна физически, но не после округления");
    Require(manager.PublishForecast(std::move(fractional)), "Не принят дробный прогноз для границы");
    manager.RequestTemporalPolicyZone(0);
    Require(manager.ServiceTemporalPolicyMaintenance(0), "Не построено поле для дробной границы");
    const auto portal = CheckBatchRoute(manager, 3, 0, departure, true);
    Require(portal.path == std::vector<EdgeID>{3, 0} && portal.etas.back() == end,
            "Физически допустимый префикс должен отображать округлённое ETA на границе");
    Require(manager.RouteTemporalPolicy(3, 1, departure).status == TemporalPolicyStatus::OutOfHorizon,
            "Округлённое время входа ровно в конец окна требует отказа от временного маршрута");
    (void)PublishBatchForecast(manager, 0, 170, 0);
    check_fallback(departure, 41);
    std::cout << "[router-forecast] закреплённый остаток: phi(0,1)=" << phi_before[1] << "→" << phi_after[1]
              << ", обычное ETA=" << ordinary_before.etas.back() << "→" << ordinary_after.etas.back()
              << ", закреплённое ETA=" << suffix_after.etas.back()
              << "; чужой буфер и границы окна=OK" << std::endl;
}
} // namespace

int main(int argc, char** argv) try {
    Require(argc == 3 && std::string(argv[1]) == "--data", "Ожидается --data PATH");
    RouterManager manager;
    const auto loaded = manager.LoadGraphs(argv[2]);
    Require(loaded.has_value(), loaded ? "" : loaded.error());
    Require(manager.IsUsingOracle() && manager.num_nodes() == 4,
            "Нужен искусственный граф из четырёх рёбер с Oracle metadata");
    TestActualRoutePath(manager, false);
    TestActualRoutePath(manager, true);
    TestLiveOnlyPotentialField(manager);
    TestAsfGate(manager);
    TestTemporalBatchLifecycle(manager);
    TestTemporalBatchRecovery(manager);
    TestPinnedSuffix(manager);
    std::cout << "router forecast integration: OK" << std::endl;
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << std::endl;
    return 1;
}
