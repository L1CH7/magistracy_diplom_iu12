#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <array>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <latch>
#include <limits>
#include <stdexcept>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "core/traffic_engine.hpp"
#include "router/control/graph_loader.hpp"
#include "common/geometry_store.hpp"

namespace traffic::core {
struct TrafficEngineRouteAdmissionTest {
    static void Inject(TrafficEngine& engine,
                       const traffic::common::net::RouteResponse& response) {
        engine.router_ep_->Send(std::span<const traffic::common::net::RouteResponse>(&response, 1));
        engine.HandleResponses();
    }
    static void InstallActive(TrafficEngine& engine,
                              std::span<const traffic::EdgeID> path,
                              std::span<const uint32_t> etas,
                              float position,
                              float velocity) {
        engine.route_arena_.UpdateRoute(0, path, etas);
        engine.agent_pool_.status[0] = traffic::data_provider::AgentStatus::ACTIVE_FREE_FLOW;
        engine.agent_pool_.is_waiting_route[0] = 1;
        engine.agent_pool_.current_edge[0] = path.size() > 1 ? path[1] : path.front();
        engine.agent_pool_.route_progress_idx[0] = 1;
        engine.agent_pool_.pos_meters[0] = position;
        engine.agent_pool_.velocity_mps[0] = velocity;
        engine.trip_started_[0] = 1;
        engine.waiting_admission_[0] = 0;
        engine.live_edge_volumes_[engine.agent_pool_.current_edge[0]] = 1;
        engine.max_live_volumes_[engine.agent_pool_.current_edge[0]] = 1;
        engine.total_spawns_.store(1);
    }
    static void InstallActiveAt(TrafficEngine& engine, std::span<const traffic::EdgeID> path,
                                std::span<const uint32_t> entries, std::span<const uint32_t> exits,
                                uint16_t index, uint32_t enter, float position, float velocity) {
        engine.route_arena_.UpdateRoute(0, path, entries, exits);
        auto& pool = engine.agent_pool_;
        pool.status[0] = traffic::data_provider::AgentStatus::ACTIVE_FREE_FLOW;
        pool.is_waiting_route[0] = 0;
        pool.current_edge[0] = path[index];
        pool.route_progress_idx[0] = index;
        pool.edge_enter_time_sec[0] = enter;
        pool.pos_meters[0] = position;
        pool.velocity_mps[0] = velocity;
        engine.trip_started_[0] = 1;
        engine.live_edge_volumes_[pool.current_edge[0]] = 1;
    }
    static void ClearResponses(TrafficEngine& engine) {
        engine.mpr_ep_->Clear();
    }
    static std::vector<uint32_t> Exits(const TrafficEngine& engine) {
        const auto exits = engine.route_arena_.GetExits(0);
        return {exits.begin(), exits.end()};
    }
    static void Reset(TrafficEngine& engine) { engine.ResetState(); }
    static int Pending(const TrafficEngine& engine) {
        return engine.router_pool_.PendingTasks();
    }
    static bool HasWaiting(const TrafficEngine& engine) {
        return std::any_of(engine.agent_pool_.is_waiting_route.begin(),
                           engine.agent_pool_.is_waiting_route.end(),
                           [](uint8_t value) { return value != 0; });
    }
    static bool RoutesEmpty(const TrafficEngine& engine) {
        return engine.route_arena_.agent_spans.empty() &&
               engine.route_arena_.flat_edges.empty() &&
               engine.route_arena_.flat_etas_sec.empty() &&
               engine.route_arena_.flat_exit_sec.empty();
    }
    static bool EndpointsEmpty(TrafficEngine& engine) {
        std::vector<traffic::common::net::RouteRequest> requests;
        std::vector<traffic::common::net::RouteResponse> responses;
        return !engine.router_ep_->Receive(requests) && !engine.mpr_ep_->Receive(responses);
    }
    template<class Run, class Cancel>
    static bool Submit(TrafficEngine& engine, Run&& run, Cancel&& cancel) {
        return engine.router_pool_.Enqueue(std::forward<Run>(run), std::forward<Cancel>(cancel));
    }
    static void SendResponse(TrafficEngine& engine, const traffic::common::net::RouteResponse& response) {
        engine.router_ep_->Send(std::span(&response, 1));
    }
    static void StopDispatcher(TrafficEngine& engine) {
        {
            std::lock_guard lock(engine.router_enqueue_mutex_);
            engine.keep_running_.store(false, std::memory_order_release);
        }
        engine.router_worker_.join();
    }
    static void ConfigureSingleReplay(TrafficEngine& engine) {
        engine.demand_tape_.events = {{0.0, 0, 1, {0, 2}}};
        engine.demand_tape_replay_ = true;
        engine.demand_tape_loaded_events_ = 1;
        engine.demand_tape_pending_events_ = 1;
        engine.demand_tape_tape_index_ = 0;
        engine.demand_tape_backlog_.assign(1, {});
    }
    static std::vector<traffic::common::net::RouteRequest> TakeRequests(TrafficEngine& engine) {
        std::vector<traffic::common::net::RouteRequest> requests;
        engine.router_ep_->Receive(requests);
        return requests;
    }
    static auto SnapshotReroute(TrafficEngine& engine, double now, uint32_t epoch) {
        engine.current_sim_time_ = now;
        engine.agent_pool_.route_epoch[0] = epoch;
        engine.agent_pool_.is_waiting_route[0] = 1;
        auto request = decision_engine::MprEngine::Snapshot(engine.agent_pool_, 0, now, epoch);
        engine.RegisterRerouteRequests(std::span(&request, 1));
        return request;
    }
    static auto Retry(TrafficEngine& engine, uint32_t tick, int tokens = 1) {
        engine.current_sim_time_ = tick;
        engine.mpr_requests_buffer_.clear();
        engine.CollectRerouteRetries(tick, tokens);
        return engine.mpr_requests_buffer_;
    }
    static void SetTime(TrafficEngine& engine, double now) { engine.current_sim_time_ = now; }
    static void SetEpochFloor(TrafficEngine& engine, uint32_t value) {
        engine.route_epoch_floor_ = value;
    }
};
} // namespace traffic::core

namespace {
namespace fs = std::filesystem;
using traffic::common::net::RouteRequest;
using traffic::core::TrafficEngine;

void Write(const fs::path& path, const void* data, size_t size) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
}

template<class T, size_t N>
void Write(const fs::path& path, const std::array<T, N>& values) {
    Write(path, values.data(), values.size() * sizeof(T));
}

fs::path MakeLinearFixture(std::array<float, 3> durations = {1, 1, 1}, float first_length = 10.0f) {
    const auto root = fs::path("/var/tmp/scratch/traffic-core-route-admission-runtime");
    const auto data_root = fs::path(root.string() + "-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(data_root / "data");
    fs::create_directories(data_root / "configs/simulation");
    const auto data = data_root / "data";

    constexpr uint32_t nodes = 130;
    constexpr uint32_t csr_edges = 129;
    constexpr uint32_t geometry_edges = nodes;
    constexpr uint32_t attribute_edges = nodes;
    std::array<uint32_t, nodes + 1> row{};
    std::array<uint32_t, csr_edges> col{};
    std::array<uint16_t, csr_edges> weights{};
    std::array<traffic::ExtendedAttributes, attribute_edges> attrs{};
    std::array<uint32_t, geometry_edges + 1> offsets{};
    std::array<traffic::common::Point2D, geometry_edges * 2> points{};
    std::array<float, geometry_edges * 2> lengths{};
    for (uint32_t i = 0; i < csr_edges; ++i) {
        row[i] = i;
        col[i] = i + 1;
        weights[i] = 1;
    }
    row[csr_edges] = csr_edges;
    row[nodes] = csr_edges;
    REQUIRE(row[0] == 0);
    for (uint32_t i = 1; i <= nodes; ++i) CHECK(row[i] >= row[i - 1]);
    CHECK(row[nodes] == csr_edges);
    for (uint32_t i = 0; i < csr_edges; ++i) CHECK(col[i] < nodes);
    for (uint32_t i = 0; i < geometry_edges; ++i) {
        offsets[i] = i * 2;
        const float y = static_cast<float>(i) * 0.0001f;
        points[2 * i] = {1.0f, 1.0f + y};
        points[2 * i + 1] = {1.00001f, 1.0f + y};
        lengths[2 * i] = 0.0f;
        lengths[2 * i + 1] = i == 0 ? first_length : 10.0f;
        attrs[i].speed_kmh = 36.0f;
        attrs[i].lanes = 1;
        attrs[i].highway_class = 6;
        attrs[i].length_m = lengths[2 * i + 1];
        attrs[i].t_free_base = i < durations.size() ? durations[i] : 1.0f;
        attrs[i].visual_capacity = 100;
        attrs[i].jam_capacity = 100;
    }
    row[nodes] = csr_edges;
    offsets[geometry_edges] = geometry_edges * 2;
    {
        std::ofstream out(data / "csr.bin", std::ios::binary | std::ios::trunc);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        const std::array<uint32_t, 2> header{nodes, csr_edges};
        out.write(reinterpret_cast<const char*>(header.data()), sizeof(header));
        out.write(reinterpret_cast<const char*>(row.data()), sizeof(row));
        out.write(reinterpret_cast<const char*>(col.data()), sizeof(col));
        out.write(reinterpret_cast<const char*>(weights.data()), sizeof(weights));
    }
    {
        std::ofstream out(data / "attributes.bin", std::ios::binary | std::ios::trunc);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        const std::array<uint32_t, 2> attribute_header{nodes, csr_edges};
        out.write(reinterpret_cast<const char*>(attribute_header.data()), sizeof(attribute_header));
        out.write(reinterpret_cast<const char*>(attrs.data()), sizeof(attrs));
    }
    {
        std::ofstream out(data / "geometry_flat.bin", std::ios::binary | std::ios::trunc);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        const std::array<uint32_t, 2> header{geometry_edges, static_cast<uint32_t>(points.size())};
        out.write(reinterpret_cast<const char*>(header.data()), sizeof(header));
        out.write(reinterpret_cast<const char*>(offsets.data()), sizeof(offsets));
        const uint32_t padding = 0;
        out.write(reinterpret_cast<const char*>(&padding), sizeof(padding));
        out.write(reinterpret_cast<const char*>(points.data()), sizeof(points));
        out.write(reinterpret_cast<const char*>(lengths.data()), sizeof(lengths));
    }
    {
        std::ofstream out(data_root / "configs/simulation/scenario.yaml");
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out << "commuters: 0.0\ncommercial: 0.0\npublic_transport: 0.0\nrandom: 1.0\n"
               "profile:\n  - hour: 0.0, ratio: 1.0\ncenter:\n  lat: 1.0\n  lon: 1.0\n  radius_km: 100.0\nresidential:\n";
    }
    return data;
}

RouteRequest Request(uint32_t id, uint32_t epoch, uint32_t target) {
    RouteRequest req{};
    req.agent_id = id;
    req.epoch = epoch;
    req.asf = 1;
    req.current_time_sec = 0;
    req.num_waypoints = 2;
    req.waypoints[0] = 0;
    req.waypoints[1] = target;
    return req;
}

void AwaitResponse(TrafficEngine& engine, size_t route_count, size_t failed_count) {
    (void)route_count;
    (void)failed_count;
    const auto initial_success = engine.GetTotalSuccessfulRoutes();
    const auto initial_failed = engine.GetTotalFailedRoutes();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (engine.GetTotalSuccessfulRoutes() == initial_success &&
           engine.GetTotalFailedRoutes() == initial_failed &&
           std::chrono::steady_clock::now() < deadline) {
        engine.Step(0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    engine.Step(0.0f);
}

struct EngineSnapshot {
    std::vector<traffic::EdgeID> route;
    std::vector<uint32_t> etas;
    std::vector<uint32_t> exits;
    traffic::data_provider::AgentStatus status;
    float position;
    float velocity;
    uint32_t current_edge;
    uint16_t route_progress;
    uint8_t waiting_route;
    std::vector<uint32_t> live;
    std::vector<uint32_t> queue;
    std::vector<uint32_t> max_live;
    float sim_time;
    uint64_t spawns;
    uint64_t completed;
    size_t successful;
    size_t discarded;
    size_t stale;
    uint8_t waiting_admission;
    uint8_t finished;
    size_t failed;

    bool operator==(const EngineSnapshot& other) const {
        return route == other.route && etas == other.etas && exits == other.exits && status == other.status &&
               position == other.position && velocity == other.velocity &&
               current_edge == other.current_edge && route_progress == other.route_progress &&
               waiting_route == other.waiting_route && live == other.live && queue == other.queue &&
               max_live == other.max_live && sim_time == other.sim_time &&
               spawns == other.spawns && completed == other.completed && successful == other.successful &&
               discarded == other.discarded && stale == other.stale &&
               waiting_admission == other.waiting_admission && finished == other.finished &&
               failed == other.failed;
    }
};

EngineSnapshot Snapshot(TrafficEngine& engine) {
    const auto& pool = engine.GetAgentPool();
    const auto route = engine.GetAgentRoute(0);
    const auto etas = engine.GetAgentETAs(0);
    const auto edge_count = engine.GetMaxLiveVolumes().size();
    EngineSnapshot result{};
    result.route.assign(route.begin(), route.end());
    result.etas.assign(etas.begin(), etas.end());
    result.exits = traffic::core::TrafficEngineRouteAdmissionTest::Exits(engine);
    result.status = pool.status[0];
    result.position = pool.pos_meters[0];
    result.velocity = pool.velocity_mps[0];
    result.current_edge = pool.current_edge[0];
    result.route_progress = pool.route_progress_idx[0];
    result.waiting_route = pool.is_waiting_route[0];
    result.live.assign(engine.GetLiveVolumes(), engine.GetLiveVolumes() + edge_count);
    result.queue.reserve(edge_count);
    for (size_t edge = 0; edge < edge_count; ++edge)
        result.queue.push_back(engine.GetQueueVolumes()[edge].load());
    result.max_live = engine.GetMaxLiveVolumes();
    result.sim_time = engine.GetCurrentSimTime();
    result.spawns = engine.GetTotalSpawns();
    result.completed = engine.GetTotalCompletedRoutes();
    result.successful = engine.GetTotalSuccessfulRoutes();
    result.discarded = engine.GetTotalDiscardedRoutes();
    result.stale = engine.GetTotalStaleRoutes();
    result.waiting_admission = engine.GetWaitingAdmissionAgents();
    result.finished = engine.GetAgentTripFinished(0);
    result.failed = engine.GetTotalFailedRoutes();
    result.sim_time = engine.GetCurrentSimTime();
    return result;
}

void PrepareInitialRequest(TrafficEngine& engine, uint32_t epoch, uint32_t target) {
    engine.SetRespawn(false);
    engine.SpawnAgents(1, 1, {1.0}, 42);
    auto& pool = engine.GetAgentPool();
    pool.status[0] = traffic::data_provider::AgentStatus::INACTIVE;
    pool.is_waiting_route[0] = 1;
    pool.route_epoch[0] = epoch;
    pool.current_edge[0] = 0;
    pool.waypoints[0][0] = 0;
    pool.waypoints[0][1] = target;
    pool.total_waypoints[0] = 2;
    pool.next_waypoint_idx[0] = 1;
}

void PrepareActiveRequest(TrafficEngine& engine, uint32_t epoch) {
    engine.SpawnAgents(1, 1, {1.0}, 42);
    const std::array<traffic::EdgeID, 2> path{0, 1};
    const std::array<uint32_t, 2> etas{10, 20};
    traffic::core::TrafficEngineRouteAdmissionTest::InstallActive(engine, path, etas, 3.25f, 2.5f);
    auto& pool = engine.GetAgentPool();
    pool.route_epoch[0] = epoch;
    pool.waypoints[0][0] = 0;
    pool.waypoints[0][1] = 2;
    pool.total_waypoints[0] = 2;
    pool.next_waypoint_idx[0] = 1;
}

traffic::common::net::RouteResponse SyntheticResponse(uint32_t epoch, uint32_t target) {
        traffic::common::net::RouteResponse response{};

    response.agent_id = 0;
    response.epoch = epoch;
    response.path_len = 3;
    response.eta_len = 3;
    response.exit_len = 3;
    response.success = true;
    response.path[0] = 0;
    response.path[1] = 1;
    response.path[2] = target;
    response.edge_etas_sec[0] = 0;
    response.edge_etas_sec[1] = 1;
    response.edge_etas_sec[2] = 2;
    response.edge_exits_sec[0] = 1;
    response.edge_exits_sec[1] = 2;
    response.edge_exits_sec[2] = 3;
    return response;
}

void RejectSyntheticResponse(traffic::common::net::RouteResponse response) {
    const auto data = MakeLinearFixture();
    TrafficEngine engine(std::vector<int>{2});
    REQUIRE(engine.Init(data.string()).has_value());
    PrepareActiveRequest(engine, 20);
    traffic::core::TrafficEngineRouteAdmissionTest::ClearResponses(engine);
    response.epoch = 20;
    const auto before = Snapshot(engine);
    traffic::core::TrafficEngineRouteAdmissionTest::Inject(engine, response);
    const auto after = Snapshot(engine);
    CHECK(after.route == before.route);
    CHECK(after.etas == before.etas);
    CHECK(after.status == before.status);
    CHECK(after.position == before.position);
    CHECK(after.velocity == before.velocity);
    CHECK(after.current_edge == before.current_edge);
    CHECK(after.route_progress == before.route_progress);
    CHECK(after.live == before.live);
    CHECK(after.queue == before.queue);
    CHECK(after.max_live == before.max_live);
    CHECK(after.sim_time == before.sim_time);
    CHECK(after.spawns == before.spawns);
    CHECK(after.completed == before.completed);
    CHECK(after.successful == before.successful);
    CHECK(after.discarded == before.discarded);
    CHECK(after.stale == before.stale);
    CHECK(after.waiting_admission == before.waiting_admission);
    CHECK(after.finished == before.finished);
    CHECK(before.waiting_route == 1);
    CHECK(after.waiting_route == 0);
    CHECK(after.failed == before.failed + 1);
    CHECK(engine.GetLiveVolumes()[1] == 1);
    engine.Stop();
    engine.Stop();
}

TEST_CASE("Production loaders reject truncated CSR and malformed geometry offsets") {
    const auto root = fs::path("/var/tmp/scratch/traffic-core-loader-rejection-") /
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    fs::create_directories(root);
    const auto csr_dir = root / "csr";
    fs::create_directories(csr_dir);
    const std::array<uint32_t, 2> short_header{2, 1};
    Write(csr_dir / "csr.bin", short_header);
    traffic::router::control::MappedGraph truncated_csr;
    CHECK_FALSE(truncated_csr.load(csr_dir.string()));

    const auto bad_offsets_path = root / "geometry.bin";
    {
        std::ofstream out(bad_offsets_path, std::ios::binary | std::ios::trunc);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        const std::array<uint32_t, 2> header{1, 2};
        const std::array<uint32_t, 2> offsets{0, 3};
        out.write(reinterpret_cast<const char*>(header.data()), sizeof(header));
        out.write(reinterpret_cast<const char*>(offsets.data()), sizeof(offsets));
    }
    traffic::common::GeometryStore malformed_geometry;
    CHECK_FALSE(malformed_geometry.load(bad_offsets_path.string()));

    const auto graph_dir = root / "bad-offset-graph";
    fs::create_directories(graph_dir);
    const std::array<uint32_t, 2> csr_header{2, 1};
    const std::array<uint32_t, 3> rows{0, 1, 1};
    const std::array<uint32_t, 1> col{1};
    const std::array<uint16_t, 1> weight{1};
    const std::array<uint32_t, 2> attr_header{2, 1};
    const std::array<traffic::ExtendedAttributes, 2> attrs{};
    {
        std::ofstream out(graph_dir / "csr.bin", std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(csr_header.data()), sizeof(csr_header));
        out.write(reinterpret_cast<const char*>(rows.data()), sizeof(rows));
        out.write(reinterpret_cast<const char*>(col.data()), sizeof(col));
        out.write(reinterpret_cast<const char*>(weight.data()), sizeof(weight));
    }
    {
        std::ofstream out(graph_dir / "attributes.bin", std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(attr_header.data()), sizeof(attr_header));
        out.write(reinterpret_cast<const char*>(attrs.data()), sizeof(attrs));
    }
    {
        std::ofstream out(graph_dir / "geometry_flat.bin", std::ios::binary | std::ios::trunc);
        const std::array<uint32_t, 2> geom_header{2, 2};
        const std::array<uint32_t, 3> offsets{0, 3, 2};
        const std::array<uint32_t, 2> padding{};
        const std::array<traffic::common::Point2D, 2> points{{{0, 0}, {1, 1}}};
        const std::array<float, 2> lengths{0, 1};
        out.write(reinterpret_cast<const char*>(geom_header.data()), sizeof(geom_header));
        out.write(reinterpret_cast<const char*>(offsets.data()), sizeof(offsets));
        out.write(reinterpret_cast<const char*>(padding.data()), sizeof(uint32_t));
        out.write(reinterpret_cast<const char*>(points.data()), sizeof(points));
        out.write(reinterpret_cast<const char*>(lengths.data()), sizeof(lengths));
    }
    traffic::router::control::MappedGraph malformed_offset_graph;
    CHECK_FALSE(malformed_offset_graph.load(graph_dir.string()));
}

TEST_CASE("Production loaders reject malformed geometry and attributes extents") {
    const auto root = fs::path("/var/tmp/scratch/traffic-core-loader-extent-") /
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::array<uint32_t, 2> csr_header{2, 1};
    const std::array<uint32_t, 3> rows{0, 1, 1};
    const std::array<uint32_t, 1> col{1};
    const std::array<uint16_t, 1> weight{1};
    const auto write_csr = [&](const fs::path& directory) {
        fs::create_directories(directory);
        std::ofstream out(directory / "csr.bin", std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(csr_header.data()), sizeof(csr_header));
        out.write(reinterpret_cast<const char*>(rows.data()), sizeof(rows));
        out.write(reinterpret_cast<const char*>(col.data()), sizeof(col));
        out.write(reinterpret_cast<const char*>(weight.data()), sizeof(weight));
    };
    const auto write_geometry = [&](const fs::path& directory,
                                    uint32_t edge_count,
                                    const std::array<uint32_t, 3>& offsets) {
        std::ofstream out(directory / "geometry_flat.bin", std::ios::binary | std::ios::trunc);
        const std::array<uint32_t, 2> geometry_header{edge_count, 2};
        const std::array<traffic::common::Point2D, 2> points{{{0, 0}, {1, 1}}};
        const std::array<float, 2> lengths{0, 1};
        out.write(reinterpret_cast<const char*>(geometry_header.data()), sizeof(geometry_header));
        out.write(reinterpret_cast<const char*>(offsets.data()), (edge_count + 1) * sizeof(uint32_t));
        const std::array<uint8_t, 8> padding{};
        const size_t offset_bytes = sizeof(uint32_t) * 2 + (edge_count + 1) * sizeof(uint32_t);
        const size_t padding_bytes = (8 - offset_bytes % 8) % 8;
        out.write(reinterpret_cast<const char*>(padding.data()), padding_bytes);
        out.write(reinterpret_cast<const char*>(points.data()), sizeof(points));
        out.write(reinterpret_cast<const char*>(lengths.data()), sizeof(lengths));
    };
    const auto write_attributes = [&](const fs::path& directory, uint32_t edge_count,
                                      uint32_t record_size, bool truncated) {
        std::ofstream out(directory / "attributes.bin", std::ios::binary | std::ios::trunc);
        const std::array<uint32_t, 2> attributes_header{edge_count, 1};
        (void)record_size;
        out.write(reinterpret_cast<const char*>(attributes_header.data()), sizeof(attributes_header));
        if (truncated) {
            const std::array<uint8_t, 8> payload{};
            out.write(reinterpret_cast<const char*>(payload.data()), sizeof(payload));
        } else {
            const std::array<traffic::ExtendedAttributes, 2> attributes{};
            out.write(reinterpret_cast<const char*>(attributes.data()), sizeof(attributes));
        }
    };

    const auto geometry_dir = root / "bad-geometry";
    write_csr(geometry_dir);
    write_geometry(geometry_dir, 2, {0, 3, 2});
    const auto geometry_path = geometry_dir / "geometry_flat.bin";
    traffic::common::GeometryStore malformed_geometry;
    CHECK(fs::file_size(geometry_path) > 0);
    CHECK_FALSE(malformed_geometry.load(geometry_path.string()));
    write_attributes(geometry_dir, 2, 32, false);
    traffic::router::control::MappedGraph malformed_geometry_graph;
    CHECK_FALSE(malformed_geometry_graph.load(geometry_dir.string()));

    const auto attributes_dir = root / "bad-attributes";
    write_csr(attributes_dir);
    write_geometry(attributes_dir, 2, {0, 1, 2});
    write_attributes(attributes_dir, 2, 1, true);
    traffic::router::control::MappedGraph malformed_attributes;
    CHECK_FALSE(malformed_attributes.load(attributes_dir.string()));

    const auto mismatched_geometry_dir = root / "geometry-domain-mismatch";
    write_csr(mismatched_geometry_dir);
    write_geometry(mismatched_geometry_dir, 1, {0, 2, 2});
    write_attributes(mismatched_geometry_dir, 2, 1, false);
    traffic::router::control::MappedGraph geometry_mismatch;
    CHECK_FALSE(geometry_mismatch.load(mismatched_geometry_dir.string()));
}
TEST_CASE("Route response validation rejects ETA mismatch empty and wrong target without side effects") {
    auto eta_mismatch = SyntheticResponse(20, 2);
    eta_mismatch.eta_len = 1;
    RejectSyntheticResponse(eta_mismatch);

    auto empty_response = SyntheticResponse(20, 2);
    empty_response.success = true;
    empty_response.path_len = 0;
    empty_response.eta_len = 0;
    RejectSyntheticResponse(empty_response);

    auto wrong_target = SyntheticResponse(20, 9);
    RejectSyntheticResponse(wrong_target);

    const std::vector<traffic::NodeID> valid{0, 1, 2};
    const std::vector<traffic::AbsoluteTime> valid_eta{0, 1, 2};
    CHECK(traffic::common::net::IsNodeInclusiveRouteAdmissible(
        valid, 0, 2, 3, valid_eta.size()));
    CHECK_FALSE(traffic::common::net::IsNodeInclusiveRouteAdmissible(
        valid, 0, 2, 3, valid_eta.size() - 1));
    CHECK_FALSE(traffic::common::net::IsNodeInclusiveRouteAdmissible(
        {}, 0, 2, 3, 0));
    CHECK_FALSE(traffic::common::net::IsNodeInclusiveRouteAdmissible(
        valid, 0, 9, 3, valid_eta.size()));
}


TEST_CASE("TrafficEngine worker accepts 128 node IDs and rejects 129 before admission") {
    const auto data = MakeLinearFixture();
    TrafficEngine engine(std::vector<int>{2});
    const auto initialized = engine.Init(data.string());
    REQUIRE(initialized.has_value());
    engine.SetRespawn(false);
    engine.SpawnAgents(1, 1, {1.0}, 42);
    REQUIRE(engine.GetAgentPool().Size() == 1);
    auto& pool = engine.GetAgentPool();
    const uint32_t edge_count = static_cast<uint32_t>(engine.GetMaxLiveVolumes().size());

    pool.status[0] = traffic::data_provider::AgentStatus::INACTIVE;
    pool.is_waiting_route[0] = 1;
    pool.route_epoch[0] = 10;
    pool.current_edge[0] = 0;
    pool.waypoints[0][0] = 0;
    pool.waypoints[0][1] = 127;
    pool.total_waypoints[0] = 2;
    pool.next_waypoint_idx[0] = 1;
    const auto before_success = engine.GetTotalSuccessfulRoutes();
    const auto before_failed = engine.GetTotalFailedRoutes();
    engine.ForceReroute({Request(0, 10, 127)});
    AwaitResponse(engine, before_success + 1, before_failed);

    CHECK(engine.GetTotalSuccessfulRoutes() == 1);
    CHECK(engine.GetTotalFailedRoutes() == 0);
    CHECK(engine.GetTotalSpawns() == 1);
    CHECK(engine.GetLiveVolumes()[0] == 1);
    CHECK(engine.GetAgentPool().status[0] == traffic::data_provider::AgentStatus::ACTIVE_FREE_FLOW);
    CHECK(engine.GetAgentRoute(0).size() == 128);
    CHECK(engine.GetAgentRoute(0).back() == 127);

    // Выводим принятый маршрут на физический финиш: 128 сегментов по 10 м и 1 м/с.
    for (uint32_t step = 0; step < 128; ++step) engine.Step(1.0f);
    CHECK(engine.GetTotalCompletedRoutes() == 1);
    CHECK(engine.GetLiveVolumes()[0] == 0);
    CHECK(engine.GetTotalSpawns() == 1);

    pool.status[0] = traffic::data_provider::AgentStatus::INACTIVE;
    pool.is_waiting_route[0] = 1;
    pool.route_epoch[0] = 11;
    pool.current_edge[0] = 0;
    pool.route_progress_idx[0] = 0;
    pool.waypoints[0][0] = 0;
    pool.waypoints[0][1] = 128;
    pool.total_waypoints[0] = 2;
    pool.next_waypoint_idx[0] = 1;
    const auto before_failed_129 = engine.GetTotalFailedRoutes();
    engine.ForceReroute({Request(0, 11, 128)});
    AwaitResponse(engine, engine.GetTotalSuccessfulRoutes(), before_failed_129 + 1);

    CHECK(engine.GetTotalSuccessfulRoutes() == 1);
    CHECK(engine.GetTotalFailedRoutes() == 1);
    CHECK(engine.GetTotalSpawns() == 1);
    CHECK(engine.GetTotalCompletedRoutes() == 1);
    CHECK(engine.GetLiveVolumes()[0] == 0);
    CHECK_FALSE(engine.GetAgentPool().is_waiting_route[0]);
    CHECK(engine.GetAgentPool().status[0] == traffic::data_provider::AgentStatus::INACTIVE);
    CHECK(engine.GetAgentRoute(0).size() == 128);
    CHECK(engine.GetTotalStaleRoutes() == 1);
    CHECK(edge_count == 130);
    engine.Stop();
}

TEST_CASE("TrafficEngine ResetState drains running and queued routing before clearing state") {
    using Access = traffic::core::TrafficEngineRouteAdmissionTest;
    const auto data = MakeLinearFixture();
    TrafficEngine engine(std::vector<int>{2});
    REQUIRE(engine.Init(data.string()).has_value());
    engine.SetRespawn(false);
    Access::StopDispatcher(engine);
    engine.SpawnAgents(1, 1, {1.0}, 42);
    auto& pool = engine.GetAgentPool();
    const auto old_epoch = pool.route_epoch[0];
    REQUIRE(pool.is_waiting_route[0]);

    std::latch running(1);
    std::latch cancelled(1);
    std::latch release_running(1);
    std::atomic<bool> ran{false};
    std::atomic<bool> incorrectly_ran{false};
    std::atomic<bool> reset_done{false};
    REQUIRE(Access::Submit(engine, [&] {
        running.count_down();
        release_running.wait();
        ran.store(true);
    }, [&] { FAIL("Выполняемая задача не должна отменяться"); }));
    running.wait();
    REQUIRE(Access::Submit(engine, [&] { incorrectly_ran.store(true); },
                           [&] { cancelled.count_down(); }));
    CHECK(Access::Pending(engine) == 2);

    std::thread resetter([&] {
        Access::Reset(engine);
        reset_done.store(true);
    });
    cancelled.wait();
    CHECK(Access::Pending(engine) == 1);
    CHECK_FALSE(reset_done.load());
    release_running.count_down();
    resetter.join();

    CHECK(ran.load());
    CHECK_FALSE(incorrectly_ran.load());
    CHECK(Access::Pending(engine) == 0);
    CHECK(Access::EndpointsEmpty(engine));
    CHECK(Access::RoutesEmpty(engine));
    CHECK_FALSE(Access::HasWaiting(engine));
    CHECK(engine.GetNumAgentsConfig() == 0);
    CHECK(engine.GetActiveAgents() == 0);
    CHECK(old_epoch == 1);
    engine.Stop();
}

TEST_CASE("TrafficEngine replay generations reject old response and admit current response") {
    using Access = traffic::core::TrafficEngineRouteAdmissionTest;
    const auto data = MakeLinearFixture();
    TrafficEngine engine(std::vector<int>{2});
    REQUIRE(engine.Init(data.string()).has_value());
    engine.SetRespawn(false);
    Access::StopDispatcher(engine);

    Access::ConfigureSingleReplay(engine);
    engine.SpawnAgents(1, 1, {1.0}, 42);
    const auto first_requests = Access::TakeRequests(engine);
    REQUIRE(first_requests.size() == 1);
    const auto old_epoch = first_requests[0].epoch;
    REQUIRE(old_epoch == 1);
    auto& pool = engine.GetAgentPool();
    REQUIRE(pool.is_waiting_route[0]);
    const auto old_response = SyntheticResponse(old_epoch, 2);
    Access::Inject(engine, old_response);
    CHECK(engine.GetTotalSuccessfulRoutes() == 1);
    REQUIRE_FALSE(pool.is_waiting_route[0]);

    Access::Reset(engine);
    CHECK(Access::Pending(engine) == 0);
    CHECK(Access::EndpointsEmpty(engine));
    CHECK(Access::RoutesEmpty(engine));
    CHECK_FALSE(Access::HasWaiting(engine));
    CHECK(engine.GetNumAgentsConfig() == 0);

    Access::ConfigureSingleReplay(engine);
    engine.SpawnAgents(1, 1, {1.0}, 42);
    const auto second_requests = Access::TakeRequests(engine);
    REQUIRE(second_requests.size() == 1);
    CHECK(second_requests[0].agent_id == first_requests[0].agent_id);
    CHECK(second_requests[0].epoch == 2);
    REQUIRE(pool.is_waiting_route[0]);
    const auto replacement_epoch = second_requests[0].epoch;
    Access::Inject(engine, old_response);
    CHECK(engine.GetTotalStaleRoutes() == 1);
    CHECK(engine.GetTotalSuccessfulRoutes() == 0);
    CHECK(engine.GetTotalFailedRoutes() == 0);
    CHECK(engine.GetAgentRoute(0).empty());
    CHECK(pool.is_waiting_route[0]);
    CHECK(pool.route_epoch[0] == replacement_epoch);

    const auto new_response = SyntheticResponse(replacement_epoch, 2);
    Access::Inject(engine, new_response);
    CHECK(engine.GetTotalStaleRoutes() == 1);
    CHECK(engine.GetTotalSuccessfulRoutes() == 1);
    CHECK_FALSE(pool.is_waiting_route[0]);
    CHECK(engine.GetAgentRoute(0).size() == 3);
    engine.Stop();
}

TEST_CASE("TrafficEngine route epoch exhaustion rejects non-replay and replay generations") {
    using Access = traffic::core::TrafficEngineRouteAdmissionTest;
    const auto data = MakeLinearFixture();
    TrafficEngine engine(std::vector<int>{2});
    REQUIRE(engine.Init(data.string()).has_value());
    engine.SetRespawn(false);

    Access::SetEpochFloor(engine, std::numeric_limits<uint32_t>::max() - 1u);
    CHECK_THROWS_AS(engine.SpawnAgents(1, 1, {1.0}, 42), std::overflow_error);

    Access::SetEpochFloor(engine, std::numeric_limits<uint32_t>::max());
    Access::ConfigureSingleReplay(engine);
    CHECK_THROWS_AS(engine.SpawnAgents(1, 1, {1.0}, 42), std::overflow_error);
    engine.Stop();
}

TEST_CASE("TrafficEngine reroute keeps the exact snapshot exit and bounds retries") {
    using Access = traffic::core::TrafficEngineRouteAdmissionTest;
    const auto data = MakeLinearFixture({2, 7, 19}, 20.0f);
    TrafficEngine engine(std::vector<int>{2});
    REQUIRE(engine.Init(data.string()).has_value());
    engine.SetRespawn(false);
    Access::StopDispatcher(engine);
    engine.SpawnAgents(1, 1, {1.0}, 42);
    Access::TakeRequests(engine);
    auto& pool = engine.GetAgentPool();
    pool.waypoints[0][0] = 0;
    pool.waypoints[0][1] = 2;
    pool.total_waypoints[0] = 2;
    pool.next_waypoint_idx[0] = 1;
    const std::array<traffic::EdgeID, 3> path{0, 1, 2};
    const std::array<uint32_t, 3> entries{100, 105, 112};
    const std::array<uint32_t, 3> exits{105, 112, 131};
    Access::InstallActiveAt(engine, path, entries, exits, 0, 100, 10.0f, 10.0f);

    auto make_response = [&](const RouteRequest& request) {
        auto reply = SyntheticResponse(request.epoch, 2);
        const uint32_t x = traffic::physics::ExportRouteTime(
            request.snapshot_query_time_sec + request.source_remaining_sec);
        reply.edge_etas_sec = {100, x, x + 7};
        reply.edge_exits_sec = {x, x + 7, x + 26};
        return reply;
    };

    SUBCASE("Same occurrence with physical movement before the forecast exit") {
        const auto request = Access::SnapshotReroute(engine, 101.0, 40);
        CHECK(request.source_remaining_sec == doctest::Approx(1.0));
        pool.pos_meters[0] = 15.0f;
        Access::SetTime(engine, 101.5);
        const auto before = Snapshot(engine);
        Access::Inject(engine, make_response(request));
        const auto after = Snapshot(engine);
        CHECK(after.successful == before.successful + 1);
        CHECK(after.etas == std::vector<uint32_t>{100, 102, 109});
        CHECK(after.exits == std::vector<uint32_t>{102, 109, 128});
        CHECK(after.position == 15.0f);
        CHECK(after.velocity == 10.0f);
        CHECK(pool.edge_enter_time_sec[0] == 100);
        CHECK(after.route_progress == before.route_progress);
        CHECK(after.live == before.live);
        CHECK(after.queue == before.queue);
        CHECK(engine.GetRerouteRetries() == 0);
    }

    SUBCASE("Exact 102.49 is still valid at 102.25 despite wire exit of 102") {
        const auto request = Access::SnapshotReroute(engine, 101.49, 40);
        REQUIRE(make_response(request).edge_exits_sec[0] == 102);
        pool.pos_meters[0] = 15.0f;
        Access::SetTime(engine, 102.25);
        Access::Inject(engine, make_response(request));
        CHECK(engine.GetTotalSuccessfulRoutes() == 1);
        CHECK(engine.GetTotalDiscardedRoutes() == 0);
        CHECK(Access::Exits(engine).front() == 102);
    }

    SUBCASE("Late response after exact exit despite wire exit in the future") {
        const auto request = Access::SnapshotReroute(engine, 101.51, 40);
        REQUIRE(make_response(request).edge_exits_sec[0] == 103);
        pool.pos_meters[0] = 15.0f;
        Access::SetTime(engine, 102.75);
        Access::Inject(engine, make_response(request));
        CHECK(engine.GetTotalDiscardedRoutes() == 1);
        CHECK(engine.GetTotalSuccessfulRoutes() == 0);
        CHECK(Access::Exits(engine) == std::vector<uint32_t>(exits.begin(), exits.end()));
    }

    SUBCASE("At the boundary an agent still on the old occurrence cannot use a late suffix") {
        const auto request = Access::SnapshotReroute(engine, 101.0, 40);
        pool.pos_meters[0] = 20.0f;
        Access::SetTime(engine, 103.0);
        const auto before = Snapshot(engine);
        const auto old = make_response(request);
        Access::Inject(engine, old);
        CHECK(engine.GetTotalDiscardedRoutes() == 1);
        CHECK(Access::Retry(engine, 103).empty());
        for (uint32_t attempt = 1; attempt <= 2; ++attempt) {
            const auto retry = Access::Retry(engine, 103 + attempt);
            REQUIRE(retry.size() == 1);
            CHECK(retry.front().epoch == 40 + attempt);
            CHECK(retry.front().snapshot_query_time_sec == 103 + attempt);
            CHECK(retry.front().source_remaining_sec == 0.0);
            Access::Inject(engine, old);
            CHECK(engine.GetRerouteRetries() == attempt);
            CHECK(engine.GetTotalStaleRoutes() == attempt);
            CHECK(pool.is_waiting_route[0] == 1);
            Access::SetTime(engine, 103.25 + attempt);
            Access::Inject(engine, make_response(retry.front()));
            CHECK(engine.GetRerouteTerminalFailures() == (attempt == 2 ? 1 : 0));
        }
        CHECK(Access::Retry(engine, 106).empty());
        const auto after = Snapshot(engine);
        CHECK(after.route == before.route);
        CHECK(after.etas == before.etas);
        CHECK(after.exits == before.exits);
        CHECK(after.position == before.position);
        CHECK(after.velocity == before.velocity);
        CHECK(after.live == before.live);
        CHECK(after.queue == before.queue);
        CHECK(after.successful == before.successful);
        CHECK(after.waiting_route == 0);
    }
    engine.Stop();
}

TEST_CASE("TrafficEngine::Step rejects invalid dt before mutation") {
    const auto data = MakeLinearFixture();
    TrafficEngine engine(std::vector<int>{2});
    REQUIRE(engine.Init(data.string()).has_value());
    engine.SetRespawn(false);
    engine.SpawnAgents(1, 1, {1.0}, 42);
    const float before = engine.GetCurrentSimTime();
    for (const float dt : {-1.0f, std::numeric_limits<float>::quiet_NaN(),
                           std::numeric_limits<float>::infinity()}) {
        CHECK_THROWS_AS(engine.Step(dt), std::invalid_argument);
        CHECK(engine.GetCurrentSimTime() == before);
    }
    engine.Stop();
}

} // namespace
