#include "router/compute/oracle_field_router.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {
using Policy = traffic::router::compute::TemporalZonePolicy;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void TestPackedZoneBuildAndLookup() {
    const std::vector<Policy::Edge> rows{0, 2, 3, 3};
    const std::vector<Policy::Node> cols{1, 2, 2};
    const std::vector<Policy::Zone> zones{1, 1, 0};
    auto provider = [](std::size_t slot, Policy::Edge edge) {
        if (edge == 0) return Policy::Transition{slot == 0 ? 2.0 : 8.0, 112.5};
        if (edge == 1) return Policy::Transition{20.0, 112.5};
        return Policy::Transition{3.0, 112.5};
    };
    Policy policy;
    Require(policy.Build(3, rows, cols, zones, 0, 112.5, provider), "fixture should build");
    Require(policy.node_count() == 3 && policy.destination_zone() == 0 &&
                policy.forecast_start_seconds() == 112.5,
            "built policy must retain the state dimensions and forecast origin");
    Require(policy.diagnostics().policy_bytes == 3 * Policy::kSlots *
                (2 * sizeof(std::uint8_t) + sizeof(float) + sizeof(double)),
            "policy storage must include ordinal, physical time, and selection cost per state");
    Require(policy.Step(0, 0, rows, cols, zones, 0).edge == 0, "slot zero choice mismatch");
    Require(policy.diagnostics().evaluated_transitions > 0, "transition counter must advance");
}

void TestFloorArrivalBoundaries() {
    const std::vector<Policy::Edge> rows{0, 1, 1};
    const std::vector<Policy::Node> cols{1};
    const std::vector<Policy::Zone> zones{1, 0};
    // Одна дуга сразу в терминал: причины промаха, кроме отсечки, исключены.
    for (const std::size_t m : {1u, 2u, 32u}) {
        const double threshold = m * Policy::kSlotWidthSeconds;
        for (const double tau : {std::nextafter(threshold, 0.0), threshold,
                                 std::nextafter(threshold, std::numeric_limits<double>::infinity())}) {
            const auto advance = tau < threshold ? m - 1 : m;
            Policy policy;
            Require(policy.Build(2, rows, cols, zones, 0, 0.0,
                        [tau](std::size_t, Policy::Edge) { return Policy::Transition{1.0, tau}; }),
                    "Не удалось построить пограничную однодуговую политику");
            Require(policy.diagnostics().tail_rejected_transitions == advance,
                    "Неверное число дуг, отвергнутых у конца окна");
            for (std::size_t slot = 0; slot < Policy::kSlots; ++slot) {
                const auto step = policy.Step(slot, 0, rows, cols, zones, 0);
                if (slot + advance < Policy::kSlots) {
                    Require(step.status == Policy::LookupStatus::TemporalHit && step.edge == 0 &&
                                step.next_policy_slot == slot + advance,
                            "Допустимая пограничная дуга потеряна или попала не в свой слой");
                    Require(step.physical_time_seconds == static_cast<float>(tau) &&
                                step.selection_cost_seconds == 1.0,
                            "Классификация слота не должна менять время и цену");
                } else {
                    Require(step.status == Policy::LookupStatus::NoPolicy,
                            "Дуга, прибывающая на границу конца или за неё, недопустима");
                }
            }
        }
    }
}
void TestAbsoluteCausalSlotBoundaries() {
    constexpr double start = 112.5;
    Require(Policy::Lookup(100.0, start) == Policy::LookupStatus::PreForecastFallback,
            "pre-forecast time must request fallback");
    Require(Policy::Slot(112.5, start) == 0, "forecast origin must be slot zero");
    Require(Policy::Slot(224.999, start) == 0, "time before boundary must remain in previous slot");
    Require(Policy::Slot(225.0, start) == 1, "exact boundary must use next slot");
    const double end = Policy::ForecastEnd(start);
    Require(Policy::Lookup(end, start) == Policy::LookupStatus::OutOfHorizon &&
                Policy::Slot(end, start) == Policy::kSlots,
            "exclusive horizon end must not clamp");
    Require(Policy::Lookup(100.0, 100.0) == Policy::LookupStatus::InvalidField,
            "non-aligned F must reject");
}


void TestBoundarySnapNeverCreatesNegativeWait() {
    const std::vector<Policy::Edge> rows{0, 1, 1};
    const std::vector<Policy::Node> cols{1};
    const std::vector<Policy::Zone> zones{1, 0};
    const double just_after = std::nextafter(Policy::kSlotWidthSeconds,
                                             std::numeric_limits<double>::infinity());
    auto provider = [just_after](std::size_t, Policy::Edge) {
        return Policy::Transition{1.0, just_after};
    };
    Policy policy;
    Require(policy.Build(2, rows, cols, zones, 0, 0.0, provider), "boundary fixture should build");
    const auto step = policy.Step(0, 0, rows, cols, zones, 0);
    Require(step.status == Policy::LookupStatus::TemporalHit && step.next_policy_slot == 1,
            "near-boundary arrival must use the aligned next layer");
    Require(step.rounding_wait_seconds >= 0.0,
            "rounding wait must not be negative immediately after an exact boundary");
}

void TestExactSuccessorSlotSurvivesFloatTauStorage() {
    const std::vector<Policy::Edge> rows{0, 1, 1};
    const std::vector<Policy::Node> cols{1};
    const std::vector<Policy::Zone> zones{1, 0};
    constexpr double tau = Policy::kSlotWidthSeconds + 1.0e-6;
    auto provider = [=](std::size_t, Policy::Edge) {
        return Policy::Transition{1.0, tau};
    };
    Policy policy;
    Require(policy.Build(2, rows, cols, zones, 0, 0.0, provider),
            "near-boundary successor fixture should build");
    const auto step = policy.Step(0, 0, rows, cols, zones, 0);
    Require(step.status == Policy::LookupStatus::TemporalHit && step.next_policy_slot == 1,
            "successor layer must follow the absolute arrival boundary");
}

void TestPolicyCursorAndPhysicalEtaAreSeparate() {
    const std::vector<Policy::Edge> rows{0, 1, 2, 2};
    const std::vector<Policy::Node> cols{1, 2};
    const std::vector<Policy::Zone> zones{1, 1, 0};
    auto provider = [](std::size_t, Policy::Edge) { return Policy::Transition{10.0, 10.0}; };
    Policy policy;
    Require(policy.Build(3, rows, cols, zones, 0, 0.0, provider), "chain should build");
    std::size_t cursor = Policy::Slot(50.0, 0.0);
    double eta = 50.0;
    std::uint32_t node = 0;
    int traversed = 0;
    while (node != 2 && traversed < 4) {
        const auto step = policy.Step(cursor, node, rows, cols, zones, 0);
        Require(step.status == Policy::LookupStatus::TemporalHit, "chain step must be a hit");
        eta += step.physical_time_seconds;
        Require(step.next_policy_slot == 0, "sub-bin edge must retain its build layer");
        Require(Policy::Slot(eta, 0.0) == 0, "physical ETA must remain in slot zero");
        Require(step.rounding_wait_seconds == 0.0,
                "same-bin closure must not insert artificial rounding wait");
        cursor = Policy::Slot(eta, 0.0);
        node = step.next_node;
        ++traversed;
    }
    Require(node == 2 && eta == 70.0, "physical ETA must add tau only");
    Require(policy.Step(cursor, node, rows, cols, zones, 0).status ==
                Policy::LookupStatus::TerminalZone,
            "destination zone is a portal, not exact target");
}

void TestLongSameSlotChain() {
    constexpr std::size_t length = 33;
    std::vector<Policy::Edge> rows(length + 1);
    std::vector<Policy::Node> cols(length - 1);
    std::vector<Policy::Zone> zones(length, 1);
    zones.back() = 0;
    for (std::size_t node = 0; node + 1 < length; ++node) {
        rows[node] = static_cast<Policy::Edge>(node);
        cols[node] = static_cast<Policy::Node>(node + 1);
    }
    rows[length - 1] = static_cast<Policy::Edge>(cols.size());
    rows[length] = static_cast<Policy::Edge>(cols.size());
    Policy policy;
    Require(policy.Build(length, rows, cols, zones, 0, 0.0,
                [](std::size_t, Policy::Edge) { return Policy::Transition{1.0, 1.0}; }),
            "long same-slot chain should build");
    std::size_t slot = 0;
    std::uint32_t node = 0;
    for (std::size_t step_index = 0; step_index < length - 1; ++step_index) {
        const auto step = policy.Step(slot, node, rows, cols, zones, 0);
        Require(step.status == Policy::LookupStatus::TemporalHit,
                "long sub-bin chain must remain finite beyond 31 edges");
        node = step.next_node;
        slot = step.next_policy_slot;
    }
    Require(node == length - 1, "long same-slot chain must reach portal");
}

void TestResidualPhaseUsesRuntimeSlot() {
    const std::vector<Policy::Edge> rows{0, 1, 3, 3, 3};
    const std::vector<Policy::Node> cols{1, 2, 3};
    const std::vector<Policy::Zone> zones{1, 1, 0, 0};
    Policy policy;
    Require(policy.Build(4, rows, cols, zones, 0, 0.0,
                [](std::size_t slot, Policy::Edge edge) {
                    if (edge == 0) return Policy::Transition{1.0, 100.0};
                    if (edge == 1) return Policy::Transition{slot == 0 ? 1.0 : 50.0, 100.0};
                    return Policy::Transition{slot == 0 ? 50.0 : 1.0, 100.0};
                }),
            "residual phase fixture should build");
    const auto first = policy.Step(Policy::Slot(50.0, 0.0), 0, rows, cols, zones, 0);
    Require(first.status == Policy::LookupStatus::TemporalHit && first.edge == 0 &&
                first.next_policy_slot == 0,
            "build bin keeps the departure-bin successor despite residual phase");
    const double physical_eta = 50.0 + first.physical_time_seconds;
    const std::size_t runtime_slot = Policy::Slot(physical_eta, 0.0);
    Require(runtime_slot == 1 && runtime_slot != first.next_policy_slot,
            "tau=100 from F+50 must separate runtime and build bins");
    const auto runtime_choice = policy.Step(runtime_slot, 1, rows, cols, zones, 0);
    const auto build_choice = policy.Step(first.next_policy_slot, 1, rows, cols, zones, 0);
    Require(runtime_choice.status == Policy::LookupStatus::TemporalHit && runtime_choice.edge == 2 &&
                build_choice.status == Policy::LookupStatus::TemporalHit && build_choice.edge == 1,
            "runtime must choose the edge from the physical-arrival bin, not the build successor bin");
}

void TestFifoInversionIsVisible() {
    const std::vector<Policy::Edge> rows{0, 1, 1};
    const std::vector<Policy::Node> cols{1};
    const std::vector<Policy::Zone> zones{1, 0};
    Policy policy;
    Require(policy.Build(2, rows, cols, zones, 0, 0.0,
                [](std::size_t slot, Policy::Edge) {
                    return Policy::Transition{1.0, slot == 0 ? 230.0 : 1.0};
                }), "FIFO inversion fixture should build with diagnostic");
    Require(policy.diagnostics().fifo_violations > 0,
            "FIFO inversion must remain visible in diagnostics");
    Policy monotone;
    Require(monotone.Build(2, rows, cols, zones, 0, 0.0,
                [](std::size_t slot, Policy::Edge) {
                    return Policy::Transition{1.0, slot == 0 ? 100.0 : 1.0};
                }), "moderate FIFO decrease fixture should build");
    Require(monotone.diagnostics().fifo_violations == 0,
            "tau decrease below one slot must not be classified as FIFO violation");
}


void TestProductionTransitionObjectiveTerms() {
    using traffic::router::compute::ComputeTemporalPolicyTransition;
    using traffic::router::compute::OracleCostMode;
    traffic::ExtendedAttributes attrs{};
    attrs.t_free_base = 5.0f;
    attrs.visual_capacity = 10;
    attrs.jam_capacity = 20;
    attrs.highway_class = 0;
    const auto ue = ComputeTemporalPolicyTransition(15.0, 20, &attrs, OracleCostMode::UserEquilibrium);
    const auto so = ComputeTemporalPolicyTransition(15.0, 20, &attrs, OracleCostMode::SystemOptimal);
    const double tau = traffic::physics::ComputeHyperbolicTravelTime(
        15.0, 5.0, 10.0, 20.0, traffic::physics::DavidsonJByClass(0));
    const double fixed = 15.0;
    const double pigou = traffic::physics::ComputeHyperbolicPigouTax(
        15.0, 5.0, 10.0, 20.0, traffic::physics::DavidsonJByClass(0));
    Require(std::abs(ue.physical_time_seconds - tau) < 1e-9 &&
                std::abs(ue.selection_cost_seconds - (tau + fixed)) < 1e-9,
            "production UE helper must add fixed penalty only to selection objective");
    Require(std::abs(so.physical_time_seconds - tau) < 1e-9 &&
                std::abs(so.selection_cost_seconds - (tau + fixed + pigou)) < 1e-9,
            "production SO helper must add exactly one fixed penalty and one Pigou tax");
}

void TestFixedSelectionPenaltyDoesNotChangePhysicalEta() {
    const std::vector<Policy::Edge> rows{0, 2, 3, 4, 4};
    const std::vector<Policy::Node> cols{1, 2, 3, 3};
    const std::vector<Policy::Zone> zones{1, 1, 1, 0};
    auto provider = [](std::size_t, Policy::Edge edge) {
        if (edge == 0) return Policy::Transition{10.0 + 30.0, 10.0};
        if (edge == 1) return Policy::Transition{25.0 + 0.0, 25.0};
        return Policy::Transition{1.0, 1.0};
    };
    Policy policy;
    Require(policy.Build(4, rows, cols, zones, 0, 0.0, provider),
            "fixed-penalty route choice fixture should build");
    const auto step = policy.Step(0, 0, rows, cols, zones, 0);
    Require(step.status == Policy::LookupStatus::TemporalHit && step.edge == 1,
            "fixed objective penalty must influence transition selection");
    Require(step.physical_time_seconds == 25.0,
            "physical ETA must retain tau only, excluding the objective penalty");
    Require(step.selection_cost_seconds == 25.0,
            "selection objective must remain visible separately from physical tau");
}

void TestSameSlotClosureAllowsShortChain() {
    const std::vector<Policy::Edge> rows{0, 1, 2, 3, 3};
    const std::vector<Policy::Node> cols{1, 2, 3};
    const std::vector<Policy::Zone> zones{1, 1, 1, 0};
    auto provider = [](std::size_t, Policy::Edge) { return Policy::Transition{10.0, 10.0}; };
    Policy policy;
    Require(policy.Build(4, rows, cols, zones, 0, 0.0, provider), "same-slot chain should build");
    std::size_t slot = 0;
    std::uint32_t node = 0;
    double eta = 0.0;
    for (std::uint32_t expected = 1; expected <= 3; ++expected) {
        const auto step = policy.Step(slot, node, rows, cols, zones, 0);
        Require(step.status == Policy::LookupStatus::TemporalHit && step.next_node == expected,
                "same-slot closure must preserve a short path");
        eta += step.physical_time_seconds;
        slot = Policy::Slot(eta, 0.0);
        node = step.next_node;
    }
    Require(node == 3 && eta == 30.0 && slot == 0, "physical ETA must not add artificial bin wait");
}

void TestPositiveCycleStillTerminates() {
    const std::vector<Policy::Edge> rows{0, 1, 3, 4, 4};
    const std::vector<Policy::Node> cols{1, 0, 2, 3};
    const std::vector<Policy::Zone> zones{1, 1, 1, 0};
    auto provider = [](std::size_t, Policy::Edge edge) {
        return Policy::Transition{edge == 1 ? 1.0 : 10.0, edge == 1 ? 1.0 : 10.0};
    };
    Policy policy;
    Require(policy.Build(4, rows, cols, zones, 0, 0.0, provider), "positive cycle fixture should build");
    const auto step = policy.Step(0, 0, rows, cols, zones, 0);
    Require(step.status == Policy::LookupStatus::TemporalHit && step.next_node == 1,
            "positive cycle must select the finite exit path");
}
void TestUnreachableAndTailStatuses() {
    const std::vector<Policy::Zone> zones{1, 0};
    const std::vector<Policy::Edge> dead_rows{0, 0, 0};
    const std::vector<Policy::Node> dead_cols;
    auto normal = [](std::size_t, Policy::Edge) { return Policy::Transition{1.0, 10.0}; };
    Policy dead;
    Require(dead.Build(2, dead_rows, dead_cols, zones, 0, 0.0, normal), "dead-end fixture should build");
    Require(dead.Step(0, 0, dead_rows, dead_cols, zones, 0).status ==
                Policy::LookupStatus::NoPolicy && dead.diagnostics().unreachable_states > 0,
            "dead-end must be explicit and counted");

    const std::vector<Policy::Edge> rows{0, 1, 1};
    const std::vector<Policy::Node> cols{1};
    auto tail = [](std::size_t slot, Policy::Edge) {
        return Policy::Transition{1.0, slot == 0 ? Policy::kSlots * Policy::kSlotWidthSeconds : 10.0};
    };
    Policy tail_only;
    Require(tail_only.Build(2, rows, cols, zones, 0, 0.0, tail), "tail fixture should build");
    Require(tail_only.Step(0, 0, rows, cols, zones, 0).status ==
                Policy::LookupStatus::NoPolicy && tail_only.diagnostics().tail_rejected_transitions > 0,
            "tail-only transition must be rejected and counted");
}

void TestOrdinalCapacityBoundaries() {
    const std::vector<Policy::Zone> zones{1, 0};
    auto provider = [](std::size_t, Policy::Edge) { return Policy::Transition{1.0, 112.5}; };
    std::vector<Policy::Edge> rows255{0, 255, 255};
    std::vector<Policy::Node> cols255(255, 1);
    Policy accepted;
    Require(accepted.Build(2, rows255, cols255, zones, 0, 0.0, provider), "degree 255 fits");
    std::vector<Policy::Edge> rows256{0, 256, 256};
    std::vector<Policy::Node> cols256(256, 1);
    Policy rejected;
    Require(!rejected.Build(2, rows256, cols256, zones, 0, 0.0, provider), "degree 256 rejects");
}

void TestInvalidOriginAndVeryLargeTau() {
    const std::vector<Policy::Edge> rows{0, 1, 1};
    const std::vector<Policy::Node> cols{1};
    const std::vector<Policy::Zone> zones{1, 0};
    auto normal = [](std::size_t, Policy::Edge) { return Policy::Transition{1.0, 10.0}; };
    Policy invalid;
    Require(!invalid.Build(2, rows, cols, zones, 0, 1.0, normal), "nonaligned F rejects");
    auto huge = [](std::size_t, Policy::Edge) {
        return Policy::Transition{1.0, std::numeric_limits<double>::max()};
    };
    Policy tail;
    Require(tail.Build(2, rows, cols, zones, 0, 0.0, huge), "huge finite tau is safely inspectable");
    Require(tail.diagnostics().tail_rejected_transitions > 0,
            "huge tau must increment tail rejection");
    Require(tail.Step(0, 0, rows, cols, zones, 0).status != Policy::LookupStatus::TemporalHit,
            "huge tau must not produce a temporal hit");
}
} // namespace

int main() {
    try {
        TestPackedZoneBuildAndLookup();
        TestAbsoluteCausalSlotBoundaries();
        TestFloorArrivalBoundaries();
        TestBoundarySnapNeverCreatesNegativeWait();
        TestExactSuccessorSlotSurvivesFloatTauStorage();
        TestPolicyCursorAndPhysicalEtaAreSeparate();
        TestSameSlotClosureAllowsShortChain();
        TestPositiveCycleStillTerminates();
        TestLongSameSlotChain();
        TestResidualPhaseUsesRuntimeSlot();
        TestFifoInversionIsVisible();
        TestUnreachableAndTailStatuses();
        TestProductionTransitionObjectiveTerms();
        TestFixedSelectionPenaltyDoesNotChangePhysicalEta();
        TestOrdinalCapacityBoundaries();
        TestInvalidOriginAndVeryLargeTau();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    std::cout << "temporal zone policy prototype: 10 groups passed\n";
    return 0;
}
