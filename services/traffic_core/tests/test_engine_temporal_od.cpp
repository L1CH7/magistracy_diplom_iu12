#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/traffic_engine.hpp"
#include "data_provider/agent_pool.hpp"

namespace {
using traffic::core::TrafficEngine;
using traffic::data_provider::AgentStatus;
using traffic::router::compute::TemporalPolicyStatus;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

bool IsPhysical(AgentStatus status) {
    return status == AgentStatus::ACTIVE_FREE_FLOW || status == AgentStatus::ACTIVE_QUEUE;
}

void CheckAccounting(TrafficEngine& engine) {
    const auto requested = engine.GetRequestedTrips();
    const auto completed = engine.GetTotalCompletedRoutes();
    Require(requested == completed + engine.GetUnresolvedDemandTrips(),
            "Нарушен баланс запрошенных, завершённых и незавершённых поездок");

    const auto counts = engine.GetAgentCounts();
    const auto& pool = engine.GetAgentPool();
    Require(counts.driving + counts.rerouting + counts.waiting_spawn +
                counts.waiting_admission + counts.virtual_buffer + counts.idle == pool.Size(),
            "Текущие состояния не образуют разбиение пула агентов");
    Require(counts.waiting_in_queue <= counts.driving,
            "Очередь должна быть подмножеством физических машин в движении");
}

void ObservePath(TrafficEngine& engine, uint64_t expected_epoch,
                 const std::vector<uint32_t>& expected, int& last_progress) {
    const auto& pool = engine.GetAgentPool();
    Require(pool.Size() == 1 && pool.route_epoch[0] == expected_epoch,
            "Проверка ожидает тот же ID и эпоху маршрута");
    if (!IsPhysical(pool.status[0])) return;

    const int progress = pool.route_progress_idx[0];
    Require(progress >= 0 && static_cast<size_t>(progress) < expected.size(),
            "Физический прогресс вышел за пределы ожидаемого пути");
    Require(pool.current_edge[0] == expected[progress],
            "Текущая дуга не совпадает с ожидаемым временным маршрутом");
    Require(last_progress < 0 || progress <= last_progress + 1,
            "Между шагами пропущен переход по маршруту");
    Require(progress >= last_progress, "Индекс маршрута физически уменьшился");
    last_progress = progress;
}

void RunUntilCompleted(TrafficEngine& engine, uint64_t target_completed,
                       uint64_t expected_epoch,
                       const std::vector<uint32_t>& expected_path,
                       uint32_t max_steps, const char* phase) {
    int last_progress = -1;
    for (uint32_t step = 0; step < max_steps; ++step) {
        engine.Step(1.0f);
        CheckAccounting(engine);
        const auto& pool = engine.GetAgentPool();
        Require(pool.route_epoch[0] == expected_epoch,
                "Пока поездка движется, route_epoch не должен меняться");
        ObservePath(engine, expected_epoch, expected_path, last_progress);
        Require(engine.GetTotalFailedRoutes() == 0,
                "Движок отклонил маршрут во время " + std::string(phase));
        Require(engine.GetTotalStaleRoutes() == 0 && engine.GetTotalDiscardedRoutes() == 0,
                "Маршрут стал устаревшим или был отброшен во время " + std::string(phase));
        Require(engine.GetTeleportedJamCount() == 0,
                "Обнаружена телепортация в ходе физического теста");
        if (engine.GetTotalCompletedRoutes() >= target_completed) {
            Require(last_progress == static_cast<int>(expected_path.size()) - 1,
                    "Поездка завершилась без наблюдения всех ожидаемых дуг");
            return;
        }
    }
    throw std::runtime_error("Не достигнуто физическое завершение на этапе " +
                             std::string(phase));
}

void CheckInitialDemand(TrafficEngine& engine) {
    const auto& pool = engine.GetAgentPool();
    Require(pool.Size() == 1, "Пул должен содержать один агент");
    Require(pool.population_type[0] == 1,
            "Единственный агент должен иметь тип Commercial");
    Require(pool.home_edge[0] == 3 && pool.work_edge[0] == 2,
            "YAML-сценарий не выбрал заданные домашнюю и рабочую дуги");
    Require(pool.total_waypoints[0] == 2 && pool.waypoints[0][0] == 3 &&
                pool.waypoints[0][1] == 2,
            "Штатный начальный OD должен быть [3,2]");
    Require(pool.is_waiting_route[0] == 1 && pool.route_epoch[0] == 1,
            "Начальный OD должен ожидать единственный маршрут эпохи 1");
}

}  // namespace

int main(int argc, char** argv) try {
    Require(argc == 3 && std::string(argv[1]) == "--data",
            "Использование: test_engine_temporal_od --data PATH");

    TrafficEngine engine;
    const auto initialized = engine.Init(argv[2]);
    Require(initialized.has_value(), initialized ? "" : initialized.error());
    Require(engine.GetRouterManager().IsUsingOracle(),
            "Искусственная фикстура должна загрузить Oracle");


    engine.SetRespawn(false);
    engine.ApplySettings(1000.0f, 25.0f, 0.0f);
    engine.SpawnAgents(1, 1, {1.0}, 42);
    CheckInitialDemand(engine);
    Require(engine.GetRequestedTrips() == 1,
            "Начальный запуск должен создать ровно один OD-запрос");

    std::cout << "[warmup] one production OD [3,2]" << std::endl;
    engine.Warmup();
    CheckAccounting(engine);
    Require(engine.GetWaitingSpawnAgents() == 0 && engine.GetWaitingAdmissionAgents() == 0,
            "Warmup не завершил начальную маршрутизацию и допуск");
    Require(engine.GetStartedTrips() == 1 && engine.GetTotalSuccessfulRoutes() == 1,
            "Начальный OD не прошёл штатный ответ и физический допуск");
    Require(engine.GetRouterManager().GetTemporalRouteCalls() == 1 &&
                engine.GetRouterManager().GetTemporalRouteHits() == 0 &&
                engine.GetRouterManager().GetTemporalRouteFallbacks() == 1,
            "После Warmup ожидается ровно один начальный temporal fallback");
    Require(engine.GetForecastValidCount() > 0 && engine.GetForecastPublishCount() > 0 &&
                engine.GetRouterManager().GetAcceptedTemporalRevision() > 0 &&
                engine.GetRouterManager().GetTemporalPolicyGenerationId() > 0 &&
                engine.GetRouterManager().GetTemporalPolicyBuildCount() >= 1,
            "Warmup не опубликовал прогноз и принятую temporal-политику");

    RunUntilCompleted(engine, 1, 1, {3, 0, 2}, 160, "первой поездки");
    Require(engine.GetRequestedTrips() == 1 && engine.GetTotalCompletedRoutes() == 1 &&
                engine.GetUnresolvedDemandTrips() == 0,
            "Первая поездка не завершилась с точным trip-level балансом");

    while (engine.GetCurrentSimTime() < 225.0f) {
        engine.Step(1.0f);
        CheckAccounting(engine);
        Require(engine.GetTeleportedJamCount() == 0,
                "Телепортация обнаружена во время ожидания временного окна");
    }

    auto& router = engine.GetRouterManager();
    const auto raw_revision = router.get_volume_manager()->revision();
    const auto raw_diagnostics = router.GetForecastDiagnostics();
    Require(raw_diagnostics.valid && raw_revision > 0,
            "Нет актуального допустимого прогноза для контролируемого prewarm");
    const auto generation_before_prewarm = router.GetTemporalPolicyGenerationId();
    const auto builds_before_prewarm = router.GetTemporalPolicyBuildCount();
    const auto publishes_before_prewarm = engine.GetForecastPublishCount();
    router.RequestTemporalPolicyZone(1);
    bool batch_accepted = false;
    uint32_t maintenance_calls = 0;
    while (maintenance_calls < 3 && !batch_accepted) {
        batch_accepted = router.ServiceTemporalPolicyMaintenance(engine.GetCurrentSimTime());
        ++maintenance_calls;
        Require(router.get_volume_manager()->revision() == raw_revision &&
                    router.GetForecastDiagnostics().valid &&
                    engine.GetForecastPublishCount() == publishes_before_prewarm,
                "Пока строится batch, pinned forecast не должен изменяться");
    }
    Require(batch_accepted && maintenance_calls == 2,
            "Полный batch зон 0+1 должен приниматься за два вызова");
    Require(router.GetTemporalPolicyBuildCount() == builds_before_prewarm + 2,
            "Controlled prewarm должен построить ровно зоны 0 и 1");
    Require(router.get_volume_manager()->revision() == raw_revision &&
                router.GetForecastDiagnostics().valid,
            "Controlled prewarm изменил или инвалидировал исходный прогноз");
    const auto accepted_revision = router.GetAcceptedTemporalRevision();
    const auto accepted_generation = router.GetTemporalPolicyGenerationId();
    Require(accepted_revision == raw_revision && accepted_generation > 0 &&
                accepted_generation != generation_before_prewarm,
            "Prewarm не принял новое поколение на закреплённой ревизии прогноза");

    const auto initial_calls = router.GetTemporalRouteCalls();
    const auto initial_hits = router.GetTemporalRouteHits();
    const auto initial_fallbacks = router.GetTemporalRouteFallbacks();
    const auto initial_alt_calls = router.GetAltRouteCalls();
    const auto initial_successes = engine.GetTotalSuccessfulRoutes();

    engine.SetRespawn(true);
    engine.Step(1.0f);
    const auto dispatch_time = static_cast<traffic::AbsoluteTime>(engine.GetCurrentSimTime());
    const auto& dispatched_pool = engine.GetAgentPool();
    Require(dispatched_pool.route_epoch[0] == 2 &&
                dispatched_pool.total_waypoints[0] == 2 &&
                dispatched_pool.waypoints[0][0] == 2 &&
                dispatched_pool.waypoints[0][1] == 3 &&
                dispatched_pool.population_type[0] == 1 &&
                dispatched_pool.home_edge[0] == 3 && dispatched_pool.work_edge[0] == 2,
            "Respawn должен создать единственный Commercial OD [2,3] при home/work 3/2");
    Require(engine.GetRequestedTrips() == 2 && engine.GetTotalCompletedRoutes() == 1,
            "Respawn не должен менять число выполненных поездок или терять новый спрос");
    CheckAccounting(engine);

    uint32_t response_steps = 0;
    while (engine.GetWaitingSpawnAgents() != 0 || engine.GetStartedTrips() != 2) {
        engine.Step(1.0f);
        CheckAccounting(engine);
        Require(engine.GetCurrentSimTime() < 500.0f,
                "Не удалось принять ответ второго OD до ограничения по времени");
        Require(++response_steps <= 180,
                "Истёк предел ожидания асинхронного ответа второго OD");
    }
    Require(engine.GetAgentPool().route_epoch[0] == 2 &&
                engine.GetAgentPool().total_waypoints[0] == 2 &&
                engine.GetAgentPool().waypoints[0][0] == 2 &&
                engine.GetAgentPool().waypoints[0][1] == 3 &&
                IsPhysical(engine.GetAgentPool().status[0]) &&
                engine.GetAgentPool().current_edge[0] == 2,
            "Второй OD [2,3] не был принят и допущен на начальную дугу того же ID");
    Require(router.GetAcceptedTemporalRevision() == accepted_revision &&
                router.GetTemporalPolicyGenerationId() == accepted_generation,
            "Generation/revision изменились до завершения async-ответа");
    Require(router.GetTemporalRouteCalls() == initial_calls + 1 &&
                router.GetTemporalRouteHits() == initial_hits + 1 &&
                router.GetTemporalRouteFallbacks() == initial_fallbacks &&
                router.GetAltRouteCalls() == initial_alt_calls,
            "Единственный второй OD не дал ровно один temporal hit без fallback");
    Require(engine.GetTotalSuccessfulRoutes() == initial_successes + 1,
            "Второй ответ не был принят штатной интеграцией маршрута");

    const auto oracle = router.RouteTemporalPolicy(2, 3, dispatch_time);
    Require(oracle.status == TemporalPolicyStatus::Hit ||
                oracle.status == TemporalPolicyStatus::HitWithSpatialSuffix,
            "Read-only temporal oracle не подтвердил hit для сохранённого OD-времени");
    Require(oracle.generation_id == accepted_generation &&
                !oracle.route.path.empty() && oracle.route.path.front() == 2 &&
                oracle.route.path.back() == 3 &&
                oracle.route.path == std::vector<uint32_t>{2, 3},
            "Temporal oracle вернул неверное поколение или путь [2,3]");
    Require(router.GetAcceptedTemporalRevision() == accepted_revision &&
                router.GetTemporalPolicyGenerationId() == accepted_generation,
            "Temporal generation/revision изменились между prewarm и oracle-проверкой");

    RunUntilCompleted(engine, 2, 2, oracle.route.path, 120,
                      "второй temporal-hit поездки");
    Require(engine.GetRequestedTrips() == 2 && engine.GetTotalCompletedRoutes() == 2 &&
                engine.GetUnresolvedDemandTrips() == 0,
            "Второй OD не завершился с точным trip-level балансом");
    Require(engine.GetStartedTrips() == 2 && engine.GetActiveAgents() == 0 &&
                engine.GetWaitingAdmissionAgents() == 0 && engine.GetWaitingSpawnAgents() == 0 &&
                engine.GetTeleportedJamCount() == 0,
            "После физического завершения остались активные/ожидающие агенты или телепортация");
    Require(router.GetAcceptedTemporalRevision() == accepted_revision &&
                router.GetTemporalPolicyGenerationId() == accepted_generation,
            "Принятые поколение/ревизия изменились до завершения второго маршрута");

    engine.Stop();
    std::cout << "PASS actual-OD temporal hit, controlled zone prewarm, physical path [2,3]"
              << " completed=" << engine.GetTotalCompletedRoutes()
              << " sim_time=" << engine.GetCurrentSimTime() << std::endl;
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << std::endl;
    return 1;
}
