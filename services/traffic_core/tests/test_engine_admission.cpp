#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/traffic_engine.hpp"

namespace {
using traffic::data_provider::AgentStatus;
using traffic::core::TrafficEngine;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void CheckState(TrafficEngine& engine) {
    const auto& pool = engine.GetAgentPool();
    const auto edges = engine.GetMaxLiveVolumes().size();
    std::vector<uint32_t> physical(edges, 0);
    std::vector<uint32_t> queued(edges, 0);
    uint32_t active = 0;
    for (size_t id = 0; id < pool.Size(); ++id) {
        const auto status = pool.status[id];
        if (status != AgentStatus::INACTIVE) ++active;
        if (status != AgentStatus::ACTIVE_FREE_FLOW && status != AgentStatus::ACTIVE_QUEUE) continue;
        Require(pool.current_edge[id] < edges, "Физический агент вне графа");
        ++physical[pool.current_edge[id]];
        if (pool.in_queue[id]) ++queued[pool.current_edge[id]];
        Require(std::isfinite(pool.pos_meters[id]) && pool.pos_meters[id] >= 0,
                "Недопустимая координата физического агента");
        Require(std::isfinite(pool.velocity_mps[id]) && pool.velocity_mps[id] >= 0,
                "Недопустимая скорость физического агента");
    }
    for (size_t edge = 0; edge < edges; ++edge) {
        Require(engine.GetLiveVolumes()[edge] == physical[edge],
                "Расхождение физической занятости ребра " + std::to_string(edge));
        Require(engine.GetQueueVolumes()[edge].load() == queued[edge],
                "Расхождение физической очереди ребра " + std::to_string(edge));
        const auto* attributes = engine.GetRouterManager().get_edge_attributes(edge);
        Require(attributes && engine.GetLiveVolumes()[edge] <= attributes->jam_capacity,
                "Превышена жёсткая вместимость ребра " + std::to_string(edge));
    }
    const auto counts = engine.GetAgentCounts();
    Require(static_cast<uint64_t>(counts.driving) + counts.rerouting + counts.waiting_spawn +
                counts.waiting_admission + counts.virtual_buffer + counts.idle == pool.Size(),
            "Категории агентов не образуют разбиение пула");
    Require(active == engine.GetActiveAgents(), "Счётчик активных агентов неверен");
    const auto requested = engine.GetRequestedTrips();
    const auto completed = engine.GetTotalCompletedRoutes();
    Require(engine.GetStartedTrips() == completed + active,
            "Начатые поездки не равны завершённым и активным");
    Require(requested == completed + active + counts.waiting_spawn + counts.waiting_admission,
            "Запрошенный спрос не равен завершённым, активным и внешнему ожиданию");
    Require(engine.GetUnresolvedDemandTrips() == requested - completed,
            "Неверный остаток спроса");
}

void PrintState(const char* phase, TrafficEngine& engine) {
    const auto counts = engine.GetAgentCounts();
    std::cout << '[' << phase << "] sim=" << engine.GetCurrentSimTime()
              << " configured=" << engine.GetNumAgentsConfig()
              << " requested=" << engine.GetRequestedTrips()
              << " started=" << engine.GetStartedTrips()
              << " completed=" << engine.GetTotalCompletedRoutes()
              << " active=" << engine.GetActiveAgents()
              << " waiting_admission=" << counts.waiting_admission
              << " pending_routes=" << counts.waiting_spawn
              << " virtual=" << counts.virtual_buffer
              << " demand_sec=" << engine.GetDemandTimeSec()
              << " external_wait_sec=" << engine.GetExternalWaitTimeSec()
              << std::endl;
}
} // namespace

int main(int argc, char** argv) try {
    std::string data;
    bool expect_oracle = true;
    uint32_t agents = 5000;
    uint32_t duration = 3600;
    for (int index = 1; index < argc; ++index) {
        const std::string option = argv[index];
        Require(index + 1 < argc, "Нет значения для " + option);
        const std::string value = argv[++index];
        if (option == "--data") data = value;
        else if (option == "--expect-oracle") expect_oracle = std::stoul(value) != 0;
        else if (option == "--agents") agents = std::stoul(value);
        else if (option == "--duration") duration = std::stoul(value);
        else throw std::invalid_argument("Неизвестный параметр " + option);
    }
    Require(!data.empty() && agents > 0 && duration >= 10,
            "Ожидается --data PATH и положительные agents/duration");
    std::cout << "Проверка реального TrafficEngine на искусственном наборе, не модель города" << std::endl;
    TrafficEngine engine;
    const auto initialized = engine.Init(data);
    Require(initialized.has_value(), initialized ? "" : initialized.error());
    Require(engine.GetRouterManager().IsUsingOracle() == expect_oracle,
            "Маршрутизатор не соответствует ожидаемому режиму");
    engine.SetRespawn(false);
    engine.ApplySettings(1000.0f, 25.0f, 0.0f);
    engine.SpawnAgents(agents, 1, {1.0}, 42);
    Require(engine.GetRequestedTrips() == agents,
            "Набор должен явно задавать постоянный профиль спроса ratio=1");
    std::cout << "[warmup] начало requested=" << engine.GetRequestedTrips() << std::endl;
    engine.Warmup();
    std::cout << "[warmup] завершён routes=" << engine.GetRoutesComputed() << std::endl;
    Require(engine.GetWaitingSpawnAgents() == 0, "Warmup оставил запросы без маршрута");
    Require(engine.GetStartedTrips() > 0, "После Warmup никто не выпущен");
    CheckState(engine);
    PrintState("initial", engine);
    uint64_t total_capacity = 0;
    for (size_t edge = 0; edge < engine.GetMaxLiveVolumes().size(); ++edge) {
        const auto* attributes = engine.GetRouterManager().get_edge_attributes(edge);
        Require(attributes, "Нет атрибутов тестового ребра");
        total_capacity += attributes->jam_capacity;
    }
    const bool admission_pressure = agents > total_capacity;
    if (admission_pressure) {
        Require(engine.GetWaitingAdmissionAgents() > 0,
                "Спрос больше вместимости, но внешнее ожидание отсутствует");
    }
    size_t checked_steps = 0;
    auto last_progress = std::chrono::steady_clock::now();
    while (engine.GetCurrentSimTime() < duration) {
        engine.Step(1.0f);
        ++checked_steps;
        CheckState(engine);
        if (engine.GetCurrentSimTime() == 10.0f) {
            PrintState("short", engine);
            if (admission_pressure) {
                Require(engine.GetWaitingAdmissionAgents() > 0,
                        "Внешнее ожидание неожиданно исчезло за короткий горизонт");
            }
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - last_progress >= std::chrono::seconds(5)) {
            PrintState("progress", engine);
            last_progress = now;
        }
    }
    PrintState("final", engine);
    Require(engine.GetTotalCompletedRoutes() == engine.GetRequestedTrips(),
            "Спрос не обслужен за заданный горизонт искусственного теста");
    Require(engine.GetActiveAgents() == 0, "После обслуживания остались активные агенты");
    Require(engine.GetWaitingAdmissionAgents() == 0, "После обслуживания осталась очередь допуска");
    Require(engine.GetUnresolvedDemandTrips() == 0, "Необслуженный спрос после полного дренирования");
    if (admission_pressure) {
        Require(engine.GetExternalWaitTimeSec() > 0.0, "Потеряно время внешнего ожидания");
        Require(engine.GetDemandTimeSec() >= engine.GetTotalTravelTimeSec(),
                "Полное время спроса меньше времени движения");
    }
    engine.Stop();
    std::cout << "SUCCESS checked_steps=" << checked_steps
              << " initial_overjam=0 max_edge_occupancy_error=0 max_queue_error=0" << std::endl;
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAILURE: " << error.what() << std::endl;
    return 1;
}
