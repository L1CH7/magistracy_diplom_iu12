"""Будущие request пока должны fail-fast, без выдачи J."""
from fractions import Fraction
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))
from oracle_d0_d4 import AgentSpec, Case, Edge, UnsupportedDueSemantics, solve_case  # noqa: E402

case = Case(
    "unsupported_request_10",
    {"fast": Edge("fast", 2, Fraction(1))},
    (
        AgentSpec("a", Fraction(10), (("fast",),)),
        AgentSpec("b", Fraction(10), (("fast",),)),
    ),
)
try:
    result = solve_case(case)
except UnsupportedDueSemantics as exc:
    assert exc.code == "unsupported_due_semantics"
    assert "request" in str(exc) and "must be 0" in str(exc)
    print("PASS: request=10 raises unsupported_due_semantics; no J returned")
else:
    raise AssertionError(f"expected fail-fast, but solver returned {result!r}")
