#include "router/compute/temporal_potential_field.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace {

using Solver = traffic::router::compute::TemporalPotentialField<double>;
using Index = Solver::Index;

void Check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::abort();
    }
}

bool Near(double actual, double expected, double tolerance = 1.0e-8) {
    return std::abs(actual - expected) <= tolerance * std::max(1.0, std::abs(expected));
}

std::vector<double> RepeatEdgeValues(std::size_t intervals,
                                    std::size_t edges,
                                    const std::vector<double>& per_edge) {
    std::vector<double> values((intervals + 1) * edges);
    for (std::size_t k = 0; k <= intervals; ++k) {
        std::copy(per_edge.begin(), per_edge.end(), values.begin() + k * edges);
    }
    return values;
}

void TestShortAndLongTransitions() {
    const std::vector<Index> rows{0, 1, 2, 2};
    const std::vector<Index> cols{1, 2};
    constexpr std::size_t intervals = 2;
    Solver::Options options{intervals, 100.0, 1.0e-12, 10000};

    std::vector<double> tau((intervals + 1) * 2);
    std::vector<double> costs((intervals + 1) * 2);
    for (std::size_t k = 0; k <= intervals; ++k) {
        tau[k * 2] = k == 1 ? 150.0 : 25.0; // short transition, then an arrival beyond H
        tau[k * 2 + 1] = 150.0; // long transition
        costs[k * 2] = k == intervals ? 5.0 : 3.0;
        costs[k * 2 + 1] = k == intervals ? 7.0 : (k == 0 ? 2.0 : 4.0);
    }

    Solver solver(3, rows, cols, tau, costs, options);
    Check(solver.valid(), "short/long transition fixture must validate");
    Check(solver.Solve(2), "short/long transition fixture must solve: " + solver.error());
    Check(Near(solver.Value(0, 0), 5.5), "sub-step arrival must interpolate future layers");
    Check(Near(solver.Value(0, 1), 2.0), "chain successor must use the current selection cost");
    Check(Near(solver.Value(1, 0), 10.0),
          "arrival after horizon must use terminal tail; actual=" + std::to_string(solver.Value(1, 0)));
    Check(Near(solver.TerminalTail(1), 7.0), "terminal tail must use nonzero terminal edge cost");
    Check(Near(solver.TerminalTail(0), 12.0), "terminal tail must solve shortest path");
    Check(Near(solver.Value(intervals, 0), solver.TerminalTail(0)),
          "the terminal layer must expose the frozen terminal shortest-path tail");
    Check(solver.diagnostics().tail_approximation,
          "frozen terminal continuation must be explicitly diagnosed as approximate");
}

void TestCrossHorizonInterpolation() {
    const std::vector<Index> rows{0, 1, 2, 2};
    const std::vector<Index> cols{1, 2};
    constexpr std::size_t intervals = 2;
    const Solver::Options options{intervals, 100.0, 1.0e-12, 10000};
    const std::vector<double> tau = RepeatEdgeValues(intervals, 2, {150.0, 150.0});
    std::vector<double> costs((intervals + 1) * 2);
    for (std::size_t k = 0; k <= intervals; ++k) {
        costs[k * 2] = k == intervals ? 5.0 : 3.0;
        costs[k * 2 + 1] = k == intervals ? 7.0 : 2.0;
    }
    Solver solver(3, rows, cols, tau, costs, options);
    Check(solver.Solve(2), "cross-horizon fixture must solve: " + solver.error());
    Check(Near(solver.Value(0, 0), 7.5),
          "arrival between the final in-horizon slice and H must interpolate to terminal tail");
    Check(Near(solver.Value(1, 0), 10.0), "later departure must use the frozen tail directly");
}

void TestContractiveCycleAndResidualCertificate() {
    const std::vector<Index> rows{0, 2, 2};
    const std::vector<Index> cols{0, 1};
    constexpr std::size_t intervals = 2;
    const Solver::Options options{intervals, 100.0, 1.0e-12, 10000};
    const std::vector<double> tau = RepeatEdgeValues(intervals, 2, {25.0, 25.0});
    std::vector<double> costs((intervals + 1) * 2);
    costs[0] = 1.0;
    costs[1] = 100.0;
    costs[2] = 1.0;
    costs[3] = 0.0;
    costs[4] = 1.0;
    costs[5] = 0.0;

    Solver solver(2, rows, cols, tau, costs, options);
    Check(solver.Solve(1), "cycle fixture must converge: " + solver.error());
    Check(Near(solver.Value(0, 0), 4.0),
          "same-layer cycle fixed point must be solved, not swept a fixed count; actual=" + std::to_string(solver.Value(0, 0)));
    Check(solver.diagnostics().iterations > 1, "cycle must exercise fixed-point iterations");
    Check(solver.FutureErrorBudget(0) > 0.0,
          "future-layer error must be budgeted separately from the local residual");
    Check(solver.diagnostics().max_bellman_residual <= options.tolerance,
          "full Bellman residual must satisfy the requested tolerance");
    Check(solver.diagnostics().max_total_error_bound >= solver.diagnostics().max_bellman_residual,
          "reported error bound must include the residual");
    Check(std::isfinite(solver.ErrorBound(0)), "cycle error certificate must be finite");
    Check(solver.FutureErrorBudget(0) > 0.0,
          "future-layer error must be budgeted separately from the local residual");
    Check(solver.ErrorBound(0) + 1.0e-15 >=
              solver.BellmanResidual(0) / (1.0 - 0.75),
          "fixed-point error bound must include residual divided by 1-q");
    Check(Near(solver.Value(0, 1), 0.0), "target must be absorbing in every temporal layer");
}

void TestFiniteReachabilityAndFrozenSnapshot() {
    const std::vector<Index> rows{0, 1, 2, 2, 2};
    const std::vector<Index> cols{1, 2};
    constexpr std::size_t intervals = 2;
    const Solver::Options options{intervals, 100.0, 1.0e-12, 10000};
    std::vector<double> tau = RepeatEdgeValues(intervals, 2, {50.0, 50.0});
    std::vector<double> costs = RepeatEdgeValues(intervals, 2, {3.0, 4.0});
    Solver solver(4, rows, cols, tau, costs, options);
    std::fill(costs.begin(), costs.end(), 1000.0);
    Check(solver.Solve(2), "disconnected node fixture must solve: " + solver.error());
    Check(Near(solver.Value(0, 0), 7.0), "solver must own a deep copy of input snapshots");
    Check(solver.IsFinite(0, 0) && solver.IsFinite(intervals, 0),
          "reachable nodes must carry an explicit finite mask");
    Check(!solver.IsFinite(0, 3) && !solver.IsFinite(intervals, 3),
          "disconnected nodes must remain explicitly unreachable");
    Check(std::isinf(solver.Value(0, 3)), "unreachable values must not be encoded as a finite sentinel");
}

void TestInvalidPhysicalTimeRejected() {
    const std::vector<Index> rows{0, 1, 1};
    const std::vector<Index> cols{1};
    const std::vector<double> valid_costs{1.0, 1.0};
    const Solver::Options options{1, 100.0, 1.0e-10, 100};

    const std::vector<double> zero_tau{0.0, 1.0};
    Solver zero_solver(2, rows, cols, zero_tau, valid_costs, options);
    Check(!zero_solver.valid(), "zero physical transition time must be rejected");

    const std::vector<double> bad_tau{std::numeric_limits<double>::quiet_NaN(), 1.0};
    Solver nan_solver(2, rows, cols, bad_tau, valid_costs, options);
    Check(!nan_solver.valid(), "nonfinite physical transition time must be rejected");

    const std::vector<double> unresolved_tau{1.0e-20, 1.0};
    Solver unresolved_solver(2, rows, cols, unresolved_tau, valid_costs, options);
    Check(!unresolved_solver.valid(), "sub-precision tau must be rejected instead of faking q < 1");

    const std::vector<double> negative_costs{-1.0, 1.0};
    const std::vector<double> valid_tau{10.0, 10.0};
    Solver cost_solver(2, rows, cols, valid_tau, negative_costs, options);
    Check(!cost_solver.valid(), "negative selection cost must be rejected by Dijkstra-tail contract");
}

double RefinedSmoothValue(std::size_t intervals, double delta) {
    const std::vector<Index> rows{0, 1, 2, 2};
    const std::vector<Index> cols{1, 2};
    const double horizon = static_cast<double>(intervals) * delta;
    std::vector<double> tau((intervals + 1) * 2);
    std::vector<double> costs((intervals + 1) * 2);
    for (std::size_t k = 0; k <= intervals; ++k) {
        const double time = static_cast<double>(k) * delta;
        tau[k * 2] = 17.0;
        tau[k * 2 + 1] = 11.0;
        costs[k * 2] = 3.0;
        costs[k * 2 + 1] = 5.0 + 0.5 * std::sin(2.0 * std::acos(-1.0) * time / 2000.0);
    }
    Solver::Options options{intervals, delta, 1.0e-12, 10000};
    Solver solver(3, rows, cols, tau, costs, options);
    Check(solver.Solve(2), "smooth refinement fixture must solve: " + solver.error());
    Check(Near(solver.TerminalTail(1), costs[intervals * 2 + 1]),
          "terminal tail must retain terminal-layer cost");
    (void)horizon;
    return solver.Value(0, 0);
}

void TestGridRefinementAndConstantExactness() {
    const double exact_smooth = 8.0 + 0.5 * std::sin(2.0 * std::acos(-1.0) * 17.0 / 2000.0);
    const double smooth32 = RefinedSmoothValue(32, 3600.0 / 32.0);
    const double smooth64 = RefinedSmoothValue(64, 3600.0 / 64.0);
    const double smooth128 = RefinedSmoothValue(128, 3600.0 / 128.0);
    const double error32 = std::abs(smooth32 - exact_smooth);
    const double error64 = std::abs(smooth64 - exact_smooth);
    const double error128 = std::abs(smooth128 - exact_smooth);
    Check(error64 < error32 && error128 < error64,
          "smooth fixture error must decrease for K=32,64,128");

    const std::vector<Index> rows{0, 1, 2, 2};
    const std::vector<Index> cols{1, 2};
    for (std::size_t intervals : {32U, 64U, 128U}) {
        const double delta = 3600.0 / static_cast<double>(intervals);
        const std::vector<double> tau = RepeatEdgeValues(intervals, 2, {17.0, 11.0});
        const std::vector<double> costs = RepeatEdgeValues(intervals, 2, {3.0, 5.0});
        Solver solver(3, rows, cols, tau, costs,
                      Solver::Options{intervals, delta, 1.0e-12, 10000});
        Check(solver.Solve(2), "constant refinement fixture must solve: " + solver.error());
        Check(Near(solver.Value(0, 0), 8.0), "constant fixture must be exact for every K");
    }
}

void TestFloatStorageInstantiation() {
    using FloatSolver = traffic::router::compute::TemporalPotentialField<float>;
    const std::vector<Index> rows{0, 1, 1};
    const std::vector<Index> cols{1};
    const std::vector<float> tau{10.0f, 10.0f};
    const std::vector<float> costs{2.0f, 3.0f};
    FloatSolver solver(2, rows, cols, tau, costs,
                       FloatSolver::Options{1, 100.0f, 1.0e-5f, 1000});
    Check(solver.Solve(1), "float storage instantiation must solve: " + solver.error());
    Check(Near(solver.Value(0, 0), 2.0, 1.0e-5), "float storage must preserve the value");
}

} // namespace

int main() {
    TestShortAndLongTransitions();
    TestCrossHorizonInterpolation();
    TestContractiveCycleAndResidualCertificate();
    TestFiniteReachabilityAndFrozenSnapshot();
    TestInvalidPhysicalTimeRejected();
    TestGridRefinementAndConstantExactness();
    TestFloatStorageInstantiation();
    std::cout << "temporal potential standalone: 7 test groups passed\n";
    return 0;
}
