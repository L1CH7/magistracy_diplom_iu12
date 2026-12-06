#pragma once
// ============================================================================
// Strict SO mode (stage 5) — Часть 3/3: CAP-политика буфера.
// Порт реализации из стенда (этап 4в).
//
// Wait-for граф по queued-агентам + DFS-детекция цикла (критерий Коффмана).
// Телепорт разрешён ТОЛЬКО в тик с циклом; вне циклов time_to_teleport = 1e6
// (запрет). FREE/PENALTY режимы — поведение как production.
// ============================================================================

#include <cmath>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "router/compute/split_flow_policy.hpp"

namespace traffic::router::compute {

class CapBufferPolicy {
public:
    [[nodiscard]] static constexpr bool AllowsReturnByOccupancy(
        std::uint32_t occupied, std::uint32_t capacity) noexcept {
        return occupied < capacity && 100ull * occupied <= 70ull * capacity;
    }

    // Минимальный срез состояния агента для wait-for графа.
    struct AgentView {
        bool queued = false;        // физически активен и доступен как владелец ресурса
        std::uint32_t current_edge = std::numeric_limits<std::uint32_t>::max();
        std::uint32_t next_edge = std::numeric_limits<std::uint32_t>::max();
        bool owns_resource = true;
        bool next_edge_full = true;
        bool has_natural_exit = false;
        bool cap_hold = false;
        bool has_physical_transition = true;
    };

    // Проверяет, что физический roster, live occupancy и отдельный счётчик
    // CAP_HOLD описывают один и тот же снимок состояния.
    static bool HasConsistentPhysicalOccupancy(
        const std::vector<AgentView> &agents,
        const std::uint32_t *live_volumes,
        std::size_t edge_count,
        std::uint32_t hold_edge,
        std::uint32_t hold_occupancy) {
        if (!live_volumes || edge_count == 0 ||
            (hold_edge != std::numeric_limits<std::uint32_t>::max() &&
             hold_edge >= edge_count)) return false;
        std::vector<std::uint32_t> roster_counts(edge_count, 0);
        std::uint32_t cap_hold_count = 0;
        for (const auto &agent : agents) {
            if (agent.owns_resource) {
                if (agent.current_edge >= edge_count) return false;
                ++roster_counts[agent.current_edge];
            }
            if (agent.cap_hold) {
                if (!agent.owns_resource || hold_edge == std::numeric_limits<std::uint32_t>::max() ||
                    agent.current_edge != hold_edge) return false;
                ++cap_hold_count;
            }
        }
        if (cap_hold_count != hold_occupancy) return false;
        for (std::size_t edge = 0; edge < edge_count; ++edge)
            if (roster_counts[edge] != live_volumes[edge]) return false;
        return true;
    }

    // Проверяет уникальность и актуальность компактной очереди CAP_HOLD.
    static bool HasConsistentCapHoldQueue(
        const std::vector<AgentView> &agents,
        const std::vector<std::uint32_t> &cap_hold_queue,
        std::uint32_t hold_edge,
        std::uint32_t hold_occupancy,
        std::uint32_t hold_capacity) {
        if (hold_occupancy > hold_capacity ||
            cap_hold_queue.size() != hold_occupancy) return false;
        static thread_local std::vector<std::uint32_t> hold_gen;
        static thread_local std::uint32_t cur_hold_gen = 0;
        if (hold_gen.size() < agents.size()) hold_gen.assign(agents.size(), 0);
        ++cur_hold_gen;
        for (const auto id : cap_hold_queue) {
            if (id >= agents.size() || hold_gen[id] == cur_hold_gen || !agents[id].cap_hold ||
                agents[id].current_edge != hold_edge) return false;
            hold_gen[id] = cur_hold_gen;
        }
        return true;
    }

    // Проверяет FIFO wait-queue и обратные позиции до любого CAP-перехода.
    static bool HasConsistentWaitQueue(
        const std::vector<AgentView> &agents,
        const std::vector<std::uint32_t> &fifo_order,
        const std::vector<std::uint32_t> &positions,
        std::uint32_t no_position,
        std::span<const std::uint32_t> active_agents = {}) {
        if (positions.size() != agents.size()) return false;
        static thread_local std::vector<std::uint32_t> wait_gen;
        static thread_local std::uint32_t cur_wait_gen = 0;
        if (wait_gen.size() < agents.size()) wait_gen.assign(agents.size(), 0);
        ++cur_wait_gen;
        for (std::size_t position = 0; position < fifo_order.size(); ++position) {
            const auto id = fifo_order[position];
            if (id >= agents.size() || wait_gen[id] == cur_wait_gen || !agents[id].queued ||
                positions[id] != position) return false;
            wait_gen[id] = cur_wait_gen;
        }
        if (positions.size() > 4096 && !active_agents.empty()) {
            for (const std::uint32_t id : active_agents) {
                if (id < positions.size() && (positions[id] != no_position) != (wait_gen[id] == cur_wait_gen)) return false;
            }
        } else {
            for (std::size_t id = 0; id < positions.size(); ++id) {
                if ((positions[id] != no_position) != (wait_gen[id] == cur_wait_gen)) return false;
            }
        }
        return true;
    }

    // Построение агентного wait-for графа в реальном FIFO-порядке.
    // Исходящая дуга существует только у FIFO-front текущего ребра, а
    // блокирующая вершина выбирается только как FIFO-front целевого ребра.
    // Поэтому хвост очереди не может создать ложный дедлок или обойти голову.
    static void BuildWaitForGraph(
        const std::vector<AgentView> &agents,
        const std::vector<std::uint32_t> &fifo_order,
        std::vector<std::vector<std::size_t>> *forward,
        std::vector<std::vector<std::size_t>> *reverse) {
        const std::size_t n = agents.size();
        if (forward->size() != n) forward->assign(n, {});
        if (reverse->size() != n) reverse->assign(n, {});
        for (const std::uint32_t id : fifo_order) {
            if (id < n) {
                (*forward)[id].clear();
                (*reverse)[id].clear();
            }
        }
        std::unordered_map<std::uint32_t, std::uint32_t> fifo_front_by_edge;
        fifo_front_by_edge.reserve(fifo_order.size());
        for (const std::uint32_t id : fifo_order) {
            if (id >= n || !agents[id].queued || !agents[id].owns_resource) continue;
            fifo_front_by_edge.try_emplace(agents[id].current_edge, id);
        }
        for (const std::size_t i : fifo_order) {
            if (i >= n || !agents[i].queued || !agents[i].owns_resource ||
                !agents[i].has_physical_transition || !agents[i].next_edge_full || agents[i].has_natural_exit ||
                agents[i].next_edge == std::numeric_limits<std::uint32_t>::max()) continue;
            const auto source_front = fifo_front_by_edge.find(agents[i].current_edge);
            if (source_front == fifo_front_by_edge.end() || source_front->second != i) continue;
            const auto target_front = fifo_front_by_edge.find(agents[i].next_edge);
            if (target_front == fifo_front_by_edge.end() || target_front->second == i) continue;
            (*forward)[i].push_back(target_front->second);
            (*reverse)[target_front->second].push_back(i);
        }
    }

    // Совместимый вызов для стендов, где порядок агентов совпадает с FIFO.
    static void BuildWaitForGraph(
        const std::vector<AgentView> &agents,
        std::vector<std::vector<std::size_t>> *forward,
        std::vector<std::vector<std::size_t>> *reverse) {
        std::vector<std::uint32_t> fifo_order(agents.size());
        for (std::uint32_t id = 0; id < agents.size(); ++id) fifo_order[id] = id;
        BuildWaitForGraph(agents, fifo_order, forward, reverse);
    }

    // Отмечает все вершины, принадлежащие нетривиальным SCC или петле.
    // Итеративный Косарайю не расходует стек на больших очередях.
    static std::vector<std::uint8_t> MarkCycleAgents(
        const std::vector<AgentView> &agents,
        const std::vector<std::uint32_t> &fifo_order) {
        const std::size_t n = agents.size();
        static thread_local std::vector<std::vector<std::size_t>> forward;
        static thread_local std::vector<std::vector<std::size_t>> reverse;
        BuildWaitForGraph(agents, fifo_order, &forward, &reverse);
        static thread_local std::vector<std::uint32_t> vis_gen;
        static thread_local std::uint32_t cur_vis = 0;
        if (vis_gen.size() < n) vis_gen.assign(n, 0);
        ++cur_vis;
        std::vector<std::size_t> order;
        order.reserve(fifo_order.size());
        for (const std::uint32_t root : fifo_order) {
            if (root >= n || !agents[root].queued || vis_gen[root] == cur_vis) continue;
            std::vector<std::pair<std::size_t, std::size_t>> stack;
            vis_gen[root] = cur_vis;
            stack.push_back({root, 0});
            while (!stack.empty()) {
                auto &frame = stack.back();
                const std::size_t v = frame.first;
                if (frame.second < forward[v].size()) {
                    const std::size_t w = forward[v][frame.second++];
                    if (vis_gen[w] != cur_vis) {
                        vis_gen[w] = cur_vis;
                        stack.push_back({w, 0});
                    }
                } else {
                    order.push_back(v);
                    stack.pop_back();
                }
            }
        }
        static thread_local std::vector<std::int32_t> component;
        if (component.size() < n) component.assign(n, -1);
        for (const std::uint32_t id : fifo_order) {
            if (id < n) component[id] = -1;
        }
        std::vector<std::uint8_t> in_cycle(n, 0);
        std::int32_t component_id = 0;
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const std::size_t root = *it;
            if (component[root] != -1) continue;
            std::vector<std::size_t> members;
            std::vector<std::size_t> stack{root};
            component[root] = component_id;
            while (!stack.empty()) {
                const std::size_t v = stack.back();
                stack.pop_back();
                members.push_back(v);
                for (const std::size_t w : reverse[v]) {
                    if (component[w] == -1) {
                        component[w] = component_id;
                        stack.push_back(w);
                    }
                }
            }
            bool cyclic = members.size() > 1;
            if (!cyclic && !members.empty()) {
                const std::size_t v = members.front();
                cyclic = std::find(forward[v].begin(), forward[v].end(), v) !=
                         forward[v].end();
            }
            if (cyclic)
                for (const std::size_t v : members) in_cycle[v] = 1;
            ++component_id;
        }
        return in_cycle;
    }

    static std::vector<std::uint32_t> MarkCycleAgentIds(
        const std::vector<AgentView> &agents,
        const std::vector<std::uint32_t> &fifo_order,
        const std::vector<std::vector<std::size_t>> *ext_forward = nullptr,
        const std::vector<std::vector<std::size_t>> *ext_reverse = nullptr) {
        std::vector<std::uint32_t> cycle_ids;
        if (fifo_order.empty()) return cycle_ids;
        const std::size_t n = agents.size();
        static thread_local std::vector<std::vector<std::size_t>> local_forward;
        static thread_local std::vector<std::vector<std::size_t>> local_reverse;
        const auto *fwd_ptr = ext_forward;
        const auto *rev_ptr = ext_reverse;
        if (!fwd_ptr || !rev_ptr) {
            BuildWaitForGraph(agents, fifo_order, &local_forward, &local_reverse);
            fwd_ptr = &local_forward;
            rev_ptr = &local_reverse;
        }
        const auto &forward = *fwd_ptr;
        const auto &reverse = *rev_ptr;
        static thread_local std::vector<std::uint32_t> vis_gen;
        static thread_local std::uint32_t cur_vis = 0;
        if (vis_gen.size() < n) vis_gen.assign(n, 0);
        ++cur_vis;
        std::vector<std::size_t> order;
        order.reserve(fifo_order.size());
        for (const std::uint32_t root : fifo_order) {
            if (root >= n || !agents[root].queued || vis_gen[root] == cur_vis) continue;
            std::vector<std::pair<std::size_t, std::size_t>> stack;
            vis_gen[root] = cur_vis;
            stack.push_back({root, 0});
            while (!stack.empty()) {
                auto &frame = stack.back();
                const std::size_t v = frame.first;
                if (frame.second < forward[v].size()) {
                    const std::size_t w = forward[v][frame.second++];
                    if (vis_gen[w] != cur_vis) {
                        vis_gen[w] = cur_vis;
                        stack.push_back({w, 0});
                    }
                } else {
                    order.push_back(v);
                    stack.pop_back();
                }
            }
        }
        static thread_local std::vector<std::int32_t> component;
        if (component.size() < n) component.assign(n, -1);
        for (const std::uint32_t id : fifo_order) {
            if (id < n) component[id] = -1;
        }
        std::int32_t component_id = 0;
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const std::size_t root = *it;
            if (component[root] != -1) continue;
            std::vector<std::size_t> members;
            std::vector<std::size_t> stack{root};
            component[root] = component_id;
            while (!stack.empty()) {
                const std::size_t v = stack.back();
                stack.pop_back();
                members.push_back(v);
                for (const std::size_t w : reverse[v]) {
                    if (component[w] == -1) {
                        component[w] = component_id;
                        stack.push_back(w);
                    }
                }
            }
            bool cyclic = members.size() > 1;
            if (!cyclic && !members.empty()) {
                const std::size_t v = members.front();
                cyclic = std::find(forward[v].begin(), forward[v].end(), v) !=
                         forward[v].end();
            }
            if (cyclic)
                for (const std::size_t v : members) cycle_ids.push_back(static_cast<std::uint32_t>(v));
            ++component_id;
        }
        return cycle_ids;
    }

    static std::vector<std::uint8_t> MarkCycleAgents(
        const std::vector<AgentView> &agents) {
        std::vector<std::uint32_t> fifo_order(agents.size());
        for (std::uint32_t id = 0; id < agents.size(); ++id) fifo_order[id] = id;
        return MarkCycleAgents(agents, fifo_order);
    }

    static bool HasWaitForCycle(
        const std::vector<AgentView> &agents,
        const std::vector<std::uint32_t> &fifo_order) {
        const auto in_cycle = MarkCycleAgents(agents, fifo_order);
        return std::find(in_cycle.begin(), in_cycle.end(), std::uint8_t{1}) !=
               in_cycle.end();
    }

    static bool HasWaitForCycle(const std::vector<AgentView> &agents) {
        std::vector<std::uint32_t> fifo_order(agents.size());
        for (std::uint32_t id = 0; id < agents.size(); ++id) fifo_order[id] = id;
        return HasWaitForCycle(agents, fifo_order);
    }

    // Strict CAP never performs hidden removal or teleport. A detected cycle is
    // only a trigger for the runtime's explicit head-release operation; this
    // policy layer must not authorize teleport itself.
    static bool AllowTeleportThisTick(StrictSoConfig::BufferMode mode,
                                      bool cycle_detected_this_tick) {
        (void)cycle_detected_this_tick;
        if (mode == StrictSoConfig::BufferMode::kCap) return false;
        return true;
    }

    static std::optional<std::uint32_t> SelectFifoCycleHead(
        const std::vector<AgentView> &agents,
        const std::vector<std::uint32_t> &fifo_order,
        std::vector<std::uint32_t> *cycle_members = nullptr,
        const std::vector<uint8_t> *eligible_heads = nullptr) {
        const std::size_t n = agents.size();
        const auto in_cycle = MarkCycleAgents(agents, fifo_order);
        if (cycle_members) {
            cycle_members->clear();
            for (std::uint32_t id = 0; id < agents.size(); ++id)
                if (in_cycle[id]) cycle_members->push_back(id);
        }

        // Голова определяется реальной позицией, а равенство разрешается ID.
        std::unordered_map<std::uint32_t, std::uint32_t> fifo_front_by_edge;
        fifo_front_by_edge.reserve(fifo_order.size());
        for (const std::uint32_t id : fifo_order) {
            if (id >= agents.size() || !agents[id].queued || !agents[id].owns_resource) continue;
            fifo_front_by_edge.try_emplace(agents[id].current_edge, id);
        }
        std::optional<std::uint32_t> selected;
        for (std::uint32_t id = 0; id < agents.size(); ++id) {
            if (!in_cycle[id]) continue;
            const auto front = fifo_front_by_edge.find(agents[id].current_edge);
            if (front == fifo_front_by_edge.end() || front->second != id) continue;
            if (eligible_heads &&
                (id >= eligible_heads->size() || !(*eligible_heads)[id])) continue;
            if (!selected || id < *selected) selected = id;
        }
        return selected;
    }

    struct PriorityKey {
        std::uint32_t priority_rank = 0;
        double due_time_sec = 0.0;
        std::uint64_t demand_ordinal = 0;
        bool valid = false;
    };

    static std::optional<std::uint32_t> SelectFifoCycleHeadWithPriority(
        const std::vector<AgentView> &agents,
        const std::vector<std::uint32_t> &fifo_order,
        const std::vector<PriorityKey> &priorities,
        std::vector<std::uint32_t> *cycle_members = nullptr,
        const std::vector<uint8_t> *eligible_heads = nullptr) {
        const auto in_cycle = MarkCycleAgents(agents, fifo_order);
        if (cycle_members) {
            cycle_members->clear();
            for (std::uint32_t id = 0; id < agents.size(); ++id)
                if (in_cycle[id]) cycle_members->push_back(id);
        }
        std::unordered_map<std::uint32_t, std::uint32_t> fifo_front_by_edge;
        fifo_front_by_edge.reserve(fifo_order.size());
        for (const std::uint32_t id : fifo_order) {
            if (id >= agents.size() || !agents[id].queued || !agents[id].owns_resource) continue;
            fifo_front_by_edge.try_emplace(agents[id].current_edge, id);
        }
        auto worse_for_hold = [&](std::uint32_t cand, std::uint32_t cur) {
            const auto &pa = priorities[cand];
            const auto &pb = priorities[cur];
            if (pa.priority_rank != pb.priority_rank) return pa.priority_rank < pb.priority_rank;
            if (pa.due_time_sec != pb.due_time_sec) return pa.due_time_sec > pb.due_time_sec;
            if (pa.demand_ordinal != pb.demand_ordinal) return pa.demand_ordinal > pb.demand_ordinal;
            return cand > cur;
        };
        std::optional<std::uint32_t> selected;
        for (std::uint32_t id = 0; id < agents.size(); ++id) {
            if (!in_cycle[id]) continue;
            if (eligible_heads && (id >= eligible_heads->size() || (*eligible_heads)[id] == 0)) continue;
            const auto front = fifo_front_by_edge.find(agents[id].current_edge);
            if (front == fifo_front_by_edge.end() || front->second != id) continue;
            if (id >= priorities.size() || !priorities[id].valid) return std::nullopt;
            if (!selected.has_value() || worse_for_hold(id, *selected)) selected = id;
        }
        return selected;
    }

    static double PenaltyCost(double tau_edge_seconds, double alpha) {
        return std::ceil(2.0 * tau_edge_seconds) * alpha;
    }
};

} // namespace traffic::router::compute
