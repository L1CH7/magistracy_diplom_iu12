#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/geometry_store.hpp"
#include "common/hyperbolic_cost.hpp"
#include "data_provider/kinematics_system.hpp"
#include "data_provider/scenario_generator.hpp"
#include "router/compute/oracle_field_router.hpp"
#include "router/control/graph_loader.hpp"

namespace {

TEST_CASE("Oracle heap capacity is bounded and overflow is reported") {
    traffic::router::compute::Strict8ArySoALazyHeap heap;
    REQUIRE(heap.reserve(32));
    CHECK(heap.size() == 0);
    for (uint32_t i = 0; i < 32; ++i) CHECK(heap.push({i + 1, i}));
    CHECK(heap.size() == 32);
    CHECK_FALSE(heap.push({33, 33}));
    CHECK(heap.size() == 32);
    CHECK(heap.overflowed());
    heap.clear();
    CHECK(heap.empty());
    CHECK_FALSE(heap.overflowed());
    CHECK_FALSE(heap.reserve(static_cast<std::size_t>(std::numeric_limits<uint32_t>::max())));

    traffic::router::compute::Strict8ArySoAEagerHeap eager;
    REQUIRE(eager.reserve(32));
    for (uint32_t i = 0; i < 32; ++i) CHECK(eager.push({i + 1, i}));
    CHECK(eager.size() == 32);
    CHECK_FALSE(eager.push({33, 33}));
    CHECK(eager.size() == 32);
    CHECK(eager.overflowed());
    eager.clear();
    CHECK(eager.empty());
    CHECK_FALSE(eager.overflowed());
    CHECK_FALSE(eager.reserve(static_cast<std::size_t>(std::numeric_limits<uint32_t>::max())));
}

using traffic::AbsoluteTime;
using traffic::EdgeID;
using traffic::EdgeWeight;
using traffic::ExtendedAttributes;
using traffic::NodeID;
using traffic::PenaltyScale;
using traffic::common::net::RouteRequest;
using traffic::data_provider::AgentPool;
using traffic::data_provider::AgentStatus;
using traffic::router::compute::OracleCostMode;
using traffic::router::compute::OracleFieldRouter;
using traffic::router::compute::VolumeBucket;
namespace fs = std::filesystem;

// Только искусственные данные для проверки программы, не модель реального города.
const fs::path kScratchRoot =
    "/var/tmp/scratch/aa0a7471-396a-4d64-894d-a4d3783fddae";

ExtendedAttributes MakeAttributes(float base_time = 10.0f,
                                  uint16_t visual_capacity = 100,
                                  uint16_t jam_capacity = 200) {
    ExtendedAttributes attrs{};
    attrs.speed_kmh = 36.0f;
    attrs.lanes = 2;
    attrs.highway_class = 6;
    attrs.oneway = 1;
    attrs.length_m = base_time * 10.0f;
    attrs.t_free_base = base_time;
    attrs.visual_capacity = visual_capacity;
    attrs.jam_capacity = jam_capacity;
    return attrs;
}

template <typename T>
void WriteValues(std::ofstream& out, const T* values, size_t count) {
    out.write(reinterpret_cast<const char*>(values),
              static_cast<std::streamsize>(count * sizeof(T)));
}

template <typename T, size_t N>
void WriteValues(std::ofstream& out, const std::array<T, N>& values) {
    WriteValues(out, values.data(), values.size());
}

std::ofstream BinaryFile(const fs::path& path) {
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(path, std::ios::binary | std::ios::out);
    return out;
}

struct CorridorFixture {
    // Два коридора 0 -> 1 -> 3 и 0 -> 2 -> 3, возврат 3 -> 0.
    // Без нагрузки первый занимает 80 с, второй — 90 с.
    std::array<EdgeID, 5> row_ptr{0, 2, 3, 4, 5};
    std::array<NodeID, 5> col_ind{1, 2, 3, 3, 0};
    std::array<EdgeWeight, 5> weights{40, 50, 40, 40, 40};
    std::array<PenaltyScale, 4> k_magic{0, 1u << 19, 0, 0};
    std::array<ExtendedAttributes, 4> attributes{
        MakeAttributes(40), MakeAttributes(40),
        MakeAttributes(50), MakeAttributes(40)};
    std::array<uint16_t, 4> zone_labels{0, 0, 0, 1};

    traffic::GraphView View() const {
        return {row_ptr.data(), col_ind.data(), weights.data()};
    }

    void Write(const fs::path& directory, bool temporal_target_suffix = false) const {
        // Не перезаписываем существующий набор или данные пользователя.
        if (fs::exists(directory) && !fs::is_empty(directory)) {
            throw std::runtime_error("Каталог набора должен быть новым или пустым: " +
                                     directory.string());
        }
        fs::create_directories(directory);
        const std::array<uint32_t, 2> header{4, 5};
        auto fixture_weights = weights;
        if (temporal_target_suffix) {
            fixture_weights[0] = 45;
            fixture_weights[2] = 45;
        }
        {
            auto out = BinaryFile(directory / "csr.bin");
            WriteValues(out, header);
            WriteValues(out, row_ptr);
            WriteValues(out, col_ind);
            WriteValues(out, fixture_weights);
        }
        {
            // Точное транспонирование исходного CSR с сохранением весов.
            const std::array<EdgeID, 5> reverse_rows{0, 1, 2, 3, 5};
            const std::array<NodeID, 5> reverse_columns{3, 0, 0, 1, 2};
            const std::array<EdgeWeight, 5> reverse_weights{
                fixture_weights[4], fixture_weights[0], fixture_weights[1], fixture_weights[2], fixture_weights[3]};
            auto out = BinaryFile(directory / "csr_rev.bin");
            WriteValues(out, header);
            WriteValues(out, reverse_rows);
            WriteValues(out, reverse_columns);
            WriteValues(out, reverse_weights);
        }
        {
            auto out = BinaryFile(directory / "zone_labels.bin");
            if (temporal_target_suffix) {
                const std::array<uint16_t, 4> labels{0, 1, 0, 1};
                WriteValues(out, labels);
            } else {
                WriteValues(out, zone_labels);
            }
        }
        {
            // Размер 512 требуется текущим загрузчиком; каждый ID существует.
            std::array<NodeID, 512> hubs{};
            hubs.fill(3);
            hubs[0] = 0;
            auto out = BinaryFile(directory / "hub_nodes.bin");
            WriteValues(out, hubs);
        }
        {
            auto out = BinaryFile(directory / "k_magic.bin");
            WriteValues(out, k_magic);
        }
        {
            // Заголовок атрибутов занимает 8 байт, как в RouterManager.
            const std::array<uint32_t, 2> attribute_header{4, 5};
            auto out = BinaryFile(directory / "attributes.bin");
            WriteValues(out, attribute_header);
            WriteValues(out, attributes);
        }
        {
            const std::array<uint32_t, 2> geometry_header{4, 8};
            const std::array<uint32_t, 5> offsets{0, 2, 4, 6, 8};
            std::array<traffic::common::Point2D, 8> points{};
            std::array<float, 8> lengths{};
            for (size_t edge = 0; edge < attributes.size(); ++edge) {
                const float y = static_cast<float>(edge) * 0.001f;
                points[2 * edge] = {1.0f, 1.0f + y};
                points[2 * edge + 1] = {1.0036f, 1.0f + y};
                lengths[2 * edge] = 0.0f;
                lengths[2 * edge + 1] = attributes[edge].length_m;
            }
            auto out = BinaryFile(directory / "geometry_flat.bin");
            WriteValues(out, geometry_header);
            WriteValues(out, offsets);
            // GeometryStore выравнивает массив точек на 8 байт.
            const uint32_t padding = 0;
            WriteValues(out, &padding, 1);
            WriteValues(out, points);
            WriteValues(out, lengths);
        }
        {
            std::ofstream out(directory / "SYNTHETIC_FIXTURE.txt");
            out.exceptions(std::ios::badbit | std::ios::failbit);
            out << "ИСКУССТВЕННЫЙ ПРОВЕРОЧНЫЙ ГРАФ: 4 узла, 5 переходов.\n"
                   "Не Казань, не реальная дорожная сеть и не калиброванный спрос.\n"
                   "Повторяющиеся 512 хабов нужны только формату загрузчика.\n"
                   "Набор проверяет интеграцию программы, не доказывает DSO/UE.\n";
        }
    }
};

fs::path NewFixturePath() {
    static std::atomic<uint32_t> sequence{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return kScratchRoot /
           ("oracle-test-" + std::to_string(stamp) + "-" +
            std::to_string(sequence.fetch_add(1)));
}

void CheckRoute(const traffic::RoutingResult& result,
                const std::vector<NodeID>& expected_path,
                AbsoluteTime start, uint32_t travel_time) {
    REQUIRE(result.total_weight != traffic::INF_WEIGHT);
    CHECK(result.path == expected_path);
    REQUIRE(result.etas.size() == result.path.size());
    CHECK(result.etas.front() == start);
    REQUIRE(result.exits.size() == result.path.size());
    CHECK(result.exits.back() == start + travel_time);
    for (size_t i = 0; i < result.path.size(); ++i) {
        CHECK(result.etas[i] <= result.exits[i]);
        if (i + 1 < result.path.size()) CHECK(result.exits[i] == result.etas[i + 1]);
    }
    CHECK(result.total_weight == travel_time);
    CHECK(std::is_sorted(result.etas.begin(), result.etas.end()));
    auto unique_nodes = result.path;
    std::sort(unique_nodes.begin(), unique_nodes.end());
    CHECK(std::adjacent_find(unique_nodes.begin(), unique_nodes.end()) ==
          unique_nodes.end());
}

// Независимая проверка: виртуальный буфер не занимает физическое ребро.
// Не вызываем IsDriving, чтобы не повторить проверяемую ошибку классификации.
std::array<uint32_t, 3> CountPhysicalAgents(const AgentPool& pool) {
    std::array<uint32_t, 3> result{};
    for (size_t agent = 0; agent < pool.Size(); ++agent) {
        if (pool.status[agent] == AgentStatus::ACTIVE_FREE_FLOW ||
            pool.status[agent] == AgentStatus::ACTIVE_QUEUE) {
            REQUIRE(pool.current_edge[agent] < result.size());
            ++result[pool.current_edge[agent]];
        }
    }
    return result;
}

struct VirtualBufferFixture {
    AgentPool pool;
    traffic::data_provider::RouteArena arena;
    std::array<uint32_t, 3> live{0, 2, 0};
    std::array<uint32_t, 3> peaks{0, 2, 0};
    std::array<std::atomic<uint32_t>, 3> queued{};
    std::array<float, 3> lengths{100.0f, 100.0f, 200.0f};
    std::array<ExtendedAttributes, 3> attributes{
        MakeAttributes(10, 2, 10), MakeAttributes(10, 2, 10), MakeAttributes(10, 2, 10)};
    traffic::data_provider::PhysicsContext context;

    explicit VirtualBufferFixture(float virtual_position = 100.0f) {
        pool.Allocate(2);
        const std::array<EdgeID, 2> path{1, 2};
        const std::array<AbsoluteTime, 2> eta{100, 110};
        for (size_t agent = 0; agent < pool.Size(); ++agent) {
            arena.UpdateRoute(static_cast<uint32_t>(agent), path, eta);
            pool.current_edge[agent] = 1;
            pool.inv_edge_length_m[agent] = 1.0f / lengths[1];
            pool.status[agent] = AgentStatus::ACTIVE_QUEUE;
            pool.in_queue[agent] = 1;
            pool.total_waypoints[agent] = 2;
            pool.next_waypoint_idx[agent] = 1;
            pool.waypoints[agent][0] = 1;
            pool.waypoints[agent][1] = 2;
        }
        // Первый агент остаётся физическим и сохраняет собственное место в очереди.
        pool.spillback_start_time_sec[0] = 100;
        pool.pos_meters[0] = 0.0f;
        // Второй переводится в VB настоящей производственной процедурой.
        pool.spillback_start_time_sec[1] = 1;
        pool.pos_meters[1] = virtual_position;
        (void)pool.EnqueueSpillbackWait(1);
        queued[1].store(2);
        attributes[2].length_m = lengths[2];
        context.live_volumes = live.data();
        context.max_volumes = peaks.data();
        context.queue_volumes = queued.data();
        context.edge_lengths_m = lengths.data();
        context.edge_attributes = attributes.data();
        context.current_time_sec = 100;
        context.deadlock_mitigation_enabled = true;
        context.deadlock_mitigation_mode = 0;
        context.time_to_teleport_sec = 10.0f;
        context.meso_jam_threshold_pct = 0.70f;
    }

    void CheckEntry() const {
        CHECK(pool.status[1] == AgentStatus::VIRTUAL_BUFFER);
        CHECK(pool.current_edge[1] == 1);
        CHECK(pool.in_queue[1] == 0);
        CHECK(live[1] == 1);
        CHECK(live[2] == 0);
        CHECK(live == CountPhysicalAgents(pool));
        CHECK(queued[1].load() == 1);
        CHECK(queued[2].load() == 0);
        CHECK(pool.virtual_buffer_queue == std::vector<uint32_t>{1});
    }
};

} // namespace

TEST_CASE("Oracle: UE and SO share physical time while SO adds only marginal cost") {
    OracleFieldRouter oracle;
    std::array<uint32_t, 1> live{4};
    std::array<PenaltyScale, 1> k_magic{1u << 20};
    const std::array<ExtendedAttributes, 1> attributes{MakeAttributes(10, 2, 8)};
    oracle.SetEdgeAttributes(attributes.data());
    oracle.SetLiveVolumes(live.data());

    CHECK(oracle.GetCostMode() == OracleCostMode::SystemOptimal);
    const auto so = oracle.ComputeEdgeCosts<true>(0, 10, 0, nullptr, k_magic.data());
    oracle.SetCostMode(OracleCostMode::UserEquilibrium);
    CHECK(oracle.GetCostMode() == OracleCostMode::UserEquilibrium);
    const auto ue = oracle.ComputeEdgeCosts<true>(0, 10, 0, nullptr, k_magic.data());

    CHECK(so.first == ue.first);
    CHECK(so.first == 16);
    CHECK(ue.second == 16);
    CHECK(so.second >= ue.second);
    CHECK(so.second == 34);
}

TEST_CASE("Oracle: zero occupancy gives equal physical and selection costs") {
    OracleFieldRouter oracle;
    std::array<uint32_t, 1> live{0};
    std::array<PenaltyScale, 1> k_magic{1u << 20};
    const std::array<ExtendedAttributes, 1> attributes{MakeAttributes(10, 2, 8)};
    oracle.SetLiveVolumes(live.data());
    oracle.SetEdgeAttributes(attributes.data());

    const auto so = oracle.ComputeEdgeCosts<true>(0, 10, 0, nullptr, k_magic.data());
    oracle.SetCostMode(OracleCostMode::UserEquilibrium);
    const auto ue = oracle.ComputeEdgeCosts<true>(0, 10, 0, nullptr, k_magic.data());
    CHECK(so == ue);
    CHECK(ue.first == 10);
    CHECK(ue.second == 10);
}

TEST_CASE("Oracle: bucket is authoritative when valid and is never mutated") {
    OracleFieldRouter oracle;
    std::array<uint32_t, 1> live{100};
    std::array<PenaltyScale, 1> k_magic{0};
    const std::array<ExtendedAttributes, 1> attributes{MakeAttributes(10, 2, 8)};
    VolumeBucket buckets[1];
    buckets[0].store_epoch_average(0, 4.0f);
    const uint64_t state_before = buckets[0].states[0].load();
    const uint32_t volume_before = buckets[0].volumes[0].load();
    oracle.SetEdgeAttributes(attributes.data());
    oracle.SetLiveVolumes(live.data());

    const auto cost = oracle.ComputeEdgeCosts<true>(0, 10, 0, buckets, k_magic.data());
    CHECK(cost.first == 16);
    CHECK(cost.second == 34);
    CHECK(buckets[0].states[0].load() == state_before);
    CHECK(buckets[0].volumes[0].load() == volume_before);
}

TEST_CASE("Oracle: TrafficEnabled false ignores dynamic inputs") {
    OracleFieldRouter oracle;
    std::array<uint32_t, 1> live{100};
    std::array<PenaltyScale, 1> k_magic{1u << 20};
    const std::array<ExtendedAttributes, 1> attributes{MakeAttributes(10, 2, 8)};
    oracle.SetEdgeAttributes(attributes.data());
    oracle.SetLiveVolumes(live.data(), 3);
    for (const auto mode : {OracleCostMode::SystemOptimal, OracleCostMode::UserEquilibrium}) {
        oracle.SetCostMode(mode);
        const auto cost = oracle.ComputeEdgeCosts<false>(0, 10, 0, nullptr, k_magic.data());
        CHECK(cost.first == 10);
        CHECK(cost.second == 10);
        const auto zero_base = oracle.ComputeEdgeCosts<false>(0, 0, 0, nullptr, k_magic.data());
        CHECK(zero_base.first == 10);
        CHECK(zero_base.second == 10);
    }
}

TEST_CASE("Oracle: temporal portal suffix preserves fractional physical arrival") {
    CorridorFixture fixture;
    fixture.weights[0] = 45;
    fixture.weights[1] = 200;
    fixture.weights[2] = 45;
    fixture.zone_labels = {0, 1, 0, 1};
    fixture.attributes[1] = MakeAttributes(40.25f, 100, 200);
    fixture.attributes[3] = MakeAttributes(45.0f, 100, 200);
    const auto directory = NewFixturePath();
    fixture.Write(directory, true);

    OracleFieldRouter oracle;
    REQUIRE(oracle.Init(directory.string(), fixture.View(), 4, nullptr,
                        fixture.attributes.data()));
    std::array<VolumeBucket, 4> buckets;
    for (auto& bucket : buckets)
        for (uint32_t epoch = 0; epoch < 32; ++epoch)
            bucket.store_epoch_average(epoch, 0.0f);
    for (uint32_t epoch = 0; epoch < 32; ++epoch) {
        buckets[1].store_epoch_average(epoch, 0.0f);
        buckets[2].store_epoch_average(epoch, 0.0f);
        buckets[3].store_epoch_average(epoch, epoch == 0 ? 0.0f : 150.0f);
    }

    traffic::router::compute::TemporalPolicyGeneration generation;
    REQUIRE(oracle.BuildTemporalPolicyZone(generation, 7, 1, 0, 0.0, 0.0,
                1, 11, 13, buckets.data(), buckets.size()));
    REQUIRE(generation.fifo_violations == 0);

    const auto early = oracle.RouteTemporalPolicy(
        generation, 0, 3, 0, buckets.data(), buckets.size(), 1);
    const auto late = oracle.RouteTemporalPolicy(
        generation, 0, 3, 100, buckets.data(), buckets.size(), 1);
    REQUIRE(early.status == traffic::router::compute::TemporalPolicyStatus::HitWithSpatialSuffix);
    REQUIRE(late.status == traffic::router::compute::TemporalPolicyStatus::HitWithSpatialSuffix);
    CHECK(early.route.path == std::vector<NodeID>{0, 1, 3});
    CHECK(late.route.path == std::vector<NodeID>{0, 1, 3});
    CHECK(early.route.etas == std::vector<AbsoluteTime>{0, 40, 80});
    CHECK(early.route.exits == std::vector<AbsoluteTime>{40, 80, 125});
    CHECK(late.route.etas == std::vector<AbsoluteTime>{100, 140, 180});
    CHECK(late.route.exits == std::vector<AbsoluteTime>{140, 180, 279});
    CHECK(early.route.physical_finish_sec == doctest::Approx(125.25));
    CHECK(late.route.physical_finish_sec == doctest::Approx(279.25));
    CHECK(early.route.total_weight == 125);
    CHECK(late.route.total_weight == 179);
}

TEST_CASE("Oracle: temporal suffix rejects physical ETA beyond AbsoluteTime max") {
    CorridorFixture fixture;
    fixture.weights[0] = 45;
    fixture.weights[1] = 200;
    fixture.weights[2] = 45;
    fixture.zone_labels = {0, 1, 0, 1};
    fixture.attributes[1] = MakeAttributes(40.25f, 100, 200);
    fixture.attributes[3] = MakeAttributes(45.0f, 100, 200);
    const auto directory = NewFixturePath();
    fixture.Write(directory, true);

    OracleFieldRouter oracle;
    REQUIRE(oracle.Init(directory.string(), fixture.View(), 4, nullptr,
                        fixture.attributes.data()));
    using Policy = traffic::router::compute::TemporalZonePolicy;
    constexpr auto absolute_max = std::numeric_limits<AbsoluteTime>::max();
    const auto first_epoch = static_cast<std::uint32_t>(std::floor(
        (static_cast<double>(absolute_max) - 1000.0) / Policy::kSlotWidthSeconds));
    const double forecast_start = traffic::router::compute::bucket_start_time(first_epoch);
    const auto start = static_cast<AbsoluteTime>(std::llround(
        forecast_start + 990.0));
    REQUIRE(start < absolute_max);
    std::array<VolumeBucket, 4> buckets;
    for (auto& bucket : buckets)
        for (std::size_t slot = 0; slot < Policy::kSlots; ++slot)
            bucket.store_epoch_average(first_epoch + static_cast<std::uint32_t>(slot), 0.0f);

    traffic::router::compute::TemporalPolicyGeneration generation;
    REQUIRE(oracle.BuildTemporalPolicyZone(generation, 9, 1, first_epoch,
                forecast_start, forecast_start, 1, 11, 13,
                buckets.data(), buckets.size()));
    const auto result = oracle.RouteTemporalPolicy(
        generation, 0, 3, start, buckets.data(), buckets.size(), 1);
    CHECK(result.status == traffic::router::compute::TemporalPolicyStatus::OutOfHorizon);
}

TEST_CASE("Oracle: full binary fixture loads through production graph and geometry readers") {
    const CorridorFixture fixture;
    const auto directory = NewFixturePath();
    fixture.Write(directory);
    INFO("Искусственный набор: " << directory.string());
    traffic::router::control::MappedGraph mapped;
    REQUIRE(mapped.load(directory.string()));
    REQUIRE(mapped.geometry_store);
    CHECK(mapped.geometry_store->num_edges() == 4);
    REQUIRE(mapped.attributes_region);
    REQUIRE(mapped.kmagic_region);
    CHECK(mapped.attributes_region->size() == 8 + 4 * sizeof(ExtendedAttributes));
    for (NodeID node = 0; node < 4; ++node) {
        const auto geometry = mapped.geometry_store->get_geometry(node);
        REQUIRE(geometry.points.size() == 2);
        REQUIRE(geometry.accum_lens.size() == 2);
        CHECK(geometry.accum_lens.front() == 0.0f);
        CHECK(geometry.accum_lens.back() == fixture.attributes[node].length_m);
        CHECK(mapped.view.row_ptr[node] == fixture.row_ptr[node]);
    }
    for (EdgeID edge = 0; edge < 5; ++edge) {
        CHECK(mapped.view.col_ind[edge] == fixture.col_ind[edge]);
        CHECK(mapped.view.static_weights[edge] == fixture.weights[edge]);
    }
}

TEST_CASE("Oracle: spatial field and local routes apply policy cost, preserve ETA, and do not mutate forecast") {
    for (const bool one_zone : {false, true}) {
        CAPTURE(one_zone);
        CorridorFixture fixture;
        fixture.weights[1] = 55;
        fixture.attributes[1] = MakeAttributes(40, 2, 8);
        if (one_zone) fixture.zone_labels.fill(1);
        const auto directory = NewFixturePath();
        fixture.Write(directory);
        INFO("Искусственный набор: " << directory.string());

        OracleFieldRouter so;
        OracleFieldRouter ue;
        ue.SetCostMode(OracleCostMode::UserEquilibrium);
        REQUIRE(so.Init(directory.string(), fixture.View(), 4, nullptr, fixture.attributes.data()));
        REQUIRE(ue.Init(directory.string(), fixture.View(), 4, nullptr, fixture.attributes.data()));
        CHECK(so.GetCostMode() == OracleCostMode::SystemOptimal);
        CHECK(ue.GetCostMode() == OracleCostMode::UserEquilibrium);
        CHECK(!so.HasTimeAxis());
        CHECK(!ue.HasTimeAxis());

        std::array<uint32_t, 4> live{0, 3, 0, 0};
        std::array<VolumeBucket, 4> so_buckets;
        std::array<VolumeBucket, 4> ue_buckets;
        so_buckets[0].store_epoch_average(5, 3.0f);
        ue_buckets[0].store_epoch_average(5, 3.0f);
        so.SetLiveVolumes(live.data());
        ue.SetLiveVolumes(live.data());
        constexpr AbsoluteTime start = 600;
        so.UpdatePotentialField(so_buckets.data(), fixture.k_magic.data(), start);
        ue.UpdatePotentialField(ue_buckets.data(), fixture.k_magic.data(), start);
        const auto so_state = so_buckets[0].states[5].load();
        const auto ue_state = ue_buckets[0].states[5].load();

        uint32_t so_steps = 0;
        uint32_t ue_steps = 0;
        uint32_t so_zone_nodes = 0;
        uint32_t ue_zone_nodes = 0;
        const auto so_result = so.Route<true, true>(
            0, 3, start, so_buckets.data(), fixture.k_magic.data(), &so_steps, &so_zone_nodes);
        const auto ue_result = ue.Route<true, true>(
            0, 3, start, ue_buckets.data(), fixture.k_magic.data(), &ue_steps, &ue_zone_nodes);

        CheckRoute(so_result, {0, 2, 3}, start, 130);
        CheckRoute(ue_result, {0, 1, 3}, start, 130);
        CHECK(so_result.etas == std::vector<AbsoluteTime>{600, 640, 690});
        CHECK(ue_result.etas == std::vector<AbsoluteTime>{600, 640, 690});
        CHECK(so_buckets[0].states[5].load() == so_state);
        CHECK(ue_buckets[0].states[5].load() == ue_state);
        const auto edge_cost = [&fixture](NodeID entered, EdgeWeight weight, float occupancy) {
            return traffic::physics::ComputeRoutingEdgeCost(
                occupancy, weight, &fixture.attributes[entered]);
        };
        const auto node1_cost = edge_cost(1, fixture.weights[0], static_cast<float>(live[1]));
        const auto node2_cost = edge_cost(2, fixture.weights[1], static_cast<float>(live[2]));
        const auto node3_from1_cost = edge_cost(3, fixture.weights[2], static_cast<float>(live[3]));
        const auto node3_from2_cost = edge_cost(3, fixture.weights[3], static_cast<float>(live[3]));
        const uint32_t so_via_node1 = traffic::physics::RoundRoutingSeconds(node1_cost.cost_so_sec) +
                                      traffic::physics::RoundRoutingSeconds(node3_from1_cost.cost_so_sec);
        const uint32_t ue_via_node1 = traffic::physics::RoundRoutingSeconds(node1_cost.tau_phys_sec) +
                                      traffic::physics::RoundRoutingSeconds(node3_from1_cost.tau_phys_sec);
        const uint32_t via_node2 = traffic::physics::RoundRoutingSeconds(node2_cost.tau_phys_sec) +
                                   traffic::physics::RoundRoutingSeconds(node3_from2_cost.tau_phys_sec);
        CHECK(so_via_node1 == 124);
        CHECK(ue_via_node1 == 90);
        CHECK(via_node2 == 95);
        // Reverse CSR potential is min(edge cost + downstream potential): the SO tax selects 95,
        // while UE selects the loaded corridor at 90. Costs come from the shared clipped helper.
        CHECK(so.GetPotential(1, 0) == std::min(so_via_node1, via_node2));
        CHECK(ue.GetPotential(1, 0) == std::min(ue_via_node1, via_node2));
        if (one_zone) {
            CHECK(so_steps == 0);
            CHECK(ue_steps == 0);
            CHECK(so_zone_nodes > 0);
            CHECK(ue_zone_nodes > 0);
        } else {
            CHECK(so_steps > 0);
            CHECK(ue_steps > 0);
        }
        CheckRoute(so.Route<false>(0, 3, start, nullptr, fixture.k_magic.data()),
                   {0, 1, 3}, start, 120);
        CheckRoute(ue.Route<false>(0, 3, start, nullptr, fixture.k_magic.data()),
                   {0, 1, 3}, start, 120);
    }
}

TEST_CASE("Oracle: fresh zero-load field yields identical routes and start-time-aware ETA") {
    const CorridorFixture fixture;
    const auto directory = NewFixturePath();
    fixture.Write(directory);
    OracleFieldRouter so;
    OracleFieldRouter ue;
    ue.SetCostMode(OracleCostMode::UserEquilibrium);
    REQUIRE(so.Init(directory.string(), fixture.View(), 4, nullptr, fixture.attributes.data()));
    REQUIRE(ue.Init(directory.string(), fixture.View(), 4, nullptr, fixture.attributes.data()));
    std::array<uint32_t, 4> live{};
    so.SetLiveVolumes(live.data());
    ue.SetLiveVolumes(live.data());
    so.UpdatePotentialField(nullptr, fixture.k_magic.data());
    ue.UpdatePotentialField(nullptr, fixture.k_magic.data());
    const auto so_route = so.Route<true>(0, 3, 17, nullptr, fixture.k_magic.data());
    const auto ue_route = ue.Route<true>(0, 3, 17, nullptr, fixture.k_magic.data());
    CheckRoute(so_route, {0, 1, 3}, 17, 120);
    CHECK(so_route.path == ue_route.path);
    CHECK(so_route.etas == ue_route.etas);
    CHECK(so_route.exits == ue_route.exits);
    CHECK(so_route.total_weight == ue_route.total_weight);
    CheckRoute(so.Route<true>(3, 3, 17), {3}, 17, 40);
}

TEST_CASE("Scenario: seed reproduces two-waypoint OD and initialized properties without hubs") {
    constexpr uint32_t count = 64;
    constexpr uint32_t max_edges = 257;
    AgentPool first;
    AgentPool same;
    AgentPool different;
    std::vector<RouteRequest> requests;
    std::vector<RouteRequest> repeated;
    std::vector<RouteRequest> changed;
    traffic::data_provider::ScenarioGenerator::SpawnRandomAgents(
        first, count, max_edges, 3, requests, nullptr, 123, {1.0}, 42);
    traffic::data_provider::ScenarioGenerator::SpawnRandomAgents(
        same, count, max_edges, 3, repeated, nullptr, 123, {1.0}, 42);
    traffic::data_provider::ScenarioGenerator::SpawnRandomAgents(
        different, count, max_edges, 3, changed, nullptr, 123, {1.0}, 43);
    REQUIRE(first.Size() == count);
    REQUIRE(same.Size() == count);
    REQUIRE(different.Size() == count);
    REQUIRE(requests.size() == count);
    REQUIRE(repeated.size() == count);
    REQUIRE(changed.size() == count);
    CHECK(first.current_edge == same.current_edge);
    CHECK(first.waypoints == same.waypoints);
    CHECK(first.total_waypoints == same.total_waypoints);
    CHECK(first.next_waypoint_idx == same.next_waypoint_idx);
    CHECK(first.status == same.status);
    CHECK(first.is_waiting_route == same.is_waiting_route);
    CHECK(first.route_epoch == same.route_epoch);
    CHECK(first.route_progress_idx == same.route_progress_idx);
    CHECK(first.edge_enter_time_sec == same.edge_enter_time_sec);
    CHECK(first.pos_meters == same.pos_meters);
    CHECK(first.velocity_mps == same.velocity_mps);
    CHECK(first.inv_edge_length_m == same.inv_edge_length_m);
    CHECK(first.home_edge == same.home_edge);
    CHECK(first.work_edge == same.work_edge);
    CHECK(first.population_type == same.population_type);
    CHECK(first.schedule_offset_sec == same.schedule_offset_sec);
    CHECK(first.in_queue == same.in_queue);
    CHECK(first.spillback_start_time_sec == same.spillback_start_time_sec);
    CHECK(first.virtual_buffer_entry_time_sec == same.virtual_buffer_entry_time_sec);
    CHECK(first.virtual_buffer_edges_count == same.virtual_buffer_edges_count);
    bool od_changed = false;
    for (uint32_t agent = 0; agent < count; ++agent) {
        const auto& request = requests[agent];
        const auto& copy = repeated[agent];
        CAPTURE(agent);
        CHECK(request.agent_id == agent);
        CHECK(request.agent_id == copy.agent_id);
        CHECK(request.epoch == copy.epoch);
        REQUIRE(request.num_waypoints == 2);
        REQUIRE(copy.num_waypoints == 2);
        CHECK(request.asf == 3);
        CHECK(request.asf == copy.asf);
        CHECK(request.current_time_sec == 123);
        CHECK(request.current_time_sec == copy.current_time_sec);
        CHECK(request.waypoints[0] == copy.waypoints[0]);
        CHECK(request.waypoints[1] == copy.waypoints[1]);
        CHECK(request.waypoints[0] > 0);
        CHECK(request.waypoints[1] > 0);
        CHECK(request.waypoints[0] < max_edges);
        CHECK(request.waypoints[1] < max_edges);
        CHECK(request.waypoints[0] != request.waypoints[1]);
        CHECK(first.current_edge[agent] == request.waypoints[0]);
        CHECK(first.waypoints[agent][1] == request.waypoints[1]);
        CHECK(first.status[agent] == AgentStatus::INACTIVE);
        CHECK(first.is_waiting_route[agent] == 1);
        od_changed |= request.waypoints[0] != changed[agent].waypoints[0] ||
                      request.waypoints[1] != changed[agent].waypoints[1];
    }
    CHECK(od_changed);
    // Без HubScenarioManager свойства населения остаются начальными значениями;
    // этот тест не заявляет воспроизводимость случайных расписаний населения.
}

TEST_CASE("Physics: clipped Davidson tau drives velocity and ETA across regimes") {
    using traffic::data_provider::ComputeEdgeEntrySpeed;
    using traffic::physics::ComputeHyperbolicTravelTime;
    using traffic::physics::DavidsonJByClass;
    using traffic::physics::RoundRoutingSeconds;

    constexpr float length_m = 100.0f;
    const std::array<traffic::EdgeWeight, 1> weights{30};
    traffic::data_provider::PhysicsContext fallback_context;
    fallback_context.static_weights = weights.data();
    CHECK(ComputeEdgeEntrySpeed(0, fallback_context, length_m) ==
          doctest::Approx(15.0f));

    std::array<ExtendedAttributes, 1> fallback_attributes{MakeAttributes(10.0f)};
    fallback_context.edge_attributes = fallback_attributes.data();
    CHECK(ComputeEdgeEntrySpeed(0, fallback_context, length_m) ==
          doctest::Approx(10.0f));

    constexpr float t0 = 10.0f;
    constexpr float c_vis = 2.0f;
    constexpr float c_jam = 6.0f;
    constexpr float j = 1.2f;
    const std::array<float, 1> lengths{length_m};
    const std::array<traffic::EdgeWeight, 1> regime_weights{10};
    std::array<ExtendedAttributes, 1> attributes{MakeAttributes(t0, c_vis, c_jam)};
    std::array<uint32_t, 1> live{};
    std::array<std::atomic<uint32_t>, 1> queued{};
    traffic::data_provider::PhysicsContext context;
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.static_weights = regime_weights.data();
    context.edge_lengths_m = lengths.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;

    AgentPool pool;
    pool.Allocate(1);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 1> path{0};
    const std::array<AbsoluteTime, 1> eta{0};
    arena.UpdateRoute(0, path, eta);
    pool.current_edge[0] = 0;
    pool.inv_edge_length_m[0] = 1.0f / length_m;
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;
    traffic::data_provider::KinematicsSystem physics(pool, arena);

    struct RegimeSample {
        uint32_t volume;
        float expected_tau;
    };
    const std::array<RegimeSample, 4> samples{{
        {1, t0},
        {3, static_cast<float>(ComputeHyperbolicTravelTime(3, t0, c_vis, c_jam, j))},
        {5, static_cast<float>(ComputeHyperbolicTravelTime(5, t0, c_vis, c_jam, j))},
        {6, 8.0f * t0},
    }};

    for (const auto& sample : samples) {
        CAPTURE(sample.volume);
        live[0] = sample.volume;
        pool.pos_meters[0] = 0.0f;
        pool.velocity_mps[0] = 0.0f;
        const float tau = static_cast<float>(ComputeHyperbolicTravelTime(
            static_cast<float>(sample.volume), t0, c_vis, c_jam, j));
        const float expected_speed = length_m / tau;
        CHECK(tau == doctest::Approx(sample.expected_tau));
        CHECK(ComputeEdgeEntrySpeed(0, context, length_m) ==
              doctest::Approx(expected_speed));
        CHECK((tau * ComputeEdgeEntrySpeed(0, context, length_m)) ==
              doctest::Approx(length_m));

        physics.AdvanceKinematics(1.0f, context);
        CHECK(pool.velocity_mps[0] == doctest::Approx(expected_speed));
        CHECK(pool.pos_meters[0] == doctest::Approx(expected_speed));
        CHECK(pool.current_edge[0] == 0);
        CHECK(RoundRoutingSeconds(tau) ==
              RoundRoutingSeconds(length_m / pool.velocity_mps[0]));
    }

    const float below_clip_volume =
        c_jam - (j * (c_jam - c_vis)) / (7.0f + j);
    const float before_jam = static_cast<float>(ComputeHyperbolicTravelTime(
        below_clip_volume, t0, c_vis, c_jam, j));
    const float at_clip_volume = static_cast<float>(ComputeHyperbolicTravelTime(
        std::nextafter(below_clip_volume, c_jam), t0, c_vis, c_jam, j));
    const float at_jam = static_cast<float>(ComputeHyperbolicTravelTime(
        c_jam, t0, c_vis, c_jam, j));
    CHECK(before_jam == doctest::Approx(8.0f * t0));
    CHECK(at_clip_volume == doctest::Approx(8.0f * t0));
    CHECK(at_jam == doctest::Approx(8.0f * t0));
    CHECK(at_jam == doctest::Approx(before_jam));
    CHECK(DavidsonJByClass(attributes[0].highway_class) == doctest::Approx(j));
}

TEST_CASE("Physics boundary regression: float32 edge length 41 completes exactly once") {
    AgentPool pool;
    pool.Allocate(1);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 1> path{0};
    const std::array<AbsoluteTime, 1> eta{0};
    arena.UpdateRoute(0, path, eta);
    pool.current_edge[0] = 0;
    pool.route_progress_idx[0] = 0;
    pool.pos_meters[0] = 0.0f;
    pool.inv_edge_length_m[0] = 1.0f / 41.0f;
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;

    const std::array<float, 1> lengths{41.0f};
    std::array<uint32_t, 1> live{1};
    std::array<std::atomic<uint32_t>, 1> queued{};
    const std::array<ExtendedAttributes, 1> attributes{MakeAttributes(1.0f, 100, 100)};
    std::vector<uint32_t> completed;
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.completed_agents_out = &completed;
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.0f, context);
    CHECK(pool.pos_meters[0] == doctest::Approx(41.0f));
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0});
    CHECK(physics.ProcessTransitions(context) == 1);
    CHECK(pool.status[0] == AgentStatus::INACTIVE);
    CHECK(live[0] == 0);
    CHECK(completed == std::vector<uint32_t>{0});
    CHECK(physics.ProcessTransitions(context) == 0);
    CHECK(completed == std::vector<uint32_t>{0});
}

TEST_CASE("Physics boundary regression: float32 residual dt crosses 41m into 13m") {
    AgentPool pool;
    pool.Allocate(1);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> path{0, 1};
    const std::array<AbsoluteTime, 2> eta{0, 1};
    arena.UpdateRoute(0, path, eta);
    pool.current_edge[0] = 0;
    pool.route_progress_idx[0] = 0;
    pool.pos_meters[0] = 0.0f;
    pool.inv_edge_length_m[0] = 1.0f / 41.0f;
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;

    const std::array<float, 2> lengths{41.0f, 13.0f};
    std::array<uint32_t, 2> live{1, 0};
    std::array<std::atomic<uint32_t>, 2> queued{};
    const std::array<ExtendedAttributes, 2> attributes{
        MakeAttributes(1.0f, 100, 100), MakeAttributes(1.0f, 100, 100)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.25f, context);
    CHECK(pool.pos_meters[0] == doctest::Approx(41.0f));
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0});
    CHECK(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 1);
    CHECK(pool.route_progress_idx[0] == 1);
    CHECK(pool.pos_meters[0] == doctest::Approx(3.25f));
    CHECK(live == std::array<uint32_t, 2>{0, 1});
}

TEST_CASE("Physics boundary regression: remaining dt uses the receiving edge speed") {
    AgentPool pool;
    pool.Allocate(1);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> path{0, 1};
    const std::array<AbsoluteTime, 2> eta{0, 1};
    arena.UpdateRoute(0, path, eta);
    pool.current_edge[0] = 0;
    pool.route_progress_idx[0] = 0;
    pool.pos_meters[0] = 90.0f;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;

    std::array<float, 2> lengths{100.0f, 200.0f};
    std::array<uint32_t, 2> live{1, 0};
    std::array<std::atomic<uint32_t>, 2> queued{};
    std::array<ExtendedAttributes, 2> attributes{
        MakeAttributes(5.0f, 100, 100), MakeAttributes(20.0f, 100, 100)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.0f, context);
    CHECK(pool.pos_meters[0] == doctest::Approx(100.0f));
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0});
    CHECK(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 1);
    CHECK(pool.pos_meters[0] == doctest::Approx(5.0f));
    CHECK(live == std::array<uint32_t, 2>{0, 1});
}

TEST_CASE("Physics boundary regression: blocked target drops stale remainder before retry") {
    AgentPool pool;
    pool.Allocate(1);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> path{0, 1};
    const std::array<AbsoluteTime, 2> eta{0, 1};
    arena.UpdateRoute(0, path, eta);
    pool.current_edge[0] = 0;
    pool.route_progress_idx[0] = 0;
    pool.pos_meters[0] = 90.0f;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;

    std::array<float, 2> lengths{100.0f, 100.0f};
    std::array<uint32_t, 2> live{1, 1};
    std::array<std::atomic<uint32_t>, 2> queued{};
    std::array<ExtendedAttributes, 2> attributes{
        MakeAttributes(5.0f, 100, 100), MakeAttributes(10.0f, 100, 1)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.current_time_sec = 10;
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.0f, context);
    CHECK(pool.pos_meters[0] == doctest::Approx(100.0f));
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 0);
    CHECK(pool.route_progress_idx[0] == 0);
    CHECK(pool.status[0] == AgentStatus::ACTIVE_QUEUE);
    CHECK(pool.in_queue[0] == 1);
    CHECK(live == std::array<uint32_t, 2>{1, 1});
    CHECK(queued[0].load() == 1);
    CHECK(queued[1].load() == 0);

    live[1] = 0;
    context.current_time_sec = 11;
    physics.AdvanceKinematics(1.0f, context);
    CHECK(pool.pos_meters[0] == doctest::Approx(100.0f));
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 1);
    CHECK(pool.route_progress_idx[0] == 1);
    CHECK(pool.status[0] == AgentStatus::ACTIVE_FREE_FLOW);
    CHECK(pool.in_queue[0] == 0);
    CHECK(pool.pos_meters[0] == doctest::Approx(10.0f));
    CHECK(live == std::array<uint32_t, 2>{0, 1});
    CHECK(queued[0].load() == 0);
    CHECK(queued[1].load() == 0);
}

TEST_CASE("Physics boundary regression: remaining dt crosses two receiving edges") {
    AgentPool pool;
    pool.Allocate(1);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 3> path{0, 1, 2};
    const std::array<AbsoluteTime, 3> eta{0, 1, 2};
    arena.UpdateRoute(0, path, eta);
    pool.current_edge[0] = 0;
    pool.route_progress_idx[0] = 0;
    pool.pos_meters[0] = 90.0f;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;

    std::array<float, 3> lengths{100.0f, 2.0f, 100.0f};
    std::array<uint32_t, 3> live{1, 0, 0};
    std::array<std::atomic<uint32_t>, 3> queued{};
    std::array<ExtendedAttributes, 3> attributes{
        MakeAttributes(5.0f, 100, 100), MakeAttributes(0.2f, 100, 100),
        MakeAttributes(20.0f, 100, 100)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.0f, context);
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 2);
    CHECK(pool.route_progress_idx[0] == 2);
    CHECK(pool.pos_meters[0] == doctest::Approx(1.5f));
    CHECK(live == std::array<uint32_t, 3>{0, 0, 1});
    CHECK(queued[0].load() == 0);
    CHECK(queued[1].load() == 0);
    CHECK(queued[2].load() == 0);
}

TEST_CASE("Physics boundary regression: released slot limits queued candidate remainder") {
    AgentPool pool;
    pool.Allocate(2);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> route_a{0, 2};
    const std::array<EdgeID, 2> route_b{1, 0};
    const std::array<AbsoluteTime, 2> eta{0, 1};
    arena.UpdateRoute(0, route_a, eta);
    arena.UpdateRoute(1, route_b, eta);
    pool.current_edge[0] = 0;
    pool.current_edge[1] = 1;
    pool.route_progress_idx[0] = 0;
    pool.route_progress_idx[1] = 0;
    pool.pos_meters[0] = 90.0f;
    pool.pos_meters[1] = 100.0f;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.inv_edge_length_m[1] = 1.0f / 100.0f;
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;
    pool.status[1] = AgentStatus::ACTIVE_QUEUE;
    pool.in_queue[1] = 1;

    std::array<float, 3> lengths{100.0f, 100.0f, 100.0f};
    std::array<uint32_t, 3> live{1, 1, 0};
    std::array<std::atomic<uint32_t>, 3> queued{};
    queued[1].store(1);
    std::array<ExtendedAttributes, 3> attributes{
        MakeAttributes(5.0f, 100, 1), MakeAttributes(10.0f, 100, 1),
        MakeAttributes(10.0f, 100, 1)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.0f, context);
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0, 1});
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 2);
    CHECK(pool.current_edge[1] == 0);
    CHECK(pool.pos_meters[1] == doctest::Approx(10.0f));
    CHECK(live == std::array<uint32_t, 3>{1, 0, 1});
    CHECK(queued[0].load() == 0);
    CHECK(queued[1].load() == 0);
    CHECK(pool.spillback_wait_queue.empty());
    CHECK(pool.spillback_wait_position[1] == AgentPool::kNoSpillbackWaitPosition);
}

TEST_CASE("Physics queue regression: capacity two preserves multiple releases") {
    AgentPool pool;
    pool.Allocate(4);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> outbound{0, 2};
    const std::array<EdgeID, 2> inbound{1, 0};
    const std::array<AbsoluteTime, 2> eta{0, 1};
    for (uint32_t agent = 0; agent < 2; ++agent) {
        arena.UpdateRoute(agent, outbound, eta);
        pool.current_edge[agent] = 0;
        pool.pos_meters[agent] = agent == 0 ? 98.0f : 96.0f;
        pool.inv_edge_length_m[agent] = 1.0f / 100.0f;
        pool.status[agent] = AgentStatus::ACTIVE_FREE_FLOW;
    }
    for (uint32_t agent = 2; agent < 4; ++agent) {
        arena.UpdateRoute(agent, inbound, eta);
        pool.current_edge[agent] = 1;
        pool.pos_meters[agent] = 100.0f;
        pool.inv_edge_length_m[agent] = 1.0f / 100.0f;
        pool.status[agent] = AgentStatus::ACTIVE_QUEUE;
        pool.in_queue[agent] = 1;
    }

    std::array<float, 3> lengths{100.0f, 100.0f, 100.0f};
    std::array<uint32_t, 3> live{2, 2, 0};
    std::array<std::atomic<uint32_t>, 3> queued{};
    queued[1].store(2);
    std::array<ExtendedAttributes, 3> attributes{
        MakeAttributes(10.0f, 100, 2), MakeAttributes(10.0f, 100, 2),
        MakeAttributes(10.0f, 100, 2)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.0f, context);
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0, 1, 2, 3});
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 2);
    CHECK(pool.current_edge[1] == 2);
    CHECK(pool.current_edge[2] == 0);
    CHECK(pool.current_edge[3] == 0);
    CHECK(pool.pos_meters[2] == doctest::Approx(8.0f));
    CHECK(pool.pos_meters[3] == doctest::Approx(6.0f));
    CHECK(live == std::array<uint32_t, 3>{2, 0, 2});
    CHECK(queued[0].load() == 0);
    CHECK(queued[1].load() == 0);
}

TEST_CASE("Physics queue regression: initial free slot survives another release") {
    AgentPool pool;
    pool.Allocate(3);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> outbound{0, 2};
    const std::array<EdgeID, 2> inbound{1, 0};
    const std::array<AbsoluteTime, 2> eta{0, 1};
    arena.UpdateRoute(0, outbound, eta);
    for (uint32_t agent = 1; agent < 3; ++agent) {
        arena.UpdateRoute(agent, inbound, eta);
        pool.current_edge[agent] = 1;
        pool.pos_meters[agent] = 100.0f;
        pool.inv_edge_length_m[agent] = 1.0f / 100.0f;
        pool.status[agent] = AgentStatus::ACTIVE_QUEUE;
        pool.in_queue[agent] = 1;
    }
    pool.current_edge[0] = 0;
    pool.pos_meters[0] = 98.0f;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;

    std::array<float, 3> lengths{100.0f, 100.0f, 100.0f};
    std::array<uint32_t, 3> live{1, 2, 0};
    std::array<std::atomic<uint32_t>, 3> queued{};
    queued[1].store(2);
    std::array<ExtendedAttributes, 3> attributes{
        MakeAttributes(10.0f, 100, 2), MakeAttributes(10.0f, 100, 2),
        MakeAttributes(10.0f, 100, 2)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.0f, context);
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0, 1, 2});
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[1] == 0);
    CHECK(pool.current_edge[2] == 0);
    CHECK(pool.pos_meters[1] == doctest::Approx(10.0f));
    CHECK(pool.pos_meters[2] == doctest::Approx(8.0f));
    CHECK(live == std::array<uint32_t, 3>{2, 0, 1});
    CHECK(queued[1].load() == 0);
    CHECK(pool.spillback_wait_queue.empty());
    REQUIRE(pool.spillback_wait_position.size() == 3);
    for (const auto position : pool.spillback_wait_position) {
        CHECK(position == AgentPool::kNoSpillbackWaitPosition);
    }
}

TEST_CASE("Physics boundary regression: later crossing uses only time after earlier release") {
    AgentPool pool;
    pool.Allocate(2);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> route_a{0, 2};
    const std::array<EdgeID, 2> route_b{1, 0};
    const std::array<AbsoluteTime, 2> eta{0, 1};
    arena.UpdateRoute(0, route_a, eta);
    arena.UpdateRoute(1, route_b, eta);
    pool.current_edge[0] = 0;
    pool.current_edge[1] = 1;
    pool.pos_meters[0] = 90.0f;
    pool.pos_meters[1] = 92.0f;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.inv_edge_length_m[1] = 1.0f / 100.0f;
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;
    pool.status[1] = AgentStatus::ACTIVE_QUEUE;
    pool.in_queue[1] = 1;

    std::array<float, 4> lengths{100.0f, 100.0f, 100.0f, 100.0f};
    std::array<uint32_t, 4> live{1, 1, 0, 0};
    std::array<std::atomic<uint32_t>, 4> queued{};
    queued[1].store(1);
    std::array<ExtendedAttributes, 4> attributes{
        MakeAttributes(5.0f, 100, 1), MakeAttributes(10.0f, 100, 1),
        MakeAttributes(10.0f, 100, 1), MakeAttributes(10.0f, 100, 1)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.0f, context);
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0, 1});
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 2);
    CHECK(pool.current_edge[1] == 0);
    CHECK(pool.pos_meters[1] == doctest::Approx(4.0f));
    CHECK(live == std::array<uint32_t, 4>{1, 0, 1, 0});
    CHECK(queued[1].load() == 0);
}

TEST_CASE("Physics boundary regression: gate checked before release waits until next step") {
    AgentPool pool;
    pool.Allocate(2);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> route_b{0, 2};
    const std::array<EdgeID, 2> route_releaser{2, 3};
    const std::array<AbsoluteTime, 2> eta{0, 1};
    arena.UpdateRoute(0, route_b, eta);
    arena.UpdateRoute(1, route_releaser, eta);
    pool.current_edge[0] = 0;
    pool.current_edge[1] = 2;
    pool.pos_meters[0] = 100.0f;
    pool.pos_meters[1] = 90.0f;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.inv_edge_length_m[1] = 1.0f / 100.0f;
    pool.status[0] = AgentStatus::ACTIVE_QUEUE;
    pool.status[1] = AgentStatus::ACTIVE_FREE_FLOW;
    pool.in_queue[0] = 1;

    std::array<float, 4> lengths{100.0f, 100.0f, 100.0f, 100.0f};
    std::array<uint32_t, 4> live{1, 0, 1, 0};
    std::array<std::atomic<uint32_t>, 4> queued{};
    queued[0].store(1);
    std::array<ExtendedAttributes, 4> attributes{
        MakeAttributes(10.0f, 100, 1), MakeAttributes(10.0f, 100, 1),
        MakeAttributes(5.0f, 100, 1), MakeAttributes(10.0f, 100, 1)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.0f, context);
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0, 1});
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 0);
    CHECK(pool.route_progress_idx[0] == 0);
    CHECK(pool.pos_meters[0] == doctest::Approx(100.0f));
    CHECK(pool.status[0] == AgentStatus::ACTIVE_QUEUE);
    CHECK(pool.current_edge[1] == 3);
    CHECK(live == std::array<uint32_t, 4>{1, 0, 0, 1});
    CHECK(queued[0].load() == 1);
    CHECK(queued[2].load() == 0);

    context.current_time_sec = 1;
    physics.AdvanceKinematics(1.0f, context);
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0});
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 2);
    CHECK(pool.route_progress_idx[0] == 1);
    CHECK(pool.pos_meters[0] == doctest::Approx(20.0f));
    CHECK(live == std::array<uint32_t, 4>{0, 0, 1, 1});
    CHECK(queued[0].load() == 0);
}

TEST_CASE("Physics boundary regression: multi-hop gate uses current crossing elapsed") {
    AgentPool pool;
    pool.Allocate(2);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 3> route_a{0, 3, 4};
    const std::array<EdgeID, 3> route_b{1, 2, 3};
    const std::array<AbsoluteTime, 3> eta{0, 1, 2};
    arena.UpdateRoute(0, route_a, eta);
    arena.UpdateRoute(1, route_b, eta);
    pool.current_edge[0] = 0;
    pool.current_edge[1] = 1;
    pool.route_progress_idx[0] = 0;
    pool.route_progress_idx[1] = 0;
    pool.pos_meters[0] = 88.0f;
    pool.pos_meters[1] = 85.0f;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.inv_edge_length_m[1] = 1.0f / 100.0f;
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;
    pool.status[1] = AgentStatus::ACTIVE_FREE_FLOW;

    std::array<float, 5> lengths{100.0f, 100.0f, 2.0f, 6.0f, 100.0f};
    std::array<uint32_t, 5> live{1, 1, 0, 0, 0};
    std::array<std::atomic<uint32_t>, 5> queued{};
    std::array<ExtendedAttributes, 5> attributes{
        MakeAttributes(5.0f, 100, 1), MakeAttributes(5.0f, 100, 1),
        MakeAttributes(0.2f, 100, 1), MakeAttributes(0.3f, 100, 1),
        MakeAttributes(10.0f, 100, 1)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(1.0f, context);
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0, 1});
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 4);
    CHECK(pool.current_edge[1] == 3);
    CHECK(pool.route_progress_idx[0] == 2);
    CHECK(pool.route_progress_idx[1] == 2);
    CHECK(pool.pos_meters[0] == doctest::Approx(1.0f));
    CHECK(pool.pos_meters[1] == doctest::Approx(1.0f));
    CHECK(live == std::array<uint32_t, 5>{0, 0, 0, 1, 1});
}

TEST_CASE("Physics: spillback and completion conserve agent count and physical occupancy") {
    AgentPool pool;
    pool.Allocate(2);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> first_path{1, 2};
    const std::array<AbsoluteTime, 2> first_eta{10, 15};
    const std::array<EdgeID, 1> second_path{2};
    const std::array<AbsoluteTime, 1> second_eta{10};
    arena.UpdateRoute(0, first_path, first_eta);
    arena.UpdateRoute(1, second_path, second_eta);
    for (size_t agent = 0; agent < 2; ++agent) {
        pool.current_edge[agent] = static_cast<EdgeID>(agent + 1);
        pool.pos_meters[agent] = 49.0f;
        pool.inv_edge_length_m[agent] = 1.0f / 50.0f;
        pool.status[agent] = AgentStatus::ACTIVE_FREE_FLOW;
        pool.total_waypoints[agent] = 2;
        pool.next_waypoint_idx[agent] = 1;
        pool.waypoints[agent][0] = pool.current_edge[agent];
        pool.waypoints[agent][1] = 2;
    }
    std::array<uint32_t, 3> live{0, 1, 1};
    std::array<uint32_t, 3> peaks{0, 1, 1};
    std::array<std::atomic<uint32_t>, 3> queued{};
    std::array<float, 3> lengths{50.0f, 50.0f, 50.0f};
    std::array<ExtendedAttributes, 3> attributes{
        MakeAttributes(5, 1, 1), MakeAttributes(5, 1, 1), MakeAttributes(5, 1, 1)};
    std::vector<uint32_t> completed;
    traffic::data_provider::PhysicsContext context;
    context.live_volumes = live.data();
    context.max_volumes = peaks.data();
    context.queue_volumes = queued.data();
    context.edge_lengths_m = lengths.data();
    context.edge_attributes = attributes.data();
    context.completed_agents_out = &completed;
    context.deadlock_mitigation_enabled = false;
    traffic::data_provider::KinematicsSystem physics(pool, arena);
    uint32_t completed_count = 0;
    for (uint32_t tick = 0; tick < 12; ++tick) {
        context.current_time_sec = 10 + tick;
        physics.AdvanceKinematics(1.0f, context);
        completed_count += physics.ProcessTransitions(context);
        uint32_t active_count = 0;
        std::array<uint32_t, 3> expected_live{};
        for (size_t agent = 0; agent < pool.Size(); ++agent) {
            CAPTURE(tick);
            CAPTURE(agent);
            CHECK(std::isfinite(pool.pos_meters[agent]));
            CHECK(std::isfinite(pool.velocity_mps[agent]));
            CHECK(pool.pos_meters[agent] >= 0.0f);
            CHECK(pool.velocity_mps[agent] >= 0.0f);
            if (pool.IsActive(agent)) {
                ++active_count;
                REQUIRE(pool.current_edge[agent] < live.size());
                ++expected_live[pool.current_edge[agent]];
                CHECK(pool.pos_meters[agent] <= lengths[pool.current_edge[agent]]);
            }
        }
        CHECK(active_count + completed_count == 2);
        CHECK(completed.size() == completed_count);
        CHECK(std::accumulate(live.begin(), live.end(), 0u) == active_count);
        CHECK(live == expected_live);
        for (size_t edge = 0; edge < live.size(); ++edge) {
            CHECK(live[edge] <= attributes[edge].jam_capacity);
        }
        if (tick == 0) {
            CHECK(pool.status[0] == AgentStatus::ACTIVE_QUEUE);
            CHECK(pool.current_edge[0] == 1);
            CHECK(pool.route_progress_idx[0] == 0);
            CHECK(pool.status[1] == AgentStatus::INACTIVE);
            CHECK(completed_count == 1);
        }
        if (completed_count == 2) break;
    }
    CHECK(completed_count == 2);
    std::sort(completed.begin(), completed.end());
    CHECK(completed == std::vector<uint32_t>{0, 1});
    CHECK(pool.Size() == 2);
    // Это локальная проверка сохранения, не свидетельство глобального DSO.
}

TEST_CASE("Physics VB regression: reentry preserves another physical agent and queue") {
    VirtualBufferFixture state;
    traffic::data_provider::DeadlockMitigationSystem mitigation(state.pool, state.arena);
    mitigation.Process(0.0f, state.context);
    state.CheckEntry();
    state.context.current_time_sec = 101;
    mitigation.Process(1.0f, state.context);
    CHECK(state.pool.status[0] == AgentStatus::ACTIVE_QUEUE);
    CHECK(state.pool.current_edge[0] == 1);
    CHECK(state.pool.in_queue[0] == 1);
    CHECK(state.pool.status[1] == AgentStatus::ACTIVE_FREE_FLOW);
    CHECK(state.pool.current_edge[1] == 2);
    CHECK(state.pool.route_progress_idx[1] == 1);
    CHECK(state.pool.next_waypoint_idx[1] == 2);
    CHECK(state.pool.edge_enter_time_sec[1] == 101);
    CHECK(state.pool.velocity_mps[1] == doctest::Approx(20.0f));
    CHECK(state.pool.in_queue[1] == 0);
    CHECK(state.pool.spillback_start_time_sec[1] == 0);
    CHECK(state.pool.inv_edge_length_m[1] == doctest::Approx(1.0f / 200.0f));
    CHECK(state.live[1] == 1);
    CHECK(state.live[2] == 1);
    CHECK(state.peaks[2] == 1);
    CHECK(state.live == CountPhysicalAgents(state.pool));
    CHECK(state.queued[1].load() == 1);
    CHECK(state.queued[2].load() == 0);
    CHECK(state.pool.virtual_buffer_queue.empty());
}

TEST_CASE("Physics VB regression: teleport frees a slot for a same-tick physical transition") {
    VirtualBufferFixture state;
    const std::array<EdgeID, 2> buffer_route{1, 2};
    const std::array<AbsoluteTime, 2> buffer_eta{100, 110};
    const std::array<EdgeID, 2> entering_route{0, 1};
    const std::array<AbsoluteTime, 2> entering_eta{100, 110};
    state.arena.UpdateRoute(1, buffer_route, buffer_eta);
    state.arena.UpdateRoute(0, entering_route, entering_eta);

    state.pool.current_edge[0] = 0;
    state.pool.route_progress_idx[0] = 0;
    state.pool.pos_meters[0] = 90.0f;
    state.pool.inv_edge_length_m[0] = 1.0f / state.lengths[0];
    state.pool.velocity_mps[0] = 10.0f;
    state.pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;
    state.pool.in_queue[0] = 0;
    state.pool.total_waypoints[0] = 2;
    state.pool.next_waypoint_idx[0] = 1;
    state.pool.waypoints[0][0] = 0;
    state.pool.waypoints[0][1] = 1;

    state.pool.current_edge[1] = 1;
    state.pool.route_progress_idx[1] = 0;
    state.pool.pos_meters[1] = 95.0f;
    state.pool.inv_edge_length_m[1] = 1.0f / state.lengths[1];
    state.pool.status[1] = AgentStatus::ACTIVE_QUEUE;
    state.pool.in_queue[1] = 1;
    state.pool.spillback_start_time_sec[1] = 1;
    state.pool.total_waypoints[1] = 2;
    state.pool.next_waypoint_idx[1] = 1;
    state.pool.waypoints[1][0] = 1;
    state.pool.waypoints[1][1] = 2;
    (void)state.pool.EnqueueSpillbackWait(1);

    state.live = {1, 1, 0};
    state.peaks = state.live;
    state.queued[0].store(0);
    state.queued[1].store(1);
    state.queued[2].store(0);
    state.attributes[1].jam_capacity = 1;
    state.attributes[1].visual_capacity = 1;
    state.context.current_time_sec = 100;
    state.context.deadlock_mitigation_enabled = true;
    state.context.deadlock_mitigation_mode = 0;
    state.context.time_to_teleport_sec = 10.0f;
    std::vector<uint32_t> completed;
    uint64_t teleported = 0;
    state.context.completed_agents_out = &completed;
    state.context.teleported_jam_count_out = &teleported;

    CHECK(state.live[1] + 1 > state.attributes[1].jam_capacity);
    const float a_speed_before = traffic::data_provider::ComputeEdgeEntrySpeed(
        1, state.context, state.lengths[1]);
    traffic::data_provider::KinematicsSystem physics(state.pool, state.arena);
    physics.AdvanceKinematics(1.0f, state.context);
    CHECK(physics.ProcessTransitions(state.context) == 0);

    CHECK(state.pool.status[1] == AgentStatus::VIRTUAL_BUFFER);
    CHECK(state.pool.status[0] == AgentStatus::ACTIVE_FREE_FLOW);
    CHECK(state.pool.current_edge[0] == 1);
    CHECK(state.pool.route_progress_idx[0] == 1);
    CHECK(state.pool.pos_meters[0] == doctest::Approx(0.0f));
    CHECK(state.pool.pos_meters[1] == doctest::Approx(100.0f));
    CHECK(teleported == 1);
    CHECK(completed.empty());
    CHECK(state.pool.virtual_buffer_queue == std::vector<uint32_t>{1});
    CHECK(state.pool.spillback_wait_queue.empty());
    CHECK(state.pool.spillback_wait_position[1] ==
          AgentPool::kNoSpillbackWaitPosition);
    CHECK(std::count(state.pool.virtual_buffer_queue.begin(),
                     state.pool.virtual_buffer_queue.end(), 1u) == 1);
    CHECK(state.live == CountPhysicalAgents(state.pool));
    CHECK(std::accumulate(state.live.begin(), state.live.end(), 0u) == 1);
    CHECK(state.live[1] <= state.attributes[1].jam_capacity);
    CHECK(state.queued[0].load() == 0);
    CHECK(state.queued[1].load() == 0);
    CHECK(state.queued[2].load() == 0);
    for (size_t agent = 0; agent < state.pool.Size(); ++agent) {
        CHECK((state.pool.in_queue[agent] != 0) ==
              (state.pool.status[agent] == AgentStatus::ACTIVE_QUEUE));
    }
}

TEST_CASE("Physics VB regression: virtual agents never enter normal transition processing") {
    VirtualBufferFixture state;
    traffic::data_provider::KinematicsSystem physics(state.pool, state.arena);
    physics.AdvanceKinematics(0.0f, state.context);
    state.CheckEntry();
    CHECK(state.pool.transition_queue.empty());
    CHECK(physics.ProcessTransitions(state.context) == 0);
    CHECK(state.pool.status[1] == AgentStatus::VIRTUAL_BUFFER);
    CHECK(state.pool.current_edge[1] == 1);
    CHECK(state.pool.route_progress_idx[1] == 0);
    CHECK(state.pool.pos_meters[1] == doctest::Approx(100.0f));
    CHECK(state.live == CountPhysicalAgents(state.pool));
    CHECK(state.queued[1].load() == 1);
    CHECK(state.queued[2].load() == 0);
    CHECK(state.pool.virtual_buffer_queue == std::vector<uint32_t>{1});

    // Даже оставшийся от прежнего состояния кандидат не должен физически
    // переместить VB; защита нужна в обоих местах, не только при фильтрации.
    state.pool.transition_queue = {1};
    CHECK(physics.ProcessTransitions(state.context) == 0);
    CHECK(state.pool.status[1] == AgentStatus::VIRTUAL_BUFFER);
    CHECK(state.pool.current_edge[1] == 1);
    CHECK(state.pool.route_progress_idx[1] == 0);
    CHECK(state.live == CountPhysicalAgents(state.pool));
    CHECK(state.queued[1].load() == 1);
    CHECK(state.queued[2].load() == 0);
}

TEST_CASE("Physics VB regression: reentry synchronizes length without a second full-dt move") {
    VirtualBufferFixture state(90.0f);
    traffic::data_provider::DeadlockMitigationSystem mitigation(state.pool, state.arena);
    mitigation.Process(0.0f, state.context);
    state.CheckEntry();
    state.context.current_time_sec = 101;
    traffic::data_provider::KinematicsSystem physics(state.pool, state.arena);
    // На старом ребре остаётся ровно 10 м при скорости 10 м/с: весь dt=1
    // израсходован до границы. Полный второй dt на новом ребре недопустим.
    physics.AdvanceKinematics(1.0f, state.context);
    CHECK(state.pool.status[1] == AgentStatus::ACTIVE_FREE_FLOW);
    CHECK(state.pool.current_edge[1] == 2);
    CHECK(state.pool.pos_meters[1] == doctest::Approx(0.0f));
    CHECK(state.pool.inv_edge_length_m[1] == doctest::Approx(1.0f / 200.0f));
    CHECK(state.pool.in_queue[1] == 0);
    CHECK(state.pool.transition_queue.empty());
    CHECK(state.live == CountPhysicalAgents(state.pool));
    CHECK(state.queued[1].load() == 1);
    CHECK(state.queued[2].load() == 0);
    CHECK(physics.ProcessTransitions(state.context) == 0);
    // Следующий полноценный тик должен быть уже физическим, v=200/10=20 м/с.
    state.context.current_time_sec = 102;
    physics.AdvanceKinematics(1.0f, state.context);
    CHECK(state.pool.current_edge[1] == 2);
    CHECK(state.pool.pos_meters[1] == doctest::Approx(20.0f));
    CHECK(state.pool.velocity_mps[1] == doctest::Approx(20.0f));
    CHECK(state.pool.inv_edge_length_m[1] == doctest::Approx(1.0f / 200.0f));
    CHECK(state.live == CountPhysicalAgents(state.pool));
    CHECK(state.queued[1].load() == 1);
    CHECK(state.queued[2].load() == 0);
}

TEST_CASE("Physics queue regression: transitions account only the owning physical agent") {
    VirtualBufferFixture state;
    state.context.deadlock_mitigation_enabled = false;
    state.pool.status[1] = AgentStatus::ACTIVE_FREE_FLOW;
    state.pool.in_queue[1] = 0;
    state.queued[1].store(1); // Единственное место принадлежит агенту 0.
    state.pool.transition_queue = {1};
    traffic::data_provider::KinematicsSystem physics(state.pool, state.arena);

    SUBCASE("A free-flow hop must not decrement another agent's queue entry") {
        CHECK(physics.ProcessTransitions(state.context) == 0);
        CHECK(state.pool.current_edge[1] == 2);
        CHECK(state.pool.status[1] == AgentStatus::ACTIVE_FREE_FLOW);
        CHECK(state.pool.in_queue[1] == 0);
        CHECK(state.pool.spillback_wait_queue.empty());
        CHECK(state.pool.spillback_wait_position[1] ==
              AgentPool::kNoSpillbackWaitPosition);
        CHECK(state.queued[1].load() == 1);
        CHECK(state.queued[2].load() == 0);
        CHECK(state.live == CountPhysicalAgents(state.pool));
    }
    SUBCASE("A free-flow completion must not decrement another agent's queue entry") {
        const std::array<EdgeID, 1> path{1};
        const std::array<AbsoluteTime, 1> eta{100};
        state.arena.UpdateRoute(1, path, eta);
        CHECK(physics.ProcessTransitions(state.context) == 1);
        CHECK(state.pool.status[1] == AgentStatus::INACTIVE);
        CHECK(state.pool.in_queue[1] == 0);
        CHECK(state.pool.spillback_wait_queue.empty());
        CHECK(state.pool.spillback_wait_position[1] ==
              AgentPool::kNoSpillbackWaitPosition);
        CHECK(state.queued[1].load() == 1);
        CHECK(state.queued[2].load() == 0);
        CHECK(state.live == CountPhysicalAgents(state.pool));
    }
    SUBCASE("A blocked physical transition registers its own queue place only once") {
        // Первый агент стоит на следующем ребре и полностью занимает его.
        state.pool.current_edge[0] = 2;
        state.pool.inv_edge_length_m[0] = 1.0f / state.lengths[2];
        state.live = {0, 1, 1};
        state.queued[1].store(0);
        state.queued[2].store(1);
        state.attributes[2].jam_capacity = 1;
        for (int retry = 0; retry < 2; ++retry) {
            CAPTURE(retry);
            CHECK(physics.ProcessTransitions(state.context) == 0);
            CHECK(state.pool.current_edge[1] == 1);
            CHECK(state.pool.route_progress_idx[1] == 0);
            CHECK(state.pool.status[1] == AgentStatus::ACTIVE_QUEUE);
            CHECK(state.pool.in_queue[1] == 1);
            CHECK(state.queued[1].load() == 1);
            CHECK(state.queued[2].load() == 1);
            CHECK(state.live == CountPhysicalAgents(state.pool));
        }
    }
}

TEST_CASE("Physics queue regression: successful transition removes spillback membership immediately") {
    AgentPool pool;
    pool.Allocate(4);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> path{1, 2};
    const std::array<AbsoluteTime, 2> eta{0, 20};
    arena.UpdateRoute(0, path, eta);
    pool.current_edge[0] = 1;
    pool.route_progress_idx[0] = 0;
    pool.pos_meters[0] = 100.0f;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.status[0] = AgentStatus::ACTIVE_QUEUE;
    pool.in_queue[0] = 1;
    pool.spillback_start_time_sec[0] = 1;
    (void)pool.EnqueueSpillbackWait(0);
    for (size_t agent = 1; agent < pool.Size(); ++agent) {
        pool.current_edge[agent] = 2;
        pool.inv_edge_length_m[agent] = 1.0f / 100.0f;
        pool.status[agent] = AgentStatus::ACTIVE_FREE_FLOW;
    }

    std::array<uint32_t, 3> live{0, 1, 3};
    std::array<std::atomic<uint32_t>, 3> queued{};
    std::array<float, 3> lengths{1.0f, 100.0f, 100.0f};
    std::array<ExtendedAttributes, 3> attributes{
        MakeAttributes(), MakeAttributes(10, 5, 10), MakeAttributes(10, 5, 4)};
    std::array<traffic::PenaltyScale, 3> k_magic{};
    std::vector<uint32_t> completed;
    traffic::data_provider::PhysicsContext context;
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_lengths_m = lengths.data();
    context.edge_attributes = attributes.data();
    context.k_magic = k_magic.data();
    context.completed_agents_out = &completed;
    context.current_time_sec = 100;
    context.time_to_teleport_sec = 10.0f;
    context.meso_jam_threshold_pct = 0.70f;

    queued[1].store(1);
    traffic::data_provider::KinematicsSystem physics(pool, arena);
    pool.transition_queue = {0};
    CHECK(physics.ProcessTransitions(context) == 0);
    REQUIRE(pool.current_edge[0] == 2);
    CHECK(pool.status[0] == AgentStatus::ACTIVE_FREE_FLOW);
    CHECK(pool.in_queue[0] == 0);
    CHECK(pool.spillback_start_time_sec[0] == 0);
    CHECK(pool.spillback_wait_queue.empty());
    CHECK(pool.spillback_wait_position[0] == AgentPool::kNoSpillbackWaitPosition);
    CHECK(live == CountPhysicalAgents(pool));

    context.current_time_sec = 200;
    (void)physics.ProcessTransitions(context);
    CHECK(pool.spillback_wait_queue.empty());
}

TEST_CASE("Physics queue regression: mitigation-disabled retries do not duplicate membership") {
    AgentPool pool;
    pool.Allocate(2);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> blocked_route{0, 1};
    const std::array<EdgeID, 2> releaser_route{1, 2};
    const std::array<AbsoluteTime, 2> eta{0, 1};
    arena.UpdateRoute(0, blocked_route, eta);
    arena.UpdateRoute(1, releaser_route, eta);
    pool.current_edge[0] = 0;
    pool.current_edge[1] = 1;
    pool.route_progress_idx[0] = 0;
    pool.route_progress_idx[1] = 0;
    pool.pos_meters[0] = 100.0f;
    pool.pos_meters[1] = 100.0f;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.inv_edge_length_m[1] = 1.0f / 100.0f;
    pool.status[0] = AgentStatus::ACTIVE_QUEUE;
    pool.status[1] = AgentStatus::ACTIVE_FREE_FLOW;
    pool.in_queue[0] = 1;

    std::array<float, 3> lengths{100.0f, 100.0f, 100.0f};
    std::array<uint32_t, 3> live{1, 1, 0};
    std::array<std::atomic<uint32_t>, 3> queued{};
    queued[0].store(1);
    std::array<ExtendedAttributes, 3> attributes{
        MakeAttributes(10.0f, 100, 1), MakeAttributes(10.0f, 100, 1),
        MakeAttributes(10.0f, 100, 1)};
    traffic::data_provider::PhysicsContext context;
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_lengths_m = lengths.data();
    context.edge_attributes = attributes.data();
    context.deadlock_mitigation_enabled = false;
    std::vector<uint32_t> completed;
    context.completed_agents_out = &completed;
    traffic::data_provider::KinematicsSystem physics(pool, arena);

    const auto check_waiting = [&] {
        CHECK(pool.current_edge[0] == 0);
        CHECK(pool.route_progress_idx[0] == 0);
        CHECK(pool.status[0] == AgentStatus::ACTIVE_QUEUE);
        CHECK(pool.pos_meters[0] == doctest::Approx(100.0f));
        CHECK(pool.in_queue[0] == 1);
        CHECK(pool.in_queue[1] == 0);
        CHECK(pool.spillback_wait_queue == std::vector<uint32_t>{0});
        CHECK(pool.spillback_wait_position[0] == 0);
        CHECK(pool.spillback_wait_position[1] == AgentPool::kNoSpillbackWaitPosition);
        CHECK(queued[0].load() == 1);
        CHECK(queued[1].load() == 0);
        CHECK(queued[2].load() == 0);
        CHECK(live == CountPhysicalAgents(pool));
        CHECK(completed.empty());
    };
    for (uint32_t cycle = 0; cycle < 3; ++cycle) {
        CAPTURE(cycle);
        // Повторяем переход только ожидающего агента; целевое ребро всё ещё занято.
        context.current_time_sec = cycle + 1;
        pool.transition_queue = {0};
        REQUIRE(physics.ProcessTransitions(context) == 0);
        CHECK(live == std::array<uint32_t, 3>{1, 1, 0});
        CHECK(pool.current_edge[1] == 1);
        check_waiting();
    }

    // Единственное изменение заполнения — фактический переход агента 1.
    context.current_time_sec = 4;
    pool.transition_queue = {1};
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[1] == 2);
    CHECK(pool.route_progress_idx[1] == 1);
    CHECK(pool.pos_meters[1] == doctest::Approx(0.0f));
    CHECK(live == std::array<uint32_t, 3>{1, 0, 1});
    check_waiting();

    context.current_time_sec = 5;
    pool.transition_queue = {0};
    REQUIRE(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 1);
    CHECK(pool.route_progress_idx[0] == 1);
    CHECK(pool.pos_meters[0] == doctest::Approx(0.0f));
    CHECK(pool.status[0] == AgentStatus::ACTIVE_FREE_FLOW);
    CHECK(pool.status[1] == AgentStatus::ACTIVE_FREE_FLOW);
    CHECK(pool.in_queue[0] == 0);
    CHECK(pool.in_queue[1] == 0);
    CHECK(pool.spillback_wait_queue.empty());
    CHECK(pool.spillback_wait_position[0] == AgentPool::kNoSpillbackWaitPosition);
    CHECK(pool.spillback_wait_position[1] == AgentPool::kNoSpillbackWaitPosition);
    for (const auto& count : queued) CHECK(count.load() == 0);
    CHECK(live == std::array<uint32_t, 3>{0, 1, 1});
    CHECK(live == CountPhysicalAgents(pool));
    CHECK(completed.empty());
}

TEST_CASE("Physics queue regression: swap-pop updates moved spillback position") {
    AgentPool pool;
    pool.Allocate(4);
    REQUIRE(pool.EnqueueSpillbackWait(0));
    REQUIRE(pool.EnqueueSpillbackWait(1));
    REQUIRE(pool.EnqueueSpillbackWait(2));
    REQUIRE(pool.EnqueueSpillbackWait(3));

    CHECK(pool.RemoveSpillbackWait(1));
    CHECK(pool.spillback_wait_queue == std::vector<uint32_t>{0, 3, 2});
    CHECK(pool.spillback_wait_position[0] == 0);
    CHECK(pool.spillback_wait_position[1] == AgentPool::kNoSpillbackWaitPosition);
    CHECK(pool.spillback_wait_position[2] == 2);
    CHECK(pool.spillback_wait_position[3] == 1);
    CHECK(!pool.EnqueueSpillbackWait(3));

    CHECK(pool.RemoveSpillbackWait(3));
    CHECK(pool.spillback_wait_queue == std::vector<uint32_t>{0, 2});
    CHECK(pool.spillback_wait_position[2] == 1);
}

TEST_CASE("Physics pool regression: reallocation clears prior transition and virtual queues") {
    AgentPool pool;
    pool.Allocate(1);
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 1> path{1};
    const std::array<AbsoluteTime, 1> eta{10};
    arena.UpdateRoute(0, path, eta);
    pool.current_edge[0] = 1;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    pool.pos_meters[0] = 0.0f;
    pool.status[0] = AgentStatus::ACTIVE_QUEUE;
    pool.in_queue[0] = 0;
    pool.spillback_start_time_sec[0] = 1;
    (void)pool.EnqueueSpillbackWait(0);

    std::array<uint32_t, 2> live{0, 1};
    std::array<std::atomic<uint32_t>, 2> queued{};
    std::array<float, 2> lengths{1.0f, 100.0f};
    std::array<ExtendedAttributes, 2> attributes{
        MakeAttributes(), MakeAttributes(10, 5, 10)};
    std::vector<uint32_t> completed;
    traffic::data_provider::PhysicsContext context;
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.edge_lengths_m = lengths.data();
    context.edge_attributes = attributes.data();
    context.completed_agents_out = &completed;
    context.current_time_sec = 100;
    context.time_to_teleport_sec = 10.0f;

    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(0.0f, context);
    CHECK(pool.status[0] == AgentStatus::ACTIVE_FREE_FLOW);
    CHECK(pool.in_queue[0] == 0);
    CHECK(pool.spillback_start_time_sec[0] == 0);
    CHECK(pool.spillback_wait_queue.empty());
    CHECK(queued[1].load() == 0);
    CHECK(live[1] == 1);
}

TEST_CASE("Physics pool regression: reallocation clears prior transition and virtual queues") {
    AgentPool pool;
    pool.Allocate(3);
    pool.status[2] = AgentStatus::VIRTUAL_BUFFER;
    pool.spillback_wait_queue = {1};
    pool.virtual_buffer_queue = {2};
    pool.transition_queue = {0, 2};
    pool.Allocate(1);
    CHECK(pool.Size() == 1);
    CHECK(pool.spillback_wait_queue.empty());
    CHECK(pool.virtual_buffer_queue.empty());
    CHECK(pool.transition_queue.empty());
    CHECK(pool.status[0] == AgentStatus::INACTIVE);
    CHECK(pool.in_queue[0] == 0);
}

TEST_CASE("Oracle loader regression: malformed topology binaries reject initialization") {
    const CorridorFixture fixture;
    const auto directory = NewFixturePath();
    fixture.Write(directory);
    INFO("Искусственный набор: " << directory.string());

    SUBCASE("Truncated zone labels") {
        auto out = BinaryFile(directory / "zone_labels.bin");
        WriteValues(out, fixture.zone_labels.data(), fixture.zone_labels.size() - 1);
    }
    SUBCASE("Zone 512 is outside the 512-zone tensor") {
        auto labels = fixture.zone_labels;
        labels[3] = 512;
        auto out = BinaryFile(directory / "zone_labels.bin");
        WriteValues(out, labels);
    }
    SUBCASE("A hub must refer to an existing node") {
        std::array<NodeID, 512> hubs{};
        hubs.fill(3);
        hubs[0] = 4; // num_nodes=4, поэтому последний допустимый ID равен3.
        auto out = BinaryFile(directory / "hub_nodes.bin");
        WriteValues(out, hubs);
    }
    SUBCASE("Reverse CSR data is truncated despite a valid header") {
        const std::array<uint32_t, 2> header{4, 5};
        const std::array<EdgeID, 5> reverse_rows{0, 1, 2, 3, 5};
        const std::array<NodeID, 5> reverse_columns{3, 0, 0, 1, 2};
        const std::array<EdgeWeight, 4> truncated_weights{40, 40, 50, 40};
        auto out = BinaryFile(directory / "csr_rev.bin");
        WriteValues(out, header);
        WriteValues(out, reverse_rows);
        WriteValues(out, reverse_columns);
        WriteValues(out, truncated_weights);
    }
    OracleFieldRouter oracle;
    CHECK_FALSE(oracle.Init(directory.string(), fixture.View(), 4));
    CHECK_FALSE(oracle.IsInitialized());
    const auto route = oracle.Route<false>(0, 3);
    CHECK(route.total_weight == traffic::INF_WEIGHT);
    CHECK(route.path.empty());
}

TEST_CASE("Oracle loader regression: uncovered zone 65535 is valid and routes return INF safely") {
    CorridorFixture fixture;
    fixture.zone_labels[3] = 65535;
    const auto directory = NewFixturePath();
    fixture.Write(directory);
    INFO("Искусственный набор: " << directory.string());
    OracleFieldRouter oracle;
    REQUIRE(oracle.Init(directory.string(), fixture.View(), 4));
    CHECK(oracle.IsInitialized());
    const auto dynamic = oracle.Route<true>(0, 3);
    const auto static_route = oracle.Route<false>(0, 3);
    CHECK(dynamic.total_weight == traffic::INF_WEIGHT);
    CHECK(dynamic.path.empty());
    CHECK(dynamic.etas.empty());
    CHECK(static_route.total_weight == traffic::INF_WEIGHT);
    CHECK(static_route.path.empty());
    CHECK(static_route.etas.empty());
}

TEST_CASE("Physics free-flow regression: no queue preserves overshoot for topological transition") {
    AgentPool pool;
    pool.Allocate(1);
    pool.status[0] = AgentStatus::ACTIVE_FREE_FLOW;
    pool.current_edge[0] = 1;
    pool.inv_edge_length_m[0] = 1.0f / 100.0f;
    traffic::data_provider::RouteArena arena;
    const std::array<EdgeID, 2> path{1, 2};
    const std::array<AbsoluteTime, 2> eta{0, 10};
    arena.UpdateRoute(0, path, eta);
    std::array<float, 3> lengths{100.0f, 100.0f, 100.0f};
    std::array<EdgeWeight, 3> weights{10, 10, 10};
    std::array<uint32_t, 3> live{0, 1, 0};
    std::array<std::atomic<uint32_t>, 3> queued{};
    std::array<ExtendedAttributes, 3> attributes{
        MakeAttributes(10, 2, 10), MakeAttributes(10, 2, 10), MakeAttributes(10, 2, 10)};
    traffic::data_provider::PhysicsContext context;
    context.edge_lengths_m = lengths.data();
    context.static_weights = weights.data();
    context.edge_attributes = attributes.data();
    context.live_volumes = live.data();
    context.queue_volumes = queued.data();
    context.deadlock_mitigation_enabled = false;
    traffic::data_provider::KinematicsSystem physics(pool, arena);
    physics.AdvanceKinematics(11.0f, context);
    CHECK(pool.pos_meters[0] == doctest::Approx(100.0f));
    CHECK(pool.in_queue[0] == 0);
    CHECK(queued[1].load() == 0);
    REQUIRE(pool.transition_queue == std::vector<uint32_t>{0});
    CHECK(physics.ProcessTransitions(context) == 0);
    CHECK(pool.current_edge[0] == 2);
    CHECK(pool.pos_meters[0] == doctest::Approx(10.0f));
    CHECK(pool.in_queue[0] == 0);
    CHECK(queued[1].load() == 0);
    CHECK(queued[2].load() == 0);
    CHECK(live == CountPhysicalAgents(pool));
}

int main(int argc, char** argv) {
    try {
        if (argc >= 2 && std::string(argv[1]) == "--write-fixture") {
            if (argc != 3) throw std::invalid_argument("Ожидается --write-fixture PATH");
            const auto directory = fs::absolute(argv[2]).lexically_normal();
            CorridorFixture{}.Write(directory);
            std::cout << "Искусственный проверочный набор записан: " << directory << '\n';
            return 0;
        }
        doctest::Context context;
        context.applyCommandLine(argc, argv);
        return context.run();
    } catch (const std::exception& error) {
        std::cerr << "Ошибка тестового набора: " << error.what() << '\n';
        return 2;
    }
}
