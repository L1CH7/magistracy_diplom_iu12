#include "core/demand_tape.hpp"
#include "core/traffic_engine.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace traffic::core {

struct StrictPriorityMergeTestAccess {
  static void EnablePriority(TrafficEngine &engine, bool v) {
    engine.EnablePriorityMergeForTest(v);
  }
  static void DisableMpr(TrafficEngine &engine) {
    engine.DisableMprForTest();
  }
  static void DisableStrictCapRelease(TrafficEngine &engine) {
    engine.DisableStrictCapReleaseForTest();
  }
  static uint32_t EdgeOf(const TrafficEngine &engine, uint32_t id) {
    return engine.agent_pool_.current_edge[id];
  }
  static float PosOf(const TrafficEngine &engine, uint32_t id) {
    return engine.agent_pool_.pos_meters[id];
  }
  static data_provider::AgentStatus StatusOf(const TrafficEngine &engine, uint32_t id) {
    return engine.agent_pool_.status[id];
  }
  static bool WaitingAdmissionOf(const TrafficEngine &engine, uint32_t id) {
    return id < engine.waiting_admission_.size() && engine.waiting_admission_[id] != 0;
  }
  static bool WaitingRouteOf(const TrafficEngine &engine, uint32_t id) {
    return engine.agent_pool_.is_waiting_route[id] != 0;
  }
  static uint32_t VolumeOf(const TrafficEngine &engine, traffic::EdgeID e) {
    return engine.live_edge_volumes_[e];
  }
};

} // namespace traffic::core

using namespace traffic;
using namespace traffic::core;

namespace {

void Check(bool cond, const std::string &msg) {
  if (!cond) throw std::runtime_error("CHECK FAILED: " + msg);
}

std::filesystem::path MakeExclusiveTempDir(const std::string &prefix) {
  const std::filesystem::path base = "/var/tmp/scratch";
  std::filesystem::create_directories(base);
  for (int i = 0; i < 1000; ++i) {
    const auto p = base / (prefix + "_" + std::to_string(i));
    if (std::filesystem::create_directory(p)) return p;
  }
  throw std::runtime_error("failed to create exclusive temp dir in /var/tmp/scratch");
}

void PrepareMergeGraphDir(const std::filesystem::path &dir, uint32_t p_int, uint32_t p_ext) {
  // Рёберный CSR: 4 ребра (e0, e1 -> e2 -> e3), 3 допустимых перехода
  std::vector<uint32_t> offsets = {0, 1, 2, 3, 3};
  std::vector<uint32_t> targets = {2, 2, 3};
  std::vector<traffic::EdgeWeight> weights = {1, 1, 1};
  const uint32_t n = 4; // edges
  const uint32_t m = 3; // transitions
  std::vector<ExtendedAttributes> attrs(n);
  for (auto &a : attrs) {
    a.length_m = 10.0f;
    a.t_free_base = 1.0f;
    a.speed_kmh = 36.0f;
    a.lanes = 1;
    a.oneway = 1;
    a.visual_capacity = 1;
    a.jam_capacity = 1;
  }

  {
    std::ofstream f(dir / "csr.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(offsets.data()), static_cast<std::streamsize>(offsets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(targets.data()), static_cast<std::streamsize>(targets.size() * sizeof(uint32_t)));
    f.write(reinterpret_cast<const char *>(weights.data()), static_cast<std::streamsize>(weights.size() * sizeof(traffic::EdgeWeight)));
  }
  {
    std::ofstream f(dir / "attributes.bin", std::ios::binary | std::ios::trunc);
    const uint32_t hdr[2] = {n, m};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(attrs.data()), static_cast<std::streamsize>(attrs.size() * sizeof(ExtendedAttributes)));
  }
  {
    std::ofstream f(dir / "geometry_flat.bin", std::ios::binary | std::ios::trunc);
    using Point = traffic::common::Point2D;
    std::vector<uint32_t> ends(n + 1);
    std::vector<Point> pts(2 * n);
    std::vector<float> lens(2 * n);
    for (uint32_t e = 0; e < n; ++e) {
      ends[e] = 2 * e;
      pts[2 * e] = Point{49.0f + 0.001f * e, 55.0f};
      pts[2 * e + 1] = Point{49.0f + 0.001f * e, 55.0002f};
      lens[2 * e] = 0.0f;
      lens[2 * e + 1] = 10.0f;
    }
    ends[n] = 2 * n;
    const uint32_t hdr[2] = {n, 2 * n};
    f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
    f.write(reinterpret_cast<const char *>(ends.data()), static_cast<std::streamsize>(ends.size() * sizeof(uint32_t)));
    const uint32_t pad = 0;
    f.write(reinterpret_cast<const char *>(&pad), sizeof(pad));
    f.write(reinterpret_cast<const char *>(pts.data()), static_cast<std::streamsize>(pts.size() * sizeof(Point)));
    f.write(reinterpret_cast<const char *>(lens.data()), static_cast<std::streamsize>(lens.size() * sizeof(float)));
  }
  {
    std::ofstream yaml(dir / "scenario.yaml", std::ios::trunc);
    yaml << "virtual_layer:\n"
         << "  mode: strict_cap\n"
         << "  cap_hold_edge: 2\n"
         << "  cap_hold_capacity: 1\n"
         << "simulation:\n"
         << "  dt_sec: 0.5\n"
         << "  deadlock_mitigation:\n"
         << "    enabled: false\n";
  }
  {
    DemandTapeWriter w(dir / "demand.tape", 2);
    // 1) Только ID0 на t=0.0: e1 -> e2 (финиш на e2)
    w.Append({0.0, 0, 1, {1, 2}, 1000, 10});
    // 2) ID1 (внутренняя голова e0 -> e2) и ID2 (внешняя e2 -> e3) на t=1.0
    w.Append({1.0, 1, 1, {0, 2}, p_int, 20});
    w.Append({1.0, 2, 1, {2, 3}, p_ext, 30});
    w.Finalize();
  }
}

void RunCase(uint32_t p_int, uint32_t p_ext, uint32_t expected_winner_id) {
  const auto dir = MakeExclusiveTempDir("sol_3221_strict");
  PrepareMergeGraphDir(dir, p_int, p_ext);

  TrafficEngine engine;
  auto cfg = engine.GetStrictSoConfig();
  cfg.enabled = true;
  cfg.buffer_mode = decltype(cfg.buffer_mode)::kCap;
  engine.ConfigureStrictSo(cfg);
  const auto init = engine.Init(dir.string(), dir / "scenario.yaml");
  if (!init) throw std::runtime_error(init.error());
  engine.LoadDemandTapeForReplay(dir / "demand.tape");
  StrictPriorityMergeTestAccess::EnablePriority(engine, true);
  StrictPriorityMergeTestAccess::DisableMpr(engine);
  StrictPriorityMergeTestAccess::DisableStrictCapRelease(engine);
  engine.SpawnAgents(3, 1);

  // Шаг 1: только ID0, штатно получить маршрут и допуск на e1 через ограниченные Step(0)
  for (int i = 0; i < 20; ++i) {
    engine.Step(0.0f);
    if (StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 1 &&
        StrictPriorityMergeTestAccess::StatusOf(engine, 0) != data_provider::AgentStatus::INACTIVE) {
      break;
    }
  }
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 1 &&
        StrictPriorityMergeTestAccess::StatusOf(engine, 0) != data_provider::AgentStatus::INACTIVE,
        "ID0 must be admitted on e1");

  // Шаг 2: положительный шаг до e2 и проверка физического ID0 на e2, x=0, объём=1
  engine.Step(1.0f);
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 0) == 2, "ID0 must be on e2");
  Check(StrictPriorityMergeTestAccess::PosOf(engine, 0) == 0.0f, "ID0 must be at x=0 on e2");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 1, "e2 volume must be 1");

  // Шаг 3: при t=1.0 через Step(0) принять ответы ID1 и ID2
  for (int i = 0; i < 20; ++i) {
    engine.Step(0.0f);
    if (StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 0 &&
        StrictPriorityMergeTestAccess::StatusOf(engine, 1) != data_provider::AgentStatus::INACTIVE &&
        StrictPriorityMergeTestAccess::WaitingAdmissionOf(engine, 2) &&
        !StrictPriorityMergeTestAccess::WaitingRouteOf(engine, 2)) {
      break;
    }
  }
  Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 0 &&
        StrictPriorityMergeTestAccess::PosOf(engine, 1) == 0.0f &&
        StrictPriorityMergeTestAccess::StatusOf(engine, 1) != data_provider::AgentStatus::INACTIVE,
        "ID1 must be physically on e0 at x=0");
  Check(StrictPriorityMergeTestAccess::WaitingAdmissionOf(engine, 2) &&
        !StrictPriorityMergeTestAccess::WaitingRouteOf(engine, 2) &&
        StrictPriorityMergeTestAccess::StatusOf(engine, 2) == data_provider::AgentStatus::INACTIVE,
        "ID2 must be route-ready and waiting admission on full e2");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 1, "e2 must still be full");

  // Шаг 4: один положительный проверяемый шаг ровно с финишем ID0 на e2
  const uint64_t completed_before = engine.GetTotalCompletedRoutes();
  engine.Step(1.0f);
  Check(engine.GetTotalCompletedRoutes() == completed_before + 1,
        "ID0 must physically finish on e2");
  Check(StrictPriorityMergeTestAccess::StatusOf(engine, 0) == data_provider::AgentStatus::INACTIVE,
        "ID0 must become INACTIVE after finishing on e2");
  Check(StrictPriorityMergeTestAccess::VolumeOf(engine, 2) == 1,
        "e2 volume must be 1 after arbitration");

  if (expected_winner_id == 2) {
    Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 2) == 2 &&
          StrictPriorityMergeTestAccess::StatusOf(engine, 2) != data_provider::AgentStatus::INACTIVE,
          "external high-P ID2 must win e2");
    Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 0,
          "internal low-P ID1 must stay on e0");
  } else {
    Check(StrictPriorityMergeTestAccess::EdgeOf(engine, 1) == 2,
          "internal high-P ID1 must win e2");
    Check(StrictPriorityMergeTestAccess::StatusOf(engine, 2) == data_provider::AgentStatus::INACTIVE &&
          StrictPriorityMergeTestAccess::WaitingAdmissionOf(engine, 2),
          "external low-P ID2 must stay waiting admission");
  }
}

} // namespace

int main() {
  RunCase(/*p_int=*/1, /*p_ext=*/100, /*expected_winner_id=*/2);
  RunCase(/*p_int=*/100, /*p_ext=*/1, /*expected_winner_id=*/1);
  std::cout << "SOL_3221_ARBITRATION_TESTS_PASSED\n";
  return 0;
}
