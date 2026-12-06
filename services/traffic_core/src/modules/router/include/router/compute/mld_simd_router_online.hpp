#pragma once
#include <immintrin.h>
#include <omp.h>
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <queue>
#include <random>
#include <string>
#include <vector>

static constexpr uint32_t INF_DIST = 0x3FFFFFFFU;

static double GetPeakRssMb() {
  struct rusage ru {};
  getrusage(RUSAGE_SELF, &ru);
  return static_cast<double>(ru.ru_maxrss) / 1024.0;
}

struct RawGraph {
  uint32_t n_seg = 0, m_man = 0;
  std::vector<uint32_t> offsets, targets, w_kin;
  std::vector<float> cx, cy;
};

static RawGraph LoadGraph(const std::string& data_dir) {
  RawGraph g;
  {
    std::ifstream f(data_dir + "/csr.bin", std::ios::binary);
    f.read(reinterpret_cast<char*>(&g.n_seg), 4);
    f.read(reinterpret_cast<char*>(&g.m_man), 4);
    g.offsets.resize(g.n_seg + 1);
    g.targets.resize(g.m_man);
    f.read(reinterpret_cast<char*>(g.offsets.data()), static_cast<std::streamsize>((g.n_seg + 1) * 4));
    f.read(reinterpret_cast<char*>(g.targets.data()), static_cast<std::streamsize>(g.m_man * 4));
  }
  std::vector<float> seg_len(g.n_seg, 0.0f);
  g.cx.assign(g.n_seg, 0.0f);
  g.cy.assign(g.n_seg, 0.0f);
  {
    std::ifstream f(data_dir + "/geometry_flat.bin", std::ios::binary);
    uint32_t gn = 0, gpts = 0;
    f.read(reinterpret_cast<char*>(&gn), 4);
    f.read(reinterpret_cast<char*>(&gpts), 4);
    std::vector<uint32_t> ends(g.n_seg + 1);
    f.read(reinterpret_cast<char*>(ends.data()), static_cast<std::streamsize>((g.n_seg + 1) * 4));
    if (((2U + g.n_seg + 1U) % 2U) != 0U) {
      uint32_t pad = 0;
      f.read(reinterpret_cast<char*>(&pad), 4);
    }
    std::vector<float> coords(static_cast<size_t>(gpts) * 2);
    f.read(reinterpret_cast<char*>(coords.data()), static_cast<std::streamsize>(gpts * 8));
    std::vector<float> accum_lens(gpts);
    f.read(reinterpret_cast<char*>(accum_lens.data()), static_cast<std::streamsize>(gpts * 4));
    for (uint32_t e = 0; e < g.n_seg; ++e) {
      uint32_t p0 = ends[e];
      uint32_t p1 = ends[e + 1] - 1;
      seg_len[e] = accum_lens[p1];
      g.cx[e] = 0.5f * (coords[p0 * 2] + coords[p1 * 2]);
      g.cy[e] = 0.5f * (coords[p0 * 2 + 1] + coords[p1 * 2 + 1]);
    }
  }
  g.w_kin.assign(g.n_seg, 1U);
  for (uint32_t e = 0; e < g.n_seg; ++e) {
    const float L = seg_len[e];
    if (std::isfinite(L) && L > 0.0f) {
      g.w_kin[e] = std::max(1U, static_cast<uint32_t>(std::ceil(L / 15.0f)));
    }
  }
  return g;
}

// Fast Dinic for unit-capacity undirected/bidirected Inertial Flow
struct DinicFlow {
  struct Edge {
    uint32_t to;
    uint32_t rev;
    int32_t cap;
  };
  uint32_t n;
  std::vector<std::vector<Edge>> adj;
  std::vector<int32_t> level;
  std::vector<uint32_t> ptr;
  std::vector<uint32_t> q;

  DinicFlow(uint32_t n_) : n(n_), adj(n_), level(n_), ptr(n_), q(n_) {}

  void add_undirected(uint32_t u, uint32_t v, int32_t cap) {
    adj[u].push_back({v, static_cast<uint32_t>(adj[v].size()), cap});
    adj[v].push_back({u, static_cast<uint32_t>(adj[u].size() - 1), cap});
  }

  bool bfs(uint32_t s, uint32_t t) {
    std::fill(level.begin(), level.end(), -1);
    level[s] = 0;
    uint32_t qh = 0, qt = 0;
    q[qt++] = s;
    while (qh < qt) {
      uint32_t u = q[qh++];
      for (const auto& e : adj[u]) {
        if (e.cap > 0 && level[e.to] < 0) {
          level[e.to] = level[u] + 1;
          q[qt++] = e.to;
          if (e.to == t) return true;
        }
      }
    }
    return level[t] >= 0;
  }

  int32_t dfs(uint32_t u, uint32_t t, int32_t pushed) {
    if (pushed == 0 || u == t) return pushed;
    for (uint32_t& cid = ptr[u]; cid < adj[u].size(); ++cid) {
      auto& e = adj[u][cid];
      if (level[u] + 1 != level[e.to] || e.cap == 0) continue;
      int32_t tr = dfs(e.to, t, std::min(pushed, e.cap));
      if (tr == 0) continue;
      e.cap -= tr;
      adj[e.to][e.rev].cap += tr;
      return tr;
    }
    return 0;
  }

  int32_t max_flow(uint32_t s, uint32_t t) {
    int32_t flow = 0;
    while (bfs(s, t)) {
      std::fill(ptr.begin(), ptr.end(), 0);
      while (int32_t pushed = dfs(s, t, 1000000)) {
        flow += pushed;
      }
    }
    return flow;
  }

  // Returns reachable from s in residual graph
  std::vector<uint8_t> min_cut_side(uint32_t s) {
    std::vector<uint8_t> vis(n, 0);
    uint32_t qh = 0, qt = 0;
    vis[s] = 1;
    q[qt++] = s;
    while (qh < qt) {
      uint32_t u = q[qh++];
      for (const auto& e : adj[u]) {
        if (e.cap > 0 && !vis[e.to]) {
          vis[e.to] = 1;
          q[qt++] = e.to;
        }
      }
    }
    return vis;
  }
};

// Inertial Flow Bisection on 4 angles (0, 45, 90, 135 deg)
static void RecursiveInertialFlow(
    const RawGraph& g,
    std::vector<uint32_t>& nodes,
    uint32_t l, uint32_t r,
    uint32_t c_start, uint32_t c_count,
    std::vector<uint32_t>& cell_out,
    std::vector<int32_t>& global_to_local) {
  if (c_count == 1) {
    for (uint32_t i = l; i < r; ++i) cell_out[nodes[i]] = c_start;
    return;
  }
  uint32_t n = r - l;
  if (n <= 4) {
    uint32_t left_c = c_count / 2;
    uint32_t mid = l + n / 2;
    RecursiveInertialFlow(g, nodes, l, mid, c_start, left_c, cell_out, global_to_local);
    RecursiveInertialFlow(g, nodes, mid, r, c_start + left_c, c_count - left_c, cell_out, global_to_local);
    return;
  }

  uint32_t left_c = c_count / 2;
  uint32_t right_c = c_count - left_c;

  // Map nodes[l..r) to local [0..n-1]
  for (uint32_t i = 0; i < n; ++i) global_to_local[nodes[l + i]] = static_cast<int32_t>(i);

  static constexpr double angles[4][2] = {
    {1.0, 0.0},
    {0.70710678, 0.70710678},
    {0.0, 1.0},
    {-0.70710678, 0.70710678}
  };

  int32_t best_cut = std::numeric_limits<int32_t>::max();
  std::vector<uint8_t> best_side(n, 0);

  std::vector<uint32_t> order(n);
  std::iota(order.begin(), order.end(), 0);

  for (int a = 0; a < 4; ++a) {
    double ux = angles[a][0], uy = angles[a][1];
    std::sort(order.begin(), order.end(), [&](uint32_t i, uint32_t j) {
      uint32_t ui = nodes[l + i], uj = nodes[l + j];
      return (g.cx[ui] * ux + g.cy[ui] * uy) < (g.cx[uj] * ux + g.cy[uj] * uy);
    });

    // Source = first 25% * (left_c / c_count) -> scaled, Sink = last 25%
    uint32_t s_cnt = std::max(1U, static_cast<uint32_t>(n * 0.25));
    uint32_t t_cnt = std::max(1U, static_cast<uint32_t>(n * 0.25));
    if (s_cnt + t_cnt >= n) {
      s_cnt = n / 3;
      t_cnt = n / 3;
    }

    // Build Dinic graph: nodes 0..n-1, S = n, T = n+1
    DinicFlow dinic(n + 2);
    uint32_t S = n, T = n + 1;
    std::vector<uint8_t> is_st(n, 0);
    for (uint32_t i = 0; i < s_cnt; ++i) {
      is_st[order[i]] = 1;
      dinic.add_undirected(S, order[i], 100000);
    }
    for (uint32_t i = n - t_cnt; i < n; ++i) {
      is_st[order[i]] = 2;
      dinic.add_undirected(order[i], T, 100000);
    }

    for (uint32_t i = 0; i < n; ++i) {
      uint32_t u = nodes[l + i];
      for (uint32_t e = g.offsets[u]; e < g.offsets[u + 1]; ++e) {
        int32_t j = global_to_local[g.targets[e]];
        if (j >= 0 && static_cast<uint32_t>(j) != i) {
          dinic.add_undirected(i, static_cast<uint32_t>(j), 1);
        }
      }
    }

    int32_t flow = dinic.max_flow(S, T);
    if (flow < best_cut) {
      best_cut = flow;
      auto vis = dinic.min_cut_side(S);
      for (uint32_t i = 0; i < n; ++i) best_side[i] = vis[i];
    }
  }

  for (uint32_t i = 0; i < n; ++i) global_to_local[nodes[l + i]] = -1;

  // Partition nodes[l..r) according to best_side
  uint32_t p = l;
  for (uint32_t i = l; i < r; ++i) {
    // We need original local index; easier to copy
  }
  std::vector<uint32_t> left_nodes, right_nodes;
  left_nodes.reserve(n);
  right_nodes.reserve(n);
  for (uint32_t i = 0; i < n; ++i) {
    if (best_side[i]) left_nodes.push_back(nodes[l + i]);
    else right_nodes.push_back(nodes[l + i]);
  }
  uint32_t mid = l + static_cast<uint32_t>(left_nodes.size());
  std::copy(left_nodes.begin(), left_nodes.end(), nodes.begin() + l);
  std::copy(right_nodes.begin(), right_nodes.end(), nodes.begin() + mid);

  RecursiveInertialFlow(g, nodes, l, mid, c_start, left_c, cell_out, global_to_local);
  RecursiveInertialFlow(g, nodes, mid, r, c_start + left_c, right_c, cell_out, global_to_local);
}

static void RefinePartitionFM(
    uint32_t N,
    const std::vector<uint32_t>& off, const std::vector<uint32_t>& tgt,
    const std::vector<uint32_t>& roff, const std::vector<uint32_t>& rsrc,
    uint32_t K, std::vector<uint32_t>& cell, int passes = 8) {
  std::vector<uint32_t> c_size(K, 0);
  for (uint32_t u = 0; u < N; ++u) c_size[cell[u]]++;
  const uint32_t max_sz = static_cast<uint32_t>((static_cast<double>(N) / K) * 1.25) + 8;
  const uint32_t min_sz = static_cast<uint32_t>((static_cast<double>(N) / K) * 0.65);

  for (int pass = 0; pass < passes; ++pass) {
    uint32_t moved = 0;
    for (uint32_t u = 0; u < N; ++u) {
      uint32_t cu = cell[u];
      if (c_size[cu] <= min_sz) continue;
      uint32_t same_cnt = 0;
      uint32_t nbr_c[64], nbr_n = 0;
      for (uint32_t idx = off[u]; idx < off[u + 1]; ++idx) {
        uint32_t c = cell[tgt[idx]];
        if (c == cu) same_cnt++;
        else if (nbr_n < 64) nbr_c[nbr_n++] = c;
      }
      for (uint32_t r = roff[u]; r < roff[u + 1]; ++r) {
        uint32_t c = cell[rsrc[r]];
        if (c == cu) same_cnt++;
        else if (nbr_n < 64) nbr_c[nbr_n++] = c;
      }
      if (nbr_n == 0) continue;
      uint32_t best_c = cu, best_cnt = same_cnt;
      for (uint32_t i = 0; i < nbr_n; ++i) {
        uint32_t c = nbr_c[i];
        if (c_size[c] >= max_sz) continue;
        uint32_t cnt = 1;
        for (uint32_t j = i + 1; j < nbr_n; ++j) if (nbr_c[j] == c) cnt++;
        if (cnt > best_cnt) {
          best_cnt = cnt;
          best_c = c;
        }
      }
      if (best_c != cu) {
        cell[u] = best_c;
        c_size[cu]--;
        c_size[best_c]++;
        moved++;
      }
    }
    if (moved < 10) break;
  }
}

// 4-ary Min-Heap
struct HeapItem {
  uint32_t dist;
  uint32_t node;
};

class Fast4Heap {
 public:
  void clear() { data_.clear(); }
  bool empty() const { return data_.empty(); }
  HeapItem top() const { return data_[0]; }
  void push(uint32_t d, uint32_t u) {
    data_.push_back({d, u});
    sift_up(data_.size() - 1);
  }
  void pop() {
    data_[0] = data_.back();
    data_.pop_back();
    if (!data_.empty()) sift_down(0);
  }

 private:
  std::vector<HeapItem> data_;
  void sift_up(size_t idx) {
    HeapItem item = data_[idx];
    while (idx > 0) {
      size_t p = (idx - 1) >> 2;
      if (item.dist >= data_[p].dist) break;
      data_[idx] = data_[p];
      idx = p;
    }
    data_[idx] = item;
  }
  void sift_down(size_t idx) {
    HeapItem item = data_[idx];
    size_t n = data_.size();
    while (true) {
      size_t c1 = (idx << 2) + 1;
      if (c1 >= n) break;
      size_t best = c1;
      size_t end = std::min(n, c1 + 4);
      for (size_t c = c1 + 1; c < end; ++c) {
        if (data_[c].dist < data_[best].dist) best = c;
      }
      if (data_[best].dist >= item.dist) break;
      data_[idx] = data_[best];
      idx = best;
    }
    data_[idx] = item;
  }
};

struct AlignedU32 {
  std::vector<uint32_t> raw;
  uint32_t* ptr = nullptr;
  void resize_inf(size_t n) {
    raw.assign(n + 8, INF_DIST);
    uintptr_t addr = reinterpret_cast<uintptr_t>(raw.data());
    uintptr_t aligned = (addr + 31U) & ~uintptr_t(31U);
    ptr = reinterpret_cast<uint32_t*>(aligned);
  }
};

struct MLDIndex {
  uint32_t N = 0;
  uint32_t L = 0;
  std::vector<uint32_t> Cs;

  std::vector<uint32_t> perm, inv_perm;
  std::vector<uint32_t> off, tgt, wt;
  std::vector<uint32_t> roff, rsrc, rwt;
  std::vector<std::vector<uint32_t>> cell;
  std::vector<uint32_t> cell_l0_start, cell_l0_end;

  struct LevelData {
    uint32_t C = 0;
    std::vector<std::vector<uint32_t>> in_nodes, out_nodes;
    std::vector<uint32_t> in_stride, out_stride;
    std::vector<int32_t> local_in_idx, local_out_idx;
    std::vector<AlignedU32> fwd_clique, bwd_clique;

    struct CliqueEdge {
      uint32_t v;
      uint32_t w;
    };
    std::vector<std::vector<uint32_t>> fwd_csr_off, bwd_csr_off;
    std::vector<std::vector<CliqueEdge>> fwd_csr_edges, bwd_csr_edges;
  };
  std::vector<LevelData> levels;
};

static MLDIndex BuildMLD(const RawGraph& g_raw, const std::vector<uint32_t>& Cs) {
  MLDIndex idx;
  idx.N = g_raw.n_seg;
  idx.L = static_cast<uint32_t>(Cs.size());
  idx.Cs = Cs;
  const uint32_t N = idx.N;

  std::vector<uint32_t> roff_raw(N + 1, 0), rsrc_raw(g_raw.m_man);
  for (uint32_t u = 0; u < N; ++u)
    for (uint32_t e = g_raw.offsets[u]; e < g_raw.offsets[u + 1]; ++e) roff_raw[g_raw.targets[e] + 1]++;
  for (uint32_t v = 0; v < N; ++v) roff_raw[v + 1] += roff_raw[v];
  {
    std::vector<uint32_t> cur = roff_raw;
    for (uint32_t u = 0; u < N; ++u)
      for (uint32_t e = g_raw.offsets[u]; e < g_raw.offsets[u + 1]; ++e) rsrc_raw[cur[g_raw.targets[e]]++] = u;
  }

  std::vector<std::vector<uint32_t>> raw_cells(idx.L, std::vector<uint32_t>(N, 0));
  std::vector<uint32_t> nodes(N);
  std::iota(nodes.begin(), nodes.end(), 0);
  std::vector<int32_t> global_to_local(N, -1);

  RecursiveInertialFlow(g_raw, nodes, 0, N, 0, Cs[idx.L - 1], raw_cells[idx.L - 1], global_to_local);
  RefinePartitionFM(N, g_raw.offsets, g_raw.targets, roff_raw, rsrc_raw, Cs[idx.L - 1], raw_cells[idx.L - 1], 8);

  for (int l = static_cast<int>(idx.L) - 2; l >= 0; --l) {
    uint32_t C_parent = Cs[l + 1];
    uint32_t C_child = Cs[l];
    uint32_t ratio = C_child / C_parent;
    std::vector<std::vector<uint32_t>> parent_nodes(C_parent);
    for (uint32_t u = 0; u < N; ++u) parent_nodes[raw_cells[l + 1][u]].push_back(u);
    for (uint32_t pc = 0; pc < C_parent; ++pc) {
      auto& pn = parent_nodes[pc];
      if (!pn.empty()) {
        RecursiveInertialFlow(g_raw, pn, 0, static_cast<uint32_t>(pn.size()),
                              pc * ratio, ratio, raw_cells[l], global_to_local);
      }
    }
    RefinePartitionFM(N, g_raw.offsets, g_raw.targets, roff_raw, rsrc_raw, C_child, raw_cells[l], 4);
    for (uint32_t u = 0; u < N; ++u) raw_cells[l + 1][u] = raw_cells[l][u] / ratio;
  }
  for (uint32_t l = 1; l < idx.L; ++l) {
    uint32_t ratio = Cs[l - 1] / Cs[l];
    for (uint32_t u = 0; u < N; ++u) raw_cells[l][u] = raw_cells[l - 1][u] / ratio;
  }

  idx.perm.resize(N);
  idx.inv_perm.resize(N);
  {
    std::vector<uint32_t> order(N);
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
      return raw_cells[0][a] < raw_cells[0][b];
    });
    for (uint32_t new_u = 0; new_u < N; ++new_u) {
      uint32_t old_u = order[new_u];
      idx.inv_perm[new_u] = old_u;
      idx.perm[old_u] = new_u;
    }
  }

  idx.off.assign(N + 1, 0);
  idx.tgt.resize(g_raw.m_man);
  idx.wt.resize(g_raw.m_man);
  for (uint32_t new_u = 0; new_u < N; ++new_u) {
    uint32_t old_u = idx.inv_perm[new_u];
    idx.off[new_u + 1] = idx.off[new_u] + (g_raw.offsets[old_u + 1] - g_raw.offsets[old_u]);
  }
  for (uint32_t new_u = 0; new_u < N; ++new_u) {
    uint32_t old_u = idx.inv_perm[new_u];
    uint32_t dst = idx.off[new_u];
    for (uint32_t e = g_raw.offsets[old_u]; e < g_raw.offsets[old_u + 1]; ++e) {
      idx.tgt[dst] = idx.perm[g_raw.targets[e]];
      idx.wt[dst] = g_raw.w_kin[old_u];
      dst++;
    }
  }

  idx.roff.assign(N + 1, 0);
  idx.rsrc.resize(g_raw.m_man);
  idx.rwt.resize(g_raw.m_man);
  for (uint32_t u = 0; u < N; ++u)
    for (uint32_t e = idx.off[u]; e < idx.off[u + 1]; ++e) idx.roff[idx.tgt[e] + 1]++;
  for (uint32_t v = 0; v < N; ++v) idx.roff[v + 1] += idx.roff[v];
  {
    std::vector<uint32_t> cur = idx.roff;
    for (uint32_t u = 0; u < N; ++u)
      for (uint32_t e = idx.off[u]; e < idx.off[u + 1]; ++e) {
        uint32_t p = cur[idx.tgt[e]]++;
        idx.rsrc[p] = u;
        idx.rwt[p] = idx.wt[e];
      }
  }

  idx.cell.assign(idx.L, std::vector<uint32_t>(N, 0));
  for (uint32_t l = 0; l < idx.L; ++l)
    for (uint32_t new_u = 0; new_u < N; ++new_u) idx.cell[l][new_u] = raw_cells[l][idx.inv_perm[new_u]];

  idx.cell_l0_start.assign(Cs[0], N);
  idx.cell_l0_end.assign(Cs[0], 0);
  for (uint32_t u = 0; u < N; ++u) {
    uint32_t c = idx.cell[0][u];
    idx.cell_l0_start[c] = std::min(idx.cell_l0_start[c], u);
    idx.cell_l0_end[c] = std::max(idx.cell_l0_end[c], u + 1);
  }
  for (uint32_t c = 0; c < Cs[0]; ++c) {
    if (idx.cell_l0_start[c] > idx.cell_l0_end[c]) idx.cell_l0_start[c] = idx.cell_l0_end[c] = 0;
  }

  idx.levels.resize(idx.L);
  for (uint32_t l = 0; l < idx.L; ++l) {
    auto& lv = idx.levels[l];
    lv.C = Cs[l];
    lv.in_nodes.resize(lv.C);
    lv.out_nodes.resize(lv.C);
    lv.local_in_idx.assign(N, -1);
    lv.local_out_idx.assign(N, -1);

    for (uint32_t u = 0; u < N; ++u) {
      uint32_t cu = idx.cell[l][u];
      bool is_out = false;
      for (uint32_t e = idx.off[u]; e < idx.off[u + 1]; ++e) {
        if (idx.cell[l][idx.tgt[e]] != cu) { is_out = true; break; }
      }
      if (is_out) {
        lv.local_out_idx[u] = static_cast<int32_t>(lv.out_nodes[cu].size());
        lv.out_nodes[cu].push_back(u);
      }
      bool is_in = false;
      for (uint32_t e = idx.roff[u]; e < idx.roff[u + 1]; ++e) {
        if (idx.cell[l][idx.rsrc[e]] != cu) { is_in = true; break; }
      }
      if (is_in) {
        lv.local_in_idx[u] = static_cast<int32_t>(lv.in_nodes[cu].size());
        lv.in_nodes[cu].push_back(u);
      }
    }

    lv.in_stride.resize(lv.C);
    lv.out_stride.resize(lv.C);
    lv.fwd_clique.resize(lv.C);
    lv.bwd_clique.resize(lv.C);
    lv.fwd_csr_off.resize(lv.C);
    lv.bwd_csr_off.resize(lv.C);
    lv.fwd_csr_edges.resize(lv.C);
    lv.bwd_csr_edges.resize(lv.C);
    for (uint32_t c = 0; c < lv.C; ++c) {
      lv.in_stride[c] = (static_cast<uint32_t>(lv.in_nodes[c].size()) + 7U) & ~7U;
      lv.out_stride[c] = (static_cast<uint32_t>(lv.out_nodes[c].size()) + 7U) & ~7U;
      lv.fwd_clique[c].resize_inf(lv.in_nodes[c].size() * lv.out_stride[c]);
      lv.bwd_clique[c].resize_inf(lv.out_nodes[c].size() * lv.in_stride[c]);
    }
  }
  return idx;
}

static void CustomizeLevel0(MLDIndex& idx, int num_threads) {
  auto& lv0 = idx.levels[0];
  const uint32_t C0 = lv0.C;

#pragma omp parallel for schedule(dynamic, 1) num_threads(num_threads)
  for (uint32_t c = 0; c < C0; ++c) {
    const uint32_t u_start = idx.cell_l0_start[c];
    const uint32_t u_end = idx.cell_l0_end[c];
    const uint32_t n_local = u_end - u_start;
    if (n_local == 0 || lv0.in_nodes[c].empty() || lv0.out_nodes[c].empty()) continue;

    std::vector<uint32_t> dist_buf(static_cast<size_t>(n_local) * 8U, INF_DIST);
    std::vector<uint8_t> in_q(n_local, 0);
    std::vector<uint32_t> q;
    q.reserve(n_local * 2);

    const uint32_t n_in = static_cast<uint32_t>(lv0.in_nodes[c].size());
    const uint32_t n_out = static_cast<uint32_t>(lv0.out_nodes[c].size());
    const uint32_t out_stride = lv0.out_stride[c];

    for (uint32_t b = 0; b < n_in; b += 8) {
      std::fill(dist_buf.begin(), dist_buf.end(), INF_DIST);
      std::fill(in_q.begin(), in_q.end(), 0);
      q.clear();

      uint32_t batch_sz = std::min(8U, n_in - b);
      for (uint32_t k = 0; k < batch_sz; ++k) {
        uint32_t u_loc = lv0.in_nodes[c][b + k] - u_start;
        dist_buf[u_loc * 8 + k] = 0;
        if (!in_q[u_loc]) { in_q[u_loc] = 1; q.push_back(u_loc); }
      }

      size_t head = 0;
      while (head < q.size()) {
        uint32_t u_loc = q[head++];
        in_q[u_loc] = 0;
        uint32_t u = u_start + u_loc;
        const __m256i du = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&dist_buf[u_loc * 8]));

        for (uint32_t e = idx.off[u]; e < idx.off[u + 1]; ++e) {
          uint32_t v = idx.tgt[e];
          if (v < u_start || v >= u_end) continue;
          uint32_t v_loc = v - u_start;
          const __m256i wv = _mm256_set1_epi32(static_cast<int>(idx.wt[e]));
          const __m256i cand = _mm256_add_epi32(du, wv);
          const __m256i dv = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&dist_buf[v_loc * 8]));
          const __m256i mn = _mm256_min_epi32(dv, cand);
          if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(dv, mn)) != -1) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dist_buf[v_loc * 8]), mn);
            if (!in_q[v_loc]) { in_q[v_loc] = 1; q.push_back(v_loc); }
          }
        }
      }

      for (uint32_t j = 0; j < n_out; ++j) {
        uint32_t v_loc = lv0.out_nodes[c][j] - u_start;
        for (uint32_t k = 0; k < batch_sz; ++k) {
          lv0.fwd_clique[c].ptr[(b + k) * out_stride + j] = dist_buf[v_loc * 8 + k];
        }
      }
    }

    const uint32_t in_stride = lv0.in_stride[c];
    for (uint32_t i = 0; i < n_in; ++i)
      for (uint32_t j = 0; j < n_out; ++j)
        lv0.bwd_clique[c].ptr[j * in_stride + i] = lv0.fwd_clique[c].ptr[i * out_stride + j];
  }
}

static void CustomizeLevelUpper(MLDIndex& idx, uint32_t l, int num_threads) {
  auto& lv = idx.levels[l];
  const auto& lv_prev = idx.levels[l - 1];
  const uint32_t C = lv.C;

#pragma omp parallel for schedule(dynamic, 1) num_threads(num_threads)
  for (uint32_t c = 0; c < C; ++c) {
    const uint32_t n_in = static_cast<uint32_t>(lv.in_nodes[c].size());
    const uint32_t n_out = static_cast<uint32_t>(lv.out_nodes[c].size());
    if (n_in == 0 || n_out == 0) continue;

    uint32_t ratio = lv_prev.C / lv.C;
    uint32_t child_start = c * ratio;
    uint32_t child_end = child_start + ratio;

    std::vector<uint32_t> local_nodes;
    for (uint32_t cc = child_start; cc < child_end; ++cc) {
      for (uint32_t u : lv_prev.in_nodes[cc]) local_nodes.push_back(u);
      for (uint32_t u : lv_prev.out_nodes[cc]) local_nodes.push_back(u);
    }
    std::sort(local_nodes.begin(), local_nodes.end());
    local_nodes.erase(std::unique(local_nodes.begin(), local_nodes.end()), local_nodes.end());

    const uint32_t n_loc = static_cast<uint32_t>(local_nodes.size());
    auto get_loc = [&](uint32_t u) -> uint32_t {
      return static_cast<uint32_t>(std::lower_bound(local_nodes.begin(), local_nodes.end(), u) - local_nodes.begin());
    };

    std::vector<uint32_t> dist_buf(static_cast<size_t>(n_loc) * 8U, INF_DIST);
    std::vector<uint8_t> in_q(n_loc, 0);
    std::vector<uint32_t> q;
    q.reserve(n_loc * 2);

    const uint32_t out_stride = lv.out_stride[c];

    for (uint32_t b = 0; b < n_in; b += 8) {
      std::fill(dist_buf.begin(), dist_buf.end(), INF_DIST);
      std::fill(in_q.begin(), in_q.end(), 0);
      q.clear();

      uint32_t batch_sz = std::min(8U, n_in - b);
      for (uint32_t k = 0; k < batch_sz; ++k) {
        uint32_t u_loc = get_loc(lv.in_nodes[c][b + k]);
        dist_buf[u_loc * 8 + k] = 0;
        if (!in_q[u_loc]) { in_q[u_loc] = 1; q.push_back(u_loc); }
      }

      size_t head = 0;
      while (head < q.size()) {
        uint32_t u_loc = q[head++];
        in_q[u_loc] = 0;
        uint32_t u = local_nodes[u_loc];
        const __m256i du = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&dist_buf[u_loc * 8]));

        int32_t li = lv_prev.local_in_idx[u];
        if (li >= 0) {
          uint32_t cc = idx.cell[l - 1][u];
          const uint32_t* row = &lv_prev.fwd_clique[cc].ptr[static_cast<size_t>(li) * lv_prev.out_stride[cc]];
          const auto& cc_out = lv_prev.out_nodes[cc];
          for (size_t j = 0; j < cc_out.size(); ++j) {
            uint32_t w = row[j];
            if (w >= INF_DIST) continue;
            uint32_t v_loc = get_loc(cc_out[j]);
            const __m256i wv = _mm256_set1_epi32(static_cast<int>(w));
            const __m256i cand = _mm256_add_epi32(du, wv);
            const __m256i dv = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&dist_buf[v_loc * 8]));
            const __m256i mn = _mm256_min_epi32(dv, cand);
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(dv, mn)) != -1) {
              _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dist_buf[v_loc * 8]), mn);
              if (!in_q[v_loc]) { in_q[v_loc] = 1; q.push_back(v_loc); }
            }
          }
        }

        if (lv_prev.local_out_idx[u] >= 0) {
          for (uint32_t e = idx.off[u]; e < idx.off[u + 1]; ++e) {
            uint32_t v = idx.tgt[e];
            if (idx.cell[l][v] != c || idx.cell[l - 1][v] == idx.cell[l - 1][u]) continue;
            uint32_t v_loc = get_loc(v);
            const __m256i wv = _mm256_set1_epi32(static_cast<int>(idx.wt[e]));
            const __m256i cand = _mm256_add_epi32(du, wv);
            const __m256i dv = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&dist_buf[v_loc * 8]));
            const __m256i mn = _mm256_min_epi32(dv, cand);
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(dv, mn)) != -1) {
              _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dist_buf[v_loc * 8]), mn);
              if (!in_q[v_loc]) { in_q[v_loc] = 1; q.push_back(v_loc); }
            }
          }
        }
      }

      for (uint32_t j = 0; j < n_out; ++j) {
        uint32_t v_loc = get_loc(lv.out_nodes[c][j]);
        for (uint32_t k = 0; k < batch_sz; ++k) {
          lv.fwd_clique[c].ptr[(b + k) * out_stride + j] = dist_buf[v_loc * 8 + k];
        }
      }
    }

    const uint32_t in_stride = lv.in_stride[c];
    for (uint32_t i = 0; i < n_in; ++i)
      for (uint32_t j = 0; j < n_out; ++j)
        lv.bwd_clique[c].ptr[j * in_stride + i] = lv.fwd_clique[c].ptr[i * out_stride + j];
  }
}

static void BuildSparseCliques(MLDIndex& idx, int num_threads) {
  for (uint32_t l = 0; l < idx.L; ++l) {
    auto& lv = idx.levels[l];
#pragma omp parallel for schedule(dynamic, 1) num_threads(num_threads)
    for (uint32_t c = 0; c < lv.C; ++c) {
      const uint32_t n_in = static_cast<uint32_t>(lv.in_nodes[c].size());
      const uint32_t n_out = static_cast<uint32_t>(lv.out_nodes[c].size());
      const uint32_t out_stride = lv.out_stride[c];
      const uint32_t in_stride = lv.in_stride[c];

      lv.fwd_csr_off[c].assign(n_in + 1, 0);
      lv.fwd_csr_edges[c].clear();
      for (uint32_t i = 0; i < n_in; ++i) {
        const uint32_t* row = &lv.fwd_clique[c].ptr[static_cast<size_t>(i) * out_stride];
        for (uint32_t j = 0; j < n_out; ++j) {
          uint32_t w = row[j];
          if (w < INF_DIST) lv.fwd_csr_edges[c].push_back({lv.out_nodes[c][j], w});
        }
        lv.fwd_csr_off[c][i + 1] = static_cast<uint32_t>(lv.fwd_csr_edges[c].size());
      }

      lv.bwd_csr_off[c].assign(n_out + 1, 0);
      lv.bwd_csr_edges[c].clear();
      for (uint32_t j = 0; j < n_out; ++j) {
        const uint32_t* row = &lv.bwd_clique[c].ptr[static_cast<size_t>(j) * in_stride];
        for (uint32_t i = 0; i < n_in; ++i) {
          uint32_t w = row[i];
          if (w < INF_DIST) lv.bwd_csr_edges[c].push_back({lv.in_nodes[c][i], w});
        }
        lv.bwd_csr_off[c][j + 1] = static_cast<uint32_t>(lv.bwd_csr_edges[c].size());
      }
    }
  }
}

static void CustomizeAll(MLDIndex& idx, int num_threads) {
  CustomizeLevel0(idx, num_threads);
  for (uint32_t l = 1; l < idx.L; ++l) CustomizeLevelUpper(idx, l, num_threads);
  BuildSparseCliques(idx, num_threads);
}

struct QueryWorkspace {
  std::vector<uint32_t> dist_f, dist_b;
  std::vector<uint32_t> stamp_f, stamp_b;
  std::vector<int8_t> cell0_to_ql;
  uint32_t cur_stamp = 0;
  Fast4Heap pq_f, pq_b;

  void init(uint32_t N, uint32_t C0 = 0) {
    dist_f.assign(N, INF_DIST);
    dist_b.assign(N, INF_DIST);
    stamp_f.assign(N, 0);
    stamp_b.assign(N, 0);
    cell0_to_ql.assign(C0, -1);
    cur_stamp = 0;
  }
};

static uint32_t QueryMLD(const MLDIndex& idx, QueryWorkspace& ws, uint32_t s_raw, uint32_t t_raw) {
  if (s_raw == t_raw) return 0;
  uint32_t s = idx.perm[s_raw];
  uint32_t t = idx.perm[t_raw];

  ws.cur_stamp++;
  const uint32_t st = ws.cur_stamp;
  ws.pq_f.clear();
  ws.pq_b.clear();

  ws.stamp_f[s] = st;
  ws.dist_f[s] = 0;
  ws.pq_f.push(0, s);

  ws.stamp_b[t] = st;
  ws.dist_b[t] = 0;
  ws.pq_b.push(0, t);

  uint32_t best_dist = INF_DIST;

  if (ws.cell0_to_ql.size() < idx.Cs[0]) ws.cell0_to_ql.resize(idx.Cs[0]);
  for (uint32_t c0 = 0; c0 < idx.Cs[0]; ++c0) {
    int8_t best_l = -1;
    uint32_t cs = idx.cell[0][s];
    uint32_t ct = idx.cell[0][t];
    uint32_t c0_cur = c0;
    for (uint32_t l = 0; l < idx.L; ++l) {
      if (l > 0) {
        uint32_t ratio = idx.Cs[l - 1] / idx.Cs[l];
        c0_cur /= ratio;
        cs /= ratio;
        ct /= ratio;
      }
      if (c0_cur != cs && c0_cur != ct) best_l = static_cast<int8_t>(l);
    }
    ws.cell0_to_ql[c0] = best_l;
  }

  while (!ws.pq_f.empty() && !ws.pq_b.empty()) {
    uint32_t top_f = ws.pq_f.top().dist;
    uint32_t top_b = ws.pq_b.top().dist;
    if (top_f + top_b >= best_dist) break;

    if (top_f <= top_b) {
      auto [du, u] = ws.pq_f.top();
      ws.pq_f.pop();
      if (du > ws.dist_f[u]) continue;

      int ql = ws.cell0_to_ql[idx.cell[0][u]];
      if (ql >= 0) {
        const auto& lv = idx.levels[ql];
        int32_t li = lv.local_in_idx[u];
        if (li >= 0) {
          uint32_t cu = idx.cell[ql][u];
          uint32_t e0 = lv.fwd_csr_off[cu][li];
          uint32_t e1 = lv.fwd_csr_off[cu][li + 1];
          const auto* edges = lv.fwd_csr_edges[cu].data();
          for (uint32_t e = e0; e < e1; ++e) {
            uint32_t v = edges[e].v;
            uint32_t nd = du + edges[e].w;
            if (ws.stamp_f[v] != st || nd < ws.dist_f[v]) {
              ws.stamp_f[v] = st;
              ws.dist_f[v] = nd;
              ws.pq_f.push(nd, v);
              if (ws.stamp_b[v] == st && nd + ws.dist_b[v] < best_dist) best_dist = nd + ws.dist_b[v];
            }
          }
        }
        if (lv.local_out_idx[u] >= 0) {
          for (uint32_t e = idx.off[u]; e < idx.off[u + 1]; ++e) {
            uint32_t v = idx.tgt[e];
            if (idx.cell[ql][v] == idx.cell[ql][u]) continue;
            uint32_t nd = du + idx.wt[e];
            if (ws.stamp_f[v] != st || nd < ws.dist_f[v]) {
              ws.stamp_f[v] = st;
              ws.dist_f[v] = nd;
              ws.pq_f.push(nd, v);
              if (ws.stamp_b[v] == st && nd + ws.dist_b[v] < best_dist) best_dist = nd + ws.dist_b[v];
            }
          }
        }
      } else {
        for (uint32_t e = idx.off[u]; e < idx.off[u + 1]; ++e) {
          uint32_t v = idx.tgt[e];
          uint32_t nd = du + idx.wt[e];
          if (ws.stamp_f[v] != st || nd < ws.dist_f[v]) {
            ws.stamp_f[v] = st;
            ws.dist_f[v] = nd;
            ws.pq_f.push(nd, v);
            if (ws.stamp_b[v] == st && nd + ws.dist_b[v] < best_dist) best_dist = nd + ws.dist_b[v];
          }
        }
      }
    } else {
      auto [du, u] = ws.pq_b.top();
      ws.pq_b.pop();
      if (du > ws.dist_b[u]) continue;

      int ql = ws.cell0_to_ql[idx.cell[0][u]];
      if (ql >= 0) {
        const auto& lv = idx.levels[ql];
        int32_t lo = lv.local_out_idx[u];
        if (lo >= 0) {
          uint32_t cu = idx.cell[ql][u];
          uint32_t e0 = lv.bwd_csr_off[cu][lo];
          uint32_t e1 = lv.bwd_csr_off[cu][lo + 1];
          const auto* edges = lv.bwd_csr_edges[cu].data();
          for (uint32_t e = e0; e < e1; ++e) {
            uint32_t v = edges[e].v;
            uint32_t nd = du + edges[e].w;
            if (ws.stamp_b[v] != st || nd < ws.dist_b[v]) {
              ws.stamp_b[v] = st;
              ws.dist_b[v] = nd;
              ws.pq_b.push(nd, v);
              if (ws.stamp_f[v] == st && ws.dist_f[v] + nd < best_dist) best_dist = ws.dist_f[v] + nd;
            }
          }
        }
        if (lv.local_in_idx[u] >= 0) {
          for (uint32_t e = idx.roff[u]; e < idx.roff[u + 1]; ++e) {
            uint32_t v = idx.rsrc[e];
            if (idx.cell[ql][v] == idx.cell[ql][u]) continue;
            uint32_t nd = du + idx.rwt[e];
            if (ws.stamp_b[v] != st || nd < ws.dist_b[v]) {
              ws.stamp_b[v] = st;
              ws.dist_b[v] = nd;
              ws.pq_b.push(nd, v);
              if (ws.stamp_f[v] == st && ws.dist_f[v] + nd < best_dist) best_dist = ws.dist_f[v] + nd;
            }
          }
        }
      } else {
        for (uint32_t e = idx.roff[u]; e < idx.roff[u + 1]; ++e) {
          uint32_t v = idx.rsrc[e];
          uint32_t nd = du + idx.rwt[e];
          if (ws.stamp_b[v] != st || nd < ws.dist_b[v]) {
            ws.stamp_b[v] = st;
            ws.dist_b[v] = nd;
            ws.pq_b.push(nd, v);
            if (ws.stamp_f[v] == st && ws.dist_f[v] + nd < best_dist) best_dist = ws.dist_f[v] + nd;
          }
        }
      }
    }
  }
  return best_dist;
}

static uint32_t ExactDijkstra(const RawGraph& g, QueryWorkspace& ws, uint32_t s, uint32_t t) {
  if (s == t) return 0;
  ws.cur_stamp++;
  const uint32_t st = ws.cur_stamp;
  ws.pq_f.clear();
  ws.stamp_f[s] = st;
  ws.dist_f[s] = 0;
  ws.pq_f.push(0, s);

  while (!ws.pq_f.empty()) {
    auto [du, u] = ws.pq_f.top();
    ws.pq_f.pop();
    if (u == t) return du;
    if (du > ws.dist_f[u]) continue;
    uint32_t w = g.w_kin[u];
    for (uint32_t e = g.offsets[u]; e < g.offsets[u + 1]; ++e) {
      uint32_t v = g.targets[e];
      uint32_t nd = du + w;
      if (ws.stamp_f[v] != st || nd < ws.dist_f[v]) {
        ws.stamp_f[v] = st;
        ws.dist_f[v] = nd;
        ws.pq_f.push(nd, v);
      }
    }
  }
  return INF_DIST;
}

