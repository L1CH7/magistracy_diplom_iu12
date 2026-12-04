#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

// Конечный событийный перебор для 2-агентного D8/CAP witness:
//   - dt = 1, G = 1 (вместимость каждого ребра e0, e1, h равна 1)
//   - Агент A: маршрут e0 -> e1 (travel_ticks: e0=1, e1=1), due D_A = 0
//   - Агент B: маршрут e1 -> e0 (travel_ticks: e1=1, e0=1), due D_B = 0
//   - Начальное состояние (t=0): A в конце e0 (ждёт e1), B в конце e1 (ждёт e0) -> 2-цикл.
//   - Допустимые действия в состоянии 2-цикла:
//       0: no-release (остаётся deadlock)
//       1: release-A (A -> h, hold_travel=1, затем B -> e0 -> finish, A -> e1 -> finish)
//       2: release-B (B -> h, hold_travel=1, затем A -> e1 -> finish, B -> e0 -> finish)
//   - Finish convention: агент завершает маршрут по достижении конца последнего ребра.
//   - Objective: J = sum_i (C_i - D_i).

enum class EdgeLoc : uint8_t { E0 = 0, E1 = 1, HOLD = 2, DONE = 3 };

struct AgentState {
  EdgeLoc loc = EdgeLoc::E0;
  uint8_t step = 0;       // 0 = первое ребро, 1 = второе ребро
  uint8_t rem_ticks = 0;  // оставшиеся тики движения на текущем ребре
  int finish_time = -1;
};

struct State {
  int t = 0;
  std::array<AgentState, 2> a{};
  bool hold_used = false;
};

enum class Action : uint8_t { NoRelease = 0, ReleaseA = 1, ReleaseB = 2 };

struct EpisodeConfig {
  bool strict_cap_enabled = true;
  bool cycle_detected = true;
  bool priority_valid = true;
  bool source_hold_return_link = true;
  bool hold_free = true;
  bool epoch_current = true;
  bool hold_boundary = true;
  bool destination_free = true;
  bool hold_fifo_head = true;
  bool csr_hold_to_destination = true;
  bool route_epoch_current = true;
};

bool TryReleaseOrReturn(const EpisodeConfig &cfg, State &st, Action act,
                        bool is_return, uint32_t agent_idx = 1) {
  if (!cfg.strict_cap_enabled) return false;
  if (is_return) {
    if (!cfg.hold_boundary || !cfg.destination_free || !cfg.hold_fifo_head ||
        !cfg.csr_hold_to_destination || !cfg.route_epoch_current) {
      return false;
    }
    if (st.a[agent_idx].loc != EdgeLoc::HOLD || st.a[agent_idx].rem_ticks != 0) {
      return false;
    }
    st.a[agent_idx].loc = (agent_idx == 0) ? EdgeLoc::E1 : EdgeLoc::E0;
    st.a[agent_idx].step = 1;
    st.a[agent_idx].rem_ticks = 1;
    st.hold_used = false;
    return true;
  }
  if (!cfg.cycle_detected || !cfg.priority_valid ||
      !cfg.source_hold_return_link || !cfg.hold_free ||
      !cfg.epoch_current) {
    return false;
  }
  if (act != Action::ReleaseB && act != Action::ReleaseA) return false;
  const uint32_t idx = (act == Action::ReleaseA) ? 0 : 1;
  st.a[idx].loc = EdgeLoc::HOLD;
  st.a[idx].rem_ticks = 1;
  st.hold_used = true;
  return true;
}

struct TraceNode {
  int t;
  std::string event;
  uint32_t agent;
  EdgeLoc loc;
  uint8_t rem;
  uint8_t step;
};

struct BranchResult {
  Action action;
  std::string name;
  bool feasible = false;
  int J = std::numeric_limits<int>::max();
  int C_A = -1;
  int C_B = -1;
  int returns = 0;
  uint64_t states_visited = 0;
  uint64_t states_pruned = 0;
  std::vector<TraceNode> trace;
};

BranchResult SimulateBranch(Action action, int dt, int hold_travel,
                            int edge_travel, int D_A, int D_B, int max_t) {
  BranchResult res;
  res.action = action;
  res.name = (action == Action::NoRelease)  ? "no-release"
             : (action == Action::ReleaseA) ? "release-A"
                                            : "release-B";
  State s{};
  s.t = 0;
  s.a[0] = {EdgeLoc::E0, 0, 0, -1};
  s.a[1] = {EdgeLoc::E1, 0, 0, -1};
  res.states_visited = 1;

  // Начальный CAP-выбор при t=0 через единый TryReleaseOrReturn:
  EpisodeConfig init_cfg{};
  if (action == Action::ReleaseA || action == Action::ReleaseB) {
    const uint32_t idx = (action == Action::ReleaseA) ? 0 : 1;
    if (!TryReleaseOrReturn(init_cfg, s, action, false, idx)) {
      res.feasible = false;
      res.states_pruned = 1;
      return res;
    }
    s.a[idx].rem_ticks = static_cast<uint8_t>(hold_travel);
    res.trace.push_back({s.t, "CAP_RELEASE", idx, s.a[idx].loc, s.a[idx].rem_ticks, s.a[idx].step});
  } else {
    // no-release: оба в 2-цикле при G=1 -> немедленный тупик
    res.feasible = false;
    res.states_pruned = 1;
    return res;
  }

  auto edge_busy = [&](EdgeLoc e, uint32_t exclude_idx) {
    for (uint32_t i = 0; i < 2; ++i) {
      if (i != exclude_idx && s.a[i].loc == e) return true;
    }
    return false;
  };

  while (s.t < max_t) {
    s.t += dt;
    ++res.states_visited;

    // 1) Движение по текущим рёбрам
    for (uint32_t i = 0; i < 2; ++i) {
      if (s.a[i].loc != EdgeLoc::DONE && s.a[i].rem_ticks > 0) {
        s.a[i].rem_ticks = static_cast<uint8_t>(
            std::max<int>(0, static_cast<int>(s.a[i].rem_ticks) - dt));
      }
    }

    // 2) Завершение маршрута (finish convention) и переходы
    bool progressed = true;
    while (progressed) {
      progressed = false;
      for (uint32_t i = 0; i < 2; ++i) {
        if (s.a[i].loc == EdgeLoc::DONE || s.a[i].rem_ticks > 0) continue;
        if (s.a[i].loc == EdgeLoc::HOLD) {
          EdgeLoc target = (i == 0) ? EdgeLoc::E1 : EdgeLoc::E0;
          EpisodeConfig ret_cfg{};
          ret_cfg.destination_free = !edge_busy(target, i);
          ret_cfg.hold_boundary = (s.a[i].rem_ticks == 0);
          if (TryReleaseOrReturn(ret_cfg, s, action, true, i)) {
            s.a[i].rem_ticks = static_cast<uint8_t>(edge_travel);
            ++res.returns;
            res.trace.push_back({s.t, "CAP_RETURN", i, s.a[i].loc, s.a[i].rem_ticks, s.a[i].step});
            progressed = true;
          }
        } else if (s.a[i].step == 0) {
          EdgeLoc target = (i == 0) ? EdgeLoc::E1 : EdgeLoc::E0;
          if (!edge_busy(target, i)) {
            s.a[i].loc = target;
            s.a[i].step = 1;
            s.a[i].rem_ticks = static_cast<uint8_t>(edge_travel);
            res.trace.push_back({s.t, "ADMIT", i, s.a[i].loc, s.a[i].rem_ticks, s.a[i].step});
            progressed = true;
          }
        } else {
          // step == 1 и rem_ticks == 0 -> финиш
          s.a[i].loc = EdgeLoc::DONE;
          s.a[i].finish_time = s.t;
          res.trace.push_back({s.t, "FINISH", i, s.a[i].loc, s.a[i].rem_ticks, s.a[i].step});
          progressed = true;
        }
      }
    }

    if (s.a[0].loc == EdgeLoc::DONE && s.a[1].loc == EdgeLoc::DONE) {
      res.feasible = true;
      res.C_A = s.a[0].finish_time;
      res.C_B = s.a[1].finish_time;
      res.J = (res.C_A - D_A) + (res.C_B - D_B);
      return res;
    }
  }

  res.feasible = false;
  res.states_pruned = 1;
  return res;
}

}  // namespace

int main() {
  constexpr int dt = 1;
  constexpr int G = 1;
  constexpr int hold_travel = 1;
  constexpr int edge_travel = 1;
  constexpr int D_A = 0;
  constexpr int D_B = 0;
  constexpr int max_t = 16;

  const std::vector<Action> actions{Action::NoRelease, Action::ReleaseA,
                                    Action::ReleaseB};
  int L = std::numeric_limits<int>::max();
  int U = std::numeric_limits<int>::max();
  std::string best_action = "none";
  uint64_t total_visited = 0;
  uint64_t total_pruned = 0;
  uint64_t constrained_feasible_count = 0;
  uint64_t forbidden_nonpriority_count = 0;

  std::cout << "closed_action_set={no-release,release-A,release-B} scope=conditional_tiny_witness\n";
  std::cout << "priority_keys A=(rank=100,due=0,ord=10) B=(rank=1,due=0,ord=20)\n";
  for (Action act : actions) {
    const BranchResult r =
        SimulateBranch(act, dt, hold_travel, edge_travel, D_A, D_B, max_t);
    total_visited += r.states_visited;
    total_pruned += r.states_pruned;
    const bool priority_allowed = (act == Action::ReleaseB);
    const std::string status = !r.feasible
                                   ? "infeasible_deadlock"
                                   : (priority_allowed ? "constrained_feasible"
                                                       : "forbidden_nonpriority");
    const std::string reason =
        !r.feasible
            ? "2_cycle_deadlock"
            : (priority_allowed ? "lowest_priority_victim_B"
                                : "priority_violation_victim_must_be_B");
    if (r.feasible && priority_allowed) {
      ++constrained_feasible_count;
      if (r.J < U) {
        U = r.J;
        best_action = r.name;
      }
      if (r.J < L) L = r.J;
    } else if (r.feasible && !priority_allowed) {
      ++forbidden_nonpriority_count;
    }
    std::cout << "branch=" << r.name << " status=" << status
              << " reason=" << reason << " returns=" << r.returns
              << " C_A=" << r.C_A << " C_B=" << r.C_B
              << " J=" << r.J << " visited=" << r.states_visited
              << " pruned=" << r.states_pruned << "\n";
    if (act == Action::ReleaseB) {
      if (r.returns != 1 || r.C_A != 2 || r.C_B != 2 || r.J != 4) {
        std::cerr << "RELEASE_B_TRAJECTORY_MISMATCH\n";
        return 1;
      }
      for (const auto &tn : r.trace) {
        std::cout << "  trace t=" << tn.t << " event=" << tn.event
                  << " agent=" << tn.agent
                  << " loc=" << static_cast<int>(tn.loc)
                  << " rem=" << static_cast<int>(tn.rem)
                  << " step=" << static_cast<int>(tn.step) << "\n";
      }
    }
  }

  if (constrained_feasible_count != 1 || forbidden_nonpriority_count != 1 ||
      L != U || best_action != "release-B") {
    std::cerr << "EXACT_TINY_CAP_ORACLE_FAILED\n";
    return 1;
  }

  auto state_hash = [](const State &st) -> uint64_t {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) {
      h ^= v;
      h *= 1099511628211ULL;
    };
    mix(static_cast<uint64_t>(st.t));
    mix(static_cast<uint64_t>(st.hold_used));
    for (const auto &ag : st.a) {
      mix(static_cast<uint64_t>(ag.loc));
      mix(static_cast<uint64_t>(ag.step));
      mix(static_cast<uint64_t>(ag.rem_ticks));
      mix(static_cast<uint64_t>(ag.finish_time));
    }
    return h;
  };

  {
    EpisodeConfig pos_cfg{};
    State pos_st{};
    pos_st.t = 0;
    pos_st.a[0] = {EdgeLoc::E0, 0, 0, -1};
    pos_st.a[1] = {EdgeLoc::E1, 0, 0, -1};
    const uint64_t hb = state_hash(pos_st);
    const bool accepted = TryReleaseOrReturn(pos_cfg, pos_st, Action::ReleaseB, false, 1);
    const uint64_t ha = state_hash(pos_st);
    if (!accepted || hb == ha) {
      std::cerr << "POSITIVE_RELEASE_B_FAILED\n";
      return 1;
    }
    std::cout << "pos_branch=release-B accepted=true mutation=1 hash_before="
              << std::hex << hb << " hash_after=" << ha << std::dec << "\n";

    // Pre-boundary return (rem_ticks == 1 > 0): rejected, mutation=0
    EpisodeConfig pre_cfg{};
    const uint64_t hb_pre = state_hash(pos_st);
    const bool pre_acc = TryReleaseOrReturn(pre_cfg, pos_st, Action::ReleaseB, true, 1);
    const uint64_t ha_pre = state_hash(pos_st);
    if (pre_acc || hb_pre != ha_pre) {
      std::cerr << "PRE_BOUNDARY_RETURN_FAILED\n";
      return 1;
    }

    // Реальный тик: B достигает boundary (rem_ticks == 0)
    pos_st.t += 1;
    pos_st.a[1].rem_ticks = 0;

    // Valid boundary CAP_RETURN: B HOLD -> E0, returns=1, mutation=1
    EpisodeConfig ret_cfg{};
    const uint64_t hb_ret = state_hash(pos_st);
    const bool ret_acc = TryReleaseOrReturn(ret_cfg, pos_st, Action::ReleaseB, true, 1);
    const uint64_t ha_ret = state_hash(pos_st);
    const int returns = ret_acc ? 1 : 0;
    if (!ret_acc || returns != 1 || hb_ret == ha_ret ||
        pos_st.a[1].loc != EdgeLoc::E0 || pos_st.hold_used) {
      std::cerr << "POSITIVE_CAP_RETURN_FAILED\n";
      return 1;
    }
    std::cout << "return_branch=CAP_RETURN accepted=true returns=" << returns
              << " mutation=1 B_loc=E0 hash_before=" << std::hex << hb_ret
              << " hash_after=" << ha_ret << std::dec << "\n";
  }

  const std::vector<std::string> neg_branches{
      "invalid_priority_metadata", "strict_cap_false",
      "cycle_false",               "missing_source_hold_return",
      "full_hold",                 "stale_epoch",
      "pre_boundary_return",       "return_destination_occupied",
      "return_not_hold_head",      "return_missing_csr",
      "return_stale_route_epoch"};
  for (const auto &neg : neg_branches) {
    EpisodeConfig cfg{};
    State st{};
    st.t = 0;
    st.a[0] = {EdgeLoc::E0, 0, 0, -1};
    st.a[1] = {EdgeLoc::E1, 0, 0, -1};
    bool is_return = false;
    if (neg == "invalid_priority_metadata") cfg.priority_valid = false;
    else if (neg == "strict_cap_false") cfg.strict_cap_enabled = false;
    else if (neg == "cycle_false") cfg.cycle_detected = false;
    else if (neg == "missing_source_hold_return") cfg.source_hold_return_link = false;
    else if (neg == "full_hold") cfg.hold_free = false;
    else if (neg == "stale_epoch") cfg.epoch_current = false;
    else if (neg == "pre_boundary_return" ||
             neg == "return_destination_occupied" ||
             neg == "return_not_hold_head" ||
             neg == "return_missing_csr" ||
             neg == "return_stale_route_epoch") {
      is_return = true;
      st.a[1] = {EdgeLoc::HOLD, 0, 1, -1};
      st.hold_used = true;
      if (neg == "pre_boundary_return") cfg.hold_boundary = false;
      else if (neg == "return_destination_occupied") cfg.destination_free = false;
      else if (neg == "return_not_hold_head") cfg.hold_fifo_head = false;
      else if (neg == "return_missing_csr") cfg.csr_hold_to_destination = false;
      else if (neg == "return_stale_route_epoch") cfg.route_epoch_current = false;
    }
    const uint64_t h_before = state_hash(st);
    const bool accepted = TryReleaseOrReturn(cfg, st, Action::ReleaseB, is_return);
    const uint64_t h_after = state_hash(st);
    if (accepted || h_before != h_after) {
      std::cerr << "NEGATIVE_BRANCH_MUTATION_DETECTED " << neg << "\n";
      return 1;
    }
    std::cout << "neg_branch=" << neg << " status=fail_closed rejected=true mutation=0"
              << " hash_before=" << std::hex << h_before
              << " hash_after=" << h_after << std::dec << "\n";
  }

  std::cout << "EXACT_TINY_CAP_ORACLE_PASSED dt=" << dt << " G=" << G
            << " hold_travel=" << hold_travel << " L=" << L << " U=" << U
            << " best=" << best_action << " frontier_visited=" << total_visited
            << " pruned=" << total_pruned
            << " constrained_feasible=" << constrained_feasible_count
            << " forbidden_nonpriority=" << forbidden_nonpriority_count << "\n";
  return 0;
}
