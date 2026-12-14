#include "router/compute/temporal_zonal_potential_field.hpp"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {
using Field = traffic::router::compute::TemporalZonalPotentialField;

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::abort();
    }
}

Field::Fixture MakeFixture() {
    Field::Fixture fixture;
    fixture.node_count = 3;
    fixture.zone_count = 2;
    fixture.row_ptr = {0, 2, 3, 3};
    fixture.col_ind = {1, 2, 2};
    fixture.edge_cost_seconds.resize(Field::kSlots * fixture.col_ind.size());
    fixture.traversal_time_seconds.resize(Field::kSlots * fixture.col_ind.size());
    fixture.node_destination_zone = {1, 1, 0};
    fixture.edge_zone = {0, 1, 1};
    fixture.metadata.epoch_origin_sec = 105.0;
    fixture.metadata.observation_time_sec = 105.0;
    fixture.metadata.publication_time_sec = 111.0;
    fixture.metadata.dt_seconds = 5.0;
    fixture.metadata.physics_substep_seconds = 0.1;
    fixture.metadata.dt_source = "synthetic fixture; dt is metadata only";
    fixture.metadata.source_kind = "synthetic_fixture";
    fixture.metadata.edge_zone_mapping_version = "fixture-map-v1";
    fixture.metadata.occupancy_units = "not_applicable_synthetic";
    fixture.metadata.cost_units = "seconds";
    fixture.metadata.traversal_time_units = "seconds";
    fixture.metadata.uncertainty_future_demand = "not_applicable_synthetic";
    fixture.metadata.uncertainty_current_occupancy_queue = "not_applicable_synthetic";
    fixture.metadata.uncertainty_future_movement = "not_applicable_synthetic";
    fixture.metadata.uncertainty_future_routing = "not_applicable_synthetic";
    for (std::size_t k = 0; k < Field::kSlots; ++k) {
        // w и tau намеренно задаются независимо.
        fixture.edge_cost_seconds[k * 3] = k == 0 ? 2.0 : 8.0;
        fixture.traversal_time_seconds[k * 3] = Field::kSlotWidthSeconds;
        fixture.edge_cost_seconds[k * 3 + 1] = 20.0;
        fixture.traversal_time_seconds[k * 3 + 1] = 112.5;
        fixture.edge_cost_seconds[k * 3 + 2] = 3.0;
        fixture.traversal_time_seconds[k * 3 + 2] = 112.5;
    }
    return fixture;
}

void TestFieldLayersAndReuse() {
    const auto fixture = MakeFixture();
    Field field(fixture);
    Field repeated(fixture);
    Check(field.valid() && repeated.valid(), "synthetic zonal field must build reproducibly");
    Check(std::abs(field.Value(0, 0, 0) - 5.0) < 1e-12,
          "slot zero must include fixture edge costs and conservative waits");
    Check(field.Value(0, 0, 0) == repeated.Value(0, 0, 0) &&
              field.Value(0, 1, 0) == repeated.Value(0, 1, 0),
          "rebuilding from the same fixture must be deterministic");
    Check(std::abs(field.Value(0, 1, 0) - 11.0) < 1e-12,
          "same node at a different departure slot must see different costs");
    const auto before = field.Value(0, 0, 0);
    // Повторно читаем готовое поле без перестройки.
    for (int query = 0; query < 100; ++query) {
        const auto choice = field.BestEdge(0, 0, 0);
        Check(choice.has_value() && choice->edge == 0,
              "precomputed field reader must return a reusable edge choice");
        Check(std::abs(choice->cumulative_cost_seconds - before) < 1e-12,
              "field read must be deterministic and must not rebuild values");
    }
    Check(field.metadata().publication_lag_seconds == 6.0 &&
              field.metadata().epoch_origin_sec == field.metadata().observation_time_sec &&
              field.metadata().forecast_start_sec == field.metadata().observation_time_sec,
          "t0 must begin at t_obs and L must equal t_pub minus t_obs");
    Check(field.metadata().slot_count == 32 &&
              field.metadata().slot_width_seconds == 112.5 &&
              field.metadata().forecast_end_sec - field.metadata().forecast_start_sec == 3600.0,
          "metadata must expose exact K, Delta and finite horizon");
    Check(field.metadata().uncertainty_future_demand == "not_applicable_synthetic" &&
              field.metadata().uncertainty_current_occupancy_queue == "not_applicable_synthetic" &&
              field.metadata().uncertainty_future_movement == "not_applicable_synthetic" &&
              field.metadata().uncertainty_future_routing == "not_applicable_synthetic",
          "synthetic uncertainty components must not imply physical data");
    Check(field.metadata().sampled_fifo,
          "monotone sampled arrivals must pass the sampled FIFO check");
    Check(std::abs(field.metadata().accumulated_rounding_wait_seconds) < 1e-12 &&
              std::abs(field.metadata().max_rounding_wait_seconds) < 1e-12,
          "fixture-aligned arrivals must have zero global rounding wait");
    Check(field.edge_zone(0) == 0 && field.edge_zone(1) == 1,
          "edge-to-zone mapping must be retained by the reusable field");
    Check(field.metadata().approximation_limited && field.metadata().phase_mode == "none",
          "conservative discrete field must remain explicitly approximation-limited");
    Check(field.metadata().field_bytes > 0 && field.metadata().zones == 2 &&
              field.metadata().nodes == 3,
          "field dimensions and storage size must be observable");
}

void TestWaitAccountingAndTailBoundary() {
    auto fixture = MakeFixture();
    fixture.traversal_time_seconds[0] = 1.0;
    fixture.traversal_time_seconds[2] = 112.5;
    fixture.traversal_time_seconds[3] = 112.5;
    fixture.edge_cost_seconds[0] = 2.0;
    fixture.edge_cost_seconds[1] = 200.0;
    fixture.edge_cost_seconds[2] = 3.0;
    fixture.edge_cost_seconds[3] = 3.0;
    Field field(std::move(fixture));
    Check(field.valid(), "boundary fixture must build");
    const auto choice = field.BestEdge(0, 0, 0);
    Check(choice && choice->edge == 0, "the lower-cost route must be selected");
    Check(std::abs(choice->cumulative_rounding_wait_seconds - 111.5) < 1e-12,
          "ceil wait must be counted separately from w and tau");
    Check(std::abs(choice->cumulative_cost_seconds - 116.5) < 1e-12,
          "returned value must include w plus explicit rounding waits");
    Check(std::abs(field.metadata().max_selected_path_rounding_wait_seconds - 111.5) < 1e-12 &&
              std::abs(field.metadata().max_selected_path_accumulated_wait_seconds - 111.5) < 1e-12,
          "metadata must report selected-path maximum and accumulated wait");
    Check(choice->path_rounding_wait_count == 1,
          "selected route wait count includes only positive rounding waits");

    auto tail_fixture = MakeFixture();
    tail_fixture.traversal_time_seconds[0] =
        (static_cast<double>(Field::kSlots) * Field::kSlotWidthSeconds) + 1.0;
    for (std::size_t slot = 0; slot < Field::kSlots; ++slot) {
        tail_fixture.edge_cost_seconds[slot * 3 + 1] = 1.0;
        tail_fixture.traversal_time_seconds[slot * 3 + 1] =
            (static_cast<double>(Field::kSlots) * Field::kSlotWidthSeconds) + 1.0;
        tail_fixture.edge_cost_seconds[slot * 3 + 2] = 1.0;
        tail_fixture.traversal_time_seconds[slot * 3 + 2] = 112.5;
    }
    Field tail(std::move(tail_fixture));
    Check(tail.valid(), "tail fixture is structurally valid");
    Check(std::isinf(tail.Value(0, 0, 0)),
          "transition beyond the horizon must be rejected, never clamped");
    Check(tail.metadata().tail_rejected_transition_count > 0,
          "tail rejection count must be exported");
}

void TestTerminalUnreachableAndInvalidInputs() {
    auto fixture = MakeFixture();
    fixture.row_ptr = {0, 1, 1, 1};
    fixture.col_ind = {1};
    fixture.edge_cost_seconds.resize(Field::kSlots);
    fixture.traversal_time_seconds.resize(Field::kSlots);
    fixture.edge_zone = {0};
    for (std::size_t k = 0; k < Field::kSlots; ++k) {
        fixture.edge_cost_seconds[k] = 1.0;
        fixture.traversal_time_seconds[k] = Field::kSlotWidthSeconds;
    }
    Field field(std::move(fixture));
    Check(field.valid(), "unreachable fixture must build");
    Check(field.Value(0, 0, 2) == 0.0,
          "destination zone is a zero-cost terminal in every layer");
    Check(std::isinf(field.Value(0, 0, 0)),
          "a dead-end node must remain unreachable");
    Check(field.metadata().unreachable_state_count > 0,
          "unreachable synthetic states must be counted");

    auto boundary = MakeFixture();
    boundary.row_ptr = {0, 1, 1, 1};
    boundary.col_ind = {2};
    boundary.edge_cost_seconds.resize(Field::kSlots);
    boundary.traversal_time_seconds.resize(Field::kSlots);
    boundary.edge_zone = {0};
    for (std::size_t k = 0; k < Field::kSlots; ++k) {
        boundary.edge_cost_seconds[k] = 1.0;
        boundary.traversal_time_seconds[k] = Field::kSlotWidthSeconds;
    }
    boundary.traversal_time_seconds[0] =
        static_cast<double>(Field::kSlots) * Field::kSlotWidthSeconds;
    Field at_horizon(std::move(boundary));
    Check(at_horizon.valid(), "exact-horizon fixture must build");
    Check(std::isinf(at_horizon.Value(0, 0, 0)),
          "arrival at exactly slot K must be rejected rather than clamped");
    Check(at_horizon.metadata().tail_rejected_transition_count > 0,
          "exact-horizon transition must increment the tail counter");

    auto invalid = MakeFixture();
    invalid.traversal_time_seconds[0] = 0.0;
    Field invalid_field(std::move(invalid));
    Check(!invalid_field.valid(), "nonpositive tau must be rejected");
}

void TestNonFifoIsExplicit() {
    auto fixture = MakeFixture();
    fixture.traversal_time_seconds[0] = 500.0;
    fixture.traversal_time_seconds[3] = 1.0;
    Field field(std::move(fixture));
    Check(field.valid(), "non-FIFO fixture remains inspectable as a synthetic field");
    Check(!field.metadata().sampled_fifo &&
              field.metadata().sampled_fifo_violation_count > 0,
          "non-FIFO sampled arrivals must be marked, not claimed FIFO");
}
} // namespace

int main() {
    TestFieldLayersAndReuse();
    TestWaitAccountingAndTailBoundary();
    TestTerminalUnreachableAndInvalidInputs();
    TestNonFifoIsExplicit();
    std::cout << "synthetic temporal zonal field: 4 test groups passed\n";
    return 0;
}
