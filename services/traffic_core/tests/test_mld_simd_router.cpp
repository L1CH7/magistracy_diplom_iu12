#include <cassert>
#include <iostream>
#include <vector>

#include "router/compute/mld_simd_router.hpp"

int main() {
  using traffic::router::MldSimdRouter;
  const uint32_t N = 8;
  // Simple directed grid/ring: 0->1->2->3->4->5->6->7 and 0->2, 4->6
  std::vector<uint32_t> off = {0, 2, 3, 4, 5, 7, 8, 9, 9};
  std::vector<uint32_t> tgt = {1, 2, 2, 3, 4, 5, 6, 6, 7};
  std::vector<uint32_t> w = {10, 10, 10, 10, 10, 10, 10, 10};
  std::vector<float> cx = {0, 1, 2, 3, 4, 5, 6, 7};
  std::vector<float> cy(N, 0.0f);

  MldSimdRouter router;
  router.Build(N, off, tgt, w, cx, cy, {4, 2});
  router.Customize(w, 2);

  MldSimdRouter::QueryWorkspace ws;
  ws.Init(N, 4);

  std::vector<uint32_t> path;
  uint32_t d = router.QueryPath(ws, 0, 7, path);
  assert(d == 50);
  assert(!path.empty() && path.front() == 0 && path.back() == 7);

  // Dynamic weight mutation test
  w[0] = 100;
  router.Customize(w, 2);
  uint32_t d2 = router.QueryDistance(ws, 0, 7);
  assert(d2 == 140);

  std::cout << "test_mld_simd_router: PASS (d=" << d << ", d_mut=" << d2 << ", path_len=" << path.size() << ")\n";
  return 0;
}
