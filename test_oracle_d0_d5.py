"""Однопоточный smoke-test изолированного bounded/exact oracle D0--D5."""
from pathlib import Path
import json
import sys

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))
from oracle_d0_d4 import (  # noqa: E402
    UnsupportedDueSemantics,
    InvalidTopology,
    d5_detector_comparison,
    make_cases,
    make_invalid_topology_case,
    replay_witness,
    simulate_fixed,
    solve_case,
    _jsonable,
)

EXPECTED = {
    "D0_no_exit_cycle": ("unresolved", None),
    "D1_reachable_physical_exit": ("terminal", "6"),
    "D2_hold_full_no_successor": ("unresolved", None),
    "D3_parallel_split": ("terminal", "2"),
    "D4_alternative_safe_costs": ("terminal", "3"),
    "D5a_capacity2_free_flow_progress": ("terminal", "12"),
    "D5b_capacity2_all_holders_blocked": ("unresolved", None),
    "D6_forced_immediate_unresolved": ("unresolved", None),
    "D7_controlled_delay_terminal": ("terminal", "9"),
}

cases = make_cases()
results = []
for number, case in enumerate(cases, 1):
    print(f"[{number}/{len(cases)}] {case.name}", flush=True)
    result = solve_case(case)
    expected_status, expected_j = EXPECTED[case.name]
    assert result.status == expected_status, (case.name, result.status)
    got_j = None if result.J_star is None else str(result.J_star)
    assert got_j == expected_j, (case.name, got_j, expected_j)
    if result.status == "terminal":
        assert result.plan is not None and result.witness
        replayed = replay_witness(case, result.plan, result.witness)
        assert sum(dict(replayed.arrivals).values()) - sum(spec.request for spec in case.agents) == result.J_star
    if case.name == "D3_parallel_split":
        costs = sorted(item["J"] for item in result.alternatives)
        assert costs == ["2", "2", "3", "3"], costs
        # При лимите 5 один план заканчивается, другой исследован не полностью.
        truncated = solve_case(case, state_limit=5)
        assert (truncated.status, truncated.J_star) == ('bounded', None)
    if case.name == "D4_alternative_safe_costs":
        costs = sorted(item["J"] for item in result.alternatives)
        assert costs == ["3", "4", "4", "9"], costs
    if case.name == "D5a_capacity2_free_flow_progress":
        comparison = d5_detector_comparison(case)
        assert comparison["detector_front_cycle"] is True
        assert comparison["exact_status"] == "terminal"
        results.append({"case": case.name, "detector_vs_exact": comparison})
    elif case.name == "D5b_capacity2_all_holders_blocked":
        comparison = d5_detector_comparison(case)
        assert comparison["detector_front_cycle"] is True
        assert comparison["exact_status"] == "unresolved"
        results.append({"case": case.name, "detector_vs_exact": comparison})
    if case.name == "D6_forced_immediate_unresolved":
        forced = simulate_fixed(case, {spec.agent: spec.candidates[0] for spec in case.agents}, force_immediate=True)
        assert forced.status == "unresolved"
    if case.name == "D7_controlled_delay_terminal":
        assert any(step["action"] == "wait" for step in result.witness)
    results.append(_jsonable(result))

invalid_case = make_invalid_topology_case()
invalid_plan = {spec.agent: spec.candidates[0] for spec in invalid_case.agents}
for operation in (
    lambda: solve_case(invalid_case),
    lambda: simulate_fixed(invalid_case, invalid_plan),
    lambda: replay_witness(invalid_case, invalid_plan, []),
):
    try:
        operation()
    except InvalidTopology as error:
        assert error.code == "invalid_topology"
    else:
        raise AssertionError("forbidden A->B topology was accepted")

out = ROOT / "oracle_d0_d5_results.json"
out.write_text(json.dumps(results, ensure_ascii=False, indent=2) + "\n")
print(f"PASS: D0-D7 exact oracle + InvalidTopology; results={out}", flush=True)
