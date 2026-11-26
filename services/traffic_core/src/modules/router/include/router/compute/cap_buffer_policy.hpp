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
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "router/compute/split_flow_policy.hpp"

namespace traffic::router::compute {

class CapBufferPolicy {
public:
    // Минимальный срез состояния агента для wait-for графа.
    struct AgentView {
        bool queued = false;        // in_queue==1 / статус ACTIVE_QUEUE
        std::uint32_t current_edge = std::numeric_limits<std::uint32_t>::max();
        std::uint32_t next_edge = std::numeric_limits<std::uint32_t>::max();
    };

    // Цикл взаимного ожидания в wait-for графе (критерий Коффмана):
    // i ждёт occupant'а своего следующего route-ребра; DFS-детекция цикла.
    static bool HasWaitForCycle(const std::vector<AgentView> &agents) {
        const std::size_t n = agents.size();
        std::vector<std::int32_t> waits(n, -1);
        for (std::size_t i = 0; i < n; ++i) {
            if (!agents[i].queued) continue;
            for (std::size_t j = 0; j < n; ++j) {
                if (j == i || !agents[j].queued) continue;
                if (agents[j].current_edge == agents[i].next_edge) {
                    waits[i] = static_cast<std::int32_t>(j);
                    break;
                }
            }
        }
        std::vector<std::uint8_t> color(n, 0);  // 0 white, 1 gray, 2 black
        for (std::size_t root = 0; root < n; ++root) {
            if (color[root] != 0) continue;
            std::vector<std::size_t> stack;
            std::size_t cur = root;
            bool found_cycle = false;
            while (true) {
                if (color[cur] == 1) { found_cycle = true; break; }
                if (color[cur] == 2) break;
                color[cur] = 1;
                stack.push_back(cur);
                const std::int32_t w = waits[cur];
                if (w < 0) break;
                cur = static_cast<std::size_t>(w);
            }
            for (std::size_t v : stack) color[v] = 2;
            if (found_cycle) return true;
        }
        return false;
    }

    // Решение о доступности телепорта на тик (порт Sim::Ctx из стенда 4в):
    // kFree/kPenalty -> как production (3.0 c); kCap -> только в тик цикла.
    static bool AllowTeleportThisTick(StrictSoConfig::BufferMode mode,
                                      bool cycle_detected_this_tick) {
        if (mode == StrictSoConfig::BufferMode::kCap)
            return cycle_detected_this_tick;
        return true;
    }

    // Штраф PENALTY (порт 4в): ceil(2*tau(edge при occupancy))*alpha.
    static double PenaltyCost(double tau_edge_seconds, double alpha) {
        return std::ceil(2.0 * tau_edge_seconds) * alpha;
    }
};

} // namespace traffic::router::compute
