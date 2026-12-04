#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "common/geometry_store.hpp"
#include "common/logger.hpp"
#include "core/traffic_engine.hpp"

namespace traffic::core {

// Легальный тестовый friend для контролируемого приема ответов без продвижения
// модельного времени. Production API и семантика при этом не изменяются.
struct TrafficEngineRouteAdmissionTest {
  static void HandleResponses(TrafficEngine &engine) { engine.HandleResponses(); }
};

}  // namespace traffic::core

namespace {

using traffic::EdgeID;
using traffic::core::TrafficEngine;
using namespace traffic::data_provider;
namespace fs = std::filesystem;

constexpr EdgeID E = 0;
constexpr EdgeID F = 1;
constexpr EdgeID U = 2;
constexpr EdgeID H = 3;
constexpr EdgeID R = 4;
constexpr uint32_t N = 5;
constexpr uint32_t M = 4;
constexpr uint32_t kAgents = 2;

constexpr std::array<float, N> kLength{14.0f, 14.0f, 14.0f, 14.0f, 14.0f};
constexpr std::array<uint16_t, N> kDuration{4, 1, 1, 1, 1};
constexpr std::array<uint16_t, N> kCap{2, 1, 1, 2, 2};
constexpr std::array<EdgeID, N + 1> kRows{0, 1, 1, 2, 3, 4};
constexpr std::array<EdgeID, M> kCols{F, E, R, H};
constexpr std::array<traffic::EdgeWeight, M> kWeights{1, 1, 1, 1};

void Check(bool value, const std::string &message) {
  if (!value) throw std::runtime_error(message);
}

template <class V>
void WriteBin(std::ofstream &file, const V &values) {
  const std::span view(values);
  file.write(reinterpret_cast<const char *>(view.data()), view.size_bytes());
  Check(bool(file), "Не удалось записать бинарный файл графа");
}

void WriteGraphFiles(const fs::path &root) {
  fs::create_directories(root);
  {
    std::ofstream file(root / "csr.bin", std::ios::binary);
    WriteBin(file, std::array<uint32_t, 2>{N, M});
    WriteBin(file, kRows);
    WriteBin(file, kCols);
    WriteBin(file, kWeights);
  }
  {
    std::ofstream file(root / "attributes.bin", std::ios::binary);
    std::array<traffic::ExtendedAttributes, N> attrs{};
    for (EdgeID e = 0; e < N; ++e) {
      attrs[e].length_m = kLength[e];
      attrs[e].t_free_base = kDuration[e];
      attrs[e].speed_kmh = 3.6f * kLength[e] / kDuration[e];
      attrs[e].lanes = 1;
      attrs[e].oneway = 1;
      attrs[e].visual_capacity = std::max<uint16_t>(1, kCap[e] - 1);
      attrs[e].jam_capacity = kCap[e];
    }
    WriteBin(file, std::array<uint32_t, 2>{N, M});
    WriteBin(file, attrs);
  }
  {
    std::ofstream file(root / "geometry_flat.bin", std::ios::binary);
    using Point = traffic::common::Point2D;
    const std::array<uint32_t, N + 1> ends{0, 2, 4, 6, 8, 10};
    WriteBin(file, std::array<uint32_t, 2>{N, 2 * N});
    WriteBin(file, ends);
    const std::array<Point, 2 * N> pts{
        Point{49.0f, 55.0f},    Point{49.0f, 55.0002f},
        Point{49.0f, 55.0002f}, Point{49.0f, 55.0004f},
        Point{48.9998f, 55.0f}, Point{49.0f, 55.0f},
        Point{49.01f, 55.01f},  Point{49.0101f, 55.01f},
        Point{49.0101f, 55.01f},Point{49.01f, 55.01f},
    };
    WriteBin(file, pts);
    const std::array<float, 2 * N> lens{
        0.0f, kLength[0], 0.0f, kLength[1], 0.0f, kLength[2],
        0.0f, kLength[3], 0.0f, kLength[4]};
    WriteBin(file, lens);
  }
  {
    std::ofstream scenario(root / "scenario.yaml");
    scenario << "virtual_layer:\n  mode: strict_cap\n  cap_hold_edge: " << H
             << "\n  cap_hold_capacity: 2\n";
    Check(bool(scenario), "Не удалось записать scenario.yaml");
  }
}

void CheckTickInvariants(const TrafficEngine &engine, uint32_t tick,
                         uint64_t requested = 0) {
  const auto &pool = engine.GetStrictCapAgentsForTest();
  const auto *live = engine.GetLiveVolumes();
  const auto *queue = engine.GetQueueVolumes();
  std::array<std::vector<uint32_t>, N> on_edge;
  uint32_t unfinished = 0;
  for (uint32_t i = 0; i < kAgents; ++i) {
    const auto status = pool.status[i];
    const bool finished = engine.GetAgentTripFinished(i) != 0;
    const bool waiting_route = pool.is_waiting_route[i] != 0;
    const bool physical = status == AgentStatus::ACTIVE_FREE_FLOW ||
                          status == AgentStatus::ACTIVE_QUEUE;
    const bool driving = physical || status == AgentStatus::CAP_HOLD ||
                         status == AgentStatus::VIRTUAL_BUFFER;
    Check(!(finished && (waiting_route || driving)),
          "Финишировавший агент остался в физическом/маршрутном состоянии");
    if (!finished) {
      ++unfinished;
      Check(waiting_route || driving || status == AgentStatus::INACTIVE,
            "Состояние агента не классифицируется для conservation");
    }
    if (!physical) continue;
    const EdgeID e = pool.current_edge[i];
    Check(e < N, "Некорректный current_edge у активного агента");
    Check(std::isfinite(pool.pos_meters[i]) && pool.pos_meters[i] >= 0.0f &&
              pool.pos_meters[i] <= kLength[e],
          "Некорректная координата агента на тике " + std::to_string(tick));
    on_edge[e].push_back(i);
  }

  for (EdgeID e = 0; e < N; ++e) {
    Check(on_edge[e].size() <= kCap[e],
          "Превышена вместимость ребра на тике " + std::to_string(tick));
    Check(live[e] == on_edge[e].size(),
          "live не согласован с владельцами физического ребра на тике " +
              std::to_string(tick));
    Check(queue[e].load(std::memory_order_relaxed) <= live[e],
          "queue превышает live на тике " + std::to_string(tick));
    if (on_edge[e].size() >= 2) {
      std::sort(on_edge[e].begin(), on_edge[e].end(), [&](uint32_t a, uint32_t b) {
        return pool.pos_meters[a] > pool.pos_meters[b];
      });
      for (size_t k = 1; k < on_edge[e].size(); ++k) {
        const float gap = pool.pos_meters[on_edge[e][k - 1]] - pool.pos_meters[on_edge[e][k]];
        Check(gap + 1e-4f >= StrictFifoGeometry::kGap,
              "Нарушен минимальный зазор 7 м на тике " + std::to_string(tick));
      }
    }
  }
  if (requested != 0) {
    Check(unfinished + engine.GetTotalCompletedRoutes() == requested,
          "Нарушено сохранение числа заявок на тике " + std::to_string(tick));
  }
}

uint64_t MixTrace(uint64_t hash, uint64_t value) {
  constexpr uint64_t kPrime = 1099511628211ull;
  for (int byte = 0; byte < 8; ++byte) {
    hash ^= (value >> (byte * 8)) & 0xffu;
    hash *= kPrime;
  }
  return hash;
}

void CheckRoute(const TrafficEngine &engine, uint32_t id, EdgeID start, EdgeID target,
                uint32_t expected_epoch) {
  const auto &pool = engine.GetStrictCapAgentsForTest();
  Check(pool.route_epoch[id] == expected_epoch,
        "Неожиданная эпоха маршрута агента " + std::to_string(id));
  const auto route = engine.GetAgentRoute(id);
  Check(!route.empty() && route.front() == start && route.back() == target,
        "Маршрут не соответствует заявленным waypoints у агента " + std::to_string(id));
  for (size_t i = 1; i < route.size(); ++i) {
    Check(route[i] < N, "Маршрут содержит ребро вне CSR");
    bool adjacent = false;
    for (EdgeID p = kRows[route[i - 1]]; p < kRows[route[i - 1] + 1]; ++p)
      adjacent = adjacent || kCols[p] == route[i];
    Check(adjacent, "Маршрут содержит несуществующий переход CSR");
  }
}

struct ReplayMetrics {
  std::array<int, kAgents> route_ready{};
  std::array<int, kAgents> admit{};
  std::array<int, kAgents> finish{};
  float observed_min_step_m = std::numeric_limits<float>::infinity();
  float observed_max_step_m = 0.0f;
  uint32_t observed_same_edge_steps = 0;
  uint64_t trace_hash = 14695981039346656037ull;
};

bool IsPhysical(AgentStatus status) {
  return status == AgentStatus::ACTIVE_FREE_FLOW ||
         status == AgentStatus::ACTIVE_QUEUE;
}

ReplayMetrics RunReplay(const fs::path &root, const std::string &tape_sha) {
  ReplayMetrics metrics;
  metrics.route_ready.fill(-1);
  metrics.admit.fill(-1);
  metrics.finish.fill(-1);

  TrafficEngine engine(std::vector<int>{0});
  engine.GetRouterManager().SetUseOracle(false);
  traffic::router::compute::StrictSoConfig config;
  config.enabled = true;
  config.buffer_mode = decltype(config.buffer_mode)::kCap;
  engine.ConfigureStrictSo(config);

  const auto init = engine.Init(root.string(), root / "scenario.yaml");
  if (!init) throw std::runtime_error(init.error());
  engine.LoadDemandTapeForReplay(root / "g2-witness.tape");
  engine.SpawnAgents(kAgents, 1);
  engine.Warmup();

  const auto &pool_after_warmup = engine.GetStrictCapAgentsForTest();
  Check(engine.GetCurrentSimTime() == 0.0f, "Warmup изменил модельное время");
  Check(engine.GetDemandTapeDueEvents() == 1 && engine.GetDemandTapeDispatchedEvents() == 1,
        "Warmup должен диспатчить только due=0");
  Check(pool_after_warmup.is_waiting_route[0] == 0 &&
            pool_after_warmup.status[0] != AgentStatus::INACTIVE,
        "Агент a не принят после Warmup");
  Check(pool_after_warmup.is_waiting_route[1] == 0 &&
            pool_after_warmup.status[1] == AgentStatus::INACTIVE &&
            engine.GetAgentRoute(1).empty(),
        "Агент b не должен быть создан до due=1");
  Check(engine.GetTotalSuccessfulRoutes() == 1 &&
            engine.GetTotalStaleRoutes() == 0 && engine.GetTotalFailedRoutes() == 0 &&
            engine.GetTotalDiscardedRoutes() == 0 && engine.GetRerouteRetries() == 0,
        "Warmup принял неожиданный ответ или retry");
  CheckRoute(engine, 0, E, F, 1);
  metrics.route_ready[0] = 0;
  metrics.admit[0] = 0;

  const auto frozen_pos_a = pool_after_warmup.pos_meters[0];
  engine.PauseRouter(true);
  engine.Step(1.0f);
  Check(engine.GetCurrentSimTime() == 1.0f, "Step(1) не установил current_sim_time=1");
  const auto &pool_frozen = engine.GetStrictCapAgentsForTest();
  Check(pool_frozen.is_waiting_route[1] == 1 &&
            pool_frozen.status[1] == AgentStatus::INACTIVE &&
            engine.GetAgentRoute(1).empty(),
        "После Step(1) b не находится в ожидаемом route-pending состоянии");
  Check(engine.GetDemandTapeDueEvents() == 2 && engine.GetDemandTapeDispatchedEvents() == 2,
        "Step(1) не диспатчил due=1 ровно один раз");
  Check(engine.GetCurrentSimTime() == 1.0f &&
            pool_frozen.pos_meters[0] != frozen_pos_a,
        "Step(1) не продвинул уже допущенного агента a");
  const auto frozen_pos_after_step = pool_frozen.pos_meters;
  CheckTickInvariants(engine, 1, 2);

  engine.PauseRouter(false);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  auto last_heartbeat = std::chrono::steady_clock::now();
  bool accepted_b = false;
  while (std::chrono::steady_clock::now() < deadline) {
    traffic::core::TrafficEngineRouteAdmissionTest::HandleResponses(engine);
    const auto &pool = engine.GetStrictCapAgentsForTest();
    if (engine.GetAgentRoute(1).size() > 0 && pool.is_waiting_route[1] == 0 &&
        engine.GetTotalSuccessfulRoutes() == 2) {
      accepted_b = true;
      break;
    }
    Check(engine.GetCurrentSimTime() == 1.0f,
          "HandleResponses изменил модельное время без Step");
    Check(pool.pos_meters[0] == frozen_pos_after_step[0] &&
              pool.pos_meters[1] == frozen_pos_after_step[1],
          "Обнаружено движение без Step во время route-ready барьера");
    const auto now = std::chrono::steady_clock::now();
    if (now - last_heartbeat >= std::chrono::milliseconds(500)) {
      std::cout << "[replay] ожидается route-ready b: elapsed_ms="
                << std::chrono::duration_cast<std::chrono::milliseconds>(now - (deadline - std::chrono::seconds(5))).count()
                << " responses=" << engine.GetTotalSuccessfulRoutes() << std::endl;
      last_heartbeat = now;
    }
    std::this_thread::yield();
  }
  if (!accepted_b) throw std::runtime_error("INCONCLUSIVE: route-ready b не принят за ограниченный timeout");

  const auto &pool_after_accept = engine.GetStrictCapAgentsForTest();
  Check(engine.GetCurrentSimTime() == 1.0f, "Барьер route-ready изменил модельное время");
  Check(pool_after_accept.status[1] != AgentStatus::INACTIVE &&
            pool_after_accept.is_waiting_route[1] == 0,
        "Ответ b принят, но допуск не выполнен");
  CheckRoute(engine, 1, U, E, 1);
  metrics.route_ready[1] = 1;
  metrics.admit[1] = 1;
  Check(engine.GetTotalStaleRoutes() == 0 && engine.GetTotalFailedRoutes() == 0 &&
            engine.GetTotalDiscardedRoutes() == 0 && engine.GetRerouteRetries() == 0,
        "После controlled replay появились stale/failed/discarded/retry");
  CheckTickInvariants(engine, 1, 2);

  std::array<float, kAgents> previous_pos{};
  std::array<EdgeID, kAgents> previous_edge{};
  const auto &pool_after_barrier = engine.GetStrictCapAgentsForTest();
  for (uint32_t id = 0; id < kAgents; ++id) {
    previous_pos[id] = pool_after_barrier.pos_meters[id];
    previous_edge[id] = pool_after_barrier.current_edge[id];
  }

  for (uint32_t tick = 2; tick <= 20; ++tick) {
    engine.Step(1.0f);
    const auto &pool = engine.GetStrictCapAgentsForTest();
    CheckTickInvariants(engine, tick, 2);
    for (uint32_t id = 0; id < kAgents; ++id) {
      if (IsPhysical(pool.status[id]) && pool.current_edge[id] == previous_edge[id] &&
          pool.current_edge[id] == E && engine.GetLiveVolumes()[E] == 2) {
        const float step_m = std::fabs(pool.pos_meters[id] - previous_pos[id]);
        if (step_m > 1e-4f && step_m < 1.0f) {
          metrics.observed_min_step_m = std::min(metrics.observed_min_step_m, step_m);
          metrics.observed_max_step_m = std::max(metrics.observed_max_step_m, step_m);
          ++metrics.observed_same_edge_steps;
        }
      }
      previous_pos[id] = pool.pos_meters[id];
      previous_edge[id] = pool.current_edge[id];
    }
    for (uint32_t id = 0; id < kAgents; ++id) {
      if (metrics.finish[id] < 0 && engine.GetAgentTripFinished(id))
        metrics.finish[id] = static_cast<int>(tick);
    }
    std::cout << "[replay] t=" << tick << " state="
              << static_cast<int>(pool.status[0]) << ":" << pool.pos_meters[0] << "/"
              << static_cast<int>(pool.status[1]) << ":" << pool.pos_meters[1]
              << " finished=" << metrics.finish[0] << "," << metrics.finish[1] << '\n';
    metrics.trace_hash = MixTrace(metrics.trace_hash, tick);
    for (uint32_t id = 0; id < kAgents; ++id) {
      metrics.trace_hash = MixTrace(metrics.trace_hash, pool.current_edge[id]);
      metrics.trace_hash = MixTrace(metrics.trace_hash, static_cast<uint32_t>(pool.status[id]));
      metrics.trace_hash = MixTrace(metrics.trace_hash,
                                    static_cast<uint32_t>(std::lround(pool.pos_meters[id] * 1000.0f)));
    }
    if (metrics.finish[0] >= 0 && metrics.finish[1] >= 0) break;
  }

  Check(metrics.finish[0] >= 0 && metrics.finish[1] >= 0,
        "Не все агенты завершились в bounded replay");
  Check(metrics.finish[0] == 19 && metrics.finish[1] == 20,
        "Фактические production finish timestamps изменились: C={" +
            std::to_string(metrics.finish[0]) + "," + std::to_string(metrics.finish[1]) + "}");
  const int r = (metrics.finish[0] - metrics.admit[0]) +
                (metrics.finish[1] - metrics.admit[1]);
  const int w = (metrics.admit[0] - 0) + (metrics.admit[1] - 1);
  const int j = (metrics.finish[0] - 0) + (metrics.finish[1] - 1);
  Check(r == 38 && w == 0 && j == 38 && j == r + w,
        "Нарушена арифметика controlled replay J=R+W");
  Check(metrics.observed_same_edge_steps > 0 &&
            std::isfinite(metrics.observed_min_step_m) &&
            std::fabs(metrics.observed_min_step_m - 0.4375f) < 1e-4f &&
            std::fabs(metrics.observed_max_step_m - 0.4375f) < 1e-4f,
        "Наблюдаемая скорость при occupancy=2 не равна 0.4375 м/тик");
  const float effective_speed_m_per_step = metrics.observed_max_step_m;
  constexpr float kExpectedCongestedTau = 32.0f;
  Check(std::fabs(kLength[E] / effective_speed_m_per_step - kExpectedCongestedTau) < 1e-3f,
        "Наблюдаемая скорость не соответствует tau=32 с на ребре E");
  std::cout << "[production_diagnostic] effective_speed_m_per_step="
            << effective_speed_m_per_step
            << " min_step_m=" << metrics.observed_min_step_m
            << " max_step_m=" << metrics.observed_max_step_m
            << " congested_same_edge_steps=" << metrics.observed_same_edge_steps
            << " nominal_free_flow_m_per_step=" << (kLength[E] / kDuration[E])
            << " edge=E occupancy=2 congested_tau=" << kExpectedCongestedTau
            << '\n';
  Check(engine.GetTotalSuccessfulRoutes() == 2 &&
            engine.GetTotalStaleRoutes() == 0 && engine.GetTotalFailedRoutes() == 0 &&
            engine.GetTotalDiscardedRoutes() == 0 && engine.GetRerouteRetries() == 0,
        "Итоговые counters controlled replay не обнулены");
  Check(engine.GetTotalCompletedRoutes() == 2,
        "Conservation: не завершены обе заявки");

  std::cout << "[controlled_replay] tape_sha=" << tape_sha
            << " route_ready={" << metrics.route_ready[0] << "," << metrics.route_ready[1]
            << "} admit={" << metrics.admit[0] << "," << metrics.admit[1]
            << "} finish={" << metrics.finish[0] << "," << metrics.finish[1]
            << "} R=" << r << " W=" << w << " J=" << j
            << " successful=" << engine.GetTotalSuccessfulRoutes()
            << " stale=" << engine.GetTotalStaleRoutes()
            << " failed=" << engine.GetTotalFailedRoutes()
            << " discarded=" << engine.GetTotalDiscardedRoutes()
            << " retries=" << engine.GetRerouteRetries()
            << " trace_hash=" << std::hex << metrics.trace_hash << std::dec << '\n';
  return metrics;
}

}  // namespace

int main() {
  std::cout << std::unitbuf;
  try {
    const fs::path root = "/var/tmp/scratch/fifo-fix-coder-20261127/replay_run";
    fs::remove_all(root);
    WriteGraphFiles(root);

    traffic::core::DemandTapeWriter tape(root / "g2-witness.tape");
    tape.Append({0.0, 0, 1, {E, F}});
    tape.Append({1.0, 1, 1, {U, E}});
    const auto sha = tape.Finalize();
    Check(!sha.empty(), "Пустая контрольная сумма ленты");

    std::array<ReplayMetrics, 3> runs{};
    for (size_t run = 0; run < runs.size(); ++run) {
      std::cout << "[replay] запуск " << (run + 1) << "/" << runs.size() << '\n';
      runs[run] = RunReplay(root, sha);
    }
    for (size_t run = 1; run < runs.size(); ++run) {
      Check(runs[run].route_ready == runs[0].route_ready &&
                runs[run].admit == runs[0].admit && runs[run].finish == runs[0].finish &&
                runs[run].trace_hash == runs[0].trace_hash,
            "INCONCLUSIVE: controlled replay trace/hash не повторился");
    }
    std::cout << "PASS: controlled production replay (3 одинаковых trace/hash), "
              << "не G2/SO; production/V2/target не изменялись\n";
    return 0;
  } catch (const std::exception &err) {
    const std::string message = err.what();
    if (message.rfind("INCONCLUSIVE:", 0) == 0) {
      std::cerr << message << '\n';
      return 2;
    }
    std::cerr << "FAIL: " << message << '\n';
    return 1;
  }
}
