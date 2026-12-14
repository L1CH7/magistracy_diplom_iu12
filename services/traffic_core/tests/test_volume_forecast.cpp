#include "router/control/volume_manager.hpp"

#include <cassert>
#include <cmath>
#include <iostream>
#include <span>
#include <vector>

using traffic::EdgeID;
using traffic::router::control::ForecastEdge;
using traffic::router::control::ForecastVehicle;
using traffic::router::control::VolumeManager;
using traffic::router::compute::BUCKET_WIDTH_SECONDS;
using traffic::router::compute::NUM_BUCKETS;

namespace {

ForecastEdge Edge(float length, float free_time, float capacity, float occupancy) {
    return ForecastEdge{length, free_time, capacity, capacity + 8.0f, occupancy, 0.6f};
}

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::abort();
    }
}

void TestTwoVehiclesOneEdge() {
    VolumeManager manager(1);
    std::vector<ForecastEdge> edges{Edge(1000.0f, 100.0f, 4.0f, 2.0f)};
    std::vector<EdgeID> path{0};
    std::vector<ForecastVehicle> vehicles{
        {1, 0, 0.0, 10.0, false, path},
        {2, 0, 100.0, 10.0, false, path},
    };
    const auto snapshot = manager.BuildForecast(vehicles, edges, 0.0);
    Check(snapshot.diagnostics.valid, "two vehicles on one edge must be valid");
    Check(snapshot.diagnostics.total_vehicle_seconds > 0.0, "exposure must be positive");
    Check(std::abs(snapshot.diagnostics.total_vehicle_seconds -
                   snapshot.diagnostics.expected_vehicle_seconds) < 1.0e-6,
          "vehicle-second integral must equal independent exposure");
    Check(std::abs(snapshot.diagnostics.total_vehicle_seconds - 190.0) < 1.0e-6,
          "two cars must contribute 100+90 seconds, not a squared occupancy");
    double reconstructed = 0.0;
    for (uint32_t k = 0; k < NUM_BUCKETS; ++k)
        reconstructed += snapshot.buckets[0].load_epoch(k) * BUCKET_WIDTH_SECONDS;
    Check(std::abs(snapshot.diagnostics.total_vehicle_seconds - reconstructed) < 1.0e-4,
          "slot averages must reconstruct exposure");
}

void TestCrossingSlotsAndCompletion() {
    VolumeManager manager(2);
    std::vector<ForecastEdge> edges{
        Edge(1125.0f, 112.5f, 4.0f, 1.0f),
        Edge(1125.0f, 112.5f, 4.0f, 0.0f),
    };
    std::vector<EdgeID> path{0, 1};
    std::vector<ForecastVehicle> vehicles{{7, 0, 0.0, 10.0, false, path}};
    const double now = 10.0;
    const auto snapshot = manager.BuildForecast(vehicles, edges, now);
    Check(snapshot.diagnostics.valid, "cross-slot projection must be valid");
    Check(snapshot.diagnostics.grid_aligned, "window must be grid aligned");
    Check(snapshot.diagnostics.forecast_start_sec == 112.5, "first epoch must use ceil(now/112.5)");
    Check(snapshot.diagnostics.completed_vehicle_count == 1, "completed route must be counted");
    Check(snapshot.buckets[0].has_epoch(snapshot.diagnostics.first_epoch), "valid epoch must be tagged");
}

void TestAverageOccupancyNonlinearCostBias() {
    using traffic::physics::ComputeHyperbolicTravelTime;
    constexpr double free_time = 20.0;
    constexpr double cvis = 2.0;
    constexpr double cjam = 10.0;
    constexpr double curvature = 1.2;
    constexpr double low = 3.0;
    constexpr double high = 7.0;
    constexpr double average = 0.5 * (low + high);
    const double cost_from_slot_average = ComputeHyperbolicTravelTime(
        average, free_time, cvis, cjam, curvature);
    const double event_resolved_mean_cost = 0.5 * (
        ComputeHyperbolicTravelTime(low, free_time, cvis, cjam, curvature) +
        ComputeHyperbolicTravelTime(high, free_time, cvis, cjam, curvature));
    Check(event_resolved_mean_cost > cost_from_slot_average,
          "nonlinear delay at average occupancy must expose convexity bias");
    Check(std::abs(event_resolved_mean_cost - cost_from_slot_average) > 1.0,
          "event-resolved mean-cost difference must be reported, not hidden");
}

void TestJamOverCapacityIsInvalid() {
    VolumeManager manager(1);
    auto edge = Edge(1125.0f, 112.5f, 2.0f, 3.0f);
    edge.jam_capacity = 2.0f;
    std::vector<ForecastEdge> edges{edge};
    std::vector<EdgeID> path{0};
    std::vector<ForecastVehicle> vehicles{
        {1, 0, 0.0, 10.0, false, path},
        {2, 0, 0.0, 10.0, false, path},
        {3, 0, 0.0, 10.0, false, path},
    };
    const auto snapshot = manager.BuildForecast(vehicles, edges, 0.0);
    Check(!snapshot.diagnostics.valid, "initial physical jam overcapacity must invalidate projection");
    Check(snapshot.diagnostics.invalid_reason.find("jam capacity") != std::string::npos,
          "capacity violation must report the physical constraint, not occupancy mismatch");
}

void TestDownstreamMergeCapacityAndPrefix() {
    VolumeManager manager(3);
    auto downstream = Edge(1.0f, 1.0f, 1.0f, 0.0f);
    downstream.jam_capacity = 1.0f;
    std::vector<ForecastEdge> edges{
        Edge(1.0f, 1.0f, 4.0f, 1.0f),
        Edge(1.0f, 1.0f, 4.0f, 1.0f),
        downstream,
    };
    std::vector<EdgeID> path_a{0, 2};
    std::vector<EdgeID> path_b{1, 2};
    std::vector<ForecastVehicle> vehicles{
        {10, 0, 0.0, 1.0, false, path_a},
        {11, 1, 0.0, 1.0, false, path_b},
    };
    const auto snapshot = manager.BuildForecast(vehicles, edges, 10.0);
    Check(!snapshot.diagnostics.valid,
          "two frozen paths merging into a one-vehicle edge must be rejected");
    Check(snapshot.diagnostics.invalid_reason.find("spillback") != std::string::npos,
          "downstream merge must be diagnosed as unmodeled spillback");

    VolumeManager prefix_manager(2);
    auto prefix_edge = Edge(20.0f, 20.0f, 2.0f, 1.0f);
    prefix_edge.jam_capacity = 1.0f;
    auto feeder_edge = Edge(5.0f, 5.0f, 2.0f, 1.0f);
    feeder_edge.jam_capacity = 2.0f;
    std::vector<ForecastEdge> prefix_edges{prefix_edge, feeder_edge};
    std::vector<EdgeID> prefix_path_a{0};
    std::vector<EdgeID> prefix_path_b{1, 0};
    std::vector<ForecastVehicle> prefix_vehicles{
        {20, 0, 0.0, 1.0, false, prefix_path_a},
        {21, 1, 0.0, 1.0, false, prefix_path_b},
    };
    const auto prefix_snapshot = prefix_manager.BuildForecast(prefix_vehicles, prefix_edges, 10.0);
    Check(!prefix_snapshot.diagnostics.valid &&
              prefix_snapshot.diagnostics.invalid_reason.find("spillback") != std::string::npos,
          "capacity violation before grid-aligned start must be checked");
}

void TestQueueHeldConservativelyToHorizon() {
    VolumeManager manager(1);
    std::vector<ForecastEdge> edges{Edge(1000.0f, 100.0f, 4.0f, 1.0f)};
    std::vector<EdgeID> path{0};
    std::vector<ForecastVehicle> vehicles{{9, 0, 50.0, 0.0, true, path}};
    const auto snapshot = manager.BuildForecast(vehicles, edges, 10.0);
    Check(snapshot.diagnostics.valid, "queued vehicle must produce a conservative forecast");
    Check(snapshot.diagnostics.limited, "queued vehicle forecast must be marked limited");
    Check(snapshot.diagnostics.total_vehicle_seconds == 3600.0,
          "queued vehicle must be held across the covered forecast horizon");
    Check(snapshot.buckets[0].load_epoch(snapshot.diagnostics.first_epoch) == 1.0f,
          "queued vehicle must occupy the first fully covered slot");
    Check(snapshot.diagnostics.limitation_reason.find("Очередь") != std::string::npos,
          "queue approximation must be explicit in diagnostics");
}

void PublishTestEpoch(VolumeManager& manager, uint32_t epoch, float occupancy) {
    VolumeManager::ForecastSnapshot snapshot;
    snapshot.buckets.resize(manager.size());
    snapshot.buckets[0].store_epoch_average(epoch, occupancy);
    snapshot.diagnostics.valid = true;
    snapshot.diagnostics.slot_count = NUM_BUCKETS;
    snapshot.diagnostics.slot_width_sec = BUCKET_WIDTH_SECONDS;
    Check(manager.Publish(std::move(snapshot)), "test epoch snapshot must publish");
}

void TestInvalidateClearsEpochTags() {
    VolumeManager manager(1);
    PublishTestEpoch(manager, 3, 1.25f);
    Check(manager.data()[0].has_epoch(3), "precondition: forecast epoch published");
    const auto revision = manager.revision();
    manager.Invalidate("queued vehicle");
    Check(!manager.data()[0].has_epoch(3),
          "invalid snapshot must clear previously published epoch tags");
    Check(manager.revision() == revision + 1,
          "invalidation must advance the snapshot revision");
    Check(manager.diagnostics().invalid_reason == "queued vehicle",
          "invalidation reason must remain available to diagnostics");
}

void TestClearAdvancesRevision() {
    VolumeManager manager(1);
    PublishTestEpoch(manager, 3, 1.25f);
    const auto revision = manager.revision();
    manager.Clear();
    Check(manager.revision() == revision + 1,
          "clearing snapshot must advance revision and stale old generations");
    Check(!manager.data()[0].has_epoch(3), "clear must remove published epoch tags");
}

void TestStaleEpochAndInvalidPublish() {
    traffic::router::compute::VolumeBucket standalone;
    standalone.store_epoch_average(0, 3.0f);
    Check(standalone.has_epoch(0), "stored epoch must be valid");
    Check(!standalone.has_epoch(1), "different epoch must be stale");
    Check(standalone.load_epoch(1) == 0.0f, "stale epoch must read zero");

    VolumeManager manager(1);
    std::vector<ForecastEdge> edges{Edge(100.0f, 10.0f, 1.0f, 1.0f)};
    std::vector<EdgeID> path{0};
    std::vector<ForecastVehicle> valid_vehicles{{2, 0, 0.0, 10.0, false, path}};
    auto valid_limited = manager.BuildForecast(valid_vehicles, edges, 0.0);
    Check(valid_limited.diagnostics.valid && valid_limited.diagnostics.limited,
          "free-flow frozen projection must be valid and marked limited");
    Check(manager.Publish(std::move(valid_limited)), "valid limited projection may publish");
    Check(manager.diagnostics().valid && manager.diagnostics().limited,
          "published metadata must retain limited status");

    const float published_volume = manager.data()[0].load_epoch(0);
    Check(published_volume > 0.0f && published_volume < 1.0f,
          "published vehicle-seconds must be normalized by exact slot width");

    std::vector<ForecastVehicle> vehicles{{1, 0, 0.0, 0.0, true, path}};
    auto queued = manager.BuildForecast(vehicles, edges, 0.0);
    Check(queued.diagnostics.valid && queued.diagnostics.limited,
          "single queued vehicle must publish a limited conservative forecast");
    Check(queued.buckets[0].load_epoch(0) == 1.0f,
          "queued vehicle must remain on its current edge through the horizon");
    Check(queued.diagnostics.limitation_reason.find("Очередь") != std::string::npos,
          "queue model limitation must be observable");
    Check(manager.Publish(std::move(queued)), "limited queue projection may publish");
    manager.Invalidate("Сброс после проверки очереди");
    Check(!manager.data()[0].has_epoch(0),
          "explicit forecast invalidation must clear published stale epochs");
    Check(!manager.diagnostics().valid && !manager.diagnostics().invalid_reason.empty(),
          "invalid state and reason must be observable after invalidation");
}

} // namespace

int main() {
    TestTwoVehiclesOneEdge();
    TestCrossingSlotsAndCompletion();
    TestAverageOccupancyNonlinearCostBias();
    TestJamOverCapacityIsInvalid();
    TestDownstreamMergeCapacityAndPrefix();
    TestQueueHeldConservativelyToHorizon();
    TestInvalidateClearsEpochTags();
    TestClearAdvancesRevision();
    TestStaleEpochAndInvalidPublish();
    std::cout << "volume forecast standalone: OK\n";
    return 0;
}
