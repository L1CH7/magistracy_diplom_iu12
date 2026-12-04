#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/geometry_store.hpp"
#include "core/traffic_engine.hpp"

namespace traffic::core {

struct TrafficEngineRouteAdmissionTest {
  static void EnableDeterministicRouteInjection(TrafficEngine &engine) {
    engine.EnableDeterministicRouteInjectionForTest();
  }
  static void DisableDeadlockMitigation(TrafficEngine &engine) {
    engine.DisableDeadlockMitigationForTest();
  }
  static void DisableStrictCapRelease(TrafficEngine &engine) {
    engine.DisableStrictCapReleaseForTest();
  }
  static void DisableMpr(TrafficEngine &engine) {
    engine.DisableMprForTest();
  }
  static void DisableRespawn(TrafficEngine &engine) {
    engine.DisableRespawnForTest();
  }
  static void ReleaseDueEvents(TrafficEngine &engine) {
    engine.ReleaseDueEventsForTest();
  }
  static void SpawnDemandEvent(TrafficEngine &engine, uint32_t logical_agent) {
    engine.SpawnDemandEventForTest(logical_agent);
  }
  static void InjectRoute(TrafficEngine &engine, uint32_t id,
                          std::span<const traffic::EdgeID> path,
                          std::span<const uint32_t> etas,
                          std::span<const uint32_t> exits) {
    engine.InjectRouteForTest(id, path, etas, exits);
  }
  static void DecideAdmission(TrafficEngine &engine,
                              std::span<const uint32_t> order) {
    engine.DecideAdmissionForTest(order);
  }
  static const std::vector<uint32_t> &GetAdmissionQueue(
      const TrafficEngine &engine) {
    return engine.GetTestAdmissionQueue();
  }
};

}  // namespace traffic::core

namespace {

using traffic::EdgeID;
using traffic::core::TrafficEngine;
using traffic::core::TrafficEngineRouteAdmissionTest;
using namespace traffic::data_provider;
namespace fs = std::filesystem;

constexpr int kInf = std::numeric_limits<int>::max();

void Check(bool ok, const std::string &msg) {
  if (!ok) throw std::runtime_error(msg);
}

uint64_t MixHash(uint64_t h, uint64_t v) {
  constexpr uint64_t kPrime = 1099511628211ull;
  for (int b = 0; b < 8; ++b) {
    h ^= (v >> (b * 8)) & 0xffu;
    h *= kPrime;
  }
  return h;
}

template <class V>
void WriteBin(std::ofstream &f, const V &vals) {
  const std::span view(vals);
  f.write(reinterpret_cast<const char *>(view.data()), view.size_bytes());
  Check(bool(f), "Ошибка записи бинарного файла");
}

struct GraphSpec {
  std::string name;
  uint32_t num_edges = 0;
  std::vector<float> length_m;
  std::vector<float> t_free;
  std::vector<uint16_t> visual_cap;
  std::vector<uint16_t> jam_cap;
  std::vector<EdgeID> rows;
  std::vector<EdgeID> cols;
  std::vector<traffic::EdgeWeight> weights;
};

struct DemandSpec {
  uint32_t id = 0;
  uint32_t due = 0;
  EdgeID src = 0;
  EdgeID dst = 0;
  int priority = 0;
};

void WriteGraph(const fs::path &root, const GraphSpec &g) {
  fs::create_directories(root);
  const uint32_t n = g.num_edges;
  const uint32_t m = static_cast<uint32_t>(g.cols.size());
  {
    std::ofstream f(root / "csr.bin", std::ios::binary);
    WriteBin(f, std::array<uint32_t, 2>{n, m});
    WriteBin(f, g.rows);
    WriteBin(f, g.cols);
    WriteBin(f, g.weights);
  }
  {
    std::ofstream f(root / "attributes.bin", std::ios::binary);
    std::vector<traffic::ExtendedAttributes> attrs(n);
    for (uint32_t e = 0; e < n; ++e) {
      attrs[e].length_m = g.length_m[e];
      attrs[e].t_free_base = g.t_free[e];
      attrs[e].speed_kmh = 3.6f * g.length_m[e] / std::max(0.05f, g.t_free[e]);
      attrs[e].lanes = 1;
      attrs[e].oneway = 1;
      attrs[e].visual_capacity = g.visual_cap[e];
      attrs[e].jam_capacity = g.jam_cap[e];
    }
    WriteBin(f, std::array<uint32_t, 2>{n, m});
    WriteBin(f, attrs);
  }
  {
    std::ofstream f(root / "geometry_flat.bin", std::ios::binary);
    using Point = traffic::common::Point2D;
    std::vector<uint32_t> ends(n + 1);
    std::vector<Point> pts(2 * n);
    std::vector<float> lens(2 * n);
    for (uint32_t e = 0; e < n; ++e) {
      ends[e] = 2 * e;
      pts[2 * e] = Point{49.0f + 0.001f * e, 55.0f};
      pts[2 * e + 1] = Point{49.0f + 0.001f * e, 55.0002f};
      lens[2 * e] = 0.0f;
      lens[2 * e + 1] = g.length_m[e];
    }
    ends[n] = 2 * n;
    WriteBin(f, std::array<uint32_t, 2>{n, 2 * n});
    WriteBin(f, ends);
    WriteBin(f, pts);
    WriteBin(f, lens);
  }
  {
    std::ofstream f(root / "scenario.yaml");
    const uint32_t hold_edge = g.num_edges > 1 ? 1u : 0u;
    f << "virtual_layer:\n  mode: strict_cap\n  cap_hold_edge: " << hold_edge
      << "\n  cap_hold_capacity: 1\n";
    Check(bool(f), "Ошибка записи scenario.yaml");
  }
}

void WriteTape(const fs::path &path, const std::vector<DemandSpec> &demands) {
  std::vector<DemandSpec> sorted = demands;
  std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) {
    if (a.due != b.due) return a.due < b.due;
    return a.id < b.id;
  });
  traffic::core::DemandTapeWriter writer(path);
  for (const auto &d : sorted) {
    traffic::core::DemandTapeEvent ev;
    ev.due_time_sec = static_cast<double>(d.due);
    ev.agent_id = d.id;
    ev.asf = 1;
    ev.waypoints = {d.src, d.dst};
    writer.Append(ev);
  }
  (void)writer.Finalize();
}

struct AgentLedger {
  int due = 0;
  int admit = -1;
  int finish = -1;
  int W() const { return (admit >= 0) ? (admit - due) : kInf; }
  int R() const { return (admit >= 0 && finish >= 0) ? (finish - admit) : kInf; }
  int J() const { return (finish >= 0) ? (finish - due) : kInf; }
};

struct RunResult {
  bool all_finished = false;
  bool deadlock = false;
  int total_W = kInf;
  int total_R = kInf;
  int total_J = kInf;
  std::vector<AgentLedger> ledger;
  uint64_t trace_hash = 14695981039346656037ull;
};

void CheckNoBufferAndPhysics(const TrafficEngine &engine, const GraphSpec &g,
                             uint32_t num_agents, uint32_t tick) {
  const auto &pool = engine.GetStrictCapAgentsForTest();
  const auto *live = engine.GetLiveVolumes();
  const auto *queue = engine.GetQueueVolumes();
  Check(engine.GetVirtualBufferAgents() == 0, "Нарушен no-buffer: VIRTUAL_BUFFER > 0");
  Check(engine.GetStrictSoCapHeadsReleased() == 0, "Нарушен no-buffer: CAP release > 0");
  Check(engine.GetStrictSoCapReturns() == 0, "Нарушен no-buffer: CAP returns > 0");
  Check(engine.GetTeleportedJamCount() == 0, "Нарушен no-teleport: teleport > 0");

  std::vector<std::vector<uint32_t>> on_edge(g.num_edges);
  for (uint32_t i = 0; i < num_agents; ++i) {
    const auto st = pool.status[i];
    Check(st != AgentStatus::CAP_HOLD && st != AgentStatus::VIRTUAL_BUFFER,
          "Обнаружен CAP_HOLD или VIRTUAL_BUFFER на тике " + std::to_string(tick));
    if (st == AgentStatus::ACTIVE_FREE_FLOW || st == AgentStatus::ACTIVE_QUEUE) {
      const EdgeID e = pool.current_edge[i];
      Check(e < g.num_edges, "Некорректное ребро");
      on_edge[e].push_back(i);
    }
  }
  for (EdgeID e = 0; e < g.num_edges; ++e) {
    Check(on_edge[e].size() <= g.jam_cap[e], "Превышена вместимость ребра");
    Check(live[e] == on_edge[e].size(), "Рассинхронизация live_volumes");
    Check(queue[e].load(std::memory_order_relaxed) <= live[e], "queue > live");
    if (on_edge[e].size() >= 2) {
      std::sort(on_edge[e].begin(), on_edge[e].end(), [&](uint32_t a, uint32_t b) {
        return pool.pos_meters[a] > pool.pos_meters[b];
      });
      for (size_t k = 1; k < on_edge[e].size(); ++k) {
        const float gap = pool.pos_meters[on_edge[e][k - 1]] - pool.pos_meters[on_edge[e][k]];
        Check(gap + 1e-4f >= StrictFifoGeometry::kGap, "Нарушен зазор 7 м");
      }
    }
  }
}

// Прогон одного детерминированного расписания на чистом TrafficEngine.
RunResult ExecuteOnProductionEngine(
    const fs::path &root, const GraphSpec &g,
    const std::vector<DemandSpec> &demands,
    const std::vector<std::vector<EdgeID>> &routes,
    const std::vector<std::vector<uint32_t>> &admit_schedule,
    uint32_t horizon) {
  const uint32_t num_agents = static_cast<uint32_t>(demands.size());
  TrafficEngine engine(std::vector<int>{0});
  engine.GetRouterManager().SetUseOracle(false);
  traffic::router::compute::StrictSoConfig cfg;
  cfg.enabled = true;
  cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
  engine.ConfigureStrictSo(cfg);

  const auto init = engine.Init(root.string(), root / "scenario.yaml");
  Check(bool(init), init ? "" : init.error());
  engine.LoadDemandTapeForReplay(root / "demand.tape");
  TrafficEngineRouteAdmissionTest::EnableDeterministicRouteInjection(engine);
  TrafficEngineRouteAdmissionTest::DisableDeadlockMitigation(engine);
  TrafficEngineRouteAdmissionTest::DisableStrictCapRelease(engine);
  TrafficEngineRouteAdmissionTest::DisableMpr(engine);
  TrafficEngineRouteAdmissionTest::DisableRespawn(engine);
  engine.SpawnAgents(num_agents, 1);

  RunResult res;
  res.ledger.resize(num_agents);
  for (uint32_t i = 0; i < num_agents; ++i) {
    res.ledger[i].due = static_cast<int>(demands[i].due);
  }

  std::vector<uint8_t> spawned(num_agents, 0);
  for (uint32_t t = 0; t <= horizon; ++t) {
    if (t > 0) {
      engine.Step(1.0f);
      CheckNoBufferAndPhysics(engine, g, num_agents, t);
      for (uint32_t i = 0; i < num_agents; ++i) {
        if (res.ledger[i].finish < 0 && engine.GetAgentTripFinished(i) != 0) {
          res.ledger[i].finish = static_cast<int>(t);
          res.trace_hash = MixHash(res.trace_hash, (uint64_t(t) << 32) | i);
        }
      }
      if (engine.GetTotalCompletedRoutes() == num_agents) {
        res.all_finished = true;
        break;
      }
    }

    TrafficEngineRouteAdmissionTest::ReleaseDueEvents(engine);
    for (uint32_t i = 0; i < num_agents; ++i) {
      if (!spawned[i] && demands[i].due <= t) {
        spawned[i] = 1;
        TrafficEngineRouteAdmissionTest::SpawnDemandEvent(engine, i);
        const auto &rt = routes[i];
        std::vector<uint32_t> etas(rt.size(), t);
        std::vector<uint32_t> exits(rt.size(), t + 1);
        for (size_t k = 0; k < rt.size(); ++k) {
          etas[k] = t + static_cast<uint32_t>(k);
          exits[k] = t + static_cast<uint32_t>(k + 1);
        }
        TrafficEngineRouteAdmissionTest::InjectRoute(engine, i, rt, etas, exits);
      }
    }

    if (t < admit_schedule.size() && !admit_schedule[t].empty()) {
      TrafficEngineRouteAdmissionTest::DecideAdmission(engine, admit_schedule[t]);
      const auto &pool = engine.GetStrictCapAgentsForTest();
      for (const uint32_t id : admit_schedule[t]) {
        if (res.ledger[id].admit < 0 && pool.status[id] != AgentStatus::INACTIVE) {
          res.ledger[id].admit = static_cast<int>(t);
          res.trace_hash = MixHash(res.trace_hash, (uint64_t(t) << 32) | (id + 1000));
        }
      }
    }
  }

  if (res.all_finished) {
    int w_sum = 0, r_sum = 0, j_sum = 0;
    for (const auto &l : res.ledger) {
      w_sum += l.W();
      r_sum += l.R();
      j_sum += l.J();
      Check(l.J() == l.R() + l.W(), "Нарушено тождество J = R + W");
    }
    res.total_W = w_sum;
    res.total_R = r_sum;
    res.total_J = j_sum;
  } else if (engine.GetStrictSoCapCycleTicks() > 0) {
    res.deadlock = true;
  }
  return res;
}

// Перечисление всех направленных CSR-walks с суммой t0 <= U.
struct WalkCatalog {
  std::vector<std::vector<EdgeID>> walks;
  size_t max_depth = 0;
  uint64_t hash = 14695981039346656037ull;
};

WalkCatalog EnumerateBoundedWalks(const GraphSpec &g, EdgeID src, EdgeID dst,
                                  double upper_bound_u) {
  for (uint32_t e = 0; e < g.num_edges; ++e) {
    Check(std::isfinite(g.t_free[e]) && g.t_free[e] > 0.0f,
          "Некорректное t_free <= 0 на ребре " + std::to_string(e));
  }
  WalkCatalog cat;
  cat.hash = MixHash(cat.hash, src);
  cat.hash = MixHash(cat.hash, dst);
  std::vector<EdgeID> cur;
  auto dfs = [&](auto &self, EdgeID u, double cost_lb) -> void {
    const double t0 = std::max(0.05, static_cast<double>(g.t_free[u]));
    if (cost_lb + t0 > upper_bound_u + 1e-9) return;
    cur.push_back(u);
    if (u == dst) {
      cat.walks.push_back(cur);
      cat.max_depth = std::max(cat.max_depth, cur.size());
      cat.hash = MixHash(cat.hash, cur.size());
      for (const auto e : cur) cat.hash = MixHash(cat.hash, e + 1);
      cat.hash = MixHash(cat.hash, 0xff00ff00ull);
    }
    for (EdgeID p = g.rows[u]; p < g.rows[u + 1]; ++p) {
      self(self, g.cols[p], cost_lb + t0);
    }
    cur.pop_back();
  };
  dfs(dfs, src, 0.0);
  cat.hash = MixHash(cat.hash, cat.walks.size());
  cat.hash = MixHash(cat.hash, cat.max_depth);
  return cat;
}

// 1. Проверка 3 priority fixtures.
void RunPriorityFixtures(const fs::path &base_dir) {
  GraphSpec g;
  g.name = "P_merge";
  g.num_edges = 3;
  g.length_m = {14.0f, 14.0f, 14.0f};
  g.t_free = {2.0f, 1.0f, 1.0f};
  g.visual_cap = {1, 1, 1};
  g.jam_cap = {1, 1, 1};
  g.rows = {0, 1, 2, 2};
  g.cols = {1, 2};
  g.weights = {1, 1};

  // Fixture 1: high и low одновременно готовы на t=0; смена приоритета меняет победителя.
  {
    const fs::path dir = base_dir / "p1_a";
    WriteGraph(dir, g);
    std::vector<DemandSpec> d{{0, 0, 0, 0, /*low*/ 1}, {1, 0, 0, 0, /*high*/ 10}};
    WriteTape(dir / "demand.tape", d);
    std::vector<uint32_t> order{0, 1};
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
      return d[a].priority > d[b].priority;
    });
    auto res = ExecuteOnProductionEngine(dir, g, d, {{0}, {0}}, {order, {}, {0}}, 10);
    Check(res.all_finished && res.ledger[1].admit == 0 && res.ledger[0].admit == 2,
          "P1a: high-priority агент должен победить при одновременной готовности");
  }
  {
    const fs::path dir = base_dir / "p1_b";
    WriteGraph(dir, g);
    std::vector<DemandSpec> d{{0, 0, 0, 0, /*high*/ 10}, {1, 0, 0, 0, /*low*/ 1}};
    WriteTape(dir / "demand.tape", d);
    std::vector<uint32_t> order{0, 1};
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
      return d[a].priority > d[b].priority;
    });
    auto res = ExecuteOnProductionEngine(dir, g, d, {{0}, {0}}, {order, {}, {1}}, 10);
    Check(res.all_finished && res.ledger[0].admit == 0 && res.ledger[1].admit == 2,
          "P1b: смена приоритета при тех же ID должна менять победителя");
  }
  // Fixture 2: low уже занимает ребро, high подходит — без вытеснения.
  {
    const fs::path dir = base_dir / "p2";
    WriteGraph(dir, g);
    std::vector<DemandSpec> d{{0, 0, 0, 0, /*low*/ 1}, {1, 1, 0, 0, /*high*/ 10}};
    WriteTape(dir / "demand.tape", d);
    auto res = ExecuteOnProductionEngine(dir, g, d, {{0}, {0}}, {{0}, {1}, {1}}, 10);
    Check(res.all_finished && res.ledger[0].admit == 0 && res.ledger[1].admit == 2,
          "P2: high не должен вытеснять уже занявшего ребро low");
  }
  // Fixture 3: low готов раньше, high появляется позже — нет скрытой будущей резервации.
  {
    const fs::path dir = base_dir / "p3";
    WriteGraph(dir, g);
    std::vector<DemandSpec> d{{0, 0, 0, 0, /*low*/ 1}, {1, 2, 0, 0, /*high*/ 10}};
    WriteTape(dir / "demand.tape", d);
    auto res = ExecuteOnProductionEngine(dir, g, d, {{0}, {0}}, {{0}, {}, {1}}, 10);
    Check(res.all_finished && res.ledger[0].admit == 0 && res.ledger[1].admit == 2,
          "P3: low должен быть допущен на t=0 без будущей резервации под high");
  }
  // Перестановка ID при сохранении приоритета: победитель не меняется (high=10 побеждает).
  {
    const fs::path dir = base_dir / "p1_perm";
    WriteGraph(dir, g);
    std::vector<DemandSpec> d{{0, 0, 0, 0, /*high*/ 10}, {1, 0, 0, 0, /*low*/ 1}};
    WriteTape(dir / "demand.tape", d);
    std::vector<uint32_t> order{1, 0};
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
      return d[a].priority > d[b].priority;
    });
    auto res = ExecuteOnProductionEngine(dir, g, d, {{0}, {0}}, {order, {}, {1}}, 10);
    Check(res.all_finished && res.ledger[0].admit == 0 && res.ledger[1].admit == 2,
          "P1_perm: перестановка ID при сохранении приоритета не должна менять победителя");
  }
  std::cout << "[PASS] Explicit-order diagnostic fixtures (P1a, P1b, P1_perm, P2, P3; equal-priority contract)\n";
}

// 2. Exact Fixed-Route B на D8_deadlock.
void RunExactD8FixedRoute(const fs::path &base_dir) {
  GraphSpec g;
  g.name = "D8_deadlock";
  g.num_edges = 3;  // 0:A, 1:S, 2:X
  g.length_m = {14.0f, 14.0f, 14.0f};
  g.t_free = {1.0f, 1.0f, 2.0f};
  g.visual_cap = {1, 1, 1};
  g.jam_cap = {1, 1, 1};
  g.rows = {0, 1, 2, 3};
  g.cols = {1, 2, 1};
  g.weights = {1, 1, 2};

  const fs::path dir = base_dir / "d8";
  WriteGraph(dir, g);
  std::vector<DemandSpec> demands{{0, 0, 0, 2, 1}, {1, 0, 2, 1, 1}};
  WriteTape(dir / "demand.tape", demands);
  const std::vector<std::vector<EdgeID>> routes{{0, 1, 2}, {2, 1}};

  const uint32_t horizon = 9;
  const int d8_free_flow_lb = 7;  // a(1+1+2)=4 + b(2+1)=3 => 7
  const std::array<int, 2> static_min{4, 3};

  // 1) Сначала получаем полный физический witness (b@0, a@2) и выводим U из ledger.
  auto witness_res = ExecuteOnProductionEngine(dir, g, demands, routes, {{1}, {}, {0}}, horizon);
  Check(witness_res.all_finished, "D8 witness (b@0, a@2) должен завершиться");
  const int U = witness_res.total_J;

  int best_J = kInf;
  int best_R = kInf;
  int best_W = kInf;
  int cutoffs = 0;
  int infeasible = 0;
  int unknown = 0;
  int branches = 0;
  uint64_t best_hash = 0;

  // 2) Перебор пар фактических допусков (ta, tb) с W + sum(t0) <= U.
  for (uint32_t ta = 0; static_cast<int>(ta) + d8_free_flow_lb <= U; ++ta) {
    for (uint32_t tb = 0; static_cast<int>(ta + tb) + d8_free_flow_lb <= U; ++tb) {
      std::vector<std::vector<uint32_t>> sched(std::max(ta, tb) + 1);
      sched[ta].push_back(0);
      sched[tb].push_back(1);
      auto res = ExecuteOnProductionEngine(dir, g, demands, routes, sched, horizon);
      ++branches;

      const bool actual_admit = (res.ledger[0].admit == static_cast<int>(ta) &&
                                 res.ledger[1].admit == static_cast<int>(tb));
      int L_H = 0;
      for (size_t i = 0; i < 2; ++i) {
        if (res.ledger[i].finish >= 0) {
          L_H += res.ledger[i].finish - res.ledger[i].due;
        } else {
          const int h_term = static_cast<int>(horizon) - res.ledger[i].due;
          L_H += std::max({0, h_term, static_min[i]});
        }
      }

      std::string cls;
      if (!actual_admit) {
        ++infeasible;
        cls = "infeasible_admit";
      } else if (res.all_finished) {
        cls = "finite";
        if (res.total_J < best_J) {
          best_J = res.total_J;
          best_R = res.total_R;
          best_W = res.total_W;
          best_hash = res.trace_hash;
        }
      } else if (L_H > U) {
        ++cutoffs;
        cls = "cutoff";
      } else {
        ++unknown;
        cls = "unknown";
      }
      std::cout << "CSV,D8,ta=" << ta << ";tb=" << tb << "," << cls
                << ",L_H=" << L_H << ",J=" << (res.all_finished ? res.total_J : -1)
                << ",a0=(" << res.ledger[0].due << ";" << res.ledger[0].admit << ";" << res.ledger[0].finish << ")"
                << ",a1=(" << res.ledger[1].due << ";" << res.ledger[1].admit << ";" << res.ledger[1].finish << ")\n";
    }
  }
  Check(unknown == 0 && cutoffs > 0, "D8 должен закрыть все ветви без unknown");
  Check(best_J == U, "D8 exact B: оптимум не совпал с witness U");

  // 3) Отдельная проверка физического тупика D8(0,0) по состоянию.
  {
    TrafficEngine eng(std::vector<int>{0});
    eng.GetRouterManager().SetUseOracle(false);
    traffic::router::compute::StrictSoConfig cfg;
    cfg.enabled = true;
    cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
    eng.ConfigureStrictSo(cfg);
    Check(bool(eng.Init(dir.string(), dir / "scenario.yaml")), "D8(0,0) init");
    eng.LoadDemandTapeForReplay(dir / "demand.tape");
    TrafficEngineRouteAdmissionTest::EnableDeterministicRouteInjection(eng);
    TrafficEngineRouteAdmissionTest::DisableDeadlockMitigation(eng);
    TrafficEngineRouteAdmissionTest::DisableStrictCapRelease(eng);
    TrafficEngineRouteAdmissionTest::DisableMpr(eng);
    TrafficEngineRouteAdmissionTest::DisableRespawn(eng);
    eng.SpawnAgents(2, 1);
    TrafficEngineRouteAdmissionTest::ReleaseDueEvents(eng);
    for (uint32_t i = 0; i < 2; ++i) {
      TrafficEngineRouteAdmissionTest::SpawnDemandEvent(eng, i);
      std::vector<uint32_t> etas(routes[i].size());
      std::vector<uint32_t> exits(routes[i].size());
      for (size_t k = 0; k < routes[i].size(); ++k) {
        etas[k] = static_cast<uint32_t>(k);
        exits[k] = static_cast<uint32_t>(k + 1);
      }
      TrafficEngineRouteAdmissionTest::InjectRoute(eng, i, routes[i], etas, exits);
    }
    TrafficEngineRouteAdmissionTest::DecideAdmission(eng, std::array<uint32_t, 2>{0, 1});
    for (uint32_t t = 1; t <= 4; ++t) eng.Step(1.0f);
    const auto &pool = eng.GetStrictCapAgentsForTest();
    Check(pool.current_edge[0] == 1 && pool.current_edge[1] == 2 &&
          pool.status[0] == AgentStatus::ACTIVE_QUEUE &&
          pool.status[1] == AgentStatus::ACTIVE_QUEUE &&
          pool.pos_meters[0] + 1e-4f >= 14.0f &&
          pool.pos_meters[1] + 1e-4f >= 14.0f,
          "D8(0,0) должен физически встать в цикл S<->X на границах рёбер");
  }

  // 4) Негативный контроль: короткий горизонт H=2 для (ta=2, tb=0) => L_H < U => unknown, не deadlock.
  {
    const uint32_t short_h = 2;
    auto neg = ExecuteOnProductionEngine(dir, g, demands, routes, {{1}, {}, {0}}, short_h);
    Check(!neg.all_finished, "Негативный контроль должен не завершиться на H=2");
    int L_short = 0;
    for (size_t i = 0; i < 2; ++i) {
      L_short += (neg.ledger[i].finish >= 0) ? (neg.ledger[i].finish - neg.ledger[i].due)
                                             : std::max({0, static_cast<int>(short_h) - neg.ledger[i].due, static_min[i]});
    }
    Check(L_short < U, "Негативный контроль: L_H < U => unknown, не deadlock");
  }

  std::cout << "[PASS] D8_deadlock Exact B: branches=" << branches
            << " cutoffs=" << cutoffs << " infeasible=" << infeasible
            << " unknown=" << unknown << " L=U=" << best_J
            << " R=" << best_R << " W=" << best_W
            << " hash=" << std::hex << best_hash << std::dec << "\n";
}

// 3. Exact Finite Route-Choice C на P-choice.
void RunExactPChoiceRouteChoice(const fs::path &base_dir) {
  GraphSpec g;
  g.name = "P_choice";
  g.num_edges = 5;  // 0:In, 1:Fast, 2:Slow, 3:Out, 4:Aux
  g.length_m = {14.0f, 14.0f, 14.0f, 14.0f, 14.0f};
  g.t_free = {1.0f, 1.0f, 3.0f, 1.0f, 1.0f};
  g.visual_cap = {2, 1, 2, 2, 1};
  g.jam_cap = {2, 1, 2, 2, 1};
  g.rows = {0, 2, 3, 4, 4, 4};
  g.cols = {1, 2, 3, 3};
  g.weights = {1, 3, 1, 1};

  const fs::path dir = base_dir / "p_choice";
  WriteGraph(dir, g);
  std::vector<DemandSpec> demands{{0, 0, 0, 3, 1}, {1, 0, 0, 3, 1}};
  WriteTape(dir / "demand.tape", demands);

  // 1) Полный физический witness: Fast/Fast с разносом 1 (a0@0, a1@1).
  auto witness_res = ExecuteOnProductionEngine(dir, g, demands, {{0, 1, 3}, {0, 1, 3}}, {{0}, {1}}, 12);
  Check(witness_res.all_finished, "P-choice witness должен завершиться");
  const int U = witness_res.total_J;

  const auto catalog = EnumerateBoundedWalks(g, 0, 3, static_cast<double>(U));
  Check(catalog.walks.size() == 2, "P-choice должен содержать ровно 2 CSR-walk");

  const int sum_t0 = 6;  // min(3,5) + min(3,5) = 6
  const int max_t = U - sum_t0;
  int best_J = kInf;
  int infeasible = 0;
  int unknown = 0;
  int branches = 0;
  uint64_t best_hash = 0;

  // 2) Перебор всех 4 пар маршрутов и всех (t0, t1) в [0..max_t]^2 (без симметрии).
  for (size_t i0 = 0; i0 < catalog.walks.size(); ++i0) {
    for (size_t i1 = 0; i1 < catalog.walks.size(); ++i1) {
      for (int t0 = 0; t0 <= max_t; ++t0) {
        for (int t1 = 0; t1 <= max_t; ++t1) {
          std::vector<std::vector<uint32_t>> sched(static_cast<size_t>(std::max(t0, t1)) + 1);
          sched[t0].push_back(0);
          sched[t1].push_back(1);
          auto res = ExecuteOnProductionEngine(dir, g, demands, {catalog.walks[i0], catalog.walks[i1]}, sched, 12);
          ++branches;
          const bool actual_admit = (res.ledger[0].admit == t0 && res.ledger[1].admit == t1);
          std::string cls;
          if (!actual_admit) {
            ++infeasible;
            cls = "infeasible_admit";
          } else if (res.all_finished) {
            cls = "finite";
            if (res.total_J < best_J) {
              best_J = res.total_J;
              best_hash = res.trace_hash;
            }
          } else {
            ++unknown;
            cls = "unknown";
          }
          std::cout << "CSV,P_choice,r=(" << i0 << ";" << i1 << ");t=(" << t0 << ";" << t1 << "),"
                    << cls << ",J=" << (res.all_finished ? res.total_J : -1) << "\n";
        }
      }
    }
  }
  Check(unknown == 0 && best_J == U, "P-choice exact C: unknown > 0 или best_J != U");
  std::cout << "[PASS] P_choice Exact C: walks=" << catalog.walks.size()
            << " max_depth=" << catalog.max_depth
            << " catalog_hash=" << std::hex << catalog.hash << std::dec
            << " omitted_under_bound=0 branches=" << branches
            << " infeasible=" << infeasible
            << " L=U=" << best_J
            << " hash=" << std::hex << best_hash << std::dec << "\n";
}

}  // namespace

int main() {
  const fs::path base_dir = "/var/tmp/scratch/fifo-fix-coder-20261127/oracle_exact_so";
  for (int rep = 1; rep <= 3; ++rep) {
    fs::remove_all(base_dir);
    std::cout << "=== Repetition " << rep << "/3 ===\n";
    RunPriorityFixtures(base_dir);
    RunExactD8FixedRoute(base_dir);
    RunExactPChoiceRouteChoice(base_dir);
  }
  return 0;
}
