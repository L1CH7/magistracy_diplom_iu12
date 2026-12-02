#pragma once

#include <immintrin.h>
#include <omp.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <vector>

namespace traffic::router {

class MldSimdRouter {
 public:
  static constexpr uint32_t kInfDist = 0x3FFFFFFFU;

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

  struct QueryWorkspace {
    std::vector<uint32_t> dist_f, dist_b;
    std::vector<uint32_t> stamp_f, stamp_b;
    std::vector<uint32_t> parent_f, parent_b;
    std::vector<int8_t> cell0_to_ql;
    uint32_t cur_stamp = 0;
    Fast4Heap pq_f, pq_b;

    void Init(uint32_t n, uint32_t c0 = 0) {
      dist_f.assign(n, kInfDist);
      dist_b.assign(n, kInfDist);
      stamp_f.assign(n, 0);
      stamp_b.assign(n, 0);
      parent_f.assign(n, UINT32_MAX);
      parent_b.assign(n, UINT32_MAX);
      cell0_to_ql.assign(c0, -1);
      cur_stamp = 0;
    }
  };

  void Build(uint32_t n_seg,
             const std::vector<uint32_t>& offsets,
             const std::vector<uint32_t>& targets,
             const std::vector<uint32_t>& w_kin,
             const std::vector<float>& cx,
             const std::vector<float>& cy,
             const std::vector<uint32_t>& Cs = {2048, 256, 32, 4, 2}) {
    n_ = n_seg;
    l_ = static_cast<uint32_t>(Cs.size());
    cs_ = Cs;

    std::vector<uint32_t> roff_raw(n_ + 1, 0), rsrc_raw(targets.size());
    for (uint32_t u = 0; u < n_; ++u)
      for (uint32_t e = offsets[u]; e < offsets[u + 1]; ++e) roff_raw[targets[e] + 1]++;
    for (uint32_t v = 0; v < n_; ++v) roff_raw[v + 1] += roff_raw[v];
    {
      std::vector<uint32_t> cur = roff_raw;
      for (uint32_t u = 0; u < n_; ++u)
        for (uint32_t e = offsets[u]; e < offsets[u + 1]; ++e) rsrc_raw[cur[targets[e]]++] = u;
    }

    std::vector<std::vector<uint32_t>> raw_cells(l_, std::vector<uint32_t>(n_, 0));
    std::vector<uint32_t> nodes(n_);
    std::iota(nodes.begin(), nodes.end(), 0);
    std::vector<int32_t> global_to_local(n_, -1);

    RecursiveInertialFlow(offsets, targets, cx, cy, nodes, 0, n_, 0, cs_[l_ - 1], raw_cells[l_ - 1], global_to_local);
    RefinePartitionFM(n_, offsets, targets, roff_raw, rsrc_raw, cs_[l_ - 1], raw_cells[l_ - 1], 8);

    for (int l = static_cast<int>(l_) - 2; l >= 0; --l) {
      uint32_t c_parent = cs_[l + 1];
      uint32_t c_child = cs_[l];
      uint32_t ratio = c_child / c_parent;
      std::vector<std::vector<uint32_t>> parent_nodes(c_parent);
      for (uint32_t u = 0; u < n_; ++u) parent_nodes[raw_cells[l + 1][u]].push_back(u);
      for (uint32_t pc = 0; pc < c_parent; ++pc) {
        auto& pn = parent_nodes[pc];
        if (!pn.empty()) {
          RecursiveInertialFlow(offsets, targets, cx, cy, pn, 0, static_cast<uint32_t>(pn.size()),
                                pc * ratio, ratio, raw_cells[l], global_to_local);
        }
      }
      RefinePartitionFM(n_, offsets, targets, roff_raw, rsrc_raw, c_child, raw_cells[l], 4);
      for (uint32_t u = 0; u < n_; ++u) raw_cells[l + 1][u] = raw_cells[l][u] / ratio;
    }
    for (uint32_t l = 1; l < l_; ++l) {
      uint32_t ratio = cs_[l - 1] / cs_[l];
      for (uint32_t u = 0; u < n_; ++u) raw_cells[l][u] = raw_cells[l - 1][u] / ratio;
    }

    perm_.resize(n_);
    inv_perm_.resize(n_);
    {
      std::vector<uint32_t> order(n_);
      std::iota(order.begin(), order.end(), 0);
      std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        return raw_cells[0][a] < raw_cells[0][b];
      });
      for (uint32_t new_u = 0; new_u < n_; ++new_u) {
        uint32_t old_u = order[new_u];
        inv_perm_[new_u] = old_u;
        perm_[old_u] = new_u;
      }
    }

    off_.assign(n_ + 1, 0);
    tgt_.resize(targets.size());
    wt_.resize(targets.size());
    for (uint32_t new_u = 0; new_u < n_; ++new_u) {
      uint32_t old_u = inv_perm_[new_u];
      off_[new_u + 1] = off_[new_u] + (offsets[old_u + 1] - offsets[old_u]);
    }
    for (uint32_t new_u = 0; new_u < n_; ++new_u) {
      uint32_t old_u = inv_perm_[new_u];
      uint32_t dst = off_[new_u];
      for (uint32_t e = offsets[old_u]; e < offsets[old_u + 1]; ++e) {
        tgt_[dst] = perm_[targets[e]];
        wt_[dst] = w_kin[old_u];
        dst++;
      }
    }

    roff_.assign(n_ + 1, 0);
    rsrc_.resize(targets.size());
    rwt_.resize(targets.size());
    for (uint32_t u = 0; u < n_; ++u)
      for (uint32_t e = off_[u]; e < off_[u + 1]; ++e) roff_[tgt_[e] + 1]++;
    for (uint32_t v = 0; v < n_; ++v) roff_[v + 1] += roff_[v];
    {
      std::vector<uint32_t> cur = roff_;
      for (uint32_t u = 0; u < n_; ++u)
        for (uint32_t e = off_[u]; e < off_[u + 1]; ++e) {
          uint32_t p = cur[tgt_[e]]++;
          rsrc_[p] = u;
          rwt_[p] = wt_[e];
        }
    }

    cell_.assign(l_, std::vector<uint32_t>(n_, 0));
    for (uint32_t l = 0; l < l_; ++l)
      for (uint32_t new_u = 0; new_u < n_; ++new_u) cell_[l][new_u] = raw_cells[l][inv_perm_[new_u]];

    cell_l0_start_.assign(cs_[0], n_);
    cell_l0_end_.assign(cs_[0], 0);
    for (uint32_t u = 0; u < n_; ++u) {
      uint32_t c = cell_[0][u];
      cell_l0_start_[c] = std::min(cell_l0_start_[c], u);
      cell_l0_end_[c] = std::max(cell_l0_end_[c], u + 1);
    }
    for (uint32_t c = 0; c < cs_[0]; ++c) {
      if (cell_l0_start_[c] > cell_l0_end_[c]) cell_l0_start_[c] = cell_l0_end_[c] = 0;
    }

    levels_.resize(l_);
    for (uint32_t l = 0; l < l_; ++l) {
      auto& lv = levels_[l];
      lv.C = cs_[l];
      lv.in_nodes.resize(lv.C);
      lv.out_nodes.resize(lv.C);
      lv.local_in_idx.assign(n_, -1);
      lv.local_out_idx.assign(n_, -1);

      for (uint32_t u = 0; u < n_; ++u) {
        uint32_t cu = cell_[l][u];
        bool is_out = false;
        for (uint32_t e = off_[u]; e < off_[u + 1]; ++e) {
          if (cell_[l][tgt_[e]] != cu) { is_out = true; break; }
        }
        if (is_out) {
          lv.local_out_idx[u] = static_cast<int32_t>(lv.out_nodes[cu].size());
          lv.out_nodes[cu].push_back(u);
        }
        bool is_in = false;
        for (uint32_t e = roff_[u]; e < roff_[u + 1]; ++e) {
          if (cell_[l][rsrc_[e]] != cu) { is_in = true; break; }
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
  }

  // Update dynamic node weights and recompute all overlay cliques
  void Customize(const std::vector<uint32_t>& w_node, int num_threads = 8) {
#pragma omp parallel for schedule(static) num_threads(num_threads)
    for (uint32_t new_u = 0; new_u < n_; ++new_u) {
      uint32_t old_u = inv_perm_[new_u];
      uint32_t w = w_node[old_u];
      for (uint32_t e = off_[new_u]; e < off_[new_u + 1]; ++e) wt_[e] = w;
    }
#pragma omp parallel for schedule(static) num_threads(num_threads)
    for (uint32_t new_v = 0; new_v < n_; ++new_v) {
      for (uint32_t e = roff_[new_v]; e < roff_[new_v + 1]; ++e) {
        uint32_t new_u = rsrc_[e];
        rwt_[e] = wt_[off_[new_u]];
      }
    }
    CustomizeLevel0(num_threads);
    for (uint32_t l = 1; l < l_; ++l) CustomizeLevelUpper(l, num_threads);
    BuildSparseCliques(num_threads);
  }

  uint32_t QueryDistance(QueryWorkspace& ws, uint32_t s_raw, uint32_t t_raw) const {
    uint32_t meet = UINT32_MAX;
    return QueryCore(ws, s_raw, t_raw, meet, false);
  }

  uint32_t QueryPath(QueryWorkspace& ws, uint32_t s_raw, uint32_t t_raw, std::vector<uint32_t>& out_path) const {
    out_path.clear();
    if (s_raw == t_raw) {
      out_path.push_back(s_raw);
      return 0;
    }
    uint32_t meet = UINT32_MAX;
    uint32_t best_dist = QueryCore(ws, s_raw, t_raw, meet, true);
    if (best_dist >= kInfDist || meet == UINT32_MAX) return kInfDist;

    uint32_t s = perm_[s_raw];
    uint32_t t = perm_[t_raw];

    std::vector<uint32_t> fwd_chain;
    for (uint32_t u = meet; u != UINT32_MAX; u = ws.parent_f[u]) {
      fwd_chain.push_back(u);
      if (u == s) break;
    }
    std::reverse(fwd_chain.begin(), fwd_chain.end());

    std::vector<uint32_t> bwd_chain;
    for (uint32_t u = ws.parent_b[meet]; u != UINT32_MAX; u = ws.parent_b[u]) {
      bwd_chain.push_back(u);
      if (u == t) break;
    }

    std::vector<uint32_t> coarse_path = std::move(fwd_chain);
    coarse_path.insert(coarse_path.end(), bwd_chain.begin(), bwd_chain.end());

    out_path.push_back(inv_perm_[coarse_path[0]]);
    for (size_t i = 0; i + 1 < coarse_path.size(); ++i) {
      uint32_t u = coarse_path[i];
      uint32_t v = coarse_path[i + 1];
      bool direct_edge = false;
      for (uint32_t e = off_[u]; e < off_[u + 1]; ++e) {
        if (tgt_[e] == v) { direct_edge = true; break; }
      }
      if (direct_edge) {
        out_path.push_back(inv_perm_[v]);
      } else {
        UnpackBaseSegment(u, v, out_path);
      }
    }
    return best_dist;
  }

 private:
  struct DinicFlow {
    struct Edge { uint32_t to, rev; int32_t cap; };
    uint32_t n;
    std::vector<std::vector<Edge>> adj;
    std::vector<int32_t> level;
    std::vector<uint32_t> ptr, q;
    explicit DinicFlow(uint32_t n_) : n(n_), adj(n_), level(n_), ptr(n_), q(n_) {}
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
        while (int32_t pushed = dfs(s, t, 1000000)) flow += pushed;
      }
      return flow;
    }
    std::vector<uint8_t> min_cut_side(uint32_t s) {
      std::vector<uint8_t> vis(n, 0);
      uint32_t qh = 0, qt = 0;
      vis[s] = 1;
      q[qt++] = s;
      while (qh < qt) {
        uint32_t u = q[qh++];
        for (const auto& e : adj[u]) {
          if (e.cap > 0 && !vis[e.to]) { vis[e.to] = 1; q[qt++] = e.to; }
        }
      }
      return vis;
    }
  };

  struct AlignedU32 {
    std::vector<uint32_t> raw;
    uint32_t* ptr = nullptr;
    void resize_inf(size_t n) {
      raw.assign(n + 8, kInfDist);
      uintptr_t addr = reinterpret_cast<uintptr_t>(raw.data());
      uintptr_t aligned = (addr + 31U) & ~uintptr_t(31U);
      ptr = reinterpret_cast<uint32_t*>(aligned);
    }
  };

  struct LevelData {
    uint32_t C = 0;
    std::vector<std::vector<uint32_t>> in_nodes, out_nodes;
    std::vector<uint32_t> in_stride, out_stride;
    std::vector<int32_t> local_in_idx, local_out_idx;
    std::vector<AlignedU32> fwd_clique, bwd_clique;
    struct CliqueEdge { uint32_t v, w; };
    std::vector<std::vector<uint32_t>> fwd_csr_off, bwd_csr_off;
    std::vector<std::vector<CliqueEdge>> fwd_csr_edges, bwd_csr_edges;
  };

  uint32_t n_ = 0, l_ = 0;
  std::vector<uint32_t> cs_;
  std::vector<uint32_t> perm_, inv_perm_;
  std::vector<uint32_t> off_, tgt_, wt_;
  std::vector<uint32_t> roff_, rsrc_, rwt_;
  std::vector<std::vector<uint32_t>> cell_;
  std::vector<uint32_t> cell_l0_start_, cell_l0_end_;
  std::vector<LevelData> levels_;

  static void RecursiveInertialFlow(
      const std::vector<uint32_t>& offsets, const std::vector<uint32_t>& targets,
      const std::vector<float>& cx, const std::vector<float>& cy,
      std::vector<uint32_t>& nodes, uint32_t l, uint32_t r,
      uint32_t c_start, uint32_t c_count,
      std::vector<uint32_t>& cell_out, std::vector<int32_t>& global_to_local) {
    if (c_count == 1) {
      for (uint32_t i = l; i < r; ++i) cell_out[nodes[i]] = c_start;
      return;
    }
    uint32_t n = r - l;
    if (n <= 4) {
      uint32_t left_c = c_count / 2;
      uint32_t mid = l + n / 2;
      RecursiveInertialFlow(offsets, targets, cx, cy, nodes, l, mid, c_start, left_c, cell_out, global_to_local);
      RecursiveInertialFlow(offsets, targets, cx, cy, nodes, mid, r, c_start + left_c, c_count - left_c, cell_out, global_to_local);
      return;
    }
    uint32_t left_c = c_count / 2;
    uint32_t right_c = c_count - left_c;
    for (uint32_t i = 0; i < n; ++i) global_to_local[nodes[l + i]] = static_cast<int32_t>(i);

    static constexpr double angles[4][2] = {
      {1.0, 0.0}, {0.70710678, 0.70710678}, {0.0, 1.0}, {-0.70710678, 0.70710678}
    };
    int32_t best_cut = std::numeric_limits<int32_t>::max();
    std::vector<uint8_t> best_side(n, 0);
    std::vector<uint32_t> order(n);
    std::iota(order.begin(), order.end(), 0);

    for (int a = 0; a < 4; ++a) {
      double ux = angles[a][0], uy = angles[a][1];
      std::sort(order.begin(), order.end(), [&](uint32_t i, uint32_t j) {
        uint32_t ui = nodes[l + i], uj = nodes[l + j];
        return (cx[ui] * ux + cy[ui] * uy) < (cx[uj] * ux + cy[uj] * uy);
      });
      uint32_t s_cnt = std::max(1U, static_cast<uint32_t>(n * 0.25));
      uint32_t t_cnt = std::max(1U, static_cast<uint32_t>(n * 0.25));
      if (s_cnt + t_cnt >= n) { s_cnt = n / 3; t_cnt = n / 3; }

      DinicFlow dinic(n + 2);
      uint32_t S = n, T = n + 1;
      for (uint32_t i = 0; i < s_cnt; ++i) dinic.add_undirected(S, order[i], 100000);
      for (uint32_t i = n - t_cnt; i < n; ++i) dinic.add_undirected(order[i], T, 100000);
      for (uint32_t i = 0; i < n; ++i) {
        uint32_t u = nodes[l + i];
        for (uint32_t e = offsets[u]; e < offsets[u + 1]; ++e) {
          int32_t j = global_to_local[targets[e]];
          if (j >= 0 && static_cast<uint32_t>(j) != i) dinic.add_undirected(i, static_cast<uint32_t>(j), 1);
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

    RecursiveInertialFlow(offsets, targets, cx, cy, nodes, l, mid, c_start, left_c, cell_out, global_to_local);
    RecursiveInertialFlow(offsets, targets, cx, cy, nodes, mid, r, c_start + left_c, right_c, cell_out, global_to_local);
  }

  static void RefinePartitionFM(
      uint32_t N, const std::vector<uint32_t>& off, const std::vector<uint32_t>& tgt,
      const std::vector<uint32_t>& roff, const std::vector<uint32_t>& rsrc,
      uint32_t K, std::vector<uint32_t>& cell, int passes) {
    std::vector<uint32_t> c_size(K, 0);
    for (uint32_t u = 0; u < N; ++u) c_size[cell[u]]++;
    const uint32_t max_sz = static_cast<uint32_t>((static_cast<double>(N) / K) * 1.25) + 8;
    const uint32_t min_sz = static_cast<uint32_t>((static_cast<double>(N) / K) * 0.65);

    for (int pass = 0; pass < passes; ++pass) {
      uint32_t moved = 0;
      for (uint32_t u = 0; u < N; ++u) {
        uint32_t cu = cell[u];
        if (c_size[cu] <= min_sz) continue;
        uint32_t same_cnt = 0, nbr_c[64], nbr_n = 0;
        for (uint32_t idx = off[u]; idx < off[u + 1]; ++idx) {
          uint32_t c = cell[tgt[idx]];
          if (c == cu) same_cnt++; else if (nbr_n < 64) nbr_c[nbr_n++] = c;
        }
        for (uint32_t r = roff[u]; r < roff[u + 1]; ++r) {
          uint32_t c = cell[rsrc[r]];
          if (c == cu) same_cnt++; else if (nbr_n < 64) nbr_c[nbr_n++] = c;
        }
        if (nbr_n == 0) continue;
        uint32_t best_c = cu, best_cnt = same_cnt;
        for (uint32_t i = 0; i < nbr_n; ++i) {
          uint32_t c = nbr_c[i];
          if (c_size[c] >= max_sz) continue;
          uint32_t cnt = 1;
          for (uint32_t j = i + 1; j < nbr_n; ++j) if (nbr_c[j] == c) cnt++;
          if (cnt > best_cnt) { best_cnt = cnt; best_c = c; }
        }
        if (best_c != cu) { cell[u] = best_c; c_size[cu]--; c_size[best_c]++; moved++; }
      }
      if (moved < 10) break;
    }
  }

  void CustomizeLevel0(int num_threads) {
    auto& lv0 = levels_[0];
#pragma omp parallel for schedule(dynamic, 1) num_threads(num_threads)
    for (uint32_t c = 0; c < lv0.C; ++c) {
      const uint32_t u_start = cell_l0_start_[c];
      const uint32_t u_end = cell_l0_end_[c];
      const uint32_t n_local = u_end - u_start;
      if (n_local == 0 || lv0.in_nodes[c].empty() || lv0.out_nodes[c].empty()) continue;

      std::vector<uint32_t> dist_buf(static_cast<size_t>(n_local) * 8U, kInfDist);
      std::vector<uint8_t> in_q(n_local, 0);
      std::vector<uint32_t> q;
      q.reserve(n_local * 2);

      const uint32_t n_in = static_cast<uint32_t>(lv0.in_nodes[c].size());
      const uint32_t n_out = static_cast<uint32_t>(lv0.out_nodes[c].size());
      const uint32_t out_stride = lv0.out_stride[c];

      for (uint32_t b = 0; b < n_in; b += 8) {
        std::fill(dist_buf.begin(), dist_buf.end(), kInfDist);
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
          for (uint32_t e = off_[u]; e < off_[u + 1]; ++e) {
            uint32_t v = tgt_[e];
            if (v < u_start || v >= u_end) continue;
            uint32_t v_loc = v - u_start;
            const __m256i wv = _mm256_set1_epi32(static_cast<int>(wt_[e]));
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
          for (uint32_t k = 0; k < batch_sz; ++k) lv0.fwd_clique[c].ptr[(b + k) * out_stride + j] = dist_buf[v_loc * 8 + k];
        }
      }
      const uint32_t in_stride = lv0.in_stride[c];
      for (uint32_t i = 0; i < n_in; ++i)
        for (uint32_t j = 0; j < n_out; ++j)
          lv0.bwd_clique[c].ptr[j * in_stride + i] = lv0.fwd_clique[c].ptr[i * out_stride + j];
    }
  }

  void CustomizeLevelUpper(uint32_t l, int num_threads) {
    auto& lv = levels_[l];
    const auto& lv_prev = levels_[l - 1];
#pragma omp parallel for schedule(dynamic, 1) num_threads(num_threads)
    for (uint32_t c = 0; c < lv.C; ++c) {
      const uint32_t n_in = static_cast<uint32_t>(lv.in_nodes[c].size());
      const uint32_t n_out = static_cast<uint32_t>(lv.out_nodes[c].size());
      if (n_in == 0 || n_out == 0) continue;

      uint32_t ratio = lv_prev.C / lv.C;
      uint32_t child_start = c * ratio, child_end = child_start + ratio;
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

      std::vector<uint32_t> dist_buf(static_cast<size_t>(n_loc) * 8U, kInfDist);
      std::vector<uint8_t> in_q(n_loc, 0);
      std::vector<uint32_t> q;
      q.reserve(n_loc * 2);
      const uint32_t out_stride = lv.out_stride[c];

      for (uint32_t b = 0; b < n_in; b += 8) {
        std::fill(dist_buf.begin(), dist_buf.end(), kInfDist);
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
            uint32_t cc = cell_[l - 1][u];
            const uint32_t* row = &lv_prev.fwd_clique[cc].ptr[static_cast<size_t>(li) * lv_prev.out_stride[cc]];
            const auto& cc_out = lv_prev.out_nodes[cc];
            for (size_t j = 0; j < cc_out.size(); ++j) {
              uint32_t w = row[j];
              if (w >= kInfDist) continue;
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
            for (uint32_t e = off_[u]; e < off_[u + 1]; ++e) {
              uint32_t v = tgt_[e];
              if (cell_[l][v] != c || cell_[l - 1][v] == cell_[l - 1][u]) continue;
              uint32_t v_loc = get_loc(v);
              const __m256i wv = _mm256_set1_epi32(static_cast<int>(wt_[e]));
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
          for (uint32_t k = 0; k < batch_sz; ++k) lv.fwd_clique[c].ptr[(b + k) * out_stride + j] = dist_buf[v_loc * 8 + k];
        }
      }
      const uint32_t in_stride = lv.in_stride[c];
      for (uint32_t i = 0; i < n_in; ++i)
        for (uint32_t j = 0; j < n_out; ++j)
          lv.bwd_clique[c].ptr[j * in_stride + i] = lv.fwd_clique[c].ptr[i * out_stride + j];
    }
  }

  void BuildSparseCliques(int num_threads) {
    for (uint32_t l = 0; l < l_; ++l) {
      auto& lv = levels_[l];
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
            if (row[j] < kInfDist) lv.fwd_csr_edges[c].push_back({lv.out_nodes[c][j], row[j]});
          }
          lv.fwd_csr_off[c][i + 1] = static_cast<uint32_t>(lv.fwd_csr_edges[c].size());
        }

        lv.bwd_csr_off[c].assign(n_out + 1, 0);
        lv.bwd_csr_edges[c].clear();
        for (uint32_t j = 0; j < n_out; ++j) {
          const uint32_t* row = &lv.bwd_clique[c].ptr[static_cast<size_t>(j) * in_stride];
          for (uint32_t i = 0; i < n_in; ++i) {
            if (row[i] < kInfDist) lv.bwd_csr_edges[c].push_back({lv.in_nodes[c][i], row[i]});
          }
          lv.bwd_csr_off[c][j + 1] = static_cast<uint32_t>(lv.bwd_csr_edges[c].size());
        }
      }
    }
  }

  uint32_t QueryCore(QueryWorkspace& ws, uint32_t s_raw, uint32_t t_raw, uint32_t& meet_node, bool track_parent) const {
    if (s_raw == t_raw) { meet_node = perm_[s_raw]; return 0; }
    uint32_t s = perm_[s_raw];
    uint32_t t = perm_[t_raw];

    ws.cur_stamp++;
    const uint32_t st = ws.cur_stamp;
    ws.pq_f.clear();
    ws.pq_b.clear();

    ws.stamp_f[s] = st; ws.dist_f[s] = 0; if (track_parent) ws.parent_f[s] = UINT32_MAX;
    ws.pq_f.push(0, s);
    ws.stamp_b[t] = st; ws.dist_b[t] = 0; if (track_parent) ws.parent_b[t] = UINT32_MAX;
    ws.pq_b.push(0, t);

    uint32_t best_dist = kInfDist;
    meet_node = UINT32_MAX;

    if (ws.cell0_to_ql.size() < cs_[0]) ws.cell0_to_ql.resize(cs_[0]);
    for (uint32_t c0 = 0; c0 < cs_[0]; ++c0) {
      int8_t best_l = -1;
      uint32_t cs = cell_[0][s], ct = cell_[0][t], c0_cur = c0;
      for (uint32_t l = 0; l < l_; ++l) {
        if (l > 0) { uint32_t r = cs_[l - 1] / cs_[l]; c0_cur /= r; cs /= r; ct /= r; }
        if (c0_cur != cs && c0_cur != ct) best_l = static_cast<int8_t>(l);
      }
      ws.cell0_to_ql[c0] = best_l;
    }

    auto relax_f = [&](uint32_t u, uint32_t v, uint32_t nd) {
      if (ws.stamp_f[v] != st || nd < ws.dist_f[v]) {
        ws.stamp_f[v] = st; ws.dist_f[v] = nd;
        if (track_parent) ws.parent_f[v] = u;
        ws.pq_f.push(nd, v);
        if (ws.stamp_b[v] == st && nd + ws.dist_b[v] < best_dist) {
          best_dist = nd + ws.dist_b[v]; meet_node = v;
        }
      }
    };
    auto relax_b = [&](uint32_t u, uint32_t v, uint32_t nd) {
      if (ws.stamp_b[v] != st || nd < ws.dist_b[v]) {
        ws.stamp_b[v] = st; ws.dist_b[v] = nd;
        if (track_parent) ws.parent_b[v] = u;
        ws.pq_b.push(nd, v);
        if (ws.stamp_f[v] == st && ws.dist_f[v] + nd < best_dist) {
          best_dist = ws.dist_f[v] + nd; meet_node = v;
        }
      }
    };

    while (!ws.pq_f.empty() && !ws.pq_b.empty()) {
      uint32_t top_f = ws.pq_f.top().dist, top_b = ws.pq_b.top().dist;
      if (top_f + top_b >= best_dist) break;

      if (top_f <= top_b) {
        auto [du, u] = ws.pq_f.top(); ws.pq_f.pop();
        if (du > ws.dist_f[u]) continue;
        int ql = ws.cell0_to_ql[cell_[0][u]];
        if (ql >= 0) {
          const auto& lv = levels_[ql];
          int32_t li = lv.local_in_idx[u];
          if (li >= 0) {
            uint32_t cu = cell_[ql][u];
            const auto* edges = lv.fwd_csr_edges[cu].data();
            for (uint32_t e = lv.fwd_csr_off[cu][li], e1 = lv.fwd_csr_off[cu][li + 1]; e < e1; ++e)
              relax_f(u, edges[e].v, du + edges[e].w);
          }
          if (lv.local_out_idx[u] >= 0) {
            for (uint32_t e = off_[u]; e < off_[u + 1]; ++e) {
              uint32_t v = tgt_[e];
              if (cell_[ql][v] != cell_[ql][u]) relax_f(u, v, du + wt_[e]);
            }
          }
        } else {
          for (uint32_t e = off_[u]; e < off_[u + 1]; ++e) relax_f(u, tgt_[e], du + wt_[e]);
        }
      } else {
        auto [du, u] = ws.pq_b.top(); ws.pq_b.pop();
        if (du > ws.dist_b[u]) continue;
        int ql = ws.cell0_to_ql[cell_[0][u]];
        if (ql >= 0) {
          const auto& lv = levels_[ql];
          int32_t lo = lv.local_out_idx[u];
          if (lo >= 0) {
            uint32_t cu = cell_[ql][u];
            const auto* edges = lv.bwd_csr_edges[cu].data();
            for (uint32_t e = lv.bwd_csr_off[cu][lo], e1 = lv.bwd_csr_off[cu][lo + 1]; e < e1; ++e)
              relax_b(u, edges[e].v, du + edges[e].w);
          }
          if (lv.local_in_idx[u] >= 0) {
            for (uint32_t e = roff_[u]; e < roff_[u + 1]; ++e) {
              uint32_t v = rsrc_[e];
              if (cell_[ql][v] != cell_[ql][u]) relax_b(u, v, du + rwt_[e]);
            }
          }
        } else {
          for (uint32_t e = roff_[u]; e < roff_[u + 1]; ++e) relax_b(u, rsrc_[e], du + rwt_[e]);
        }
      }
    }
    return best_dist;
  }

  // Unpack a shortcut (u -> v) on the base graph inside their common top-most cell
  void UnpackBaseSegment(uint32_t u, uint32_t v, std::vector<uint32_t>& out_path) const {
    Fast4Heap pq;
    std::vector<uint32_t> dist(n_, kInfDist);
    std::vector<uint32_t> par(n_, UINT32_MAX);
    dist[u] = 0;
    pq.push(0, u);
    while (!pq.empty()) {
      auto [du, x] = pq.top(); pq.pop();
      if (x == v) break;
      if (du > dist[x]) continue;
      for (uint32_t e = off_[x]; e < off_[x + 1]; ++e) {
        uint32_t y = tgt_[e];
        uint32_t nd = du + wt_[e];
        if (nd < dist[y]) {
          dist[y] = nd;
          par[y] = x;
          pq.push(nd, y);
        }
      }
    }
    std::vector<uint32_t> seg;
    for (uint32_t x = v; x != u && x != UINT32_MAX; x = par[x]) seg.push_back(x);
    std::reverse(seg.begin(), seg.end());
    for (uint32_t x : seg) out_path.push_back(inv_perm_[x]);
  }
};

}  // namespace traffic::router
