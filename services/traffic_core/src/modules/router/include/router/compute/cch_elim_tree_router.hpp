#pragma once

#include <omp.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <vector>

namespace traffic::router {

class CchElimTreeRouter {
 public:
  static constexpr uint32_t kInfDist = 0x3FFFFFFFU;
  static constexpr uint32_t kNoMid = 0xFFFFFFFFU;

  struct QueryWorkspace {
    std::vector<uint32_t> dist_f, dist_b, dist_f2;
    std::vector<uint32_t> stamp_f, stamp_b;
    std::vector<uint32_t> parent_f, parent_b;
    std::vector<uint32_t> fwd_chain, bwd_chain;
    uint32_t cur_stamp = 0;
    uint32_t cur_stamp_b = 0;

    void Init(uint32_t n) {
      dist_f.assign(n, kInfDist);
      dist_b.assign(n, kInfDist);
      dist_f2.assign(n, kInfDist);
      stamp_f.assign(n, 0);
      stamp_b.assign(n, 0);
      parent_f.assign(n, UINT32_MAX);
      parent_b.assign(n, UINT32_MAX);
      fwd_chain.reserve(256);
      bwd_chain.reserve(256);
      cur_stamp = 0;
      cur_stamp_b = 0;
    }
  };

  void Build(uint32_t n_seg,
             const std::vector<uint32_t>& offsets,
             const std::vector<uint32_t>& targets,
             const std::vector<float>& cx,
             const std::vector<float>& cy) {
    n_ = n_seg;
    std::vector<uint32_t> roff(n_ + 1, 0), rsrc(targets.size());
    for (uint32_t u = 0; u < n_; ++u)
      for (uint32_t e = offsets[u]; e < offsets[u + 1]; ++e) roff[targets[e] + 1]++;
    for (uint32_t v = 0; v < n_; ++v) roff[v + 1] += roff[v];
    {
      std::vector<uint32_t> cur = roff;
      for (uint32_t u = 0; u < n_; ++u)
        for (uint32_t e = offsets[u]; e < offsets[u + 1]; ++e) rsrc[cur[targets[e]]++] = u;
    }

    std::vector<uint32_t> nodes(n_);
    std::iota(nodes.begin(), nodes.end(), 0);
    std::vector<int32_t> global_to_local(n_, -1);
    inv_rank_.resize(n_);
    uint32_t out_pos = 0;
    ComputeNestedDissectionOrder(offsets, targets, roff, rsrc, cx, cy, nodes, 0, n_, global_to_local, inv_rank_, out_pos);

    rank_.resize(n_);
    for (uint32_t r = 0; r < n_; ++r) rank_[inv_rank_[r]] = r;

    std::vector<std::vector<uint32_t>> up_adj(n_);
    for (uint32_t old_u = 0; old_u < n_; ++old_u) {
      uint32_t u = rank_[old_u];
      for (uint32_t e = offsets[old_u]; e < offsets[old_u + 1]; ++e) {
        uint32_t v = rank_[targets[e]];
        if (u < v) up_adj[u].push_back(v);
        else if (v < u) up_adj[v].push_back(u);
      }
    }

    elim_parent_.assign(n_, UINT32_MAX);
    for (uint32_t u = 0; u < n_; ++u) {
      auto& adj = up_adj[u];
      std::sort(adj.begin(), adj.end());
      adj.erase(std::unique(adj.begin(), adj.end()), adj.end());
      if (!adj.empty()) {
        uint32_t p = adj[0];
        elim_parent_[u] = p;
        if (adj.size() > 1) up_adj[p].insert(up_adj[p].end(), adj.begin() + 1, adj.end());
      }
    }

    up_off_.assign(n_ + 1, 0);
    for (uint32_t u = 0; u < n_; ++u) up_off_[u + 1] = up_off_[u] + static_cast<uint32_t>(up_adj[u].size());
    up_tgt_.resize(up_off_[n_]);
    for (uint32_t u = 0; u < n_; ++u) {
      std::copy(up_adj[u].begin(), up_adj[u].end(), up_tgt_.begin() + up_off_[u]);
    }
    up_packed_.assign(up_off_[n_], Pack(kInfDist, kNoMid));
    down_packed_.assign(up_off_[n_], Pack(kInfDist, kNoMid));

    std::vector<uint32_t> lvl(n_, 0);
    max_level_ = 0;
    for (uint32_t u = 0; u < n_; ++u) {
      uint32_t p = elim_parent_[u];
      if (p != UINT32_MAX) lvl[p] = std::max(lvl[p], lvl[u] + 1);
      max_level_ = std::max(max_level_, lvl[u]);
    }
    level_nodes_off_.assign(max_level_ + 2, 0);
    for (uint32_t u = 0; u < n_; ++u) level_nodes_off_[lvl[u] + 1]++;
    for (uint32_t l = 0; l <= max_level_; ++l) level_nodes_off_[l + 1] += level_nodes_off_[l];
    level_nodes_.resize(n_);
    std::vector<uint32_t> cur = level_nodes_off_;
    for (uint32_t u = 0; u < n_; ++u) level_nodes_[cur[lvl[u]]++] = u;
  }

  // Thread-safe atomic customization with 64-bit CAS (weight + witness packed)
  void Customize(const std::vector<uint32_t>& offsets,
                 const std::vector<uint32_t>& targets,
                 const std::vector<uint32_t>& w_node,
                 int num_threads = 8) {
    const uint64_t inf_pack = Pack(kInfDist, kNoMid);
    const bool edge_weights = (w_node.size() == targets.size());
    if (orig_edge_map_.size() != targets.size()) {
      orig_edge_map_.assign(targets.size(), UINT32_MAX);
      for (uint32_t old_u = 0; old_u < n_; ++old_u) {
        uint32_t u = rank_[old_u];
        for (uint32_t e = offsets[old_u]; e < offsets[old_u + 1]; ++e) {
          uint32_t v = rank_[targets[e]];
          if (u < v) {
            orig_edge_map_[e] = (FindEdge(u, v) << 1);
          } else if (v < u) {
            orig_edge_map_[e] = (FindEdge(v, u) << 1) | 1u;
          }
        }
      }
      prev_w_node_.clear();
      BuildLowerTriangles();
    }

    bool any_changed = false;
    bool any_increased = false;
    if (prev_w_node_.size() == w_node.size()) {
      if (dirty_node_.size() != n_) dirty_node_.assign(n_, 0);
      else std::fill(dirty_node_.begin(), dirty_node_.end(), 0);
      for (uint32_t old_u = 0; old_u < n_; ++old_u) {
        if (edge_weights) {
          for (uint32_t e = offsets[old_u]; e < offsets[old_u + 1]; ++e) {
            if (w_node[e] != prev_w_node_[e]) {
              any_changed = true;
              if (w_node[e] > prev_w_node_[e]) any_increased = true;
              uint32_t ru = rank_[old_u];
              uint32_t rv = rank_[targets[e]];
              uint32_t u = (ru < rv) ? ru : rv;
              while (u != UINT32_MAX && !dirty_node_[u]) {
                dirty_node_[u] = 1;
                u = elim_parent_[u];
              }
            }
          }
        } else {
          if (w_node[old_u] != prev_w_node_[old_u]) {
            any_changed = true;
            if (w_node[old_u] > prev_w_node_[old_u]) any_increased = true;
            uint32_t u = rank_[old_u];
            while (u != UINT32_MAX && !dirty_node_[u]) {
              dirty_node_[u] = 1;
              u = elim_parent_[u];
            }
          }
        }
      }
      if (!any_changed) return;
    } else {
      any_changed = true;
      any_increased = true;
    }
    prev_w_node_ = w_node;

    const bool full_rebuild = !prev_valid_;
    prev_valid_ = true;
    const bool incremental_dec = !full_rebuild && !any_increased;
    const bool incremental_inc = !full_rebuild && any_increased;

    if (full_rebuild) {
      std::fill(up_packed_.begin(), up_packed_.end(), inf_pack);
      std::fill(down_packed_.begin(), down_packed_.end(), inf_pack);
    } else if (incremental_inc) {
      for (uint32_t u = 0; u < n_; ++u) {
        if (!dirty_node_[u]) continue;
        std::fill(up_packed_.begin() + up_off_[u], up_packed_.begin() + up_off_[u + 1], inf_pack);
        std::fill(down_packed_.begin() + up_off_[u], down_packed_.begin() + up_off_[u + 1], inf_pack);
      }
    }

    for (uint32_t old_u = 0; old_u < n_; ++old_u) {
      const uint32_t ru = rank_[old_u];
      if (incremental_dec && !dirty_node_[ru]) continue;
      for (uint32_t e = offsets[old_u]; e < offsets[old_u + 1]; ++e) {
        uint32_t m = orig_edge_map_[e];
        if (m == UINT32_MAX) continue;
        if (incremental_inc) {
          const uint32_t rv = rank_[targets[e]];
          const uint32_t min_uv = (ru < rv) ? ru : rv;
          if (!dirty_node_[min_uv]) continue;
        }
        uint32_t w = edge_weights ? w_node[e] : w_node[old_u];
        uint64_t p_val = Pack(w, kNoMid);
        uint32_t pos = m >> 1;
        if ((m & 1u) == 0u) {
          if (p_val < up_packed_[pos]) up_packed_[pos] = p_val;
        } else {
          if (p_val < down_packed_[pos]) down_packed_[pos] = p_val;
        }
      }
    }

    const int eff_threads = std::min(num_threads, 4);
    if (incremental_inc) {
      for (uint32_t l = 0; l <= max_level_; ++l) {
        uint32_t l0 = level_nodes_off_[l];
        uint32_t l1 = level_nodes_off_[l + 1];
#pragma omp parallel for schedule(dynamic, 8) num_threads(num_threads) if ((l1 - l0) > 256 && num_threads > 1)
        for (uint32_t idx = l0; idx < l1; ++idx) {
          uint32_t v = level_nodes_[idx];
          if (!dirty_node_[v]) continue;
          uint32_t ve0 = up_off_[v], ve1 = up_off_[v + 1];
          for (uint32_t k = ve0; k < ve1; ++k) {
            uint64_t best_up = up_packed_[k];
            uint64_t best_down = down_packed_[k];
            uint32_t t0 = lt_off_[k], t1 = lt_off_[k + 1];
            for (uint32_t t = t0; t < t1; ++t) {
              if (t + 4 < t1) __builtin_prefetch(&lt_data_[t + 4], 0, 1);
              const auto& tri = lt_data_[t];
              uint32_t u_to_v = UnpackDist(up_packed_[tri.i]);
              uint32_t v_to_u = UnpackDist(down_packed_[tri.i]);
              uint32_t u_to_w = UnpackDist(up_packed_[tri.j]);
              uint32_t w_to_u = UnpackDist(down_packed_[tri.j]);
              if (v_to_u < kInfDist && u_to_w < kInfDist) {
                uint64_t cand = Pack(v_to_u + u_to_w, tri.u);
                if (cand < best_up) best_up = cand;
              }
              if (u_to_v < kInfDist && w_to_u < kInfDist) {
                uint64_t cand = Pack(u_to_v + w_to_u, tri.u);
                if (cand < best_down) best_down = cand;
              }
            }
            up_packed_[k] = best_up;
            down_packed_[k] = best_down;
          }
        }
      }
    } else {
    for (uint32_t l = 0; l <= max_level_; ++l) {
      uint32_t l0 = level_nodes_off_[l];
      uint32_t l1 = level_nodes_off_[l + 1];
#pragma omp parallel for schedule(dynamic, 16) num_threads(eff_threads) if ((l1 - l0) > 512 && eff_threads > 1)
      for (uint32_t idx = l0; idx < l1; ++idx) {
        uint32_t u = level_nodes_[idx];
        if (incremental_dec && !dirty_node_[u]) continue;
        uint32_t e0 = up_off_[u], e1 = up_off_[u + 1];
        for (uint32_t i = e0; i < e1; ++i) {
          uint32_t v = up_tgt_[i];
          uint32_t u_to_v = UnpackDist(up_packed_[i]);
          uint32_t v_to_u = UnpackDist(down_packed_[i]);
          if (u_to_v >= kInfDist && v_to_u >= kInfDist) continue;

          uint32_t ve0 = up_off_[v], ve1 = up_off_[v + 1];
          uint32_t k = ve0;
          for (uint32_t j = i + 1; j < e1; ++j) {
            uint32_t w = up_tgt_[j];
            while (k < ve1 && up_tgt_[k] < w) ++k;
            if (k < ve1 && up_tgt_[k] == w) {
              uint32_t u_to_w = UnpackDist(up_packed_[j]);
              if (v_to_u < kInfDist && u_to_w < kInfDist) {
                AtomicFetchMinU64(&up_packed_[k], Pack(v_to_u + u_to_w, u));
              }
              uint32_t w_to_u = UnpackDist(down_packed_[j]);
              if (u_to_v < kInfDist && w_to_u < kInfDist) {
                AtomicFetchMinU64(&down_packed_[k], Pack(u_to_v + w_to_u, u));
              }
            }
          }
        }
      }
    }
    }

    if (up_edges_.size() != up_packed_.size()) {
      up_edges_.resize(up_packed_.size());
      down_edges_.resize(down_packed_.size());
    }
    const size_t n_up_p = up_packed_.size();
#pragma omp parallel for schedule(static) num_threads(num_threads) if (num_threads > 1 && n_up_p > 8192)
    for (size_t idx = 0; idx < n_up_p; ++idx) {
      const uint32_t t_v = up_tgt_[idx];
      up_edges_[idx] = {t_v, UnpackDist(up_packed_[idx])};
      down_edges_[idx] = {t_v, UnpackDist(down_packed_[idx])};
    }

    static const bool self_check = []() {
      const char* e = std::getenv("TRAFFIC_CCH_SELF_CHECK");
      return e && std::string(e) == "1";
    }();
    if (self_check && !full_rebuild) {
      static int call_idx = 0;
      ++call_idx;
      if (call_idx <= 3 || (call_idx >= 360 && call_idx <= 480 && (call_idx % 20 == 0))) {
        std::vector<uint64_t> ref_up(up_packed_.size(), inf_pack);
        std::vector<uint64_t> ref_down(down_packed_.size(), inf_pack);
        for (uint32_t old_u = 0; old_u < n_; ++old_u) {
          for (uint32_t e = offsets[old_u]; e < offsets[old_u + 1]; ++e) {
            uint32_t m = orig_edge_map_[e];
            if (m == UINT32_MAX) continue;
            uint32_t w = edge_weights ? w_node[e] : w_node[old_u];
            uint64_t p_val = Pack(w, kNoMid);
            uint32_t pos = m >> 1;
            if ((m & 1u) == 0u) { if (p_val < ref_up[pos]) ref_up[pos] = p_val; }
            else { if (p_val < ref_down[pos]) ref_down[pos] = p_val; }
          }
        }
        for (uint32_t l = 0; l <= max_level_; ++l) {
          for (uint32_t idx = level_nodes_off_[l]; idx < level_nodes_off_[l + 1]; ++idx) {
            uint32_t u = level_nodes_[idx];
            uint32_t e0 = up_off_[u], e1 = up_off_[u + 1];
            for (uint32_t i = e0; i < e1; ++i) {
              uint32_t v = up_tgt_[i];
              uint32_t u_to_v = UnpackDist(ref_up[i]), v_to_u = UnpackDist(ref_down[i]);
              if (u_to_v >= kInfDist && v_to_u >= kInfDist) continue;
              uint32_t ve0 = up_off_[v], ve1 = up_off_[v + 1], k = ve0;
              for (uint32_t j = i + 1; j < e1; ++j) {
                uint32_t w = up_tgt_[j];
                while (k < ve1 && up_tgt_[k] < w) ++k;
                if (k < ve1 && up_tgt_[k] == w) {
                  uint32_t u_to_w = UnpackDist(ref_up[j]);
                  if (v_to_u < kInfDist && u_to_w < kInfDist) {
                    uint64_t p = Pack(v_to_u + u_to_w, u);
                    if (p < ref_up[k]) ref_up[k] = p;
                  }
                  uint32_t w_to_u = UnpackDist(ref_down[j]);
                  if (u_to_v < kInfDist && w_to_u < kInfDist) {
                    uint64_t p = Pack(u_to_v + w_to_u, u);
                    if (p < ref_down[k]) ref_down[k] = p;
                  }
                }
              }
            }
          }
        }
        uint64_t diff_cnt = 0;
        for (size_t idx = 0; idx < up_packed_.size(); ++idx) {
          if (UnpackDist(up_packed_[idx]) != UnpackDist(ref_up[idx])) ++diff_cnt;
          if (UnpackDist(down_packed_[idx]) != UnpackDist(ref_down[idx])) ++diff_cnt;
        }
        if (diff_cnt > 0) {
          std::cerr << "[CCH_SELF_CHECK] FAIL call=" << call_idx << " inc=" << incremental_inc
                    << " diff_cnt=" << diff_cnt << "\n";
        } else {
          std::cerr << "[CCH_SELF_CHECK] PASS call=" << call_idx << " inc=" << incremental_inc
                    << " max_diff=0\n";
        }
      }
    }
  }

  uint32_t QueryDistance(QueryWorkspace& ws, uint32_t s_raw, uint32_t t_raw) const {
    uint32_t meet = UINT32_MAX;
    return QueryCore(ws, s_raw, t_raw, meet, false);
  }

  void PrepareBackward(QueryWorkspace& ws, uint32_t t_raw) const {
    const uint32_t t = rank_[t_raw];
    const uint32_t stb = ++ws.cur_stamp_b;
    const uint32_t* __restrict ep = elim_parent_.data();
    const uint32_t* __restrict uo = up_off_.data();
    const CchEdge* __restrict de = down_edges_.data();
    uint32_t* __restrict sb = ws.stamp_b.data();
    uint32_t* __restrict db = ws.dist_b.data();
    ws.bwd_chain.clear();
    for (uint32_t u = t; u != UINT32_MAX; u = ep[u]) {
      ws.bwd_chain.push_back(u);
      sb[u] = stb;
      db[u] = kInfDist;
    }
    db[t] = 0;
    const size_t n_ch = ws.bwd_chain.size();
    const uint32_t* __restrict ch = ws.bwd_chain.data();
    for (size_t i = 0; i < n_ch; ++i) {
      const uint32_t u = ch[i];
      if (i + 2 < n_ch) __builtin_prefetch(&de[uo[ch[i + 2]]], 0, 1);
      const uint32_t du = db[u];
      if (du >= kInfDist) continue;
      const uint32_t eb = uo[u];
      const uint32_t ee = uo[u + 1];
      for (uint32_t e = eb; e < ee; ++e) {
        const CchEdge edge = de[e];
        const uint32_t nd = du + edge.dist;
        if (nd < db[edge.tgt]) db[edge.tgt] = nd;
      }
    }
  }

  uint32_t QueryFromPreparedBackward(QueryWorkspace& ws, uint32_t s_raw,
                                     uint32_t limit_cs = kInfDist) const {
    const uint32_t s = rank_[s_raw];
    const uint32_t stb = ws.cur_stamp_b;
    const uint32_t* __restrict ep = elim_parent_.data();
    const uint32_t* __restrict uo = up_off_.data();
    const CchEdge* __restrict ue = up_edges_.data();
    const uint32_t* __restrict sb = ws.stamp_b.data();
    const uint32_t* __restrict db = ws.dist_b.data();
    uint32_t* __restrict df = ws.dist_f.data();
    df[s] = 0;
    uint32_t best_dist = limit_cs;
    for (uint32_t u = s; u != UINT32_MAX; u = ep[u]) {
      const uint32_t p = ep[u];
      if (p != UINT32_MAX) __builtin_prefetch(&ue[uo[p]], 0, 1);
      const uint32_t du = df[u];
      df[u] = kInfDist;
      if (du >= best_dist) continue;
      if (sb[u] == stb) {
        const uint32_t cand = du + db[u];
        if (cand < best_dist) best_dist = cand;
      }
      const uint32_t eb = uo[u];
      const uint32_t ee = uo[u + 1];
      for (uint32_t e = eb; e < ee; ++e) {
        const CchEdge edge = ue[e];
        const uint32_t nd = du + edge.dist;
        if (nd < df[edge.tgt]) df[edge.tgt] = nd;
      }
    }
    return best_dist;
  }

  void QueryFromPreparedBackward2(QueryWorkspace& ws, uint32_t s0_raw, uint32_t s1_raw,
                                  uint32_t& out_d0, uint32_t& out_d1) const {
    uint32_t u0 = rank_[s0_raw];
    uint32_t u1 = rank_[s1_raw];
    const uint32_t stb = ws.cur_stamp_b;
    const uint32_t* __restrict ep = elim_parent_.data();
    const uint32_t* __restrict uo = up_off_.data();
    const CchEdge* __restrict ue = up_edges_.data();
    const uint32_t* __restrict sb = ws.stamp_b.data();
    const uint32_t* __restrict db = ws.dist_b.data();
    uint32_t* __restrict df0 = ws.dist_f.data();
    uint32_t* __restrict df1 = ws.dist_f2.data();
    df0[u0] = 0;
    df1[u1] = 0;
    uint32_t b0 = kInfDist;
    uint32_t b1 = kInfDist;
    while (u0 != u1) {
      if (u0 < u1) {
        const uint32_t du = df0[u0];
        df0[u0] = kInfDist;
        if (du < b0) {
          if (sb[u0] == stb) {
            const uint32_t cand = du + db[u0];
            if (cand < b0) b0 = cand;
          }
          const uint32_t eb = uo[u0], ee = uo[u0 + 1];
          for (uint32_t e = eb; e < ee; ++e) {
            const CchEdge edge = ue[e];
            const uint32_t nd = du + edge.dist;
            if (nd < df0[edge.tgt]) df0[edge.tgt] = nd;
          }
        }
        u0 = ep[u0];
      } else {
        const uint32_t du = df1[u1];
        df1[u1] = kInfDist;
        if (du < b1) {
          if (sb[u1] == stb) {
            const uint32_t cand = du + db[u1];
            if (cand < b1) b1 = cand;
          }
          const uint32_t eb = uo[u1], ee = uo[u1 + 1];
          for (uint32_t e = eb; e < ee; ++e) {
            const CchEdge edge = ue[e];
            const uint32_t nd = du + edge.dist;
            if (nd < df1[edge.tgt]) df1[edge.tgt] = nd;
          }
        }
        u1 = ep[u1];
      }
    }
    for (uint32_t u = u0; u != UINT32_MAX; u = ep[u]) {
      const uint32_t p = ep[u];
      if (p != UINT32_MAX) __builtin_prefetch(&ue[uo[p]], 0, 1);
      const uint32_t d0 = df0[u];
      const uint32_t d1 = df1[u];
      df0[u] = kInfDist;
      df1[u] = kInfDist;
      const bool a0 = (d0 < b0);
      const bool a1 = (d1 < b1);
      if (!a0 && !a1) continue;
      if (sb[u] == stb) {
        const uint32_t dbu = db[u];
        if (a0) {
          const uint32_t c0 = d0 + dbu;
          if (c0 < b0) b0 = c0;
        }
        if (a1) {
          const uint32_t c1 = d1 + dbu;
          if (c1 < b1) b1 = c1;
        }
      }
      const uint32_t eb = uo[u], ee = uo[u + 1];
      if (a0 && a1) {
        for (uint32_t e = eb; e < ee; ++e) {
          const CchEdge edge = ue[e];
          const uint32_t n0 = d0 + edge.dist;
          const uint32_t n1 = d1 + edge.dist;
          if (n0 < df0[edge.tgt]) df0[edge.tgt] = n0;
          if (n1 < df1[edge.tgt]) df1[edge.tgt] = n1;
        }
      } else if (a0) {
        for (uint32_t e = eb; e < ee; ++e) {
          const CchEdge edge = ue[e];
          const uint32_t n0 = d0 + edge.dist;
          if (n0 < df0[edge.tgt]) df0[edge.tgt] = n0;
        }
      } else {
        for (uint32_t e = eb; e < ee; ++e) {
          const CchEdge edge = ue[e];
          const uint32_t n1 = d1 + edge.dist;
          if (n1 < df1[edge.tgt]) df1[edge.tgt] = n1;
        }
      }
    }
    out_d0 = b0;
    out_d1 = b1;
  }

  // Lazy unpacking: returns next hop segment ID in original numbering, or UINT32_MAX if unreachable
  uint32_t QueryNextHop(QueryWorkspace& ws, uint32_t s_raw, uint32_t t_raw, uint32_t* out_dist = nullptr) const {
    if (s_raw == t_raw) {
      if (out_dist) *out_dist = 0;
      return s_raw;
    }
    uint32_t meet = UINT32_MAX;
    uint32_t best_dist = QueryCore(ws, s_raw, t_raw, meet, true);
    if (out_dist) *out_dist = best_dist;
    if (best_dist >= kInfDist || meet == UINT32_MAX) return UINT32_MAX;

    uint32_t s = rank_[s_raw];
    if (meet != s) {
      uint32_t cur = meet;
      while (ws.parent_f[cur] != s && ws.parent_f[cur] != UINT32_MAX) cur = ws.parent_f[cur];
      return inv_rank_[UnpackFirstHopUp(s, cur)];
    } else {
      uint32_t cur = ws.parent_b[meet];
      return inv_rank_[UnpackFirstHopDown(cur, s)];
    }
  }

  // Full path unpacking: returns distance and fills out_path in original numbering
  uint32_t QueryPath(QueryWorkspace& ws, uint32_t s_raw, uint32_t t_raw, std::vector<uint32_t>& out_path) const {
    out_path.clear();
    if (s_raw == t_raw) {
      out_path.push_back(s_raw);
      return 0;
    }
    uint32_t meet = UINT32_MAX;
    uint32_t best_dist = QueryCore(ws, s_raw, t_raw, meet, true);
    if (best_dist >= kInfDist || meet == UINT32_MAX) return kInfDist;

    uint32_t s = rank_[s_raw];
    uint32_t t = rank_[t_raw];

    auto& fwd_chain = ws.fwd_chain;
    fwd_chain.clear();
    for (uint32_t u = meet; u != UINT32_MAX; u = ws.parent_f[u]) {
      fwd_chain.push_back(u);
      if (u == s) break;
    }
    std::reverse(fwd_chain.begin(), fwd_chain.end());

    out_path.push_back(s_raw);
    for (size_t i = 0; i + 1 < fwd_chain.size(); ++i) {
      UnpackUp(fwd_chain[i], fwd_chain[i + 1], out_path);
    }
    for (uint32_t u = meet; u != t && u != UINT32_MAX; u = ws.parent_b[u]) {
      UnpackDown(ws.parent_b[u], u, out_path);
    }
    return best_dist;
  }

  // Compressed path stack: each uint64_t encodes (u << 33) | (v << 1) | is_up
  // Top of stack (back()) is the next edge from current position towards t.
  uint32_t QueryCompressedPath(QueryWorkspace& ws, uint32_t s_raw, uint32_t t_raw,
                               std::vector<uint64_t>& out_stack) const {
    out_stack.clear();
    if (s_raw == t_raw) return 0;
    uint32_t meet = UINT32_MAX;
    uint32_t best_dist = QueryCore(ws, s_raw, t_raw, meet, true);
    if (best_dist >= kInfDist || meet == UINT32_MAX) return kInfDist;

    uint32_t s = rank_[s_raw];
    uint32_t t = rank_[t_raw];

    auto& fwd_chain = ws.fwd_chain;
    fwd_chain.clear();
    for (uint32_t u = meet; u != UINT32_MAX; u = ws.parent_f[u]) {
      fwd_chain.push_back(u);
      if (u == s) break;
    }
    std::reverse(fwd_chain.begin(), fwd_chain.end());

    auto& bwd_chain = ws.bwd_chain;
    bwd_chain.clear();
    for (uint32_t u = meet; u != t && u != UINT32_MAX; u = ws.parent_b[u]) {
      bwd_chain.push_back(u);
    }

    // Push in reverse order so back() is the first edge from s
    for (size_t i = bwd_chain.size(); i > 0; --i) {
      uint32_t u = bwd_chain[i - 1];
      uint32_t v = ws.parent_b[u];
      out_stack.push_back(PackHop(u, v, false));
    }
    for (size_t i = fwd_chain.size(); i > 1; --i) {
      uint32_t u = fwd_chain[i - 2];
      uint32_t v = fwd_chain[i - 1];
      out_stack.push_back(PackHop(u, v, true));
    }
    return best_dist;
  }

  // O(1) amortized lazy unpacking of the next base segment from compressed stack
  uint32_t PopNextHop(std::vector<uint64_t>& stack) const {
    while (!stack.empty()) {
      uint64_t item = stack.back();
      stack.pop_back();
      uint32_t u = static_cast<uint32_t>(item >> 33);
      uint32_t v = static_cast<uint32_t>((item >> 1) & 0xFFFFFFFFULL);
      bool is_up = (item & 1ULL) != 0;
      uint32_t mid = is_up ? UnpackMid(up_packed_[FindEdge(u, v)])
                           : UnpackMid(down_packed_[FindEdge(v, u)]);
      if (mid == kNoMid) {
        return inv_rank_[v];
      }
      // u -> mid (down, since mid < u) then mid -> v (up, since mid < min(u,v))
      stack.push_back(PackHop(mid, v, true));
      stack.push_back(PackHop(u, mid, false));
    }
    return UINT32_MAX;
  }

  uint32_t NumChEdges() const { return up_off_.empty() ? 0 : up_off_.back(); }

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

  uint32_t n_ = 0, max_level_ = 0;
  std::vector<uint32_t> rank_, inv_rank_;
  std::vector<uint32_t> up_off_, up_tgt_, elim_parent_;
  std::vector<uint64_t> up_packed_, down_packed_;
  struct CchEdge { uint32_t tgt; uint32_t dist; };
  mutable std::vector<CchEdge> up_edges_, down_edges_;
  struct LowerTri { uint32_t u, i, j; };
  mutable std::vector<uint32_t> lt_off_;
  mutable std::vector<LowerTri> lt_data_;

  void BuildLowerTriangles() const {
    const size_t m = up_tgt_.size();
    std::vector<uint32_t> cnt(m, 0);
    for (uint32_t u = 0; u < n_; ++u) {
      uint32_t e0 = up_off_[u], e1 = up_off_[u + 1];
      for (uint32_t i = e0; i < e1; ++i) {
        uint32_t v = up_tgt_[i];
        uint32_t ve0 = up_off_[v], ve1 = up_off_[v + 1], k = ve0;
        for (uint32_t j = i + 1; j < e1; ++j) {
          uint32_t w = up_tgt_[j];
          while (k < ve1 && up_tgt_[k] < w) ++k;
          if (k < ve1 && up_tgt_[k] == w) ++cnt[k];
        }
      }
    }
    lt_off_.assign(m + 1, 0);
    for (size_t k = 0; k < m; ++k) lt_off_[k + 1] = lt_off_[k] + cnt[k];
    lt_data_.resize(lt_off_[m]);
    std::vector<uint32_t> cur = lt_off_;
    for (uint32_t u = 0; u < n_; ++u) {
      uint32_t e0 = up_off_[u], e1 = up_off_[u + 1];
      for (uint32_t i = e0; i < e1; ++i) {
        uint32_t v = up_tgt_[i];
        uint32_t ve0 = up_off_[v], ve1 = up_off_[v + 1], k = ve0;
        for (uint32_t j = i + 1; j < e1; ++j) {
          uint32_t w = up_tgt_[j];
          while (k < ve1 && up_tgt_[k] < w) ++k;
          if (k < ve1 && up_tgt_[k] == w) lt_data_[cur[k]++] = {u, i, j};
        }
      }
    }
  }

  mutable std::vector<uint32_t> orig_edge_map_;
  mutable std::vector<uint32_t> prev_w_node_;
  mutable std::vector<uint8_t> dirty_node_;
  mutable bool prev_valid_ = false;
  std::vector<uint32_t> level_nodes_off_, level_nodes_;

  static inline uint64_t Pack(uint32_t dist, uint32_t mid) {
    return (static_cast<uint64_t>(dist) << 32) | mid;
  }
  static inline uint64_t PackHop(uint32_t u, uint32_t v, bool is_up) {
    return (static_cast<uint64_t>(u) << 33) | (static_cast<uint64_t>(v) << 1) | (is_up ? 1ULL : 0ULL);
  }
  static inline uint32_t UnpackDist(uint64_t p) { return static_cast<uint32_t>(p >> 32); }
  static inline uint32_t UnpackMid(uint64_t p) { return static_cast<uint32_t>(p & 0xFFFFFFFFULL); }

  static inline void AtomicFetchMinU64(uint64_t* addr, uint64_t val) {
    uint64_t cur = __atomic_load_n(addr, __ATOMIC_RELAXED);
    while (val < cur) {
      if (__atomic_compare_exchange_n(addr, &cur, val, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
  }

  inline uint32_t FindEdge(uint32_t u, uint32_t v) const {
    auto it = std::lower_bound(up_tgt_.begin() + up_off_[u], up_tgt_.begin() + up_off_[u + 1], v);
    return static_cast<uint32_t>(it - up_tgt_.begin());
  }

  uint32_t QueryCore(QueryWorkspace& ws, uint32_t s_raw, uint32_t t_raw, uint32_t& meet_node, bool track_parent) const {
    if (s_raw == t_raw) { meet_node = rank_[s_raw]; return 0; }
    uint32_t s = rank_[s_raw];
    uint32_t t = rank_[t_raw];

    ws.cur_stamp++;
    const uint32_t st = ws.cur_stamp;

    for (uint32_t u = s; u != UINT32_MAX; u = elim_parent_[u]) {
      ws.stamp_f[u] = st;
      ws.dist_f[u] = kInfDist;
    }
    ws.dist_f[s] = 0;
    if (track_parent) ws.parent_f[s] = UINT32_MAX;

    for (uint32_t u = s; u != UINT32_MAX; u = elim_parent_[u]) {
      uint32_t p = elim_parent_[u];
      if (p != UINT32_MAX) __builtin_prefetch(&up_edges_[up_off_[p]], 0, 1);
      uint32_t du = ws.dist_f[u];
      if (du >= kInfDist) continue;
      for (uint32_t e = up_off_[u]; e < up_off_[u + 1]; ++e) {
        const CchEdge edge = up_edges_[e];
        uint32_t v = edge.tgt;
        uint32_t nd = du + edge.dist;
        if (!track_parent) {
          ws.dist_f[v] = (nd < ws.dist_f[v]) ? nd : ws.dist_f[v];
        } else if (nd < ws.dist_f[v]) {
          ws.dist_f[v] = nd;
          ws.parent_f[v] = u;
        }
      }
    }

    for (uint32_t u = t; u != UINT32_MAX; u = elim_parent_[u]) {
      ws.stamp_b[u] = st;
      ws.dist_b[u] = kInfDist;
    }
    ws.dist_b[t] = 0;
    if (track_parent) ws.parent_b[t] = UINT32_MAX;

    uint32_t best_dist = kInfDist;
    meet_node = UINT32_MAX;
    for (uint32_t u = t; u != UINT32_MAX; u = elim_parent_[u]) {
      uint32_t p = elim_parent_[u];
      if (p != UINT32_MAX) __builtin_prefetch(&down_edges_[up_off_[p]], 0, 1);
      uint32_t du = ws.dist_b[u];
      if (du >= best_dist) continue;
      if (ws.stamp_f[u] == st && ws.dist_f[u] + du < best_dist) {
        best_dist = ws.dist_f[u] + du;
        meet_node = u;
      }
      for (uint32_t e = up_off_[u]; e < up_off_[u + 1]; ++e) {
        const CchEdge edge = down_edges_[e];
        uint32_t v = edge.tgt;
        uint32_t nd = du + edge.dist;
        if (!track_parent) {
          ws.dist_b[v] = (nd < ws.dist_b[v]) ? nd : ws.dist_b[v];
        } else if (nd < ws.dist_b[v]) {
          ws.dist_b[v] = nd;
          ws.parent_b[v] = u;
        }
      }
    }
    for (uint32_t u = s; u != UINT32_MAX; u = elim_parent_[u]) ws.dist_f[u] = kInfDist;
    return best_dist;
  }

  uint32_t UnpackFirstHopUp(uint32_t u, uint32_t v) const {
    uint32_t mid = UnpackMid(up_packed_[FindEdge(u, v)]);
    while (mid != kNoMid) {
      v = mid;
      mid = UnpackMid(down_packed_[FindEdge(v, u)]);
      // Note: u -> v (u < v) unpacked via mid < u: path is u -> mid (down) then mid -> v (up).
      // So first hop from u is in (mid, u) down-edge!
      return UnpackFirstHopDown(v, u);
    }
    return v;
  }

  uint32_t UnpackFirstHopDown(uint32_t v, uint32_t u) const {
    // Path from u to v where v < u
    uint32_t mid = UnpackMid(down_packed_[FindEdge(v, u)]);
    while (mid != kNoMid) {
      // mid < v < u: path is u -> mid (down) then mid -> v (up)
      v = mid;
      mid = UnpackMid(down_packed_[FindEdge(v, u)]);
    }
    return v;
  }

  void UnpackUp(uint32_t u, uint32_t v, std::vector<uint32_t>& out_path) const {
    uint32_t mid = UnpackMid(up_packed_[FindEdge(u, v)]);
    if (mid == kNoMid) {
      out_path.push_back(inv_rank_[v]);
      return;
    }
    UnpackDown(mid, u, out_path);
    UnpackUp(mid, v, out_path);
  }

  void UnpackDown(uint32_t v, uint32_t u, std::vector<uint32_t>& out_path) const {
    uint32_t mid = UnpackMid(down_packed_[FindEdge(v, u)]);
    if (mid == kNoMid) {
      out_path.push_back(inv_rank_[v]);
      return;
    }
    UnpackDown(mid, u, out_path);
    UnpackUp(mid, v, out_path);
  }

  static void ComputeNestedDissectionOrder(
      const std::vector<uint32_t>& offsets, const std::vector<uint32_t>& targets,
      const std::vector<uint32_t>& roff, const std::vector<uint32_t>& rsrc,
      const std::vector<float>& cx, const std::vector<float>& cy,
      std::vector<uint32_t>& nodes, uint32_t l, uint32_t r,
      std::vector<int32_t>& global_to_local,
      std::vector<uint32_t>& order_out, uint32_t& out_pos) {
    uint32_t n = r - l;
    if (n <= 64) {
      for (uint32_t i = l; i < r; ++i) order_out[out_pos++] = nodes[i];
      return;
    }
    for (uint32_t i = 0; i < n; ++i) global_to_local[nodes[l + i]] = static_cast<int32_t>(i);

    static constexpr double angles[4][2] = {
      {1.0, 0.0}, {0.70710678, 0.70710678}, {0.0, 1.0}, {-0.70710678, 0.70710678}
    };
    int32_t best_cut = std::numeric_limits<int32_t>::max();
    std::vector<uint8_t> best_side(n, 0);
    std::vector<uint32_t> idx_order(n);
    std::iota(idx_order.begin(), idx_order.end(), 0);

    for (int a = 0; a < 4; ++a) {
      double ux = angles[a][0], uy = angles[a][1];
      std::sort(idx_order.begin(), idx_order.end(), [&](uint32_t i, uint32_t j) {
        uint32_t ui = nodes[l + i], uj = nodes[l + j];
        return (cx[ui] * ux + cy[ui] * uy) < (cx[uj] * ux + cy[uj] * uy);
      });
      uint32_t s_cnt = std::max(1U, static_cast<uint32_t>(n * 0.25));
      uint32_t t_cnt = std::max(1U, static_cast<uint32_t>(n * 0.25));
      if (s_cnt + t_cnt >= n) { s_cnt = n / 3; t_cnt = n / 3; }

      DinicFlow dinic(n + 2);
      uint32_t S = n, T = n + 1;
      for (uint32_t i = 0; i < s_cnt; ++i) dinic.add_undirected(S, idx_order[i], 100000);
      for (uint32_t i = n - t_cnt; i < n; ++i) dinic.add_undirected(idx_order[i], T, 100000);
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

    std::vector<uint32_t> left_nodes, right_nodes, sep_nodes;
    left_nodes.reserve(n / 2);
    right_nodes.reserve(n / 2);
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t u = nodes[l + i];
      if (best_side[i]) {
        bool is_sep = false;
        for (uint32_t e = offsets[u]; e < offsets[u + 1]; ++e) {
          int32_t j = global_to_local[targets[e]];
          if (j >= 0 && !best_side[j]) { is_sep = true; break; }
        }
        if (!is_sep) {
          for (uint32_t e = roff[u]; e < roff[u + 1]; ++e) {
            int32_t j = global_to_local[rsrc[e]];
            if (j >= 0 && !best_side[j]) { is_sep = true; break; }
          }
        }
        if (is_sep) sep_nodes.push_back(u);
        else left_nodes.push_back(u);
      } else {
        right_nodes.push_back(u);
      }
    }
    for (uint32_t i = 0; i < n; ++i) global_to_local[nodes[l + i]] = -1;

    uint32_t n_left = static_cast<uint32_t>(left_nodes.size());
    uint32_t n_right = static_cast<uint32_t>(right_nodes.size());
    std::copy(left_nodes.begin(), left_nodes.end(), nodes.begin() + l);
    std::copy(right_nodes.begin(), right_nodes.end(), nodes.begin() + l + n_left);
    std::copy(sep_nodes.begin(), sep_nodes.end(), nodes.begin() + l + n_left + n_right);

    ComputeNestedDissectionOrder(offsets, targets, roff, rsrc, cx, cy, nodes, l, l + n_left, global_to_local, order_out, out_pos);
    ComputeNestedDissectionOrder(offsets, targets, roff, rsrc, cx, cy, nodes, l + n_left, l + n_left + n_right, global_to_local, order_out, out_pos);
    for (uint32_t u : sep_nodes) order_out[out_pos++] = u;
  }
};

}  // namespace traffic::router
