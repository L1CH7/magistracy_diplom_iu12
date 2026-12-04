#include <algorithm>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr int kGapHalfMeters = 14;  // 7 м в целых половинах метра.
constexpr const char *kRules =
    "micro-so-toy-v2;integer-events;fixed-routes;single-lane;head-only;no-overtake;"
    "min-gap-half-m=14;capacity;"
    "kinematics=floor(length_half_m*min(elapsed,travel_ticks)/travel_ticks);"
    "exact-phase-order=transition-closure->admission-closure->time+1;"
    "mandatory-transition-closure;no-voluntary-hold;"
    "horizon=max_due+witness_bound;no-cap;no-reroute;no-teleport;J=sum(C-a)=R+W";

struct Edge {
  std::string name;
  int length_half_m = 0;
  int travel_ticks = 0;
  int capacity = 0;
  std::vector<int> successors;
};

struct AgentSpec {
  std::string name;
  std::vector<int> route;
  int due = 0;
};

struct Scenario {
  std::string name;
  std::vector<Edge> edges;
  std::vector<AgentSpec> agents;
  int witness_bound = 0;
  int analytical_lower_bound = 0;
  std::string lower_bound_reason;
};

struct AgentState {
  int route_index = -1;  // -1 означает ожидание внешнего допуска.
  int admitted_at = -1;
  int entered_at = -1;
  int finished_at = -1;
  std::uint64_t order = 0;
  bool finished = false;
};

struct State {
  int time = 0;
  std::uint64_t next_order = 0;
  std::vector<AgentState> agents;
  std::vector<std::string> trace;
};

struct Outcome {
  int cost = std::numeric_limits<int>::max();
  int running = 0;
  int waiting = 0;
  std::vector<int> admitted_at;
  std::vector<int> finished_at;
  std::vector<std::string> trace;
  std::uint64_t trace_hash = 0;
};

[[noreturn]] void Fail(const std::string &message) {
  throw std::runtime_error(message);
}

void Check(bool condition, const std::string &message) {
  if (!condition) Fail(message);
}

std::uint64_t Hash(std::string_view text) {
  std::uint64_t value = 14695981039346656037ull;
  for (const unsigned char byte : text) {
    value ^= byte;
    value *= 1099511628211ull;
  }
  return value;
}

std::string Hex(std::uint64_t value) {
  std::ostringstream out;
  out << std::hex << std::setfill('0') << std::setw(16) << value;
  return out.str();
}

std::string Serialize(const Scenario &scenario, int horizon) {
  std::ostringstream out;
  out << kRules << '\n'
      << scenario.name << ":horizon=" << horizon
      << ":witness=" << scenario.witness_bound
      << ":external_lb=" << scenario.analytical_lower_bound << '\n';
  for (const auto &edge : scenario.edges) {
    out << edge.name << ':' << edge.length_half_m << ':' << edge.travel_ticks
        << ':' << edge.capacity << ':';
    for (const int next : edge.successors) out << next << ',';
    out << '\n';
  }
  for (const auto &agent : scenario.agents) {
    out << agent.name << ':' << agent.due << ':';
    for (const int edge : agent.route) out << edge << ',';
    out << '\n';
  }
  return out.str();
}

std::string TraceText(const std::vector<std::string> &trace) {
  std::ostringstream out;
  for (const auto &event : trace) out << event << '\n';
  return out.str();
}

Scenario MakeG0() {
  Scenario s;
  s.name = "G0_chain";
  s.edges = {
      {"A", 28, 1, 1, {1}},
      {"B", 28, 2, 1, {}},
  };
  s.agents = {{"x", {0, 1}, 2}};
  s.witness_bound = 3;
  s.analytical_lower_bound = 3;
  s.lower_bound_reason = "Единственный маршрут требует 1+2=3 тика после заявки.";
  return s;
}

Scenario MakeG1() {
  Scenario s;
  s.name = "G1_merge";
  s.edges = {
      {"A", 28, 1, 1, {2}},
      {"B", 28, 1, 1, {2}},
      {"M", 28, 1, 1, {3}},
      {"F", 28, 3, 1, {4}},
      {"G", 28, 1, 1, {}},
  };
  s.agents = {
      {"n", {0, 2}, 0},
      {"b", {1, 2, 3}, 0},
      {"c", {3, 4}, 0},
  };
  s.witness_bound = 12;
  s.analytical_lower_bound = 12;
  s.lower_bound_reason =
      "M/F конфликт: если n занимает M первым, n>=2, c>=4, b>=6; если b "
      "занимает M первым, он ждёт освобождения F и сумма не меньше 14; значит J>=12.";
  return s;
}

Scenario MakeG2() {
  Scenario s;
  s.name = "G2_gap";
  s.edges = {
      {"E", 28, 4, 2, {1}},
      {"F", 28, 1, 1, {}},
      {"U", 28, 1, 1, {0}},
  };
  s.agents = {
      {"a", {0, 1}, 0},
      {"b", {2, 0}, 0},
  };
  s.witness_bound = 11;
  s.analytical_lower_bound = 11;
  s.lower_bound_reason =
      "Если a занимает E первым, b не может войти до t=2 из-за 7 м зазора, "
      "поэтому C_a>=5 и C_b>=6. Если b занимает E первым, J>=15.";
  return s;
}

Scenario MakeD8() {
  Scenario s;
  s.name = "D8_deadlock";
  s.edges = {
      {"A", 28, 1, 1, {1}},
      {"S", 28, 1, 1, {2}},
      {"X", 28, 2, 1, {1}},
  };
  s.agents = {
      {"a", {0, 1, 2}, 0},
      {"b", {2, 1}, 0},
  };
  s.witness_bound = 9;
  s.analytical_lower_bound = 9;
  s.lower_bound_reason =
      "При одновременном допуске a@0,b@0 возникает взаимная блокировка на S/X "
      "(deadlocks>0); оптимум задерживает a до t=2: C_b=3, C_a=6, R=7, W=2, J=9.";
  return s;
}

class ExactOracle {
 public:
  explicit ExactOracle(const Scenario &scenario) : scenario_(scenario) {
    int max_due = 0;
    for (const auto &agent : scenario_.agents) max_due = std::max(max_due, agent.due);
    horizon_ = max_due + scenario_.witness_bound;
    Check(scenario_.witness_bound > 0, "Нужна положительная верхняя граница-свидетель");
    Check(scenario_.analytical_lower_bound >= 0, "Нижняя граница не может быть отрицательной");
    ValidateScenario();
  }

  Outcome Run() {
    upper_bound_seen_ = scenario_.witness_bound;
    State initial;
    initial.agents.resize(scenario_.agents.size());
    CheckState(initial);
    ExploreAtTime(initial);
    Check(best_.has_value(), scenario_.name + ": в заданном горизонте нет полной трассы");
    Check(best_->cost <= scenario_.witness_bound,
          scenario_.name + ": найденная верхняя граница хуже заявленного свидетеля");
    Check(best_->cost == scenario_.analytical_lower_bound,
          scenario_.name + ": поиск и аналитическая нижняя граница не совпали");
    Check(best_->cost == upper_bound_seen_,
          scenario_.name + ": верхняя граница не совпадает с найденным оптимумом");
    return *best_;
  }

  [[nodiscard]] const std::optional<Outcome> &Alternative() const noexcept {
    return alternative_;
  }
  [[nodiscard]] std::uint64_t Expanded() const noexcept { return expanded_; }
  [[nodiscard]] std::uint64_t Deadlocks() const noexcept { return deadlocks_; }
  [[nodiscard]] std::uint64_t HorizonCutoffs() const noexcept { return horizon_cutoffs_; }
  [[nodiscard]] int Horizon() const noexcept { return horizon_; }

  static void VerifyDeadlockClassifier() {
    Scenario s;
    s.name = "deadlock_unit";
    s.edges = {{"A", 28, 2, 1, {1}}, {"B", 28, 2, 1, {0}}};
    s.agents = {{"a", {0, 1}, 2}, {"b", {1, 0}, 0}};
    s.witness_bound = 10;
    s.analytical_lower_bound = 4;
    ExactOracle oracle(s);

    // 1. due-future: до наступления due не deadlock.
    State due_future;
    due_future.time = 1;
    due_future.agents = {{/*route_index*/ -1, -1, -1, -1, 0, false},
                         {/*route_index*/ 0, 0, 0, -1, 1, false}};
    Check(!oracle.IsStructuralDeadlock(due_future),
          "due-future состояние ошибочно классифицировано как deadlock");

    // 2. active elapsed < travel_ticks: движущийся агент не deadlock.
    State moving;
    moving.time = 1;
    moving.agents = {{0, 0, 0, -1, 0, false}, {0, 0, 0, -1, 1, false}};
    Check(!oracle.IsStructuralDeadlock(moving),
          "движущееся состояние (elapsed<travel) ошибочно классифицировано как deadlock");

    // 3. После due при elapsed>=travel и пустых действиях: структурный deadlock.
    State stuck;
    stuck.time = 2;
    stuck.agents = {{0, 0, 0, -1, 0, false}, {0, 0, 0, -1, 1, false}};
    Check(oracle.IsStructuralDeadlock(stuck),
          "заблокированное состояние не классифицировано как deadlock");
  }

 private:
  void ValidateScenario() const {
    Check(!scenario_.edges.empty() && !scenario_.agents.empty(), "Пустой сценарий");
    for (std::size_t e = 0; e < scenario_.edges.size(); ++e) {
      const auto &edge = scenario_.edges[e];
      Check(edge.length_half_m > 0 && edge.travel_ticks > 0 && edge.capacity > 0,
            "Некорректные параметры ребра " + edge.name);
      for (const int next : edge.successors)
        Check(next >= 0 && static_cast<std::size_t>(next) < scenario_.edges.size(),
              "CSR содержит неверную цель на " + edge.name);
    }
    for (const auto &agent : scenario_.agents) {
      Check(agent.due >= 0 && !agent.route.empty(), "Некорректная заявка " + agent.name);
      for (std::size_t i = 0; i < agent.route.size(); ++i) {
        const int edge = agent.route[i];
        Check(edge >= 0 && static_cast<std::size_t>(edge) < scenario_.edges.size(),
              "Маршрут содержит неверное ребро: " + agent.name);
        if (i > 0) {
          const auto &from = scenario_.edges[agent.route[i - 1]];
          Check(std::find(from.successors.begin(), from.successors.end(), edge) !=
                    from.successors.end(),
                "Маршрут не соответствует CSR: " + agent.name);
        }
      }
    }
  }

  [[nodiscard]] int CurrentEdge(const AgentState &agent, std::size_t id) const {
    if (agent.finished || agent.route_index < 0) return -1;
    return scenario_.agents[id].route[static_cast<std::size_t>(agent.route_index)];
  }

  [[nodiscard]] std::vector<std::size_t> Owners(const State &state, int edge) const {
    std::vector<std::size_t> owners;
    for (std::size_t id = 0; id < state.agents.size(); ++id)
      if (CurrentEdge(state.agents[id], id) == edge) owners.push_back(id);
    std::sort(owners.begin(), owners.end(), [&](std::size_t a, std::size_t b) {
      return state.agents[a].order < state.agents[b].order;
    });
    return owners;
  }

  [[nodiscard]] std::int64_t PositionNumerator(const State &state,
                                               std::size_t id,
                                               int edge) const {
    const auto &spec = scenario_.edges[static_cast<std::size_t>(edge)];
    const auto elapsed = std::max(0, state.time - state.agents[id].entered_at);
    return static_cast<std::int64_t>(spec.length_half_m) *
           std::min(elapsed, spec.travel_ticks) / spec.travel_ticks;
  }

  [[nodiscard]] bool CanEnter(const State &state, int edge) const {
    const auto owners = Owners(state, edge);
    const auto &spec = scenario_.edges[static_cast<std::size_t>(edge)];
    if (owners.size() >= static_cast<std::size_t>(spec.capacity)) return false;
    if (owners.empty()) return true;
    const auto tail = owners.back();
    return PositionNumerator(state, tail, edge) >=
           static_cast<std::int64_t>(kGapHalfMeters);
  }

  void CheckState(const State &state) const {
    std::unordered_set<std::uint64_t> order_ids;
    for (const auto &agent : state.agents) {
      if (agent.route_index >= 0 && !agent.finished)
        Check(order_ids.insert(agent.order).second, "Дублированный порядок владельцев");
    }
    for (std::size_t edge = 0; edge < scenario_.edges.size(); ++edge) {
      const auto owners = Owners(state, static_cast<int>(edge));
      Check(owners.size() <= static_cast<std::size_t>(scenario_.edges[edge].capacity),
            "Превышена вместимость ребра " + scenario_.edges[edge].name);
      for (std::size_t i = 1; i < owners.size(); ++i) {
        const auto leader = owners[i - 1];
        const auto follower = owners[i];
        const auto delta = PositionNumerator(state, leader, static_cast<int>(edge)) -
                           PositionNumerator(state, follower, static_cast<int>(edge));
        if (delta < static_cast<std::int64_t>(kGapHalfMeters)) {
          std::ostringstream detail;
          detail << "Нарушен минимальный зазор на " << scenario_.edges[edge].name
                 << " leader=" << PositionNumerator(state, leader, static_cast<int>(edge))
                 << " follower=" << PositionNumerator(state, follower, static_cast<int>(edge))
                 << " t=" << state.time;
          Fail(detail.str());
        }
      }
    }
  }

  [[nodiscard]] bool AllFinished(const State &state) const {
    return std::all_of(state.agents.begin(), state.agents.end(),
                       [](const AgentState &agent) { return agent.finished; });
  }

  [[nodiscard]] std::string StateKey(const State &state,
                                      std::string_view phase) const {
    // Ключ сериализует все данные, влияющие на будущие действия. Абсолютные
    // номера order несущественны: для геометрии важен только ранг на ребре.
    std::ostringstream key;
    key << phase << ':' << state.time << ';';
    for (std::size_t id = 0; id < state.agents.size(); ++id) {
      const auto &agent = state.agents[id];
      key << agent.route_index << ',' << agent.admitted_at << ','
          << agent.entered_at << ',' << agent.finished_at << ','
          << (agent.finished ? 1 : 0);
      if (!agent.finished && agent.route_index >= 0) {
        const int edge = CurrentEdge(agent, id);
        const auto owners = Owners(state, edge);
        const auto rank = std::find(owners.begin(), owners.end(), id) - owners.begin();
        key << ',' << rank;
      }
      key << '|';
    }
    return key.str();
  }

  bool Seen(const State &state, std::string_view phase) {
    return !seen_states_.insert(StateKey(state, phase)).second;
  }

  [[nodiscard]] std::vector<std::size_t> EnabledTransitions(const State &state) const {
    std::vector<std::size_t> enabled;
    for (std::size_t id = 0; id < state.agents.size(); ++id) {
      const auto &runtime = state.agents[id];
      if (runtime.finished || runtime.route_index < 0) continue;
      const int source = CurrentEdge(runtime, id);
      const auto owners = Owners(state, source);
      if (owners.empty() || owners.front() != id) continue;  // Только физическая голова.
      const auto &edge = scenario_.edges[static_cast<std::size_t>(source)];
      if (state.time - runtime.entered_at < edge.travel_ticks) continue;
      const auto &route = scenario_.agents[id].route;
      const auto next_index = static_cast<std::size_t>(runtime.route_index) + 1;
      if (next_index < route.size() && !CanEnter(state, route[next_index])) continue;
      enabled.push_back(id);
    }
    return enabled;
  }

  [[nodiscard]] std::vector<std::size_t> EnabledAdmissions(const State &state) const {
    std::vector<std::size_t> enabled;
    for (std::size_t id = 0; id < state.agents.size(); ++id) {
      const auto &runtime = state.agents[id];
      if (runtime.finished || runtime.route_index >= 0 ||
          state.time < scenario_.agents[id].due) continue;
      const int first = scenario_.agents[id].route.front();
      if (CanEnter(state, first)) enabled.push_back(id);
    }
    return enabled;
  }

  Outcome MakeOutcome(const State &state) const {
    Outcome out;
    out.cost = 0;
    out.admitted_at.reserve(state.agents.size());
    out.finished_at.reserve(state.agents.size());
    for (std::size_t id = 0; id < state.agents.size(); ++id) {
      const auto &runtime = state.agents[id];
      Check(runtime.admitted_at >= scenario_.agents[id].due && runtime.finished,
            "Финишная трасса имеет недопущенную или незавершённую заявку");
      const int wait = runtime.admitted_at - scenario_.agents[id].due;
      const int running = runtime.finished_at - runtime.admitted_at;
      const int so = runtime.finished_at - scenario_.agents[id].due;
      Check(wait >= 0 && running >= 0 && so == wait + running,
            "Нарушено равенство J=R+W");
      out.waiting += wait;
      out.running += running;
      out.cost += so;
      out.admitted_at.push_back(runtime.admitted_at);
      out.finished_at.push_back(runtime.finished_at);
    }
    out.trace = state.trace;
    out.trace_hash = Hash(TraceText(out.trace));
    return out;
  }

  void Record(const State &state) {
    if (!AllFinished(state)) return;
    const auto candidate = MakeOutcome(state);
    ++complete_traces_;
    upper_bound_seen_ = std::min(upper_bound_seen_, candidate.cost);
    if (!best_ || candidate.cost < best_->cost) {
      if (best_ && (!alternative_ || best_->cost < alternative_->cost))
        alternative_ = best_;
      best_ = candidate;
    } else if (candidate.cost > best_->cost &&
               (!alternative_ || candidate.cost < alternative_->cost)) {
      alternative_ = candidate;
    }
  }

  void ExploreAtTime(const State &state) {
    if (Seen(state, "time")) return;
    ++expanded_;
    ExploreTransitionClosure(state);
  }

  void ExploreTransitionClosure(const State &state) {
    if (Seen(state, "transition")) return;
    ++expanded_;
    Record(state);
    if (AllFinished(state)) return;

    const auto enabled = EnabledTransitions(state);
    if (enabled.empty()) {
      // Контракт oracle: в текущем тике сначала исчерпываются переходы,
      // затем перебираются все допустимые порядки внешнего допуска.
      ExploreAdmissionClosure(state);
      return;
    }
    for (const std::size_t id : enabled) {
      State next = state;
      auto &runtime = next.agents[id];
      const int source = CurrentEdge(runtime, id);
      const auto &route = scenario_.agents[id].route;
      const auto next_index = static_cast<std::size_t>(runtime.route_index) + 1;
      std::ostringstream event;
      event << "t=" << state.time << " transition " << scenario_.agents[id].name
            << ' ' << scenario_.edges[static_cast<std::size_t>(source)].name << "->";
      if (next_index == route.size()) {
        runtime.finished = true;
        runtime.finished_at = state.time;
        event << "DONE";
      } else {
        const int destination = route[next_index];
        runtime.route_index = static_cast<int>(next_index);
        runtime.entered_at = state.time;
        runtime.order = next.next_order++;
        event << scenario_.edges[static_cast<std::size_t>(destination)].name;
      }
      next.trace.push_back(event.str());
      CheckState(next);
      ExploreTransitionClosure(next);
    }
  }

  [[nodiscard]] bool IsStructuralDeadlock(const State &state) const {
    if (AllFinished(state)) return false;
    if (!EnabledTransitions(state).empty() || !EnabledAdmissions(state).empty())
      return false;
    for (std::size_t id = 0; id < state.agents.size(); ++id) {
      const auto &runtime = state.agents[id];
      if (runtime.finished) continue;
      if (runtime.route_index < 0) {
        if (state.time < scenario_.agents[id].due) return false;
        continue;
      }
      const int edge_id = CurrentEdge(runtime, id);
      const auto &edge = scenario_.edges[static_cast<std::size_t>(edge_id)];
      if (state.time - runtime.entered_at < edge.travel_ticks) return false;
    }
    return true;
  }

  void ExploreAdmissionClosure(const State &state) {
    if (Seen(state, "admission")) return;
    ++expanded_;
    Record(state);
    if (AllFinished(state)) return;

    const auto enabled_admissions = EnabledAdmissions(state);
    if (enabled_admissions.empty()) {
      if (IsStructuralDeadlock(state)) {
        ++deadlocks_;
        return;
      }
      if (state.time >= horizon_) {
        ++horizon_cutoffs_;
        return;
      }
    }

    // Пустая последовательность допуска разрешена: перейти к следующему тику.
    if (state.time < horizon_) {
      State next = state;
      ++next.time;
      CheckState(next);
      ExploreAtTime(next);
    } else if (!enabled_admissions.empty()) {
      // На границе горизонта учитываем отсечение только если дальше уже некуда идти.
      ++horizon_cutoffs_;
    }
    // Остальные ветви перечисляют каждый допустимый порядок допусков.
    for (const std::size_t id : enabled_admissions) {
      State next = state;
      auto &runtime = next.agents[id];
      runtime.route_index = 0;
      runtime.admitted_at = state.time;
      runtime.entered_at = state.time;
      runtime.order = next.next_order++;
      std::ostringstream event;
      event << "t=" << state.time << " admit " << scenario_.agents[id].name
            << "->" << scenario_.edges[static_cast<std::size_t>(
                   scenario_.agents[id].route.front())].name;
      next.trace.push_back(event.str());
      CheckState(next);
      ExploreAdmissionClosure(next);
    }
  }

  const Scenario &scenario_;
  int horizon_ = 0;
  std::uint64_t expanded_ = 0;
  std::uint64_t complete_traces_ = 0;
  std::uint64_t deadlocks_ = 0;
  std::uint64_t horizon_cutoffs_ = 0;
  std::optional<Outcome> best_;
  std::optional<Outcome> alternative_;
  std::unordered_set<std::string> seen_states_;
  int upper_bound_seen_ = std::numeric_limits<int>::max();
};

void PrintOutcome(const Scenario &scenario, const Outcome &outcome,
                  const char *label) {
  std::cout << label << " admit={";
  for (std::size_t i = 0; i < outcome.admitted_at.size(); ++i) {
    if (i) std::cout << ',';
    std::cout << scenario.agents[i].name << ':' << outcome.admitted_at[i];
  }
  std::cout << "} finish={";
  for (std::size_t i = 0; i < outcome.finished_at.size(); ++i) {
    if (i) std::cout << ',';
    std::cout << scenario.agents[i].name << ':' << outcome.finished_at[i];
  }
  std::cout << "} R=" << outcome.running << " W=" << outcome.waiting
            << " J=" << outcome.cost << " trace_fnv1a64="
            << Hex(outcome.trace_hash) << '\n';
  for (const auto &event : outcome.trace) std::cout << "  " << event << '\n';
}

void RunScenario(const Scenario &scenario) {
  ExactOracle oracle(scenario);
  const auto best = oracle.Run();
  Check(best.cost == scenario.analytical_lower_bound,
        scenario.name + ": точная нижняя граница не совпала с оптимумом");
  if (scenario.name == "D8_deadlock") {
    Check(oracle.Deadlocks() > 0, "D8_deadlock: ожидались структурные блокировки (deadlocks>0)");
    Check(oracle.HorizonCutoffs() > 0, "D8_deadlock: диагностическая проверка horizon_cutoffs>0");
  }
  const auto input_text = Serialize(scenario, oracle.Horizon());
  std::cout << "[" << scenario.name << "] rules_fnv1a64=" << Hex(Hash(kRules))
            << " input_fnv1a64=" << Hex(Hash(input_text))
            << " states_expanded=" << oracle.Expanded()
            << " deadlocks=" << oracle.Deadlocks()
            << " horizon_cutoffs=" << oracle.HorizonCutoffs()
            << " horizon=" << oracle.Horizon() << '\n';
  std::cout << "  L=" << scenario.analytical_lower_bound
            << " U=" << best.cost << " exact="
            << (scenario.analytical_lower_bound == best.cost ? "true" : "false")
            << " (условный сертификат toy-mu с внешним аналитическим LB) ; "
            << scenario.lower_bound_reason << '\n';
  PrintOutcome(scenario, best, "  optimum");
  if (oracle.Alternative()) {
    const auto &alt = *oracle.Alternative();
    Check(alt.cost > best.cost, scenario.name + ": отрицательный порядок не хуже оптимума");
    PrintOutcome(scenario, alt, "  nonoptimal_complete");
  } else {
    std::cout << "  nonoptimal_complete=none\n";
  }
}

}  // namespace

int main() {
  std::cout << std::unitbuf;
  try {
    ExactOracle::VerifyDeadlockClassifier();
    RunScenario(MakeG0());
    RunScenario(MakeG1());
    RunScenario(MakeG2());
    RunScenario(MakeD8());
    std::cout << "PASS: независимый точный перебор G0/G1/G2/D8; L=U, J=R+W,"
                 " маршруты/CSR, head-only, gap, capacity, deadlock-classification\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
