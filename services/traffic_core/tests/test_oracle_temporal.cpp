#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <vector>

#include "router/compute/oracle_field_router.hpp"

namespace {
using traffic::EdgeWeight;
using traffic::EdgeID;
using traffic::ExtendedAttributes;
using traffic::NodeID;
using traffic::PenaltyScale;
using traffic::router::compute::OracleCostMode;
using traffic::router::compute::OracleFieldRouter;
using traffic::router::compute::TemporalRouteResult;
using traffic::router::compute::VolumeBucket;
namespace fs = std::filesystem;

ExtendedAttributes Attr(float t, uint16_t cap = 2, uint16_t jam = 8) {
    ExtendedAttributes value{};
    value.t_free_base = t;
    value.visual_capacity = cap;
    value.jam_capacity = jam;
    value.highway_class = 6;
    value.length_m = t * 10.0f;
    value.speed_kmh = 36.0f;
    value.lanes = 1;
    value.oneway = 1;
    return value;
}

template <typename T>
void Write(std::ofstream& out, const T* data, std::size_t count) {
    out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(count * sizeof(T)));
}

template <typename T, std::size_t N>
void Write(std::ofstream& out, const std::array<T, N>& data) { Write(out, data.data(), N); }

fs::path FixturePath() {
    static std::uint32_t serial = 0;
    return fs::path("/var/tmp/scratch/temporal-oracle-" + std::to_string(++serial));
}

struct Fixture {
    std::array<EdgeID, 6> rows{0, 2, 4, 5, 6, 7};
    std::array<NodeID, 7> cols{1, 2, 3, 4, 4, 4, 0};
    std::array<EdgeWeight, 7> weights{100, 100, 100, 100, 100, 100, 100};
    std::array<ExtendedAttributes, 7> attrs{
        Attr(100), Attr(100), Attr(100), Attr(100), Attr(100), Attr(100), Attr(100)};
    std::array<std::uint32_t, 6> reverse_rows{0, 1, 2, 3, 4, 7};
    std::array<NodeID, 7> reverse_cols{4, 0, 1, 2, 3, 0, 1};
    std::array<EdgeWeight, 7> reverse_weights{100, 100, 100, 100, 100, 100, 100};
    std::array<std::uint16_t, 5> labels{0, 0, 0, 0, 0};
    std::array<std::uint32_t, 512> hubs{};

    traffic::GraphView View() const { return {rows.data(), cols.data(), weights.data()}; }

    fs::path WriteToDisk() const {
        const fs::path dir = FixturePath();
        fs::create_directories(dir);
        const std::array<std::uint32_t, 2> header{5, 7};
        {
            std::ofstream out(dir / "csr_rev.bin", std::ios::binary);
            Write(out, header); Write(out, reverse_rows); Write(out, reverse_cols); Write(out, reverse_weights);
        }
        {
            std::ofstream out(dir / "zone_labels.bin", std::ios::binary);
            Write(out, labels);
        }
        {
            std::ofstream out(dir / "hub_nodes.bin", std::ios::binary);
            std::array<std::uint32_t, 512> values{}; values.fill(4); Write(out, values);
        }
        return dir;
    }
};

VolumeBucket MakeForecast(float slot0, float slot1, float slot2) {
    VolumeBucket bucket;
    bucket.store_epoch_average(0, slot0);
    bucket.store_epoch_average(1, slot1);
    bucket.store_epoch_average(2, slot2);
    return bucket;
}

void RequireValid(const TemporalRouteResult& result) {
    REQUIRE(result.diagnostics.valid);
    REQUIRE(result.diagnostics.has_time_axis);
    REQUIRE(result.diagnostics.approximation);
    REQUIRE(!result.route.path.empty());
}
} // namespace

TEST_CASE("Oracle temporal route uses 32x112.5 snapshot, multi-slot exposure, and frozen input") {
    Fixture fixture;
    const fs::path directory = fixture.WriteToDisk();
    OracleFieldRouter router;
    REQUIRE(router.Init(directory.string(), fixture.View(), 5, nullptr, fixture.attrs.data()));

    std::array<VolumeBucket, 7> forecast;
    for (auto& bucket : forecast) bucket = MakeForecast(3.0f, 3.0f, 3.0f);
    const std::uint64_t before = forecast[1].states[0].load();
    const auto result = router.RouteTemporal(0, 4, 0, forecast.data());
    RequireValid(result);
    CHECK(result.diagnostics.intervals == 32);
    CHECK(result.diagnostics.delta_seconds == doctest::Approx(112.5));
    CHECK(result.diagnostics.forecast_end_seconds == doctest::Approx(3600.0));
    CHECK(result.diagnostics.selected_slot_exposure_seconds.size() == 32);
    CHECK(result.diagnostics.selected_slot_exposure_seconds[0] > 0.0);
    CHECK(result.diagnostics.selected_slot_exposure_seconds[1] > 0.0);
    CHECK(result.diagnostics.total_exposure_vehicle_seconds > 0.0);
    CHECK(result.diagnostics.total_physical_time_seconds > 0.0);
    CHECK(forecast[1].states[0].load() == before);
    CHECK(result.diagnostics.limitation_reason.find("not a global DSO") != std::string::npos);
}

TEST_CASE("Oracle temporal UE preserves tau while SO changes selection price only") {
    Fixture fixture;
    const fs::path directory = fixture.WriteToDisk();
    std::array<VolumeBucket, 7> forecast;
    for (auto& bucket : forecast) bucket = MakeForecast(0.0f, 0.0f, 0.0f);
    forecast[1] = MakeForecast(6.0f, 6.0f, 6.0f);

    OracleFieldRouter ue;
    ue.SetCostMode(OracleCostMode::UserEquilibrium);
    REQUIRE(ue.Init(directory.string(), fixture.View(), 5, nullptr, fixture.attrs.data()));
    const auto ue_result = ue.RouteTemporal(0, 4, 0, forecast.data());
    RequireValid(ue_result);

    OracleFieldRouter so;
    so.SetCostMode(OracleCostMode::SystemOptimal);
    REQUIRE(so.Init(directory.string(), fixture.View(), 5, nullptr, fixture.attrs.data()));
    const auto so_result = so.RouteTemporal(0, 4, 0, forecast.data());
    RequireValid(so_result);

    CHECK(ue_result.diagnostics.total_physical_time_seconds ==
          doctest::Approx(so_result.diagnostics.total_physical_time_seconds));
    CHECK(so_result.diagnostics.total_system_optimal_fd_cost_seconds >=
          so_result.diagnostics.total_user_equilibrium_cost_seconds);
    CHECK(so_result.diagnostics.total_selection_cost_seconds >=
          ue_result.diagnostics.total_selection_cost_seconds);
    CHECK(ue_result.diagnostics.cost_mode == OracleCostMode::UserEquilibrium);
    CHECK(so_result.diagnostics.cost_mode == OracleCostMode::SystemOptimal);
}

TEST_CASE("Oracle temporal opt-in does not change spatial HasTimeAxis metadata") {
    OracleFieldRouter router;
    CHECK(!router.HasTimeAxis());
}

TEST_CASE("Oracle temporal route rejects missing frozen forecast") {
    Fixture fixture;
    const fs::path directory = fixture.WriteToDisk();
    OracleFieldRouter router;
    REQUIRE(router.Init(directory.string(), fixture.View(), 5, nullptr, fixture.attrs.data()));
    const auto result = router.RouteTemporal(0, 4, 0, nullptr);
    CHECK(!result.diagnostics.valid);
    CHECK(result.diagnostics.has_time_axis);
}
