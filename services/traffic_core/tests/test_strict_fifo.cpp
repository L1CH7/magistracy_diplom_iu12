#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <sched.h>
#include <span>
#include <stdexcept>
#include <vector>

#include "common/geometry_store.hpp"
#include "common/logger.hpp"
#include "core/traffic_engine.hpp"

namespace {
using traffic::EdgeID;
using traffic::core::TrafficEngine;
using namespace traffic::data_provider;
namespace fs = std::filesystem;
constexpr auto kFree = AgentStatus::ACTIVE_FREE_FLOW;
constexpr auto kQueued = AgentStatus::ACTIVE_QUEUE;
constexpr auto kInactive = AgentStatus::INACTIVE;
constexpr float kGap = StrictFifoGeometry::kGap;
static_assert(kGap == 7.0f);
constexpr EdgeID E = 0, U1 = 1, U2 = 2, U3 = 3, F = 4, G = 5, D = 6, H = 7, R = 8, X = 9, Y = 10;
constexpr uint32_t N = 11, M = 10, A = 4, B = 5, C = 1, T = 0, People = 6;
constexpr std::array<uint32_t, 4> EarliestFirst{A, B, C, T};
constexpr std::array<uint32_t, 4> EnterAt{0, 1, 2, 3};
constexpr std::array<float, N> Length{35, 10, 20, 30, 50, 80, 20, 14, 14, 10, 10};
constexpr std::array<uint16_t, N> Duration{1, 1, 2, 3, 5, 8, 2, 2, 2, 1, 1};
constexpr std::array<uint16_t, N> Cap{5, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1};
constexpr std::array<EdgeID, N + 1> Rows{0, 3, 4, 5, 6, 7, 8, 8, 9, 10, 10, 10};
constexpr std::array<EdgeID, M> Cols{F, G, D, E, E, E, X, Y, R, H};
constexpr std::array<traffic::EdgeWeight, M> Weights{5, 8, 2, 1, 1, 1, 1, 1, 2, 2};

void check(bool value, const char *message) {
  if (!value) throw std::runtime_error(message);
}

template<class V> void write(std::ofstream &file, const V &values) {
  const std::span view(values);
  file.write(reinterpret_cast<const char*>(view.data()), view.size_bytes());
  check(bool(file), "Не удалось записать граф");
}

std::array<traffic::ExtendedAttributes, N> attributes() {
  std::array<traffic::ExtendedAttributes, N> attrs{};
  for (EdgeID e = 0; e < N; ++e) {
    attrs[e].length_m = Length[e];
    attrs[e].t_free_base = Duration[e];
    attrs[e].speed_kmh = 3.6f * Length[e] / Duration[e];
    attrs[e].lanes = 1;
    attrs[e].oneway = 1;
    attrs[e].visual_capacity = std::max<uint16_t>(1, Cap[e] - 1);
    attrs[e].jam_capacity = Cap[e];
  }
  return attrs;
}

void files(const fs::path &root, bool multilane = false) {
  fs::create_directories(root);
  {
    std::ofstream file(root / "csr.bin", std::ios::binary);
    write(file, std::array<uint32_t, 2>{N, M});
    write(file, Rows); write(file, Cols); write(file, Weights);
  }
  {
    std::ofstream file(root / "attributes.bin", std::ios::binary);
    auto attrs = attributes();
    if (multilane) attrs[E].lanes = 2;
    write(file, std::array<uint32_t, 2>{N, M});
    write(file, attrs);
  }
  {
    std::ofstream file(root / "geometry_flat.bin", std::ios::binary);
    using Point = traffic::common::Point2D;
    const Point p{49.0f, 55.0f}, q{49.0f, 55.0003f}, r{49.01f, 55.01f}, s{49.0101f, 55.01f};
    constexpr auto ends = [] {
      std::array<uint32_t, N + 1> a{};
      for (EdgeID e = 0; e <= N; ++e) a[e] = 2 * e;
      return a;
    }();
    write(file, std::array<uint32_t, 2>{N, 2 * N});
    write(file, ends);
    const Point f_end{49.0f, 55.0008f}, g_end{49.001f, 55.0003f};
    write(file, std::array<Point, 2 * N>{p, q, Point{48.9999f,55.0f}, p,
          Point{49.0002f,55.0f}, p, Point{49.0f,54.9997f}, p,
          q, f_end, q, g_end, q, Point{48.9997f,55.0003f}, r, s, s, r,
          f_end, Point{49.0f, 55.0009f}, g_end, Point{49.0011f, 55.0003f}});
    std::array<float, 2 * N> lens{};
    for (EdgeID e = 0; e < N; ++e) lens[2 * e + 1] = Length[e];
    write(file, lens);
  }
  std::ofstream scenario(root / "scenario.yaml");
  scenario << "virtual_layer:\n  mode: strict_cap\n  cap_hold_edge: " << H << "\n  cap_hold_capacity: 2\n";
  check(bool(scenario), "Не удалось записать сценарий");
}

void configure(TrafficEngine &engine) {
  engine.GetRouterManager().SetUseOracle(false);
  traffic::router::compute::StrictSoConfig config;
  config.enabled = true;
  config.buffer_mode = decltype(config.buffer_mode)::kCap;
  engine.ConfigureStrictSo(config);
}

void step_test(const fs::path &root, int cpu) {
  files(root);
  traffic::core::DemandTapeWriter tape(root / "strict-fifo.tape");
  tape.Append({0.0, T, 1, {U3, D}});
  tape.Append({0.0, C, 1, {U2, D}});
  tape.Append({0.0, 2, 1, {F, X}});
  tape.Append({0.0, 3, 1, {G, Y}});
  tape.Append({0.0, A, 1, {E, F}});
  tape.Append({0.0, B, 1, {U1, G}});
  const auto sha = tape.Finalize();
  check(!sha.empty(), "Пустая контрольная сумма ленты");
  std::cout << "sha256_ленты=" << sha << '\n';
  TrafficEngine engine(std::vector<int>{cpu});
  configure(engine);
  const auto init = engine.Init(root.string(), root / "scenario.yaml");
  if (!init) throw std::runtime_error(init.error());
  engine.LoadDemandTapeForReplay(root / "strict-fifo.tape");
  engine.SpawnAgents(People, 1);
  engine.Warmup();
  check(engine.GetStartedTrips() == People && engine.GetTotalFailedRoutes() == 0,
        "Одновременный допуск на различные начальные рёбра не воспроизведён");
  check(std::ranges::equal(engine.GetAgentRoute(B), std::array<EdgeID, 3>{U1, E, G}) &&
        std::ranges::equal(engine.GetAgentRoute(C), std::array<EdgeID, 3>{U2, E, D}) &&
        std::ranges::equal(engine.GetAgentRoute(T), std::array<EdgeID, 3>{U3, E, D}),
        "Маршруты хвостов не проходят через E в нужной последовательности");

  const auto &pool = engine.GetStrictCapAgentsForTest();
  std::array<EdgeID, People> previous_edges{};
  std::array<float, People> previous_pos{};
  std::array<uint32_t, 4> entered{}, left{};
  constexpr std::array<uint32_t, 4> ExpectedLeft{5, 8, 9, 10};
  for (uint32_t tick = 0; tick <= 20; ++tick) {
    if (tick != 0) engine.Step(1.0f); // Ровно один внутренний подшаг.
    check(engine.GetCurrentSimTime() == tick, "Неверное время подшага");
    std::array<uint32_t, N> live{}, queues{};
    std::array<std::vector<float>, N> positions;
    std::vector<uint32_t> expected_cap;
    uint32_t completed = 0;
    std::cout << "t=" << tick;
    for (uint32_t id = 0; id < People; ++id) {
      const auto edge = pool.current_edge[id];
      const auto pos = pool.pos_meters[id];
      const auto status = pool.status[id];
      const bool member = pool.spillback_wait_position[id] != AgentPool::kNoSpillbackWaitPosition;
      check(member == (status == kQueued), "CAP-членство не совпадает со статусом");
      if (member) {
        check(pool.in_queue[id] && pool.spillback_wait_position[id] < pool.spillback_wait_queue.size() &&
              pool.spillback_wait_queue[pool.spillback_wait_position[id]] == id, "Повреждена обратная позиция");
        expected_cap.push_back(id);
      }
      if (status == kInactive) {
        check(engine.GetAgentTripFinished(id) && !pool.in_queue[id], "Скрытое исчезновение владельца");
        ++completed;
      } else {
        check((status == kFree || status == kQueued) && edge < N && std::isfinite(pos) &&
              pos >= 0.0f && pos <= Length[edge], "Некорректные координаты или статус");
        ++live[edge];
        queues[edge] += pool.in_queue[id];
        positions[edge].push_back(pos);
        if (tick > 0 && edge == previous_edges[id])
          check(pos >= previous_pos[id], "Координата ушла назад на том же ребре");
      }
      std::cout << " id=" << id << ':' << edge << '@' << pos << '/' << unsigned(pool.in_queue[id]);
    }
    check(expected_cap.size() == pool.spillback_wait_queue.size(), "Лишняя запись CAP");
    for (EdgeID edge = 0; edge < N; ++edge) {
      auto &ps = positions[edge];
      std::sort(ps.begin(), ps.end());
      for (size_t j = 1; j < ps.size(); ++j)
        check(static_cast<double>(ps[j]) - ps[j - 1] >= kGap, "Наложение на подшаге");
      check(live[edge] == engine.GetLiveVolumes()[edge] && live[edge] <= Cap[edge] &&
            queues[edge] == engine.GetQueueVolumes()[edge].load(), "Нарушен по-рёберный учёт");
    }
    check(engine.GetWaitingInQueueAgents() == std::accumulate(queues.begin(), queues.end(), 0u) &&
          engine.GetAgentCounts().waiting_in_queue == engine.GetWaitingInQueueAgents(), "Неверный публичный счётчик очереди");
    check(std::accumulate(live.begin(), live.end(), completed) == People &&
          completed == engine.GetTotalCompletedRoutes(), "Нарушен баланс состава");
    for (size_t i = 0; i < EarliestFirst.size(); ++i) {
      const auto id = EarliestFirst[i];
      const bool on_e = pool.IsPhysicalDriving(id) && pool.current_edge[id] == E;
      if (tick == EnterAt[i]) {
        check(on_e && pool.pos_meters[id] == 0.0f && pool.edge_enter_time_sec[id] == tick,
              "Въезд не совпадает с концом ожидаемого подшага");
        entered[i] = 1;
      }
      if (on_e) {
        check(entered[i] && !left[i], "Неожиданное или повторное вхождение в E");
        for (size_t j = 0; j < i; ++j) {
          const auto leader = EarliestFirst[j];
          if (!left[j]) check(pool.current_edge[leader] == E &&
              pool.pos_meters[leader] > pool.pos_meters[id], "Нарушен порядок прибытия, отличный от ID");
        }
      } else if (entered[i] && !left[i]) {
        check(tick == ExpectedLeft[i] && pool.pos_meters[id] == 0.0f &&
              pool.edge_enter_time_sec[id] == tick, "Выезд из E не на ожидаемой границе подшага");
        left[i] = tick;
      }
    }
    if (tick == 4) check(live[E] == 4 && queues[E] == 4 && expected_cap == std::vector<uint32_t>{A},
                         "Нужны три геометрических хвоста и одна CAP-голова");
    if (tick==6 || tick==7) check(pool.status[B] == kQueued && pool.current_edge[B] == E &&
        pool.current_edge[C] == E && pool.current_edge[T] == E && live[G] == 1,
        "Вторая блокировка головы не удержала оставшихся хвостов");
    const auto &trace = engine.GetStrictCapTrace();
    std::cout << " live_E=" << live[E] << " очередь_E=" << queues[E] << " CAP=" << expected_cap.size()
              << " повторных_допусков=" << trace.fifo_admission_retries << " финишей=" << completed << '\n';
    check(engine.GetStrictSoCapCycleTicks() == 0 && engine.GetStrictSoCapHeadsReleased() == 0 &&
          engine.GetStrictSoCapReturns() == 0 && engine.GetStrictCapHoldOccupancy() == 0 &&
          engine.GetTeleportedJamCount() == 0 && engine.GetTotalReroutes() == 0,
          "Поездки изменены посторонним вмешательством");
    for (uint32_t id = 0; id < People; ++id) {
      previous_edges[id] = pool.current_edge[id]; previous_pos[id] = pool.pos_meters[id];
    }
    if (completed == People) break;
  }
  check(left == ExpectedLeft && engine.GetUnresolvedDemandTrips() == 0, "Не все поездки доставлены");
}

void reject_bad_snapshots() {
  AgentPool pool;
  pool.Allocate(2);
  RouteArena routes;
  pool.status = {kFree, kFree};
  pool.current_edge = {E, E};
  pool.inv_edge_length_m = {1.f / Length[E], 1.f / Length[E]};
  pool.pos_meters = {Length[E] - 1, 0};
  pool.is_waiting_route[0] = 1; // Допустимое ожидание ответа без пути.
  routes.UpdateRoute(1, std::vector<EdgeID>{E, F}, std::vector<uint32_t>{0, 1});
  auto attrs = attributes();
  auto rows = Rows;
  const traffic::GraphView view{rows.data(), Cols.data(), Weights.data(), nullptr, N, M};
  std::array<uint32_t, N> live{};
  live[E] = 2;
  std::array<std::atomic<uint32_t>, N> queue{};
  uint32_t hold = 0;
  PhysicsContext ctx{};
  ctx.live_volumes = live.data(); ctx.queue_volumes = queue.data();
  ctx.edge_count = N; ctx.edge_lengths_m = Length.data(); ctx.edge_attributes = attrs.data();
  ctx.graph_view = &view; ctx.strict_cap_enabled = true;
  ctx.cap_hold_edge_id = H; ctx.cap_hold_capacity = 2; ctx.cap_hold_occupancy = &hold;
  KinematicsSystem motion(pool, routes);
  const auto reject = [&] {
    const auto before = pool;
    check(!motion.AdvanceKinematics(1.0f, ctx) &&
          motion.ProcessTransitions(ctx) == KinematicsSystem::kInvalidStrictTransition,
          "Невалидный снимок не отклонён");
    check(before.pos_meters == pool.pos_meters && before.status == pool.status &&
          before.current_edge == pool.current_edge && before.velocity_mps == pool.velocity_mps &&
          before.spillback_wait_queue == pool.spillback_wait_queue && before.in_queue == pool.in_queue &&
          live[E] == 2 && queue[E].load() == 0, "Отказ изменил состояние");
  };
  pool.spillback_wait_queue.push_back(UINT32_MAX); reject(); pool.spillback_wait_queue.clear();
  pool.transition_queue.push_back(UINT32_MAX); reject(); pool.transition_queue.clear();
  pool.current_edge[0] = N; reject(); pool.current_edge[0] = E;
  attrs[G].lanes = 2; reject(); attrs[G].lanes = 1;
  rows[2] = M + 1; reject(); rows[2] = Rows[2];
  pool.pos_meters[1] = pool.pos_meters[0]; reject(); pool.pos_meters[1] = 0;
  routes.flat_edges.back() = N; reject(); routes.flat_edges.back() = F;
  pool.is_waiting_route[0] = 0; reject(); pool.is_waiting_route[0] = 1;
  check(motion.AdvanceKinematics(1.0f, ctx) && motion.ProcessTransitions(ctx) == 0,
        "Ожидание ответа не должно считаться повреждённым маршрутом");
  check(pool.current_edge[0] == E && pool.pos_meters[0] == Length[E] && pool.status[0] == kFree &&
        !pool.in_queue[0] && pool.spillback_wait_queue.empty() && pool.in_queue[1] &&
        pool.pos_meters[0] - pool.pos_meters[1] == kGap && queue[E].load() == 1 &&
        motion.ValidateStrictState(ctx).valid, "Ожидание маршрута смешано с членством CAP");
  std::cout << "Отклонены неверные ID, CSR, наложение, маршрут и полосность; ожидание ответа отдельно\n";
}
} // namespace

int main(int argc, char **argv) {
  std::cout << std::unitbuf;
  try {
    check(argc == 2, "Нужен отдельный каталог для данных проверки");
    cpu_set_t allowed{};
    check(sched_getaffinity(0, sizeof(allowed), &allowed) == 0, "Не удалось получить список ядер");
    int cpu = 0;
    while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &allowed)) ++cpu;
    check(cpu < CPU_SETSIZE, "Нет доступного ядра");
    traffic::core::logging::init_logger(static_cast<uint16_t>(cpu));
    const fs::path root = argv[1];
    {
      files(root / "multilane", true);
      TrafficEngine engine(std::vector<int>{cpu});
      configure(engine);
      const auto result = engine.Init((root / "multilane").string(), root / "multilane/scenario.yaml");
      check(!result && result.error().find("однополосный") != std::string::npos,
            "Многополосный граф не отклонён контролируемо");
      engine.Step(1.0f);
      check(engine.GetCurrentSimTime() == 0.0f, "После отказа инициализации движок начал движение");
    }
    reject_bad_snapshots();
    step_test(root / "fifo", cpu);
    std::cout << "PASS: строгий FIFO, зазор, учёт и контролируемый отказ\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
