"""Изолированный точный дискретно-событийный оракул D0--D4.

Модель не использует production traffic_core и не кодирует атомарную резервацию
полного маршрута. Маршрут выбирается как кандидат, а занятость и пропускная
способность проверяются только в момент фактического перехода на следующее ребро.
Очередь каждого ребра FIFO; выйти или перейти может только ее голова.
"""
from __future__ import annotations

from dataclasses import dataclass, field
from fractions import Fraction
from itertools import product
from typing import Dict, Hashable, Iterable, List, Optional, Sequence, Tuple


EdgeName = str
AgentId = str
Route = Tuple[EdgeName, ...]


@dataclass(frozen=True)
class Edge:
    name: EdgeName
    capacity: int
    duration: Fraction


@dataclass(frozen=True)
class AgentSpec:
    agent: AgentId
    request: Fraction
    candidates: Tuple[Route, ...]
    # Для D5 свободно движущийся держатель может выполнить legal successor,
    # даже если перед ним в очереди есть заблокированный queued holder.
    free_flow: bool = False


@dataclass(frozen=True)
class Case:
    name: str
    edges: Dict[EdgeName, Edge]
    agents: Tuple[AgentSpec, ...]
    # Для D0–D2 агент уже находится на первом ребре маршрута.
    initial: Tuple[Tuple[AgentId, EdgeName], ...] = ()
    # Постоянная внешняя занятость не является управляющим агентом.
    static_occupancy: Tuple[Tuple[EdgeName, int], ...] = ()
    # Независимая ориентированная топология; не выводится из маршрутов.
    transitions: frozenset[Tuple[EdgeName, EdgeName]] = frozenset()
    # Разрешать ли сознательно ждать, пропуская доступный переход.
    allow_voluntary_wait: bool = False


class UnsupportedDueSemantics(ValueError):
    """Запросы позже t=0 пока не входят в подтверждённую семантику стенда."""

    code = "unsupported_due_semantics"


class InvalidTopology(ValueError):
    """Кандидатный маршрут содержит ребро или дугу вне явной топологии."""

    code = "invalid_topology"


def _validate_plan(case: Case, plan: Dict[AgentId, Route]) -> None:
    expected_agents = {spec.agent for spec in case.agents}
    if set(plan) != expected_agents:
        raise InvalidTopology(
            f"invalid_topology: selected plan agents {sorted(plan)} differ from {sorted(expected_agents)}"
        )
    for agent, route in plan.items():
        if not route:
            raise InvalidTopology(f"invalid_topology: empty route for {agent!r}")
        for edge in route:
            if edge not in case.edges:
                raise InvalidTopology(f"invalid_topology: unknown edge {edge!r} in route for {agent!r}")
        for source, destination in zip(route, route[1:]):
            if (source, destination) not in case.transitions:
                raise InvalidTopology(
                    f"invalid_topology: forbidden transition {source!r}->{destination!r} for {agent!r}"
                )


def validate_case(case: Case) -> None:
    """Fail-fast по времени, ресурсам и смежности независимой топологии."""
    for spec in case.agents:
        if spec.request != 0:
            raise UnsupportedDueSemantics(
                f"unsupported_due_semantics: request for {spec.agent!r} must be 0, got {spec.request}"
            )
    edge_names = set(case.edges)
    for source, destination in case.transitions:
        if source not in edge_names or destination not in edge_names:
            raise InvalidTopology(
                f"invalid_topology: transition {source!r}->{destination!r} references an unknown edge"
            )
    agent_ids = [spec.agent for spec in case.agents]
    if len(set(agent_ids)) != len(agent_ids):
        raise InvalidTopology("invalid_topology: duplicate agent identifier")
    for spec in case.agents:
        for route in spec.candidates:
            if not route or any(edge not in edge_names for edge in route):
                raise InvalidTopology(f"invalid_topology: invalid edge in candidate route for {spec.agent!r}")
            for source, destination in zip(route, route[1:]):
                if (source, destination) not in case.transitions:
                    raise InvalidTopology(
                        f"invalid_topology: candidate transition {source!r}->{destination!r} "
                        f"for {spec.agent!r} is not in explicit topology"
                    )
    initial = dict(case.initial)
    if len(initial) != len(case.initial) or not set(initial).issubset(set(agent_ids)):
        raise InvalidTopology("invalid_topology: malformed initial occupancy roster")
    for spec in case.agents:
        if spec.agent in initial and any(route[0] != initial[spec.agent] for route in spec.candidates):
            raise InvalidTopology(f"invalid_topology: initial edge mismatch for {spec.agent!r}")
    for edge, count in case.static_occupancy:
        if edge not in edge_names or count < 0 or count > case.edges[edge].capacity:
            raise InvalidTopology(f"invalid_topology: invalid static occupancy for {edge!r}")


@dataclass(frozen=True)
class State:
    t: Fraction
    queues: Tuple[Tuple[EdgeName, Tuple[AgentId, ...]], ...]
    active: Tuple[Tuple[AgentId, bool], ...]
    ready: Tuple[Tuple[AgentId, Fraction], ...]
    idx: Tuple[Tuple[AgentId, int], ...]
    arrivals: Tuple[Tuple[AgentId, Fraction], ...]


@dataclass
class Simulation:
    status: str
    reason: str
    J: Optional[Fraction]
    arrivals: Dict[AgentId, Fraction]
    witness: List[dict]
    explored_states: int
    winning: bool


@dataclass
class OracleResult:
    name: str
    status: str
    reason: str
    J_star: Optional[Fraction]
    plan: Optional[Dict[AgentId, Route]]
    alternatives: List[dict]
    winning_plan_count: int
    witness: List[dict]
    explored_states: int
    K_prefixes: List[List[dict]]


def _dict_tuple(mapping: Dict[Hashable, object]) -> Tuple[Tuple[Hashable, object], ...]:
    return tuple(sorted(mapping.items(), key=lambda item: str(item[0])))


def _state_from_parts(t, queues, active, ready, idx, arrivals):
    return State(
        t=t,
        queues=_dict_tuple({e: tuple(q) for e, q in queues.items()}),
        active=_dict_tuple(active),
        ready=_dict_tuple(ready),
        idx=_dict_tuple(idx),
        arrivals=_dict_tuple(arrivals),
    )


def _parts(s: State):
    queues = {e: list(q) for e, q in s.queues}
    active = dict(s.active)
    ready = dict(s.ready)
    idx = dict(s.idx)
    arrivals = dict(s.arrivals)
    return queues, active, ready, idx, arrivals


def _sig(s: State):
    return s


def _static(case: Case) -> Dict[EdgeName, int]:
    return dict(case.static_occupancy)


def _occupancy(case: Case, queues, active, idx, edge: EdgeName) -> int:
    return _static(case).get(edge, 0) + sum(
        1 for agent, is_active in active.items()
        if is_active and queues[edge] and agent in queues[edge] and idx[agent] >= 0
    )


def _activate_head(case: Case, queues, active, ready, idx, edge: EdgeName, now: Fraction):
    """Заполняет свободные физические слоты строго с головы FIFO."""
    q = queues[edge]
    while True:
        active_count = sum(1 for a in q if active.get(a, False)) + _static(case).get(edge, 0)
        if active_count >= case.edges[edge].capacity:
            return
        waiting = next((a for a in q if not active.get(a, False)), None)
        if waiting is None:
            return
        active[waiting] = True
        ready[waiting] = now + case.edges[edge].duration


def _initial_state(case: Case, plan: Dict[AgentId, Route]) -> State:
    validate_case(case)
    _validate_plan(case, plan)
    queues = {e: [] for e in case.edges}
    active = {a.agent: False for a in case.agents}
    ready: Dict[AgentId, Fraction] = {}
    idx = {a.agent: -1 for a in case.agents}
    arrivals: Dict[AgentId, Fraction] = {}
    initial = dict(case.initial)
    for spec in case.agents:
        route = plan[spec.agent]
        edge = initial.get(spec.agent, route[0])
        idx[spec.agent] = 0
        # Общий roster может превышать capacity: избыток остаётся ожидающим в FIFO.
        # Ограничение capacity применяется только к активным и статическим держателям.
        queues[edge].append(spec.agent)
        ready[spec.agent] = max(spec.request, Fraction(0))
    for edge in case.edges:
        _activate_head(case, queues, active, ready, idx, edge, Fraction(0))
    return _state_from_parts(Fraction(0), queues, active, ready, idx, arrivals)


def _agent_at_edge(s: State, agent: AgentId, edge: EdgeName) -> bool:
    return agent in dict(s.queues).get(edge, ())


def _advance_to_next_event(s: State) -> Optional[State]:
    """Переносит время только к ближайшему строго будущему событию готовности."""
    future = [ready for agent, ready in dict(s.ready).items()
              if dict(s.active).get(agent, False) and ready > s.t]
    if not future:
        return None
    next_t = min(future)
    return State(next_t, s.queues, s.active, s.ready, s.idx, s.arrivals)


def _legal_moves(case: Case, plan: Dict[AgentId, Route], s: State) -> List[Tuple[str, AgentId, EdgeName, Optional[EdgeName]]]:
    queues, active, ready, idx, arrivals = _parts(s)
    moves = []
    for edge, q in sorted(queues.items()):
        if not q:
            continue
        # The FIFO head is always eligible; explicitly marked free-flow agents
        # are additional positional successors (the D5 contract only).
        candidates = [q[0]]
        candidates.extend(
            agent for agent in q[1:]
            if active.get(agent, False)
            and any(spec.agent == agent and spec.free_flow for spec in case.agents)
        )
        for head in candidates:
            if not active.get(head, False) or ready[head] > s.t:
                continue
            route = plan[head]
            current_idx = idx[head]
            if current_idx == len(route) - 1:
                moves.append(("exit", head, edge, None))
                continue
            successor = route[current_idx + 1]
            if (edge, successor) not in case.transitions:
                raise InvalidTopology(
                    f"invalid_topology: runtime transition {edge!r}->{successor!r} is not declared"
                )
            if _occupancy(case, queues, active, idx, successor) < case.edges[successor].capacity:
                moves.append(("move", head, edge, successor))
    return moves


def _apply_move(case: Case, plan: Dict[AgentId, Route], s: State, move):
    kind, agent, edge, successor = move
    queues, active, ready, idx, arrivals = _parts(s)
    assert agent in queues[edge]
    # Базовая μ удаляет только FIFO-head. D5a/b добавляют явно помеченный
    # positional/free-flow держатель как отдельный контрпример detector-а.
    if queues[edge][0] != agent:
        assert any(spec.agent == agent and spec.free_flow for spec in case.agents)
    queues[edge].remove(agent)
    active[agent] = False
    if kind == "exit":
        arrivals[agent] = s.t
        idx[agent] = -1
        ready.pop(agent, None)
        _activate_head(case, queues, active, ready, idx, edge, s.t)
        return _state_from_parts(s.t, queues, active, ready, idx, arrivals)
    assert successor is not None
    idx[agent] += 1
    queues[successor].append(agent)
    active[agent] = True
    ready[agent] = s.t + case.edges[successor].duration
    _activate_head(case, queues, active, ready, idx, edge, s.t)
    # Перемещение разрешено только при свободном месте, поэтому агент входит.
    return _state_from_parts(s.t, queues, active, ready, idx, arrivals)


def _all_arrived(case: Case, s: State) -> bool:
    return len(dict(s.arrivals)) == len(case.agents)


def _cost(case: Case, arrivals: Dict[AgentId, Fraction]) -> Fraction:
    requests = {a.agent: a.request for a in case.agents}
    return sum(arrivals[a] - requests[a] for a in arrivals)


def simulate_fixed(case: Case, plan: Dict[AgentId, Route], state_limit: int = 10000,
                   force_immediate: bool = False) -> Simulation:
    """Перебирает физические события для плана; topology проверяется до state build."""
    validate_case(case)
    _validate_plan(case, plan)
    initial = _initial_state(case, plan)
    if force_immediate:
        case = Case(case.name, case.edges, case.agents, case.initial,
                    case.static_occupancy, case.transitions, False)
    memo: Dict[State, Optional[Tuple[Fraction, List[dict], Dict[AgentId, Fraction]]]] = {}
    visiting = set()
    explored = 0
    cutoff = False

    def dfs(s: State):
        nonlocal explored, cutoff
        if s in memo:
            return memo[s]
        explored += 1
        if explored > state_limit:
            cutoff = True
            return None
        if _all_arrived(case, s):
            arrivals = dict(s.arrivals)
            return (_cost(case, arrivals), [], arrivals)
        if s in visiting:
            return None
        visiting.add(s)
        moves = _legal_moves(case, plan, s)
        candidates = []
        if moves:
            for move in moves:
                child = _apply_move(case, plan, s, move)
                result = dfs(child)
                if result is not None:
                    cost, witness, arrivals = result
                    candidates.append((cost, [{"t": str(s.t), "action": move[0], "agent": move[1], "from": move[2], "to": move[3]}] + witness, arrivals))
            if case.allow_voluntary_wait:
                next_state = _advance_to_next_event(s)
                if next_state is not None:
                    result = dfs(next_state)
                    if result is not None:
                        cost, witness, arrivals = result
                        candidates.append((cost, [{"t": str(s.t), "action": "wait", "to_t": str(next_state.t)}] + witness, arrivals))
        else:
            # Без готового легального перехода часы идут только до ближайшего события.
            next_state = _advance_to_next_event(s)
            if next_state is not None:
                result = dfs(next_state)
                if result is not None:
                    cost, witness, arrivals = result
                    candidates.append((cost, [{"t": str(s.t), "action": "advance", "to_t": str(next_state.t)}] + witness, arrivals))
        visiting.remove(s)
        if not candidates:
            memo[s] = None
            return None
        best = min(candidates, key=lambda item: (item[0], len(item[1]), repr(item[1])))
        memo[s] = best
        return best

    result = dfs(initial)
    if cutoff:
        return Simulation("bounded", "state_limit", None, {}, [], explored, False)
    if result is None:
        return Simulation("unresolved", "no_legal_continuation", None, {}, [], explored, False)
    cost, witness, arrivals = result
    return Simulation("terminal", "complete", cost, arrivals, witness, explored, True)


def _plans(case: Case) -> Iterable[Dict[AgentId, Route]]:
    specs = list(case.agents)
    for choices in product(*(spec.candidates for spec in specs)):
        yield {spec.agent: route for spec, route in zip(specs, choices)}


def _plan_json(plan: Dict[AgentId, Route]):
    return {agent: list(route) for agent, route in sorted(plan.items())}


def solve_case(case: Case, state_limit: int = 10000) -> OracleResult:
    all_results = []
    for plan in _plans(case):
        sim = simulate_fixed(case, plan, state_limit=state_limit)
        all_results.append((plan, sim))
    if any(sim.status == 'bounded' for _, sim in all_results):
        return OracleResult(case.name, 'bounded', 'state_limit', None, None, [], 0, [], sum(sim.explored_states for _, sim in all_results), [])
    winning = [(plan, sim) for plan, sim in all_results if sim.winning]
    prefixes = []
    if winning:
        order = [a.agent for a in case.agents]
        seen = set()
        for plan, _ in winning:
            for n in range(1, len(order) + 1):
                prefix = tuple((agent, tuple(plan[agent])) for agent in order[:n])
                if prefix not in seen:
                    seen.add(prefix)
                    prefixes.append([{"agent": a, "route": list(r)} for a, r in prefix])
    if not winning:
        # Все candidate plans были проверены исчерпывающе; если хотя бы один
        # bounded, нельзя объявлять глобальный no-solution точным.
        bounded = [sim for _, sim in all_results if sim.status == "bounded"]
        status = "bounded" if bounded else "unresolved"
        reason = "state_limit" if bounded else next((sim.reason for _, sim in all_results), "no_legal_continuation")
        return OracleResult(case.name, status, reason, None, None, [], 0, [], sum(sim.explored_states for _, sim in all_results), prefixes)
    winning.sort(key=lambda item: (item[1].J, len(item[1].witness), repr(item[0])))
    best_plan, best_sim = winning[0]
    alternatives = []
    for plan, sim in sorted(winning, key=lambda item: (item[1].J, repr(item[0]))):
        alternatives.append({"plan": _plan_json(plan), "J": str(sim.J), "arrivals": {k: str(v) for k, v in sorted(sim.arrivals.items())}})
    return OracleResult(case.name, "terminal", "complete", best_sim.J, best_plan, alternatives, len(winning), best_sim.witness, best_sim.explored_states, prefixes)


def replay_witness(case: Case, plan: Dict[AgentId, Route], witness: Sequence[dict]) -> State:
    """Переигрывает witness с проверкой каждого legal перехода.

    Это не новый поиск: контроллер обязан выбрать ровно одно действие из
    winning set K, а replay проверяет, что записанное действие действительно
    разрешено в текущем состоянии и приводит к указанному времени/ребру.
    """
    state = _initial_state(case, plan)
    for number, step in enumerate(witness, 1):
        expected_t = Fraction(step["t"])
        if state.t != expected_t:
            raise AssertionError((number, "timestamp", state.t, expected_t))
        action = step["action"]
        if action in ("advance", "wait"):
            legal_moves = _legal_moves(case, plan, state)
            if action == "advance" and legal_moves:
                raise AssertionError((number, "advance_with_legal_move", state))
            if action == "wait" and (not case.allow_voluntary_wait or not legal_moves):
                raise AssertionError((number, "voluntary_wait_not_enabled_or_unneeded", state))
            next_state = _advance_to_next_event(state)
            if next_state is None or Fraction(step["to_t"]) != next_state.t:
                raise AssertionError((number, "invalid_next_event", state, step))
            state = next_state
            continue
        if action not in ("move", "exit"):
            raise AssertionError((number, "unknown_action", action))
        expected = (action, step["agent"], step["from"], step["to"])
        legal = _legal_moves(case, plan, state)
        if expected not in legal:
            raise AssertionError((number, "nonlegal_move", expected, legal))
        state = _apply_move(case, plan, state, expected)
    if not _all_arrived(case, state):
        raise AssertionError(("witness_not_terminal", state))
    return state


def front_wait_detector(case: Case, plan: Dict[AgentId, Route], state: State) -> bool:
    """Упрощённый detector: только FIFO-front каждого ребра.

    Он намеренно моделирует подозреваемую production-эвристику и нужен лишь
    для контрпримеров D5. Exact verdict берётся из `simulate_fixed`, а не из
    этого графа.
    """
    queues, active, ready, idx, _ = _parts(state)
    edge_names = [edge for edge, q in queues.items() if q]
    edge_pos = {edge: n for n, edge in enumerate(edge_names)}
    graph = {edge: set() for edge in edge_names}
    for edge in edge_names:
        head = queues[edge][0]
        if not active.get(head, False) or ready[head] > state.t:
            continue
        route = plan[head]
        successor_idx = idx[head] + 1
        if successor_idx >= len(route):
            continue
        successor = route[successor_idx]
        if _occupancy(case, queues, active, idx, successor) >= case.edges[successor].capacity:
            graph[edge].add(successor)
    def reaches(start, target, seen=None):
        seen = set() if seen is None else seen
        if start == target and seen:
            return True
        if start in seen:
            return False
        seen.add(start)
        return any(reaches(nxt, target, seen) for nxt in graph[start])
    return any(reaches(edge, edge) for edge in edge_names)


def d5_detector_comparison(case: Case):
    plan = {spec.agent: spec.candidates[0] for spec in case.agents}
    state = _initial_state(case, plan)
    due = set(dict(state.ready).values())
    assert len(due) == 1
    state = State(due.pop(), state.queues, state.active, state.ready, state.idx, state.arrivals)
    exact = simulate_fixed(case, plan)
    return {
        "name": case.name,
        "detector_front_cycle": front_wait_detector(case, plan, state),
        "exact_status": exact.status,
        "exact_reason": exact.reason,
        "exact_J": None if exact.J is None else str(exact.J),
        "exact_witness": exact.witness,
        "initial_state": {
            "queues": {edge: list(q) for edge, q in state.queues},
            "active": dict(state.active),
            "ready": {agent: str(t) for agent, t in state.ready},
        },
    }


def _e(name, duration, capacity=1):
    return Edge(name, capacity, Fraction(duration))


def make_cases():
    # D0: чистый 3-cycle, у каждого successor занят, выхода нет.
    d0 = Case(
        "D0_no_exit_cycle",
        {"A": _e("A", 1), "B": _e("B", 1), "C": _e("C", 1)},
        (
            AgentSpec("a", Fraction(0), (("A", "B"),)),
            AgentSpec("b", Fraction(0), (("B", "C"),)),
            AgentSpec("c", Fraction(0), (("C", "A"),)),
        ),
        initial=(("a", "A"), ("b", "B"), ("c", "C")),
        transitions=frozenset({("A", "B"), ("B", "C"), ("C", "A")}),
    )
    # D1: физический выход X освобождает цикл; затем остальные проходят FIFO.
    d1 = Case(
        "D1_reachable_physical_exit",
        {"A": _e("A", 1), "B": _e("B", 1), "C": _e("C", 1), "X": _e("X", 1)},
        (
            AgentSpec("a", Fraction(0), (("A", "X"),)),
            AgentSpec("b", Fraction(0), (("B", "C"),)),
            AgentSpec("c", Fraction(0), (("C", "A"),)),
        ),
        initial=(("a", "A"), ("b", "B"), ("c", "C")),
        transitions=frozenset({("A", "X"), ("B", "C"), ("C", "A")}),
    )
    # D2: hold H существует, но его единственная физическая ёмкость занята
    # внешним держателем; safe successor отсутствует.
    d2 = Case(
        "D2_hold_full_no_successor",
        {"A": _e("A", 1), "H": _e("H", 1)},
        (AgentSpec("a", Fraction(0), (("A", "H"),)),),
        initial=(("a", "A"),),
        static_occupancy=(("H", 1),),
        transitions=frozenset({("A", "H")}),
    )
    # D3: два parallel edge; split дает 1+1=2, same edge FIFO дает 1+2=3.
    d3 = Case(
        "D3_parallel_split",
        {"e1": _e("e1", 1), "e2": _e("e2", 1)},
        (
            AgentSpec("a", Fraction(0), (("e1",), ("e2",))),
            AgentSpec("b", Fraction(0), (("e1",), ("e2",))),
        ),
        transitions=frozenset(),
    )
    # D4: два безопасных плана с разной стоимостью; exact должен выбрать fast-fast.
    d4 = Case(
        "D4_alternative_safe_costs",
        {"fast": _e("fast", 1), "slow": _e("slow", 3)},
        (
            AgentSpec("a", Fraction(0), (("fast",), ("slow",))),
            AgentSpec("b", Fraction(0), (("fast",), ("slow",))),
        ),
        transitions=frozenset(),
    )
    # D5a: E has two slots. A (FIFO head) waits for S, W waits for E,
    # while B is a positional/free-flow holder with a legal E->Q exit.
    d5a = Case(
        "D5a_capacity2_free_flow_progress",
        {"S": _e("S", 1), "E": _e("E", 1, 2), "Q": _e("Q", 1), "R": _e("R", 1)},
        (
            AgentSpec("w", Fraction(0), (("S", "E", "R"),)),
            AgentSpec("a", Fraction(0), (("E", "S", "R"),)),
            AgentSpec("b", Fraction(0), (("E", "Q", "R"),), free_flow=True),
        ),
        initial=(("w", "S"), ("a", "E"), ("b", "E")),
        transitions=frozenset({("S", "E"), ("E", "S"), ("E", "Q"), ("E", "R"), ("Q", "E"), ("Q", "R"), ("S", "R")}),
    )
    # D5b: same E/S cycle, but B's Q successor is held by C and C's E
    # successor is full. All physical holders are blocked; no continuation.
    d5b = Case(
        "D5b_capacity2_all_holders_blocked",
        {"S": _e("S", 1), "E": _e("E", 1, 2), "Q": _e("Q", 1), "R": _e("R", 1)},
        (
            AgentSpec("w", Fraction(0), (("S", "E", "R"),)),
            AgentSpec("a", Fraction(0), (("E", "S", "R"),)),
            AgentSpec("b", Fraction(0), (("E", "Q", "R"),), free_flow=True),
            AgentSpec("c", Fraction(0), (("Q", "E", "R"),)),
        ),
        initial=(("w", "S"), ("a", "E"), ("b", "E"), ("c", "Q")),
        transitions=frozenset({("S", "E"), ("E", "S"), ("E", "Q"), ("E", "R"), ("Q", "E"), ("Q", "R"), ("S", "R")}),
    )
    # D6/D7: альтернативная физическая модель ожидания до следующего события.
    delay_edges = {"A": _e("A", 1), "S": _e("S", 1), "X": _e("X", 2)}
    delay_agents = (
        AgentSpec("a", Fraction(0), (("A", "S", "X"),)),
        AgentSpec("b", Fraction(0), (("X", "S"),)),
    )
    delay_topology = frozenset({("A", "S"), ("S", "X"), ("X", "S")})
    d6_forced = Case(
        "D6_forced_immediate_unresolved", delay_edges, delay_agents,
        initial=(("a", "A"), ("b", "X")), transitions=delay_topology,
        allow_voluntary_wait=False,
    )
    d7_delayed = Case(
        "D7_controlled_delay_terminal", delay_edges, delay_agents,
        initial=(("a", "A"), ("b", "X")), transitions=delay_topology,
        allow_voluntary_wait=True,
    )
    return (d0, d1, d2, d3, d4, d5a, d5b, d6_forced, d7_delayed)


def make_invalid_topology_case() -> Case:
    """A/B с существующими ресурсами, но запрещённой дугой A→B."""
    return Case(
        "invalid_forbidden_A_to_B",
        {"A": _e("A", 1), "B": _e("B", 1)},
        (AgentSpec("a", Fraction(0), (("A", "B"),)),),
        initial=(("a", "A"),), transitions=frozenset(),
    )


def _jsonable(result: OracleResult):
    def scalar(x):
        return None if x is None else str(x)
    return {
        "name": result.name,
        "status": result.status,
        "reason": result.reason,
        "J_star": scalar(result.J_star),
        "plan": None if result.plan is None else _plan_json(result.plan),
        "alternatives": result.alternatives,
        "winning_plan_count": result.winning_plan_count,
        "witness": result.witness,
        "explored_states": result.explored_states,
        "K_prefixes": result.K_prefixes,
    }


def run_all():
    import json
    results = [_jsonable(solve_case(case)) for case in make_cases()]
    print(json.dumps(results, ensure_ascii=False, indent=2))
    return results


if __name__ == "__main__":
    run_all()
