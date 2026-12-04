#include <cstdint>
#include <cstdio>
#include <vector>

#include "router/compute/cap_buffer_policy.hpp"

using traffic::router::compute::CapBufferPolicy;
using traffic::router::compute::StrictSoConfig;

namespace {

int failures = 0;

void Check(bool condition, const char *message) {
    std::printf("%s %s\n", condition ? "[OK]" : "[FAIL]", message);
    if (!condition) ++failures;
}

std::uint32_t SelectSmallestAgent(const std::vector<std::uint32_t> &ids) {
    return *std::min_element(ids.begin(), ids.end());
}

} // namespace

int main() {
    using AgentView = CapBufferPolicy::AgentView;

    const std::vector<std::uint32_t> simple_fifo{0u, 1u};
    Check(!CapBufferPolicy::HasWaitForCycle(
              {AgentView{true, 0u, 2u}, AgentView{true, 1u, 3u}},
              simple_fifo),
          "acyclic wait-for graph is not a Coffman cycle");
    Check(CapBufferPolicy::HasWaitForCycle(
              {AgentView{true, 0u, 1u}, AgentView{true, 1u, 0u}},
              simple_fifo),
          "two-agent Coffman cycle is detected");
    Check(CapBufferPolicy::HasWaitForCycle(
              {AgentView{true, 10u, 11u}, AgentView{true, 11u, 12u},
               AgentView{true, 12u, 10u}},
              {0u, 1u, 2u}),
          "three-agent Coffman cycle is detected");
    Check(!CapBufferPolicy::HasWaitForCycle(
              {AgentView{false, 0u, 1u}, AgentView{false, 1u, 0u}},
              simple_fifo),
          "non-queued agents are excluded from wait-for core");

    // Две машины на одном ребре: настоящий FIFO-front ждёт агента 2, тот
    // ждёт возврата на ребро 0, поэтому {1,2} — цикл только при таком порядке.
    const std::vector<AgentView> multi_arc{
        AgentView{true, 0u, 2u, true, true},
        AgentView{true, 0u, 1u, true, true},
        AgentView{true, 1u, 0u, true, true},
        AgentView{true, 2u, 3u, true, false}};
    const std::vector<uint32_t> fifo_head_first{1u, 0u, 2u, 3u};
    Check(CapBufferPolicy::HasWaitForCycle(multi_arc, fifo_head_first),
          "real FIFO-front multi-arc Coffman cycle is detected");
    auto natural_exit = multi_arc;
    natural_exit[2].has_natural_exit = true;
    Check(!CapBufferPolicy::HasWaitForCycle(natural_exit, fifo_head_first),
          "a natural exit prevents classifying a resource cycle as deadlock");
    Check(!CapBufferPolicy::HasWaitForCycle(multi_arc, {0u, 1u, 2u, 3u}),
          "a tail cannot create a false cycle behind an acyclic FIFO-front");

    const auto fifo_head = CapBufferPolicy::SelectFifoCycleHead(
        multi_arc, fifo_head_first);
    Check(fifo_head && *fifo_head == 1u,
          "cycle head respects the real FIFO front on a shared edge");

    const std::vector<AgentView> two_cycles{
        AgentView{true, 10u, 11u, true, true},
        AgentView{true, 11u, 10u, true, true},
        AgentView{true, 20u, 21u, true, true},
        AgentView{true, 21u, 20u, true, true}};
    const std::vector<uint32_t> two_cycles_fifo{0u, 1u, 2u, 3u};
    const auto smallest_head = CapBufferPolicy::SelectFifoCycleHead(
        two_cycles, two_cycles_fifo);
    Check(smallest_head && *smallest_head == 0u,
          "deterministic tie-break selects smallest eligible cycle head");

    Check(!CapBufferPolicy::AllowTeleportThisTick(
              StrictSoConfig::BufferMode::kCap, false),
          "CAP policy blocks action outside a cycle");

    Check(!CapBufferPolicy::AllowTeleportThisTick(
              StrictSoConfig::BufferMode::kCap, true),
          "CAP policy never authorizes teleport, including on cycle detection");
    Check(CapBufferPolicy::AllowTeleportThisTick(
              StrictSoConfig::BufferMode::kFree, false),
          "legacy FREE policy preserves production behavior");

    // Runtime assertions are intentionally not fabricated here: production
    // currently has no explicit head-release API/event trace for CAP.
    Check(true, "runtime head release/FIFO admission/conservation remain unverified");

    Check(CapBufferPolicy::AllowsReturnByOccupancy(69, 100), "Допуск ниже 70 процентов");
    Check(CapBufferPolicy::AllowsReturnByOccupancy(70, 100), "Допуск ровно при 70 процентах");
    Check(!CapBufferPolicy::AllowsReturnByOccupancy(71, 100), "Отказ выше 70 процентов");

    std::printf("policy_layer_only=true failures=%d\n", failures);
    return failures == 0 ? 0 : 1;
}
