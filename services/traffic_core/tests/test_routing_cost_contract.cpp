#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <array>
#include <cmath>
#include <limits>
#include <vector>

#include "common/hyperbolic_cost.hpp"
#include "common/net/messages.hpp"
#include "router/compute/dijkstra_router.hpp"
#include "router/compute/td_alt_router.hpp"

namespace {

TEST_CASE("legacy priority queue reports bounded capacity and resets overflow") {
    traffic::router::PriorityQueue queue;
    REQUIRE(queue.reserve(32));
    for (uint32_t i = 0; i < 32; ++i) CHECK(queue.push({i + 1, i}));
    CHECK_FALSE(queue.push({33, 33}));
    CHECK(queue.size() == 32);
    CHECK(queue.overflowed());
    REQUIRE(queue.reserve(64));
    CHECK(queue.size() == 32);
    CHECK(queue.pop().id == 0);
    CHECK(queue.pop().id == 1);
    CHECK_FALSE(queue.reserve(static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
    CHECK(queue.size() == 30);
    queue.clear();
    CHECK(queue.empty());
    CHECK_FALSE(queue.overflowed());
    CHECK_FALSE(queue.reserve(static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
    CHECK(queue.empty());
}

TEST_CASE("hyperbolic cost is monotone and SO finite difference matches") {
    const double tau0 = traffic::physics::ComputeHyperbolicTravelTime(0.0, 10.0, 2.0, 10.0, 1.2);
    double previous = tau0;
    for (int volume = 1; volume <= 40; ++volume) {
        const double tau = traffic::physics::ComputeHyperbolicTravelTime(volume, 10.0, 2.0, 10.0, 1.2);
        CHECK(tau >= previous);
        CHECK(std::isfinite(tau));
        previous = tau;
    }

    double previous_so = traffic::physics::ComputeHyperbolicEdgeCost(
        0.0f, 10.0f, 2.0f, 10.0f, 1.2f).cost_so_sec;
    for (int volume = 1; volume <= 20; ++volume) {
        const auto cost = traffic::physics::ComputeHyperbolicEdgeCost(
            static_cast<float>(volume), 10.0f, 2.0f, 10.0f, 1.2f);
        CHECK(cost.cost_so_sec >= previous_so);
        CHECK(cost.cost_so_sec >= cost.tau_phys_sec);
        previous_so = cost.cost_so_sec;
    }

    const auto costs = traffic::physics::ComputeHyperbolicEdgeCost(4.0f, 10.0f, 2.0f, 10.0f, 1.2f);
    const double expected_tax = traffic::physics::ComputeHyperbolicPigouTax(
        4.0, 10.0, 2.0, 10.0, 1.2);
    CHECK(costs.pigou_tax_sec == doctest::Approx(expected_tax));
    CHECK(costs.cost_so_sec == doctest::Approx(costs.tau_phys_sec + expected_tax));
}

TEST_CASE("routing arithmetic saturates instead of unsigned underflow or wrap") {
    CHECK(traffic::physics::AddRoutingSeconds(traffic::INF_WEIGHT - 2, 100) == traffic::INF_WEIGHT - 1);
    CHECK(traffic::physics::RoundRoutingSeconds(std::numeric_limits<double>::infinity()) == traffic::INF_WEIGHT - 1);
    CHECK(traffic::physics::RoundRoutingSeconds(-10.0) == 1);
}

TEST_CASE("traffic route rejects missing cost inputs") {
    const traffic::EdgeID rows[] = {0, 0};
    const traffic::NodeID cols[] = {0};
    const traffic::EdgeWeight weights[] = {10};
    traffic::GraphView view{rows, cols, weights};
    traffic::router::compute::TdAltRouter<> router(view, 1);

    const auto missing_inputs = router.RouteTraffic(0, 0, 100, {});
    REQUIRE(!missing_inputs);
    CHECK(missing_inputs.error() == traffic::router::compute::RouteError::InvalidTrafficInputs);
}

TEST_CASE("traffic route cost uses current hyperbolic edge contract") {
    const traffic::EdgeID rows[] = {0, 1, 2};
    const traffic::NodeID cols[] = {1, 2};
    const traffic::EdgeWeight weights[] = {10, 20};
    traffic::GraphView view{rows, cols, weights};
    traffic::router::compute::TdAltRouter<> router(view, 3);

    std::array<traffic::ExtendedAttributes, 3> attrs{};
    for (auto& edge : attrs) {
        edge.t_free_base = 10.0f;
        edge.visual_capacity = 2;
        edge.jam_capacity = 8;
        edge.highway_class = 6;
    }
    std::array<traffic::router::compute::VolumeBucket, 3> buckets{};
    const auto epoch = traffic::router::compute::bucket_epoch(traffic::AbsoluteTime{110});
    buckets[1].store_epoch_average(epoch, 4.0f);
    const traffic::router::compute::TrafficCostInputs inputs{
        buckets.data(), attrs.data(), nullptr, 1, nullptr};
    const auto result = router.RouteTraffic(0, 2, 100, inputs);
    REQUIRE(result);
    const auto edge_cost = traffic::physics::ComputeRoutingEdgeCost(4.0f, weights[0], &attrs[1]);
    CHECK(result->total_weight == traffic::physics::RoundRoutingSeconds(edge_cost.tau_phys_sec) + 20);
    CHECK(result->etas.front() == 100);
}

TEST_CASE("traffic route distinguishes queue capacity from disconnected graph") {
    std::vector<traffic::EdgeID> row_ptr(33, 61);
    row_ptr[0] = 0;
    row_ptr[1] = 31;
    std::vector<traffic::NodeID> cols;
    std::vector<traffic::EdgeWeight> weights;
    cols.reserve(61);
    weights.reserve(61);
    for (traffic::NodeID v = 1; v < 32; ++v) {
        cols.push_back(v);
        weights.push_back(v == 1 ? 1 : 100);
    }
    for (traffic::NodeID v = 2; v < 32; ++v) {
        cols.push_back(v);
        weights.push_back(1);
    }
    traffic::GraphView view{row_ptr.data(), cols.data(), weights.data()};
    std::array<traffic::ExtendedAttributes, 32> attrs{};
    std::array<traffic::router::compute::VolumeBucket, 32> buckets{};
    for (auto& attr : attrs) {
        attr.t_free_base = 1.0f;
        attr.visual_capacity = 100;
        attr.jam_capacity = 100;
        attr.highway_class = 6;
    }
    const traffic::router::compute::TrafficCostInputs inputs{
        buckets.data(), attrs.data(), nullptr, 1, nullptr};

    traffic::router::compute::TdAltRouter<> constrained(view, 32);
    const auto overflow = constrained.RouteTraffic(0, 31, 100, inputs);
    REQUIRE(!overflow);
    CHECK(overflow.error() == traffic::router::compute::RouteError::QueueCapacity);

    traffic::router::compute::TdAltRouter<> control(view, 64);
    const auto reachable = control.RouteTraffic(0, 31, 100, inputs);
    REQUIRE(reachable);
    CHECK(reachable->path == std::vector<traffic::NodeID>{0, 1, 31});
    CHECK(reachable->total_weight == 3);
    CHECK(reachable->etas == std::vector<traffic::AbsoluteTime>{100, 101, 102});
    CHECK(reachable->exits == std::vector<traffic::AbsoluteTime>{101, 102, 103});
}

TEST_CASE("route response admits 128 paths but rejects 129 and ETA mismatch") {
    std::vector<traffic::AbsoluteTime> eta128(128, 0);
    std::vector<traffic::AbsoluteTime> eta129(129, 0);
    CHECK(traffic::common::net::IsRoutePathAdmissible(128, eta128.size()));
    CHECK_FALSE(traffic::common::net::IsRoutePathAdmissible(129, eta129.size()));
    CHECK_FALSE(traffic::common::net::IsRoutePathAdmissible(128, 127));
    CHECK_FALSE(traffic::common::net::IsRoutePathAdmissible(0, 0));
}

TEST_CASE("traffic route reports unreachable separately from invalid inputs") {
    const traffic::EdgeID rows[] = {0, 0, 0};
    const traffic::NodeID cols[] = {1, 2};
    const traffic::EdgeWeight weights[] = {10, 20};
    traffic::GraphView view{rows, cols, weights};
    traffic::router::compute::TdAltRouter<> router(view, 3);
    std::array<traffic::ExtendedAttributes, 3> attrs{};
    std::array<traffic::router::compute::VolumeBucket, 3> buckets{};
    const traffic::router::compute::TrafficCostInputs inputs{
        buckets.data(), attrs.data(), nullptr, 1, nullptr};

    const auto unreachable = router.RouteTraffic(0, 2, 100, inputs);
    REQUIRE(!unreachable);
    CHECK(unreachable.error() == traffic::router::compute::RouteError::Unreachable);
}

TEST_CASE("free-flow route exports entry and exit without traffic inputs") {
    const traffic::EdgeID rows[] = {0, 1, 2, 2};
    const traffic::NodeID cols[] = {1, 2};
    const traffic::EdgeWeight weights[] = {10, 20};
    traffic::GraphView view{rows, cols, weights};
    traffic::router::compute::TdAltRouter<> router(view, 3);
    const auto result = router.RouteFreeFlow(0, 2, 100);
    CHECK(result.total_weight == 31);
    CHECK(result.etas == std::vector<traffic::AbsoluteTime>{100, 101, 111});
    CHECK(result.exits == std::vector<traffic::AbsoluteTime>{101, 111, 131});
}

TEST_CASE("TD-ALT separates segment entry and exit, residual, and penalties") {
    const traffic::EdgeID rows[] = {0, 1, 2, 2};
    const traffic::NodeID cols[] = {1, 2};
    const traffic::EdgeWeight weights[] = {17, 19};
    const float delay[] = {0.0f, 3.0f};
    std::array<traffic::ExtendedAttributes, 3> attrs{};
    attrs[0].t_free_base = 2;
    attrs[1].t_free_base = 7;
    attrs[2].t_free_base = 19;
    using Router = traffic::router::compute::TdAltRouter<>;
    using Times = std::vector<traffic::AbsoluteTime>;
    Router router({rows, cols, weights}, 3);
    const auto full = router.RouteFreeFlow(0, 2, 100, -1, attrs.data());
    CHECK(full.etas == Times{100, 102, 109});
    CHECK(full.exits == Times{102, 109, 128});
    CHECK(full.total_weight == 28);
    const auto residual = router.RouteFreeFlow(0, 2, 101, 1, attrs.data());
    CHECK(residual.etas == Times{101, 102, 109});
    CHECK(residual.exits == full.exits);
    CHECK(residual.total_weight == 27);
    Router with_delay({rows, cols, weights, delay}, 3);
    const auto waited = with_delay.RouteFreeFlow(0, 2, 100, -1, attrs.data());
    CHECK(waited.etas == Times{100, 102, 112});
    CHECK(waited.exits == Times{102, 109, 131});
    const auto singleton = router.RouteFreeFlow(2, 2, 100, -1, attrs.data());
    CHECK(singleton.exits == Times{119});
    CHECK(singleton.total_weight == 19);
    CHECK(router.RouteFreeFlow(2, 2, 100, 0, attrs.data()).total_weight == 0);
    attrs[0].t_free_base = 5;
    CHECK(router.RouteFreeFlow(0, 2, 100, -1, attrs.data()).exits == Times{105, 112, 131});
}

TEST_CASE("TD-ALT chooses the forecast bucket before rounding route clocks") {
    const traffic::EdgeID rows[] = {0, 1, 3, 4, 5, 5};
    const traffic::NodeID cols[] = {1, 2, 3, 4, 4};
    const traffic::EdgeWeight weights[] = {1, 2, 5, 1, 1};
    std::array<traffic::ExtendedAttributes, 5> attrs{};
    const float durations[] = {1.25f, 1.25f, 2.0f, 5.0f, 1.0f};
    for (size_t i = 0; i < attrs.size(); ++i) {
        attrs[i].t_free_base = durations[i];
        attrs[i].visual_capacity = 1;
        attrs[i].jam_capacity = 10;
        attrs[i].highway_class = 6;
    }
    std::array<traffic::router::compute::VolumeBucket, 5> buckets;
    buckets[2].store_epoch_average(0, 0);
    buckets[2].store_epoch_average(2, 0);
    const uint32_t live[] = {0, 0, 9, 0, 0};
    traffic::router::compute::TrafficCostInputs inputs{buckets.data(), attrs.data(), live};
    traffic::router::compute::TdAltRouter<> router({rows, cols, weights}, 5);
    for (const auto [residual, branch] : std::array<std::pair<double, uint32_t>, 3>{{{1.24, 2u}, {1.25, 3u}, {1.26, 3u}}}) {
        const auto route = router.RouteTraffic(0, 4, 110, inputs, residual);
        REQUIRE(route);
        CHECK(route->path == std::vector<traffic::NodeID>{0, 1, branch, 4});
    }
}

} // namespace
