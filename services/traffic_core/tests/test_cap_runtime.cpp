#include <atomic>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <vector>

#include "core/strict_cap_detector.hpp"
#include "data_provider/agent_pool.hpp"
#include "data_provider/deadlock_mitigation_system.hpp"
#include "data_provider/kinematics_system.hpp"
#include "data_provider/physics_context.hpp"
#include "data_provider/route_arena.hpp"

using traffic::core::StrictCapDetector;
using namespace traffic::data_provider;

namespace {
int failures = 0;
void Check(bool condition, const char *message) {
    std::printf("%s %s\n", condition ? "[OK]" : "[FAIL]", message);
    if (!condition) ++failures;
}
}

int main() {
    AgentPool pool;
    RouteArena arena;
    pool.Allocate(3);

    // Реальный production DeadlockMitigationSystem на synthetic AgentPool/
    // RouteArena/PhysicsContext, без графа Казани.
    const std::vector<traffic::EdgeID> route0{0, 1};
    const std::vector<traffic::EdgeID> route1{1, 2};
    const std::vector<traffic::EdgeID> route2{2, 0};
    const std::vector<std::uint32_t> times{0, 1};
    arena.UpdateRoute(0, route0, times);
    arena.UpdateRoute(1, route1, times);
    arena.UpdateRoute(2, route2, times);
    for (std::uint32_t id = 0; id < 3; ++id) {
        pool.status[id] = AgentStatus::ACTIVE_QUEUE;
        pool.in_queue[id] = 1;
        pool.current_edge[id] = id;
        pool.route_progress_idx[id] = 0;
        if (id == 0) {
            pool.total_waypoints[id] = 2;
            pool.next_waypoint_idx[id] = 1;
            pool.waypoints[id][0] = 0;
            pool.waypoints[id][1] = 1;
        }
        pool.inv_edge_length_m[id] = 0.1f;
        pool.pos_meters[id] = 10.0f;
        pool.spillback_start_time_sec[id] = 0;
        (void)pool.EnqueueSpillbackWait(id);
    }
    std::uint32_t volumes[4] = {1, 1, 1, 0};
    std::atomic<std::uint32_t> queues[4];
    for (std::size_t i = 0; i < 3; ++i) queues[i].store(1);
    queues[3].store(0);
    float lengths[4] = {10.0f, 10.0f, 10.0f, 10.0f};
    traffic::ExtendedAttributes attrs[4]{};
    for (auto &attr : attrs) {
        attr.length_m = 10.0f;
        attr.t_free_base = 1.0f;
        attr.visual_capacity = 1;
    }
    // Реалистичные вместимости для фикстуры: циклические рёбра должны быть
    // заняты на входе, иначе wait-for графа нет. Hold остаётся свободным.
    attrs[0].jam_capacity = 1;
    attrs[1].jam_capacity = 1;
    attrs[2].jam_capacity = 1;
    attrs[3].jam_capacity = 2;
    // Ребро 3 — явный hold: каждое циклическое ребро связано с ним, а
    // hold связан с каждым возможным следующим ребром. Это проверяет именно
    // физический source->hold->destination, а не скрытый перенос состояния.
    const std::vector<traffic::EdgeID> graph_rows{0, 2, 4, 6, 9};
    const std::vector<traffic::NodeID> graph_cols{1, 3, 2, 3, 0, 3, 0, 1, 2};
    const std::vector<traffic::EdgeWeight> graph_weights(graph_cols.size(), 1);
    const traffic::GraphView graph{graph_rows.data(), graph_cols.data(),
                                   graph_weights.data(), nullptr, 4, 9};
    uint64_t released = 0;
    uint64_t returns = 0;
    uint32_t hold_occupancy = 0;
    PhysicsContext::CapTrace trace;
    PhysicsContext ctx{};
    ctx.live_volumes = volumes;
    ctx.max_volumes = volumes;
    ctx.queue_volumes = queues;
    ctx.edge_lengths_m = lengths;
    ctx.edge_attributes = attrs;
    ctx.graph_view = &graph;
    ctx.edge_count = 4;
    ctx.deadlock_mitigation_enabled = true;
    ctx.strict_cap_enabled = true;
    ctx.strict_cap_cycle_detected = true;
    ctx.cap_heads_released_out = &released;
    ctx.cap_returns_out = &returns;
    ctx.cap_hold_capacity = 1;
    ctx.cap_hold_edge_id = 3;
    ctx.cap_hold_occupancy = &hold_occupancy;
    ctx.cap_trace_out = &trace;
    std::vector<std::uint32_t> trip_epochs{1, 1, 1};
    std::vector<PhysicsContext::TripPriorityMeta> prio_meta{
        {1, 0.0, 10, 1, true},
        {50, 0.0, 20, 1, true},
        {100, 0.0, 30, 1, true},
    };
    ctx.trip_epoch = trip_epochs;
    ctx.trip_priority_meta = prio_meta;

    const auto validate_snapshot = [](const AgentPool &test_pool,
                                      const RouteArena &test_arena,
                                      const PhysicsContext &test_ctx) {
        return StrictCapDetector::ValidateCapSnapshot(
            test_pool, test_arena,
            std::span<const std::uint32_t>(test_ctx.live_volumes, test_ctx.edge_count),
            test_ctx.edge_attributes, test_ctx.graph_view, test_ctx.cap_hold_edge_id,
            *test_ctx.cap_hold_occupancy, test_pool.cap_hold_queue,
            test_ctx.cap_hold_capacity, test_ctx.queue_volumes, test_ctx.edge_lengths_m);
    };

    DeadlockMitigationSystem system(pool, arena);

    // Розсинхрон roster/live occupancy должен остановить весь CAP до мутаций.
    volumes[0] = 0;
    system.Process(0.0f, ctx);
    Check(released == 0 && pool.status[0] == AgentStatus::ACTIVE_QUEUE &&
              pool.spillback_wait_position[0] != AgentPool::kNoSpillbackWaitPosition &&
              hold_occupancy == 0 && volumes[1] == 1 && volumes[2] == 1,
          "occupancy mismatch fails closed without partial CAP mutation");
    volumes[0] = 1;

    // Сырые status/in_queue/position и strict hold-resource должны быть
    // согласованы до любой фазы CAP: admission/release также блокируются.
    pool.in_queue[0] = 0;
    system.Process(0.0f, ctx);
    Check(released == 0 && hold_occupancy == 0 &&
              pool.status[0] == AgentStatus::ACTIVE_QUEUE &&
              pool.spillback_wait_position[0] != AgentPool::kNoSpillbackWaitPosition,
          "in_queue/status mismatch fails closed before admission");
    pool.in_queue[0] = 1;
    const auto saved_hold_edge = ctx.cap_hold_edge_id;
    ctx.cap_hold_edge_id = AgentPool::kNoSpillbackWaitPosition;
    system.Process(0.0f, ctx);
    Check(released == 0 && hold_occupancy == 0 &&
              pool.status[0] == AgentStatus::ACTIVE_QUEUE,
          "missing strict CAP hold resource fails closed before mutation");
    ctx.cap_hold_edge_id = saved_hold_edge;

    ctx.priority_merge_enabled = true;

    // Из hold есть выходы на все рёбра цикла, но из цикла в hold входов нет.
    const std::vector<traffic::EdgeID> no_hold_rows{0, 1, 2, 3, 6};
    const std::vector<traffic::NodeID> no_hold_cols{1, 2, 0, 0, 1, 2};
    const std::vector<traffic::EdgeWeight> no_hold_weights(no_hold_cols.size(), 1);
    const traffic::GraphView no_hold_graph{no_hold_rows.data(), no_hold_cols.data(),
                                           no_hold_weights.data(), nullptr, 4, 6};
    ctx.graph_view = &no_hold_graph;
    const auto no_hold_snapshot = validate_snapshot(pool, arena, ctx);
    Check(no_hold_snapshot.valid, "cycle without a source-to-hold link has a valid snapshot");
    ctx.strict_cap_cycle_detected = no_hold_snapshot.valid &&
        StrictCapDetector::CapPolicy::HasWaitForCycle(no_hold_snapshot.agents,
                                                      pool.spillback_wait_queue);
    Check(ctx.strict_cap_cycle_detected, "cycle is detected without a source-to-hold link");
    system.Process(0.0f, ctx);
    Check(released == 0 && hold_occupancy == 0 && volumes[0] == 1 &&
              volumes[1] == 1 && volumes[2] == 1 && volumes[3] == 0 &&
              pool.spillback_wait_queue == std::vector<std::uint32_t>{0, 1, 2} &&
              trace.wait_for_members == std::vector<std::uint32_t>{0, 1, 2} &&
              validate_snapshot(pool, arena, ctx).valid,
          "detected cycle without a source-to-hold link keeps FIFO and occupancy unchanged");
    ctx.graph_view = &graph;
    ctx.strict_cap_cycle_detected = true;

    system.Process(0.0f, ctx);

    Check(released == 1, "strict CAP releases exactly one head per tick");
    Check(pool.status[0] != AgentStatus::VIRTUAL_BUFFER &&
              pool.status[0] != AgentStatus::INACTIVE,
          "CAP head remains a physical agent after hold/return");
    Check(pool.status[1] == AgentStatus::ACTIVE_FREE_FLOW &&
              pool.status[2] == AgentStatus::ACTIVE_FREE_FLOW,
          "FIFO admission retry moves only physical front agents");
    Check(pool.cap_hold_queue.size() == 1 && pool.cap_hold_queue.front() == 0 &&
              pool.status[0] == AgentStatus::CAP_HOLD && hold_occupancy == 1,
          "CAP head occupies a physical hold edge after cycle release");
    Check(pool.status[1] == AgentStatus::ACTIVE_FREE_FLOW &&
              pool.status[2] == AgentStatus::ACTIVE_FREE_FLOW,
          "FIFO admission retry moves only physical front agents");
    Check(pool.in_queue[0] == 0 && volumes[0] == 1 && volumes[1] == 0 &&
              volumes[2] == 1 && volumes[3] == 1,
          "per-edge occupancy includes the CAP_HOLD agent exactly once");
    Check(pool.status[0] != AgentStatus::INACTIVE,
          "CAP release does not hidden-finish or delete agent");
    Check(released == 1, "one-head counter does not repeat in same tick");
    Check(trace.teleports == 0 && !trace.sequence.empty(),
          "CAP trace records physical phases without teleport");
    Check(returns == 0, "CAP does not return before hold-edge traversal");
    // Дублированный ID CAP_HOLD должен отклоняться без второй мутации.
    pool.cap_hold_queue.push_back(0);
    system.Process(0.0f, ctx);
    Check(returns == 0 && pool.status[0] == AgentStatus::CAP_HOLD &&
              pool.cap_hold_queue.size() == 2 && hold_occupancy == 1 &&
              volumes[0] == 1 && volumes[1] == 0 && volumes[2] == 1 &&
              volumes[3] == 1,
          "duplicate CAP_HOLD ID fails closed without double return");
    pool.cap_hold_queue.pop_back();
    // Имитация фактически пройденного hold-edge перед следующим вызовом.
    pool.pos_meters[0] = 0.0f;
    traffic::data_provider::KinematicsSystem hold_kinematics(pool, arena);
    hold_kinematics.AdvanceKinematics(10.0f, ctx);
    Check(pool.pos_meters[0] >= lengths[3],
          "CAP_HOLD advances physically along hold-edge length at model speed");
    ctx.strict_cap_cycle_detected = false;
    system.Process(0.0f, ctx);
    Check(returns == 1 && pool.status[0] == AgentStatus::ACTIVE_FREE_FLOW &&
              pool.current_edge[0] == 1 && pool.route_progress_idx[0] == 1,
          "CAP returns only after hold traversal and connected destination admission");
    Check(trace.fifo_admission_retries == 0 && trace.returns == 1,
          "CAP trace reports actual second-tick hold return");
    Check(volumes[0] == 1 && volumes[1] == 1 && volumes[2] == 1 &&
              volumes[3] == 0 && hold_occupancy == 0,
          "edge volumes and hold occupancy balance after return");

    // Acyclic queue must not release a head even when strict path is enabled.
    AgentPool dag_pool;
    RouteArena dag_arena;
    dag_pool.Allocate(2);
    const std::vector<traffic::EdgeID> dag_route0{0, 1};
    const std::vector<traffic::EdgeID> dag_route1{1, 2};
    dag_arena.UpdateRoute(0, dag_route0, times);
    dag_arena.UpdateRoute(1, dag_route1, times);
    for (std::uint32_t id = 0; id < 2; ++id) {
        dag_pool.status[id] = AgentStatus::ACTIVE_QUEUE;
        dag_pool.in_queue[id] = 1;
        dag_pool.current_edge[id] = id;
        dag_pool.route_progress_idx[id] = 0;
        dag_pool.inv_edge_length_m[id] = 0.1f;
        dag_pool.pos_meters[id] = 10.0f;
        (void)dag_pool.EnqueueSpillbackWait(id);
    }
    uint32_t dag_volumes[4] = {1, 1, 0, 0};
    std::atomic<std::uint32_t> dag_queues[4]{1, 1, 0, 0};
    uint64_t dag_released = 0;
    uint32_t dag_hold_occupancy = 0;
    auto dag_ctx = ctx;
    dag_ctx.live_volumes = dag_volumes;
    dag_ctx.max_volumes = nullptr;
    dag_ctx.queue_volumes = dag_queues;
    dag_ctx.cap_heads_released_out = &dag_released;
    dag_ctx.cap_hold_occupancy = &dag_hold_occupancy;
    const auto dag_snapshot = validate_snapshot(dag_pool, dag_arena, dag_ctx);
    Check(dag_snapshot.valid, "acyclic queue has a valid snapshot before processing");
    dag_ctx.strict_cap_cycle_detected = dag_snapshot.valid &&
        StrictCapDetector::CapPolicy::HasWaitForCycle(dag_snapshot.agents,
                                                      dag_pool.spillback_wait_queue);
    Check(dag_snapshot.valid && !dag_ctx.strict_cap_cycle_detected,
          "valid acyclic queue has no wait-for cycle");
    DeadlockMitigationSystem dag_system(dag_pool, dag_arena);
    dag_system.Process(0.0f, dag_ctx);
    Check(dag_released == 0 && dag_hold_occupancy == 0 && dag_pool.cap_hold_queue.empty() &&
              dag_pool.virtual_buffer_queue.empty() && trace.teleports == 0,
          "non-cycle strict CAP performs no release/teleport");
    Check(trace.fifo_admission_retries == 0 &&
              dag_pool.spillback_wait_queue == std::vector<std::uint32_t>{0, 1} &&
              dag_pool.current_edge == std::vector<traffic::EdgeID>{0, 1} &&
              validate_snapshot(dag_pool, dag_arena, dag_ctx).valid,
          "valid acyclic queue does not trigger CAP retry");

    // Физический пороговый опыт: на 70 м помещаются 10 мест по 7 м.
    // Существующие владельцы стоят на 7, 14, ..., 56 м; перед ними остаётся
    // место для въезда в 0 м. Hold имеет 14 м и два места.
    const auto run_threshold_case = [&](std::uint32_t occupancy, bool should_return) {
        constexpr float gap = StrictFifoGeometry::kGap;
        const float threshold_lengths[4] = {10.0f, 10 * gap, 10.0f, 2 * gap};
        AgentPool threshold_pool;
        RouteArena threshold_arena;
        threshold_pool.Allocate(occupancy + 1);
        const std::vector<traffic::EdgeID> hold_route{0, 1, 2};
        const std::vector<std::uint32_t> threshold_etas{0, 1, 2};
        const std::vector<std::uint32_t> threshold_exits{1, 2, 3};
        threshold_arena.UpdateRoute(0, hold_route, threshold_etas, threshold_exits);
        for (std::uint32_t id = 1; id <= occupancy; ++id) {
            threshold_pool.status[id] = AgentStatus::ACTIVE_FREE_FLOW;
            threshold_pool.current_edge[id] = 1;
            threshold_pool.route_progress_idx[id] = 0;
            threshold_pool.pos_meters[id] = id * gap;
            threshold_pool.inv_edge_length_m[id] = 1.0f / threshold_lengths[1];
            threshold_arena.UpdateRoute(id, std::vector<traffic::EdgeID>{1, 2},
                                        std::vector<std::uint32_t>{0, 1});
        }
        threshold_pool.status[0] = AgentStatus::CAP_HOLD;
        threshold_pool.current_edge[0] = 3;
        threshold_pool.is_waiting_route[0] = 1;
        threshold_pool.route_progress_idx[0] = 0;
        threshold_pool.pos_meters[0] = threshold_lengths[3];
        threshold_pool.inv_edge_length_m[0] = 1.0f / threshold_lengths[3];
        threshold_pool.cap_hold_queue.push_back(0);
        threshold_pool.cap_hold_edge[0] = 3;
        threshold_pool.cap_hold_source_edge[0] = 0;
        threshold_pool.total_waypoints[0] = 0;
        std::uint32_t threshold_volumes[4] = {0, occupancy, 0, 0};
        uint32_t threshold_hold_occupancy = 1;
        uint64_t threshold_returns = 0;
        PhysicsContext::CapTrace threshold_trace;
        traffic::ExtendedAttributes threshold_attrs[4]{};
        const uint16_t threshold_caps[4] = {1, 10, 1, 2};
        for (uint32_t e = 0; e < 4; ++e) {
            auto &attr = threshold_attrs[e];
            attr.length_m = threshold_lengths[e];
            attr.lanes = 1;
            attr.t_free_base = e == 1 ? 7.0f : 1.0f;
            attr.jam_capacity = threshold_caps[e];
            attr.visual_capacity = std::max<uint16_t>(1, attr.jam_capacity - 1);
        }
        const std::vector<traffic::EdgeID> threshold_rows{0, 2, 3, 3, 4};
        const std::vector<traffic::NodeID> threshold_cols{1, 3, 2, 1};
        const std::vector<traffic::EdgeWeight> threshold_weights{7, 1, 1, 7};
        const traffic::GraphView threshold_graph{threshold_rows.data(),
            threshold_cols.data(), threshold_weights.data(), nullptr, 4, 4};
        PhysicsContext threshold_ctx{};
        threshold_ctx.strict_cap_enabled = true;
        threshold_ctx.live_volumes = threshold_volumes;
        std::atomic<uint32_t> threshold_queues[4]{};
        threshold_ctx.queue_volumes = threshold_queues;
        threshold_ctx.edge_lengths_m = threshold_lengths;
        threshold_ctx.edge_attributes = threshold_attrs;
        threshold_ctx.graph_view = &threshold_graph;
        threshold_ctx.edge_count = 4;
        threshold_ctx.cap_hold_edge_id = 3;
        threshold_ctx.cap_hold_capacity = 2;
        threshold_volumes[3] = 1;
        threshold_ctx.cap_hold_occupancy = &threshold_hold_occupancy;
        threshold_ctx.cap_returns_out = &threshold_returns;
        threshold_ctx.cap_trace_out = &threshold_trace;
        DeadlockMitigationSystem threshold_system(threshold_pool, threshold_arena);
        if (!validate_snapshot(threshold_pool, threshold_arena, threshold_ctx).valid) return false;
        threshold_system.Process(0.0f, threshold_ctx);
        if (!validate_snapshot(threshold_pool, threshold_arena, threshold_ctx).valid ||
            threshold_returns != (should_return ? 1u : 0u) ||
            threshold_volumes[1] != occupancy + static_cast<uint32_t>(should_return) ||
            threshold_hold_occupancy != static_cast<uint32_t>(!should_return)) return false;
        if (!should_return) return threshold_pool.status[0] == AgentStatus::CAP_HOLD;
        KinematicsSystem motion(threshold_pool, threshold_arena);
        return threshold_pool.status[0] == AgentStatus::ACTIVE_FREE_FLOW &&
               threshold_pool.current_edge[0] == 1 && threshold_pool.pos_meters[0] == 0.0f &&
               motion.AdvanceKinematics(0.5f, threshold_ctx) && threshold_pool.pos_meters[0] > 0.0f &&
               validate_snapshot(threshold_pool, threshold_arena, threshold_ctx).valid;
    };
    Check(run_threshold_case(6, true), "Возврат при 6 из 10 мест с зазором на входе");
    Check(run_threshold_case(7, true), "Возврат ровно при 7 из 10 мест с зазором на входе");
    Check(run_threshold_case(8, false), "Отказ при 8 из 10 мест даже со свободным входом");

    std::printf("runtime_integration=true failures=%d\n", failures);
    return failures == 0 ? 0 : 1;
}
