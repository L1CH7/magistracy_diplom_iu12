#include "core/traffic_engine.hpp"
namespace traffic::core { extern std::vector<double> g_b3_intent; extern std::vector<double> g_b3_ema_tt; extern std::vector<double> g_b3_ema_ynofree; extern std::vector<double> g_b3_w_raw; extern std::vector<uint32_t> g_b3_tau_stall_sec; extern std::vector<double> g_b3_fifo_head_age; extern std::vector<uint32_t> g_b3_planned_occ; extern std::vector<double> g_b3_mu_hat; extern std::vector<double> g_b3_vol_ema; extern std::vector<double> g_b3_lam_out; extern std::vector<uint32_t> g_b3_approaching; extern std::vector<double> g_b3_lagrange_lam; extern double g_completed_tkin_sum; extern uint64_t g_completed_tkin_cnt; void RecordB3XrayTripFinish(uint32_t id, float real_time, float free_flow); }
#include "core/strict_cap_detector.hpp"
#include "common/hyperbolic_cost.hpp"
#include "common/net/inproc_transport.hpp"
#include "data_provider/scenario_generator.hpp"

#include "core/telemetry_worker.hpp"
#include <algorithm>
#include <unordered_set>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <expected>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <unordered_map>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif
#include <queue>
#include "router/compute/mld_simd_router_online.hpp"
#include "router/compute/cch_elim_tree_router.hpp"
#include <omp.h>

namespace {
struct OnlineDualController {
  int mode = 0; // 0=off, 1=ue, 2=pigou, 3=jalota
  double gamma = 2.0;
  double rho = 0.75;
  double dt = 20.0;
  double last_update_t = -1e9;
  std::vector<double> tau;
  std::vector<double> prev_occ;
  std::vector<double> t_free_vec;
  std::vector<double> t1_hyp_vec;
  std::vector<double> weights;
  bool use_mld = false;
  bool mld_built = false;
  MLDIndex mld_idx;
  bool use_cch = false;
  bool cch_built = false;
  std::vector<uint32_t> divert_cnt;
  std::vector<double> q_eff_vec;
  std::vector<double> max_q_age_vec;
  traffic::router::CchElimTreeRouter cch_router;
  int multi_cch_k{1};
  double multi_cch_eps{0.0};
  std::vector<traffic::router::CchElimTreeRouter> cch_routers_k;
  std::vector<std::vector<uint32_t>> cch_wt_cs_k;
  std::vector<traffic::router::CchElimTreeRouter::QueryWorkspace> cch_wss;
  std::vector<uint32_t> cch_offsets, cch_targets, cch_wt_cs;
  uint64_t prof_ticks = 0;
  uint64_t prof_pricing_ns = 0;
  uint64_t prof_cust_ns = 0;
  std::vector<uint32_t> snap_pred_peak;
  uint64_t cch_epoch = 0;
  uint64_t prof_query_ns = 0;
  uint64_t prof_step_ns = 0;
  static constexpr double kSlotSec = 300.0;
  struct WardropTrip { uint32_t agent_id; uint32_t orig; uint32_t dest; uint32_t dep_slot; double dep_sec; double actual_sec; };
  std::vector<std::vector<uint64_t>> slot_occ_ticks;
  std::vector<std::vector<uint64_t>> slot_exits;
  std::vector<uint32_t> wardrop_prev_edge;
  std::vector<WardropTrip> wardrop_trips;
  double last_gap_pos = 0.0;
  uint32_t due_profile_K = 0;
  uint32_t due_profile_n_edges = 0;
  std::vector<float> due_profile_in;
  int32_t due_last_slot = -1;
  double due_swap_prob = 1.0;
  uint32_t due_iter = 0;
  bool due_routes_loaded = false;
  std::unordered_map<uint32_t, std::vector<uint32_t>> due_routes_in;
  std::unordered_map<uint32_t, std::vector<uint32_t>> due_routes_out;
  std::vector<double> scf_ema_w;

  std::vector<uint32_t> wardrop_agent_orig;
  std::vector<uint32_t> wardrop_agent_dest;

  void RecordTripStart(uint32_t agent_id, uint32_t orig, uint32_t dest) {
    if (agent_id >= wardrop_agent_orig.size()) {
      wardrop_agent_orig.resize(agent_id + 1, UINT32_MAX);
      wardrop_agent_dest.resize(agent_id + 1, UINT32_MAX);
    }
    wardrop_agent_orig[agent_id] = orig;
    wardrop_agent_dest[agent_id] = dest;
  }

  void RecordTripFinishById(uint32_t agent_id, double dep_sec, double actual_sec) {
    if (agent_id < wardrop_agent_orig.size() && wardrop_agent_orig[agent_id] != UINT32_MAX) {
      const uint32_t dep_slot = static_cast<uint32_t>(std::max(0.0, dep_sec) / kSlotSec);
      wardrop_trips.push_back({agent_id, wardrop_agent_orig[agent_id], wardrop_agent_dest[agent_id], dep_slot, dep_sec, std::max(1.0, actual_sec)});
      wardrop_agent_orig[agent_id] = UINT32_MAX;
    }
  }

  void RecordWardropTick(uint32_t n_edges, std::span<const uint32_t> live,
                         const traffic::data_provider::AgentPool& pool,
                         const traffic::data_provider::RouteArena& /*arena*/,
                         double sim_t) {
    const size_t slot = static_cast<size_t>(std::max(0.0, sim_t) / kSlotSec);
    if (slot >= slot_occ_ticks.size()) {
      slot_occ_ticks.resize(slot + 1);
      slot_exits.resize(slot + 1);
    }
    if (slot_occ_ticks[slot].size() != n_edges) {
      slot_occ_ticks[slot].assign(n_edges, 0);
      slot_exits[slot].assign(n_edges, 0);
    }
    auto& occ_vec = slot_occ_ticks[slot];
    auto& ex_vec = slot_exits[slot];
    for (uint32_t e = 0; e < n_edges; ++e) occ_vec[e] += live[e];
    const size_t n_ag = pool.Size();
    if (wardrop_prev_edge.size() != n_ag) {
      wardrop_prev_edge.assign(n_ag, UINT32_MAX);
    }
    for (size_t id = 0; id < n_ag; ++id) {
      const auto st = pool.status[id];
      const bool active = (st == traffic::data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
                           st == traffic::data_provider::AgentStatus::ACTIVE_QUEUE);
      const uint32_t prev_e = wardrop_prev_edge[id];
      if (active) {
        const uint32_t cur_e = pool.current_edge[id];
        if (prev_e != UINT32_MAX && prev_e != cur_e && prev_e < n_edges) {
          ++ex_vec[prev_e];
        }
        wardrop_prev_edge[id] = cur_e;
      } else if (prev_e != UINT32_MAX) {
        if (prev_e < n_edges) ++ex_vec[prev_e];
        wardrop_prev_edge[id] = UINT32_MAX;
      }
    }
  }

  void InitFromEnv(uint32_t n_edges, const traffic::data_provider::PhysicsContext& ctx,
                   std::span<const uint32_t> live_counts,
                   const std::vector<uint32_t>& gate_caps) {
    static const char* m = std::getenv("TRAFFIC_ONLINE_DUAL_MODE");
    if (!m || !*m) { mode = 0; return; }
    std::string ms(m);
    if (ms == "ue") mode = 1;
    else if (ms == "so" || ms == "davidson_so") mode = 2;
    else if (ms == "queue_marginal_so") mode = 3;
    else if (ms == "spillback_bp_so") mode = 4;
    else if (ms == "mfd_geom_so") mode = 5;
    else if (ms == "lagrangian_flow_so") mode = 6;
    else if (ms == "queue_exact_so") mode = 7;
    else if (ms == "local_gating_t6_so") mode = 8;
    else if (ms == "due") mode = 9;
    else if (ms == "t7_lead_so") mode = 17;
    else { mode = 0; return; }
    if (mode == 9 && !due_routes_loaded) {
      due_routes_loaded = true;
      if (const char* sp = std::getenv("TRAFFIC_DUE_SWAP_PROB")) due_swap_prob = std::strtod(sp, nullptr);
      if (const char* di = std::getenv("TRAFFIC_DUE_ITER")) due_iter = static_cast<uint32_t>(std::strtoul(di, nullptr, 10));
      if (const char* rin = std::getenv("TRAFFIC_DUE_ROUTES_IN")) {
        std::ifstream ifs(rin, std::ios::binary);
        if (ifs) {
          uint32_t aid = 0, len = 0;
          while (ifs.read(reinterpret_cast<char*>(&aid), sizeof(uint32_t)) &&
                 ifs.read(reinterpret_cast<char*>(&len), sizeof(uint32_t))) {
            std::vector<uint32_t> path(len);
            if (len > 0) ifs.read(reinterpret_cast<char*>(path.data()), static_cast<std::streamsize>(len * sizeof(uint32_t)));
            if (ifs) due_routes_in[aid] = std::move(path);
          }
        }
      }
    }
    if (mode == 9 && due_profile_in.empty()) {
      if (const char* pin = std::getenv("TRAFFIC_DUE_PROFILE_IN")) {
        std::ifstream ifs(pin, std::ios::binary);
        if (ifs) {
          uint32_t k_in = 0, n_in = 0;
          ifs.read(reinterpret_cast<char*>(&k_in), sizeof(uint32_t));
          ifs.read(reinterpret_cast<char*>(&n_in), sizeof(uint32_t));
          if (k_in > 0 && n_in == n_edges) {
            due_profile_K = k_in;
            due_profile_n_edges = n_in;
            due_profile_in.resize(static_cast<size_t>(k_in) * n_in);
            ifs.read(reinterpret_cast<char*>(due_profile_in.data()),
                     static_cast<std::streamsize>(due_profile_in.size() * sizeof(float)));
          }
        }
      }
    }
    if (const char* g = std::getenv("TRAFFIC_DUAL_GAMMA")) gamma = std::strtod(g, nullptr);
    if (const char* r = std::getenv("TRAFFIC_DUAL_RHO")) rho = std::strtod(r, nullptr);
    if (const char* d = std::getenv("TRAFFIC_DUAL_DT")) dt = std::strtod(d, nullptr);
    if (const char* um = std::getenv("TRAFFIC_USE_MLD")) use_mld = (std::atoi(um) != 0);
    if (const char* uc = std::getenv("TRAFFIC_USE_CCH")) use_cch = (std::atoi(uc) != 0);
    if (tau.size() != n_edges) {
      tau.assign(n_edges, 0.0);
      prev_occ.assign(n_edges, 0.0);
      t_free_vec.assign(n_edges, 4.0);
      t1_hyp_vec.assign(n_edges, 4.0);
      if (ctx.edge_attributes != nullptr) {
        for (uint32_t e = 0; e < n_edges; ++e) {
          if (ctx.edge_attributes[e].t_free_base > 0.0f) {
            t_free_vec[e] = static_cast<double>(ctx.edge_attributes[e].t_free_base);
          }
          const auto& a = ctx.edge_attributes[e];
          const double t1 = static_cast<double>(traffic::physics::ComputeHyperbolicTravelTime(
              1.0f, static_cast<float>(t_free_vec[e]), a.visual_capacity, a.jam_capacity,
              traffic::physics::DavidsonJByClass(a.highway_class)));
          t1_hyp_vec[e] = std::max(1.0, std::ceil(t1));
        }
      } else if (ctx.graph_view && ctx.graph_view->static_weights) {
        for (uint32_t u = 0; u < n_edges; ++u) {
          for (uint32_t ei = ctx.graph_view->row_ptr[u]; ei < ctx.graph_view->row_ptr[u + 1]; ++ei) {
            const uint32_t v = ctx.graph_view->col_ind[ei];
            if (v < n_edges && ctx.graph_view->static_weights[ei] > 0) {
              t_free_vec[v] = static_cast<double>(ctx.graph_view->static_weights[ei]) * 0.01;
            }
          }
        }
      }
      weights = t_free_vec;
    }
    if (use_cch && !cch_built && ctx.graph_view) {
      const char* dd = std::getenv("TRAFFIC_DATA_DIR");
      RawGraph g_raw = dd ? LoadGraph(dd) : RawGraph{};
      if (g_raw.n_seg == 0) {
        g_raw.n_seg = n_edges;
        g_raw.m_man = ctx.graph_view->row_ptr[n_edges];
        g_raw.offsets.assign(ctx.graph_view->row_ptr, ctx.graph_view->row_ptr + n_edges + 1);
        g_raw.targets.assign(ctx.graph_view->col_ind, ctx.graph_view->col_ind + g_raw.m_man);
        g_raw.cx.assign(n_edges, 0.0f);
        g_raw.cy.assign(n_edges, 0.0f);
      }
      cch_offsets = std::move(g_raw.offsets);
      cch_targets = std::move(g_raw.targets);
      cch_wt_cs.assign(cch_targets.size(), 400);
      cch_router.Build(n_edges, cch_offsets, cch_targets, g_raw.cx, g_raw.cy);
      for (uint32_t u = 0; u < n_edges; ++u) {
        for (uint32_t ei = cch_offsets[u]; ei < cch_offsets[u + 1]; ++ei) {
          uint32_t v = cch_targets[ei];
          double w = (v < weights.size() && weights[v] > 0.0) ? weights[v] : 4.0;
          cch_wt_cs[ei] = static_cast<uint32_t>(std::max(1.0, std::min(1e7, w * 100.0)));
        }
      }
      int nt = std::max(1, omp_get_max_threads());
      cch_router.Customize(cch_offsets, cch_targets, cch_wt_cs, nt);
      const char* mk_env = std::getenv("TRAFFIC_B3_MULTI_CCH_K");
      const char* me_env = std::getenv("TRAFFIC_B3_MULTI_CCH_EPS");
      multi_cch_k = mk_env ? std::max(1, std::atoi(mk_env)) : 1;
      multi_cch_eps = me_env ? std::atof(me_env) : 0.0;
      if (multi_cch_k > 1) {
        cch_routers_k.resize(static_cast<size_t>(multi_cch_k - 1));
        cch_wt_cs_k.assign(static_cast<size_t>(multi_cch_k - 1), cch_wt_cs);
        for (int m = 0; m < multi_cch_k - 1; ++m) {
          cch_routers_k[m].Build(n_edges, cch_offsets, cch_targets, g_raw.cx, g_raw.cy);
          cch_routers_k[m].Customize(cch_offsets, cch_targets, cch_wt_cs_k[m], nt);
        }
      }
      cch_wss.resize(nt);
      for (int ti = 0; ti < nt; ++ti) cch_wss[ti].Init(n_edges);
      cch_built = true;
    }
    if (use_mld && !mld_built && ctx.graph_view) {
      const char* dd = std::getenv("TRAFFIC_DATA_DIR");
      RawGraph g_raw = dd ? LoadGraph(dd) : RawGraph{};
      if (g_raw.n_seg == 0) {
        g_raw.n_seg = n_edges;
        g_raw.m_man = ctx.graph_view->row_ptr[n_edges];
        g_raw.offsets.assign(ctx.graph_view->row_ptr, ctx.graph_view->row_ptr + n_edges + 1);
        g_raw.targets.assign(ctx.graph_view->col_ind, ctx.graph_view->col_ind + g_raw.m_man);
        g_raw.w_kin.assign(g_raw.m_man, 400);
        g_raw.cx.assign(n_edges, 0.0f);
        g_raw.cy.assign(n_edges, 0.0f);
      }
      std::vector<uint32_t> Cs = (n_edges > 50000) ? std::vector<uint32_t>{512, 64, 8}
                                                   : std::vector<uint32_t>{64, 8};
      mld_idx = BuildMLD(g_raw, Cs);
      mld_built = true;
    }
    if (mode == 9) {
      const int32_t cur_slot = static_cast<int32_t>(std::max(0.0, static_cast<double>(ctx.current_time_sec)) / kSlotSec);
      if (cur_slot != due_last_slot && due_profile_K > 0 && due_profile_n_edges == n_edges) {
        due_last_slot = cur_slot;
        const uint32_t s = std::min(static_cast<uint32_t>(cur_slot), due_profile_K - 1);
        const float* src = due_profile_in.data() + static_cast<size_t>(s) * n_edges;
        for (uint32_t e = 0; e < n_edges; ++e) {
          weights[e] = static_cast<double>(src[e]);
        }
        static const int b3_nofuture_mode = []() {
        const char* env = std::getenv("TRAFFIC_B3_NOFUTURE_MODE");
        return env ? std::atoi(env) : 0;
      }();
      static const double b3_little_h_skip = []() {
        const char* s = std::getenv("TRAFFIC_B3_LITTLE_INTENT_H");
        return s ? std::atof(s) : 0.0;
      }();
      static const bool b3_ynf_barrier_w = []() {
        const char* s = std::getenv("TRAFFIC_B3_YNOFREE_BARRIER");
        return s && std::atoi(s) == 1;
      }();
      if (b3_ynf_barrier_w && traffic::core::g_b3_ema_ynofree.size() == n_edges) {
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double ynf = traffic::core::g_b3_ema_ynofree[e];
          if (ynf > 1e-6) {
            weights[e] += t_free_vec[e] * ynf;
          }
        }
      }
      if (b3_nofuture_mode == 1 && b3_little_h_skip <= 0.0) {
        static const double b3_intent_alpha = []() {
          const char* s = std::getenv("TRAFFIC_B3_INTENT_ALPHA");
          return s ? std::atof(s) : 0.5;
        }();
        namespace tc = traffic::core;
        if (tc::g_b3_intent.size() == n_edges) {
          for (uint32_t e = 0; e < n_edges; ++e) {
            const double cap = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
            weights[e] += t_free_vec[e] * b3_intent_alpha * (tc::g_b3_intent[e] / cap);
          }
        }
      } else if (b3_nofuture_mode == 2) {
        static thread_local double last_dq_t = -1e9;
        static thread_local std::vector<double> occ_prev;
        static thread_local std::vector<double> dq_val;
        if (occ_prev.size() != n_edges) {
          occ_prev.assign(n_edges, 0.0);
          dq_val.assign(n_edges, 0.0);
        }
        if (ctx.current_time_sec - last_dq_t >= 20.0 - 1e-9) {
          last_dq_t = ctx.current_time_sec;
          for (uint32_t e = 0; e < n_edges; ++e) {
            const double occ_now = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
            dq_val[e] = std::max(0.0, (occ_now - occ_prev[e]) / 20.0);
            occ_prev[e] = occ_now;
          }
        }
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double cap = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
          weights[e] += t_free_vec[e] * 15.0 * (dq_val[e] / cap);
        }
      } else if (b3_nofuture_mode == 3) {
        static thread_local std::vector<double> w_ema;
        if (w_ema.size() != n_edges) {
          w_ema = weights;
        } else {
          for (uint32_t e = 0; e < n_edges; ++e) {
            w_ema[e] = 0.7 * w_ema[e] + 0.3 * weights[e];
            weights[e] = w_ema[e];
          }
        }
      }
      static const bool b3_actual_ema = []() {
        const char* env = std::getenv("TRAFFIC_B3_ACTUAL_EMA");
        return env && std::string(env) == "1";
      }();
      if (b3_actual_ema) {
        namespace tc = traffic::core;
        if (tc::g_b3_ema_tt.size() == n_edges) {
          static const double dual_dt_ema = []() {
            const char* s = std::getenv("TRAFFIC_DUAL_DT");
            double v = (s && *s) ? std::atof(s) : 5.0;
            return (v > 0.0) ? v : 5.0;
          }();
          const double alpha_dec = 1.0 - std::exp(-dual_dt_ema / 30.0);
          for (uint32_t e = 0; e < n_edges; ++e) {
            if (ctx.edge_attributes != nullptr) {
              const uint32_t occ_e = (e < live_counts.size()) ? live_counts[e] : 0u;
              const uint32_t vis_c = std::max<uint32_t>(1u, ctx.edge_attributes[e].visual_capacity);
              if (occ_e < vis_c) {
                const double tf_e = (e < t_free_vec.size() && t_free_vec[e] > 0.0)
                    ? t_free_vec[e]
                    : std::max(0.1, static_cast<double>(ctx.edge_attributes[e].t_free_base));
                tc::g_b3_ema_tt[e] += alpha_dec * (tf_e - tc::g_b3_ema_tt[e]);
              }
            }
            weights[e] = std::max(weights[e], tc::g_b3_ema_tt[e]);
          }
        }
      }
      static const bool b3_node_contention = []() {
        const char* env = std::getenv("TRAFFIC_B3_NODE_CONTENTION");
        return env && std::string(env) == "1";
      }();
      if (b3_node_contention && ctx.graph_view != nullptr &&
          ctx.graph_view->row_ptr != nullptr && ctx.graph_view->col_ind != nullptr) {
        static thread_local std::vector<double> in_q_sum;
        in_q_sum.assign(n_edges, 0.0);
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double qe = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          if (qe <= 0.0) continue;
          const uint32_t beg = ctx.graph_view->row_ptr[e];
          const uint32_t end = ctx.graph_view->row_ptr[e + 1];
          for (uint32_t k = beg; k < end; ++k) {
            const uint32_t out_e = ctx.graph_view->col_ind[k];
            if (out_e < n_edges) in_q_sum[out_e] += qe;
          }
        }
        static thread_local std::vector<double> cont_p0, cont_p, cont_next;
        cont_p0.assign(n_edges, 0.0);
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double qe = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          const uint32_t beg = ctx.graph_view->row_ptr[e];
          const uint32_t end = ctx.graph_view->row_ptr[e + 1];
          double max_comp_q = 0.0;
          double total_out_cap = 0.0;
          for (uint32_t k = beg; k < end; ++k) {
            const uint32_t out_e = ctx.graph_view->col_ind[k];
            if (out_e < n_edges) {
              max_comp_q = std::max(max_comp_q, std::max(0.0, in_q_sum[out_e] - qe));
              total_out_cap += static_cast<double>(std::max<uint32_t>(1u, ctx.edge_attributes[out_e].lanes)) / 1.8;
            }
          }
          cont_p0[e] = (max_comp_q > 0.0) ? (max_comp_q / std::max(1.0, total_out_cap)) : 0.0;
        }
        cont_p = cont_p0;
        static const double diff_gamma = []() {
          const char* s = std::getenv("TRAFFIC_B3_CONT_DIFF_GAMMA");
          return s ? std::atof(s) : 0.0;
        }();
        static const int diff_contrast = []() {
          const char* s = std::getenv("TRAFFIC_B3_CONT_DIFF_CONTRAST");
          return s ? std::atoi(s) : 0;
        }();
        static const int diff_iters = []() {
          const char* s = std::getenv("TRAFFIC_B3_CONT_DIFF_ITERS");
          return s ? std::atoi(s) : 2;
        }();
        if (diff_gamma > 0.0) {
          cont_next.resize(n_edges);
          for (int it = 0; it < diff_iters; ++it) {
            for (uint32_t e = 0; e < n_edges; ++e) {
              const uint32_t beg = ctx.graph_view->row_ptr[e];
              const uint32_t end = ctx.graph_view->row_ptr[e + 1];
              double sum_out = 0.0;
              double min_out = 1e18;
              double max_out = 0.0;
              uint32_t cnt_out = 0;
              for (uint32_t k = beg; k < end; ++k) {
                const uint32_t v = ctx.graph_view->col_ind[k];
                if (v < n_edges) {
                  const double pv = cont_p[v];
                  sum_out += pv;
                  if (pv < min_out) min_out = pv;
                  if (pv > max_out) max_out = pv;
                  ++cnt_out;
                }
              }
              const double avg_out = (cnt_out > 0) ? (sum_out / static_cast<double>(cnt_out)) : 0.0;
              double c_factor = 1.0;
              if (diff_contrast == 1 && cnt_out > 0) {
                c_factor = (max_out > 1e-6) ? ((max_out - min_out) / max_out) : 0.0;
              }
              cont_next[e] = cont_p0[e] + diff_gamma * c_factor * avg_out;
            }
            cont_p.swap(cont_next);
          }
        }
        static const double node_cont_w = []() {
          const char* s = std::getenv("TRAFFIC_B3_NODE_CONT_WEIGHT");
          return s ? std::atof(s) : 1.0;
        }();
        for (uint32_t e = 0; e < n_edges; ++e) {
          if (cont_p[e] > 0.0) {
            weights[e] += node_cont_w * cont_p[e];
          }
        }
      }
      static const bool b3_density_cost = []() {
        const char* env = std::getenv("TRAFFIC_B3_DENSITY_COST");
        return env && std::string(env) == "1";
      }();
      if (b3_density_cost) {
        static const double snap_alpha = []() {
          const char* s = std::getenv("TRAFFIC_B3_SNAP_ALPHA");
          return s ? std::atof(s) : 0.3;
        }();
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double occ_live = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          const double pred_p = (e < snap_pred_peak.size()) ? static_cast<double>(snap_pred_peak[e]) : 0.0;
          const double occ = occ_live + snap_alpha * std::max(0.0, pred_p - occ_live);
          const double cap = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
          const double rho = std::min(0.95, occ / cap);
          if (rho > 0.25) {
            const double tf = (e < t_free_vec.size()) ? t_free_vec[e] : 0.0;
            weights[e] += tf * (rho / std::max(0.15, 1.0 - rho));
          }
        }
      }
      static const double b3_marginal_mult = []() {
        const char* env = std::getenv("TRAFFIC_B3_MARGINAL_MULT");
        return env ? std::atof(env) : 1.0;
      }();
      if (std::abs(b3_marginal_mult - 1.0) > 1e-9) {
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double tf = (e < t_free_vec.size()) ? t_free_vec[e] : 0.0;
          weights[e] = tf + b3_marginal_mult * std::max(0.0, weights[e] - tf);
        }
      }
      static const double b3_jam_barrier = []() {
        const char* s = std::getenv("TRAFFIC_B3_JAM_BARRIER_SEC");
        return s ? std::atof(s) : 0.0;
      }();
      if (b3_jam_barrier > 0.0 && ctx.edge_attributes != nullptr) {
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double occ_now = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          const double c_jam = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
          const double rho = occ_now / c_jam;
          if (rho > 0.90) {
            const double x = std::min(1.5, (rho - 0.90) / 0.10);
            weights[e] += b3_jam_barrier * x * x;
          }
        }
      }
      static const bool b3_tau_stall = []() {
        const char* s = std::getenv("TRAFFIC_B3_TAU_STALL");
        return s && std::atoi(s) == 1;
      }();
      if (b3_tau_stall && traffic::core::g_b3_tau_stall_sec.size() == n_edges) {
        for (uint32_t e = 0; e < n_edges; ++e) {
          const uint32_t ts = traffic::core::g_b3_tau_stall_sec[e];
          if (ts > 0u) {
            weights[e] += static_cast<double>(ts);
          }
        }
      }
      static const bool b3_fifo_head_age = []() {
        const char* s = std::getenv("TRAFFIC_B3_FIFO_HEAD_AGE");
        return s && std::atoi(s) == 1;
      }();
      static thread_local std::vector<double> b3_age_def;
      if (b3_fifo_head_age && traffic::core::g_b3_fifo_head_age.size() == n_edges) {
        b3_age_def.assign(n_edges, 0.0);
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double ah = traffic::core::g_b3_fifo_head_age[e];
          if (ah > weights[e]) {
            b3_age_def[e] = ah - weights[e];
            weights[e] = ah;
          }
        }
      }
      static const bool b3_plan_excess = []() {
        const char* s = std::getenv("TRAFFIC_B3_PLAN_EXCESS");
        return s && std::atoi(s) == 1;
      }();
      if (b3_plan_excess && ctx.edge_attributes != nullptr &&
          traffic::core::g_b3_planned_occ.size() == n_edges) {
        const double t_bar = (traffic::core::g_completed_tkin_cnt > 0)
            ? std::max(60.0, traffic::core::g_completed_tkin_sum / static_cast<double>(traffic::core::g_completed_tkin_cnt))
            : 600.0;
        for (uint32_t e = 0; e < n_edges; ++e) {
          const uint32_t p_occ = traffic::core::g_b3_planned_occ[e];
          if (p_occ == 0u) continue;
          const double q_e = std::max(0.1, static_cast<double>(std::max<uint32_t>(1u, ctx.edge_attributes[e].lanes)) / 1.8);
          const double excess = static_cast<double>(p_occ) - q_e * t_bar;
          if (excess > 0.0) {
            weights[e] += excess / q_e;
          }
        }
      }
      static const bool b3_obs_discharge = []() {
        const char* s = std::getenv("TRAFFIC_B3_OBS_DISCHARGE");
        return s && std::atoi(s) == 1;
      }();
      static const double b3_obs_h = []() {
        const char* s = std::getenv("TRAFFIC_B3_LITTLE_INTENT_H");
        double v = s ? std::atof(s) : 30.0;
        return (v > 0.0) ? v : 30.0;
      }();
      static thread_local std::vector<double> b3_obs_def;
      if (b3_obs_discharge && ctx.edge_attributes != nullptr &&
          traffic::core::g_b3_mu_hat.size() == n_edges) {
        b3_obs_def.assign(n_edges, 0.0);
        const double inv_h = 1.0 / b3_obs_h;
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double occ_e = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          const double q_vol = (ctx.queue_volumes != nullptr)
              ? static_cast<double>(ctx.queue_volumes[e].load(std::memory_order_relaxed))
              : 0.0;
          const double c_vis = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].visual_capacity));
          if (occ_e >= c_vis || q_vol > 0.0) {
            const double t_obs = occ_e / std::max(traffic::core::g_b3_mu_hat[e], inv_h);
            if (t_obs > weights[e]) {
              b3_obs_def[e] = t_obs - weights[e];
              weights[e] = t_obs;
            }
          }
        }
      }
      static const int b3_bp_wave = []() {
        const char* s = std::getenv("TRAFFIC_B3_BACK_PRESSURE_WAVE");
        return s ? std::atoi(s) : 0;
      }();
      if (b3_bp_wave > 0 && ctx.edge_attributes != nullptr &&
          ctx.graph_view != nullptr && ctx.graph_view->row_ptr != nullptr &&
          ctx.graph_view->col_ind != nullptr) {
        static std::vector<double> bp_q_cap;
        static std::vector<double> bp_rho;
        static std::vector<double> bp_pi0;
        static std::vector<double> bp_cur;
        static std::vector<double> bp_next;
        bp_q_cap.resize(n_edges);
        bp_rho.resize(n_edges);
        bp_pi0.resize(n_edges);
        bp_cur.resize(n_edges);
        bp_next.resize(n_edges);
        #pragma omp parallel for schedule(static) if(n_edges >= 4096)
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double lanes_e = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].lanes));
          const double q_cap = lanes_e / 1.8;
          const double c_jam = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
          const double tf_e = (e < t_free_vec.size() && t_free_vec[e] > 0.0) ? t_free_vec[e] : 1.0;
          const double n_crit = std::min(c_jam, q_cap * tf_e);
          const double occ_e = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          const double q_vol = (ctx.queue_volumes != nullptr)
              ? static_cast<double>(ctx.queue_volumes[e].load(std::memory_order_relaxed))
              : 0.0;
          const double mu_e = (std::max(0.0, occ_e - n_crit) + q_vol) / q_cap;
          bp_q_cap[e] = q_cap;
          bp_rho[e] = std::min(1.0, occ_e / c_jam);
          const double tau_s = (b3_tau_stall && e < traffic::core::g_b3_tau_stall_sec.size())
              ? static_cast<double>(traffic::core::g_b3_tau_stall_sec[e])
              : 0.0;
          const double age_d = (b3_fifo_head_age && e < b3_age_def.size()) ? b3_age_def[e] : 0.0;
          const double obs_d = (b3_obs_discharge && e < b3_obs_def.size()) ? b3_obs_def[e] : 0.0;
          bp_pi0[e] = 2.0 * mu_e + tau_s + age_d + obs_d;
          bp_cur[e] = bp_pi0[e];
        }
        const uint32_t row_cnt = std::min<uint32_t>(n_edges, ctx.graph_view->row_count);
        #pragma omp parallel if(n_edges >= 4096)
        {
          for (int iter = 0; iter < 3; ++iter) {
            #pragma omp for schedule(static)
            for (uint32_t e = 0; e < row_cnt; ++e) {
              const uint32_t beg = ctx.graph_view->row_ptr[e];
              const uint32_t end = ctx.graph_view->row_ptr[e + 1];
              double agg = 0.0;
              if (beg < end) {
                if (b3_bp_wave == 1) {
                  const double q_thresh = 0.5 * bp_q_cap[e];
                  double min_major = 1e30;
                  double min_all = 1e30;
                  bool has_major = false;
                  bool has_any = false;
                  for (uint32_t k = beg; k < end; ++k) {
                    const uint32_t v = ctx.graph_view->col_ind[k];
                    if (v >= n_edges) continue;
                    has_any = true;
                    if (bp_cur[v] < min_all) min_all = bp_cur[v];
                    if (bp_q_cap[v] >= q_thresh) {
                      has_major = true;
                      if (bp_cur[v] < min_major) min_major = bp_cur[v];
                    }
                  }
                  agg = has_major ? min_major : (has_any ? min_all : 0.0);
                } else {
                  double num = 0.0;
                  double den = 0.0;
                  for (uint32_t k = beg; k < end; ++k) {
                    const uint32_t v = ctx.graph_view->col_ind[k];
                    if (v >= n_edges) continue;
                    num += bp_q_cap[v] * bp_cur[v];
                    den += bp_q_cap[v];
                  }
                  agg = (den > 0.0) ? (num / den) : 0.0;
                }
              }
              bp_next[e] = bp_pi0[e] + bp_rho[e] * agg;
            }
            #pragma omp single
            {
              for (uint32_t e = row_cnt; e < n_edges; ++e) {
                bp_next[e] = bp_pi0[e];
              }
              bp_cur.swap(bp_next);
            }
          }
          #pragma omp for schedule(static)
          for (uint32_t e = 0; e < n_edges; ++e) {
            const double delta_pi = bp_cur[e] - bp_pi0[e];
            if (delta_pi > 0.0) {
              weights[e] += delta_pi;
            }
          }
        }
      }
      static const double weight_ema_beta = []() {
        const char* s = std::getenv("TRAFFIC_B3_WEIGHT_EMA_BETA");
        return s ? std::atof(s) : 0.0;
      }();
      static const double weight_ema_beta_up = []() {
        const char* s = std::getenv("TRAFFIC_B3_WEIGHT_EMA_BETA_UP");
        return s ? std::atof(s) : weight_ema_beta;
      }();
      if (weight_ema_beta > 0.0) {
        static std::vector<double> w_ema_final;
        if (w_ema_final.size() != n_edges) {
          w_ema_final = weights;
        } else {
          static const bool b3_xray_wraw = []() {
            const char* s = std::getenv("TRAFFIC_B3_XRAY");
            return s && std::atoi(s) == 1;
          }();
          if (b3_xray_wraw) traffic::core::g_b3_w_raw = weights;
          static const bool b3_weight_lead = []() {
            const char* s = std::getenv("TRAFFIC_B3_WEIGHT_LEAD");
            return s && std::atoi(s) == 1;
          }();
          #pragma omp parallel for schedule(static) if(n_edges >= 4096)
          for (uint32_t e = 0; e < n_edges; ++e) {
            const double w_raw = weights[e];
            const double b = (w_raw > w_ema_final[e]) ? weight_ema_beta_up : weight_ema_beta;
            w_ema_final[e] = b * w_ema_final[e] + (1.0 - b) * w_raw;
            weights[e] = b3_weight_lead
                ? std::max(t_free_vec[e], w_raw + (w_raw - w_ema_final[e]))
                : w_ema_final[e];
          }
        }
      }
      static const bool b3_omd_damp_w = []() {
        const char* s = std::getenv("TRAFFIC_B3_OMD_DAMP");
        return s && std::atoi(s) == 1;
      }();
      if (b3_omd_damp_w) {
        static thread_local std::vector<double> omd_prev_w;
        if (omd_prev_w.size() != n_edges) {
          omd_prev_w = weights;
          traffic::core::g_b3_vol_ema.assign(n_edges, 0.0);
        } else {
          if (traffic::core::g_b3_vol_ema.size() != n_edges) {
            traffic::core::g_b3_vol_ema.assign(n_edges, 0.0);
          }
          for (uint32_t e = 0; e < n_edges; ++e) {
            const double pw = omd_prev_w[e];
            const double dw = std::abs(weights[e] - pw) / std::max(1.0, pw);
            traffic::core::g_b3_vol_ema[e] = 0.8 * traffic::core::g_b3_vol_ema[e] + 0.2 * dw;
            omd_prev_w[e] = weights[e];
          }
        }
      }
      if (use_cch && cch_built) {
          auto tc0 = std::chrono::steady_clock::now();
          const size_t n_arcs_m2 = cch_targets.size();
          #pragma omp parallel for schedule(static) if(n_arcs_m2 >= 16384)
          for (size_t ei = 0; ei < n_arcs_m2; ++ei) {
            uint32_t v = cch_targets[ei];
            cch_wt_cs[ei] = static_cast<uint32_t>(std::max(1.0, std::min(1e7, weights[v] * 100.0)));
          }
          cch_router.Customize(cch_offsets, cch_targets, cch_wt_cs, omp_get_max_threads());
        if (multi_cch_k > 1 && static_cast<int>(cch_routers_k.size()) == multi_cch_k - 1) {
          static const double b3_probit_alpha = []() {
            const char* s = std::getenv("TRAFFIC_B3_PROBIT_ALPHA");
            return s ? std::atof(s) : 0.0;
          }();
          for (int m = 0; m < multi_cch_k - 1; ++m) {
            auto& wt_m = cch_wt_cs_k[m];
            const uint64_t seed_m = static_cast<uint64_t>(m + 1) * 0x9E3779B97F4A7C15ULL;
            for (uint32_t u = 0; u < n_edges; ++u) {
              for (uint32_t ei = cch_offsets[u]; ei < cch_offsets[u + 1]; ++ei) {
                uint32_t v = cch_targets[ei];
                uint64_t z = static_cast<uint64_t>(v) ^ seed_m;
                z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
                z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
                z = z ^ (z >> 31);
                double w_pert = weights[v];
                if (b3_probit_alpha > 0.0) {
                  // Приближение N(0, 1) из трёх независимых 16-битных кусков z (Irwin-Hall, std=1.0).
                  const double u1 = (static_cast<double>(z & 0xFFFFu) / 32767.5) - 1.0;
                  const double u2 = (static_cast<double>((z >> 16) & 0xFFFFu) / 32767.5) - 1.0;
                  const double u3 = (static_cast<double>((z >> 32) & 0xFFFFu) / 32767.5) - 1.0;
                  const double g = u1 + u2 + u3;
                  w_pert = std::max(0.05, weights[v] + b3_probit_alpha * std::sqrt(std::max(0.01, weights[v])) * g);
                } else {
                  const double h = (static_cast<double>(z >> 11) * (1.0 / static_cast<double>(1ULL << 53))) * 2.0 - 1.0;
                  w_pert = weights[v] * (1.0 + multi_cch_eps * h);
                }
                wt_m[ei] = static_cast<uint32_t>(std::max(1.0, std::min(1e7, w_pert * 100.0)));
              }
            }
            cch_routers_k[m].Customize(cch_offsets, cch_targets, wt_m, omp_get_max_threads());
          }
        }
        ++cch_epoch;
          ++cch_epoch;
          auto tc1 = std::chrono::steady_clock::now();
          prof_cust_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(tc1 - tc0).count();
        }
      }
      return;
    }
    if (ctx.current_time_sec - last_update_t >= dt - 1e-9) {
      last_update_t = ctx.current_time_sec;
      static const bool dump_lorenz = []() {
        const char* s = std::getenv("TRAFFIC_B3_DUMP_LORENZ");
        return s && std::string(s) == "1";
      }();
      static thread_local bool dumped_32400 = false;
      static thread_local bool dumped_68400 = false;
      if (dump_lorenz && ctx.edge_attributes != nullptr &&
          ((!dumped_32400 && ctx.current_time_sec >= 32400.0 - 1e-6) ||
           (!dumped_68400 && ctx.current_time_sec >= 68400.0 - 1e-6))) {
        if (ctx.current_time_sec >= 68400.0 - 1e-6) dumped_68400 = true;
        else dumped_32400 = true;
        struct EdgeLoss {
          uint32_t e;
          double occ;
          double c_vis;
          double c_jam;
          double t_free;
          double tau;
          double loss;
          uint32_t out_deg;
        };
        std::vector<EdgeLoss> losses;
        losses.reserve(n_edges);
        double total_loss = 0.0;
        uint32_t over_cvis = 0;
        uint32_t clipped_tau = 0;
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double occ = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          if (occ <= 0.0) continue;
          const auto& a = ctx.edge_attributes[e];
          const double tf = t_free_vec[e];
          const float j_val = traffic::physics::DavidsonJByClass(a.highway_class);
          const double tau = static_cast<double>(traffic::physics::ComputeHyperbolicTravelTime(
              static_cast<float>(occ), static_cast<float>(tf),
              a.visual_capacity, a.jam_capacity, j_val));
          const double loss = std::max(0.0, tau - tf) * occ;
          if (occ > static_cast<double>(a.visual_capacity)) ++over_cvis;
          if (tau >= 7.99 * tf) ++clipped_tau;
          if (loss > 0.0) {
            uint32_t out_deg = 0;
            if (ctx.graph_view != nullptr && ctx.graph_view->row_ptr != nullptr) {
              out_deg = ctx.graph_view->row_ptr[e + 1] - ctx.graph_view->row_ptr[e];
            }
            losses.push_back({e, occ, static_cast<double>(a.visual_capacity),
                              static_cast<double>(a.jam_capacity), tf, tau, loss, out_deg});
            total_loss += loss;
          }
        }
        std::sort(losses.begin(), losses.end(),
                  [](const EdgeLoss& a, const EdgeLoss& b) { return a.loss > b.loss; });
        double sum10 = 0.0, sum50 = 0.0, sum200 = 0.0, sum500 = 0.0;
        double cum = 0.0;
        size_t n50 = 0, n80 = 0, n90 = 0;
        for (size_t i = 0; i < losses.size(); ++i) {
          const double l = losses[i].loss;
          if (i < 10) sum10 += l;
          if (i < 50) sum50 += l;
          if (i < 200) sum200 += l;
          if (i < 500) sum500 += l;
          cum += l;
          if (n50 == 0 && total_loss > 0.0 && cum >= 0.50 * total_loss) n50 = i + 1;
          if (n80 == 0 && total_loss > 0.0 && cum >= 0.80 * total_loss) n80 = i + 1;
          if (n90 == 0 && total_loss > 0.0 && cum >= 0.90 * total_loss) n90 = i + 1;
        }
        const double denom = std::max(1e-9, total_loss);
        std::printf("[LORENZ t=%.0f] total_loss=%.1f over_cvis=%u clipped_tau=%u loss_edges=%zu "
                    "top10=%.1f%% top50=%.1f%% top200=%.1f%% top500=%.1f%% n50=%zu n80=%zu n90=%zu\n",
                    ctx.current_time_sec, total_loss, over_cvis, clipped_tau, losses.size(),
                    100.0 * sum10 / denom, 100.0 * sum50 / denom, 100.0 * sum200 / denom,
                    100.0 * sum500 / denom, n50, n80, n90);
        const size_t topk = std::min<size_t>(20, losses.size());
        for (size_t i = 0; i < topk; ++i) {
          const auto& x = losses[i];
          std::printf("[LORENZ_TOP t=%.0f #%zu] e=%u occ=%.1f c_vis=%.1f c_jam=%.1f t_free=%.2f tau=%.2f ratio=%.2f loss=%.1f share=%.2f%% out_deg=%u\n",
                      ctx.current_time_sec, i + 1, x.e, x.occ, x.c_vis, x.c_jam, x.t_free, x.tau,
                      x.tau / std::max(1e-6, x.t_free), x.loss, 100.0 * x.loss / denom, x.out_deg);
        }
        std::fflush(stdout);
      }
      static const bool kirchhoff_split = []() {
        const char* k = std::getenv("TRAFFIC_KIRCHHOFF_SPLIT");
        return k && std::string(k) == "1";
      }();
      static std::vector<uint32_t> target_active_in;
      if (kirchhoff_split && ctx.graph_view != nullptr) {
        if (target_active_in.size() != n_edges) target_active_in.assign(n_edges, 0);
        else std::fill(target_active_in.begin(), target_active_in.end(), 0);
        for (uint32_t e = 0; e < n_edges; ++e) {
          if (e < live_counts.size() && live_counts[e] > 0) {
            const uint32_t beg = ctx.graph_view->row_ptr[e];
            const uint32_t end = ctx.graph_view->row_ptr[e + 1];
            for (uint32_t k = beg; k < end; ++k) {
              const uint32_t v = ctx.graph_view->col_ind[k];
              if (v < n_edges) ++target_active_in[v];
            }
          }
        }
      }
      static const double occ_ema_beta = []() {
        const char* s = std::getenv("TRAFFIC_B3_OCC_EMA_BETA");
        return s ? std::atof(s) : 0.0;
      }();
      static const double occ_ema_beta_up = []() {
        const char* s = std::getenv("TRAFFIC_B3_OCC_EMA_BETA_UP");
        return s ? std::atof(s) : occ_ema_beta;
      }();
      static std::vector<double> occ_ema_vec;
      if (occ_ema_beta > 0.0 && occ_ema_vec.size() != n_edges) {
        occ_ema_vec.assign(n_edges, 0.0);
        for (uint32_t ee = 0; ee < n_edges; ++ee) {
          occ_ema_vec[ee] = (ee < live_counts.size()) ? static_cast<double>(live_counts[ee]) : 0.0;
        }
      }
      static const int b3_akcelik_vdf_pre = []() {
        const char* s = std::getenv("TRAFFIC_B3_AKCELIK_VDF");
        return s ? std::atoi(s) : 0;
      }();
      static std::vector<double> g_b3_hcm_ja;
      if (b3_akcelik_vdf_pre == 6 && ctx.edge_attributes != nullptr && g_b3_hcm_ja.size() != n_edges) {
        g_b3_hcm_ja.resize(n_edges);
        for (uint32_t ie = 0; ie < n_edges; ++ie) {
          const double tf_i = (ie < t_free_vec.size() && t_free_vec[ie] > 0.0)
              ? t_free_vec[ie]
              : std::max(0.1, static_cast<double>(ctx.edge_attributes[ie].t_free_base));
          const double len_i = (ctx.edge_lengths_m != nullptr && ctx.edge_lengths_m[ie] > 0.0f)
              ? static_cast<double>(ctx.edge_lengths_m[ie])
              : (13.89 * tf_i);
          const double v0_kmh = (len_i / std::max(0.5, tf_i)) * 3.6;
          g_b3_hcm_ja[ie] = (v0_kmh >= 90.0) ? 0.005
                          : (v0_kmh >= 70.0) ? 0.05
                          : (v0_kmh >= 55.0) ? 0.15
                          : (v0_kmh >= 45.0) ? 0.30
                                             : 0.40;
        }
      }
      if (mode == 7 || mode == 8 || mode == 17) {
        if (divert_cnt.size() != n_edges) divert_cnt.assign(n_edges, 0u);
        else std::fill(divert_cnt.begin(), divert_cnt.end(), 0u);
        if (q_eff_vec.size() != n_edges) q_eff_vec.assign(n_edges, 1.0);
        if (mode == 17 && scf_ema_w.size() != n_edges) scf_ema_w.assign(n_edges, 0.0);
      }
      #pragma omp parallel for schedule(static) if(n_edges >= 4096)
      for (uint32_t e = 0; e < n_edges; ++e) {
        double t_free = t_free_vec[e];
        double cap = (e < gate_caps.size()) ? std::max(1.0, static_cast<double>(gate_caps[e])) : 1.0;
        double occ = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
        if (occ_ema_beta > 0.0) {
          const double b = (occ > occ_ema_vec[e]) ? occ_ema_beta_up : occ_ema_beta;
          occ_ema_vec[e] = b * occ_ema_vec[e] + (1.0 - b) * occ;
          occ = occ_ema_vec[e];
        }
        if (ctx.edge_attributes == nullptr) {
          weights[e] = t_free;
        } else {
          const auto& a = ctx.edge_attributes[e];
          const float j_val = traffic::physics::DavidsonJByClass(a.highway_class);
          if (mode == 1) {
            weights[e] = static_cast<double>(traffic::physics::ComputeHyperbolicTravelTime(
                static_cast<float>(occ), static_cast<float>(t_free),
                a.visual_capacity, a.jam_capacity, j_val));
          } else if (mode == 2 || mode == 5) {
            static const double little_h = []() {
              const char* s = std::getenv("TRAFFIC_B3_LITTLE_INTENT_H");
              return s ? std::atof(s) : 0.0;
            }();
            static const bool little_dd1 = []() {
              const char* s = std::getenv("TRAFFIC_B3_LITTLE_DD1");
              return s && std::atoi(s) == 1;
            }();
            static const bool little_true_t = []() {
              const char* s = std::getenv("TRAFFIC_B3_LITTLE_TRUE_T");
              return s && std::atoi(s) == 1;
            }();
            static const bool little_speed_marg = []() {
              const char* s = std::getenv("TRAFFIC_B3_SPEED_MARGINAL");
              return s && std::atoi(s) == 1;
            }();
            static const int b3_ctm_balance = []() {
              const char* s = std::getenv("TRAFFIC_B3_CTM_BALANCE");
              return s ? std::atoi(s) : 0;
            }();
            double occ_eff = occ;
            double lam_e = 0.0;
            if (little_h > 0.0 && e < traffic::core::g_b3_intent.size()) {
              lam_e = traffic::core::g_b3_intent[e];
              if (b3_ctm_balance == 1 || b3_ctm_balance == 2) {
                const double lam_out = (e < traffic::core::g_b3_lam_out.size()) ? traffic::core::g_b3_lam_out[e] : 0.0;
                const double c_jam_d = std::max(1.0, static_cast<double>(a.jam_capacity));
                const double net_rate = (b3_ctm_balance == 1) ? std::max(0.0, lam_e - lam_out) : (lam_e - lam_out);
                occ_eff = std::clamp(occ + little_h * net_rate, 0.0, c_jam_d);
              } else {
                double t_sojourn = t_free;
                if (little_speed_marg) {
                  const double t_hyp_live = static_cast<double>(traffic::physics::ComputeHyperbolicTravelTime(
                      static_cast<float>(occ), static_cast<float>(t_free),
                      a.visual_capacity, a.jam_capacity, j_val));
                  t_sojourn = std::sqrt(std::max(1e-6, t_free * t_hyp_live));
                } else if (little_true_t && ctx.queue_volumes != nullptr) {
                  const double q_vol = static_cast<double>(ctx.queue_volumes[e]);
                  if (q_vol > 0.0) {
                    const double cap_q = static_cast<double>(std::max<uint32_t>(1u, a.lanes)) / 1.8;
                    t_sojourn = std::min(little_h, t_free + q_vol / cap_q);
                  }
                }
                occ_eff = occ + lam_e * t_sojourn;
              }
            }
            static const double b3_approach_h = []() {
              const char* s = std::getenv("TRAFFIC_B3_APPROACH_INTENT_H");
              return (s && *s) ? std::atof(s) : 0.0;
            }();
            if (b3_approach_h > 0.0 && e < traffic::core::g_b3_approaching.size()) {
              const double c_jam_d = std::max(1.0, static_cast<double>(a.jam_capacity));
              occ_eff = std::clamp(occ + static_cast<double>(traffic::core::g_b3_approaching[e]), 0.0, c_jam_d);
            }
            static const int b3_akcelik_vdf = []() {
              const char* s = std::getenv("TRAFFIC_B3_AKCELIK_VDF");
              return s ? std::atoi(s) : 0;
            }();
            static const double b3_akcelik_T = []() {
              const char* s = std::getenv("TRAFFIC_B3_AKCELIK_T");
              double v = (s && *s) ? std::atof(s) : 30.0;
              return (v > 0.0) ? v : 30.0;
            }();
            static const double b3_akcelik_eps = []() {
              const char* s = std::getenv("TRAFFIC_B3_AKCELIK_EPS");
              double v = (s && *s) ? std::atof(s) : 0.05;
              return (v > 0.0) ? v : 0.05;
            }();
            double w_so = 0.0;
            if (b3_akcelik_vdf > 0) {
              double cv = std::max(1.0, static_cast<double>(a.visual_capacity));
              double T_eff = b3_akcelik_T;
              double eps_eff = b3_akcelik_eps;
              if (b3_akcelik_vdf == 2) {
                cv = std::max(1.0, std::max(static_cast<double>(a.visual_capacity), 0.15 * static_cast<double>(a.jam_capacity)));
                T_eff = b3_akcelik_T * (0.6 + 0.7 * static_cast<double>(j_val));
              } else if (b3_akcelik_vdf == 3 || b3_akcelik_vdf == 4 || b3_akcelik_vdf == 5 || b3_akcelik_vdf == 6) {
                const double w_mps = 7.5 / 1.8;
                const double edge_len_m = (ctx.edge_lengths_m != nullptr && ctx.edge_lengths_m[e] > 0.0f)
                    ? static_cast<double>(ctx.edge_lengths_m[e])
                    : (13.89 * t_free);
                const double vf_mps = std::max(1.0, edge_len_m / std::max(0.05, t_free));
                const double rho_c = w_mps / (vf_mps + w_mps);
                cv = std::max(0.25, rho_c * std::max(1.0, static_cast<double>(a.jam_capacity)));
                if (b3_akcelik_vdf == 4) {
                  T_eff = b3_akcelik_T * (rho_c / 0.20);
                } else if (b3_akcelik_vdf == 5) {
                  const double q_e = cv / std::max(0.5, t_free);
                  T_eff = b3_akcelik_T;
                  eps_eff = (8.0 * b3_akcelik_eps) / std::max(1e-6, q_e * T_eff);
                } else if (b3_akcelik_vdf == 6) {
                  const double q_e = cv / std::max(0.5, t_free);
                  T_eff = b3_akcelik_T;
                  eps_eff = (8.0 * g_b3_hcm_ja[e]) / std::max(1e-6, q_e * T_eff);
                }
              }
              const double x = std::max(0.0, occ_eff) / cv;
              const double dm = x - 1.0;
              const double sq = std::sqrt(dm * dm + eps_eff * x);
              const double tau = t_free + 0.25 * T_eff * (dm + sq);
              const double dt_dx = (sq > 1e-12)
                  ? (0.25 * T_eff * (1.0 + (2.0 * dm + eps_eff) / (2.0 * sq)))
                  : 0.0;
              const double pigou = x * dt_dx;
              w_so = tau + pigou;
            } else {
              const auto cost = traffic::physics::ComputeHyperbolicEdgeCost(
                  static_cast<float>(occ_eff), static_cast<float>(t_free),
                  a.visual_capacity, a.jam_capacity, j_val);
              w_so = static_cast<double>(cost.cost_so_sec);
            }
            static const double b3_lagrange_eta_w = []() {
              const char* s = std::getenv("TRAFFIC_B3_LAGRANGE_ETA");
              return (s && *s) ? std::atof(s) : 0.0;
            }();
            if (b3_lagrange_eta_w > 0.0 && e < traffic::core::g_b3_lagrange_lam.size()) {
              if (b3_akcelik_vdf > 0) {
                w_so += traffic::core::g_b3_lagrange_lam[e];
              } else {
                w_so = t_free + traffic::core::g_b3_lagrange_lam[e];
              }
            }
            static const bool b3_unclip_pigou = []() {
              const char* s = std::getenv("TRAFFIC_B3_UNCLIP_PIGOU");
              return s && std::atoi(s) == 1;
            }();
            static const bool b3_unclip_ncrit = []() {
              const char* s = std::getenv("TRAFFIC_B3_UNCLIP_NCRIT");
              return s && std::atoi(s) == 1;
            }();
            if (b3_unclip_pigou) {
              const double c_vis = static_cast<double>(a.visual_capacity);
              const double q_e = static_cast<double>(std::max<uint32_t>(1u, a.lanes)) / 1.8;
              const double c_thr = b3_unclip_ncrit ? std::min(c_vis, q_e * t_free) : c_vis;
              const double q_vol = (ctx.queue_volumes != nullptr) ? static_cast<double>(ctx.queue_volumes[e]) : 0.0;
              if (occ_eff > c_thr || q_vol > 0.0) {
                const auto cost_v = traffic::physics::ComputeHyperbolicEdgeCost(
                    static_cast<float>(std::min(occ_eff, c_thr)), static_cast<float>(t_free),
                    a.visual_capacity, a.jam_capacity, j_val);
                w_so = static_cast<double>(cost_v.cost_so_sec)
                     + 2.0 * std::max(0.0, occ_eff - c_thr) / q_e
                     + 2.0 * q_vol / q_e;
              }
            }
            if (little_h > 0.0 && little_dd1) {
              const double q_e = static_cast<double>(std::max<uint32_t>(1u, a.lanes)) / 1.8;
              if (lam_e > q_e) {
                w_so += little_h * (lam_e / q_e - 1.0);
              }
            }
            static const bool b3_lwr_barrier = []() {
              const char* s = std::getenv("TRAFFIC_B3_LWR_BARRIER");
              return s && std::atoi(s) == 1;
            }();
            if (b3_lwr_barrier && occ > 0.0) {
              const double tn = std::max(1e-6, static_cast<double>(traffic::physics::ComputeHyperbolicTravelTime(
                  static_cast<float>(occ), static_cast<float>(t_free),
                  a.visual_capacity, a.jam_capacity, j_val)));
              const double tn1 = std::max(1e-6, static_cast<double>(traffic::physics::ComputeHyperbolicTravelTime(
                  static_cast<float>(occ + 1.0), static_cast<float>(t_free),
                  a.visual_capacity, a.jam_capacity, j_val)));
              const double fn = occ / tn;
              const double fn1 = (occ + 1.0) / tn1;
              if (fn1 < fn && fn1 > 1e-9) {
                w_so += tn * (fn - fn1) / fn1;
              }
            }
            static const double b3_precliff_alpha = []() {
              const char* s = std::getenv("TRAFFIC_B3_PRECLIFF_ALPHA");
              return s ? std::atof(s) : 0.0;
            }();
            if (b3_precliff_alpha > 0.0) {
              const double rho_eff_pc = occ_eff / std::max(1.0, static_cast<double>(a.jam_capacity));
              if (rho_eff_pc > 0.60) {
                const double x = (rho_eff_pc - 0.60) / std::max(0.05, 1.0 - std::min(0.99, rho_eff_pc));
                w_so *= (1.0 + b3_precliff_alpha * x * x);
              }
            }
            weights[e] = w_so;
          } else if (mode == 3) {
            const double q_e = static_cast<double>(std::max<uint32_t>(1u, a.lanes)) / 1.8;
            const double q_vol = (ctx.queue_volumes != nullptr) ? static_cast<double>(ctx.queue_volumes[e]) : 0.0;
            weights[e] = t_free + (q_vol + occ) / q_e;
          } else if (mode == 7 || mode == 8 || mode == 17) {
            double q_e = static_cast<double>(std::max<uint32_t>(1u, a.lanes)) / 1.8;
            static const int cap_q_one = []() {
              const char* cq = std::getenv("TRAFFIC_CAP_Q_ONE");
              return cq ? std::atoi(cq) : 0;
            }();
            if (cap_q_one == 2) {
              q_e = 1.0;
            } else if (cap_q_one == 1) {
              q_e = std::min(q_e, 1.0);
            }
            if (kirchhoff_split && ctx.graph_view != nullptr) {
              const uint32_t beg = ctx.graph_view->row_ptr[e];
              const uint32_t end = ctx.graph_view->row_ptr[e + 1];
              double out_q_sum = 0.0;
              for (uint32_t k = beg; k < end; ++k) {
                const uint32_t v = ctx.graph_view->col_ind[k];
                if (v < n_edges) {
                  out_q_sum += static_cast<double>(std::max<uint32_t>(1u, ctx.edge_attributes[v].lanes)) / 1.8;
                }
              }
              if (out_q_sum > 0.0) {
                const double m_v = static_cast<double>(std::max(1u, target_active_in[e]));
                q_e = std::max(0.05, std::min(q_e, out_q_sum / m_v));
              }
            }
            if (e < q_eff_vec.size()) q_eff_vec[e] = q_e;
            const double q_vol = (ctx.queue_volumes != nullptr) ? static_cast<double>(ctx.queue_volumes[e]) : 0.0;
            double d_e = q_vol / q_e;
            static const bool head_wait_floor = []() {
              const char* hw = std::getenv("TRAFFIC_HEAD_WAIT_FLOOR");
              return hw && std::string(hw) == "1";
            }();
            if (head_wait_floor && q_vol > 0.0 && e < max_q_age_vec.size()) {
              d_e = std::max(d_e, max_q_age_vec[e]);
            }
            static const int t7_hyp_mode = []() {
              const char* hm = std::getenv("TRAFFIC_T7_HYP_MODE");
              return hm ? std::atoi(hm) : 0;
            }();
            double base_t = t_free;
            if (t7_hyp_mode == 1 || t7_hyp_mode == 3) {
              base_t = static_cast<double>(traffic::physics::ComputeHyperbolicTravelTime(
                  static_cast<float>(occ), static_cast<float>(t_free),
                  a.visual_capacity, a.jam_capacity, j_val));
            } else if (t7_hyp_mode == 2) {
              static const int hyp2_use_snap = []() {
                const char* s = std::getenv("TRAFFIC_B3_HYP2_USE_SNAP");
                return s ? std::atoi(s) : 0;
              }();
              static const double hyp2_snap_alpha = []() {
                const char* s = std::getenv("TRAFFIC_B3_SNAP_ALPHA");
                return s ? std::atof(s) : 0.3;
              }();
              double occ_eff = occ;
              if (hyp2_use_snap > 0 && e < snap_pred_peak.size()) {
                occ_eff = occ + hyp2_snap_alpha * std::max(0.0, snap_pred_peak[e] - occ);
              }
              const float tau_0 = traffic::physics::ComputeHyperbolicTravelTime(
                  static_cast<float>(occ_eff), static_cast<float>(t_free),
                  a.visual_capacity, a.jam_capacity, j_val);
              const float tau_1 = traffic::physics::ComputeHyperbolicTravelTime(
                  static_cast<float>(occ_eff + 1.0), static_cast<float>(t_free),
                  a.visual_capacity, a.jam_capacity, j_val);
              const double occ_free = std::max(0.0, occ_eff - q_vol);
              base_t = static_cast<double>(tau_0) + occ_free * static_cast<double>(tau_1 - tau_0);
            }
            const double q_mult = (t7_hyp_mode == 3) ? 1.0 : 2.0;
            double w_t7 = base_t + q_mult * d_e;
            if (mode == 17) {
              const double w_prev = scf_ema_w[e];
              scf_ema_w[e] = w_t7;
              if (w_prev > 0.0 && dt > 0) {
                w_t7 += t_free * std::max(0.0, (w_t7 - w_prev) / static_cast<double>(dt));
              }
            }
            weights[e] = w_t7;
          } else if (mode == 4) {
            const auto cost_e = traffic::physics::ComputeHyperbolicEdgeCost(
                static_cast<float>(occ), static_cast<float>(t_free),
                a.visual_capacity, a.jam_capacity, j_val);
            double w_t3 = static_cast<double>(cost_e.cost_so_sec);
            if (ctx.graph_view != nullptr) {
              const uint32_t beg = ctx.graph_view->row_ptr[e];
              const uint32_t end = ctx.graph_view->row_ptr[e + 1];
              double num = 0.0;
              double den = 0.0;
              for (uint32_t k = beg; k < end; ++k) {
                const uint32_t v = ctx.graph_view->col_ind[k];
                if (v >= n_edges || v == ctx.cap_hold_edge_id) continue;
                const auto& av = ctx.edge_attributes[v];
                const double q_v = static_cast<double>(std::max<uint32_t>(1u, av.lanes)) / 1.8;
                const double occ_v = (v < live_counts.size()) ? static_cast<double>(live_counts[v]) : 0.0;
                const double g_v = std::max(1.0, static_cast<double>(av.jam_capacity));
                const double rho_v = occ_v / g_v;
                const double tf_v = (v < t_free_vec.size()) ? t_free_vec[v] : 4.0;
                const float j_v = traffic::physics::DavidsonJByClass(av.highway_class);
                const auto cv = traffic::physics::ComputeHyperbolicEdgeCost(
                    static_cast<float>(occ_v), static_cast<float>(tf_v),
                    av.visual_capacity, av.jam_capacity, j_v);
                const float tv = traffic::physics::ComputeHyperbolicTravelTime(
                    static_cast<float>(occ_v), static_cast<float>(tf_v),
                    av.visual_capacity, av.jam_capacity, j_v);
                num += q_v * rho_v * std::max(0.0, static_cast<double>(cv.cost_so_sec - tv));
                den += q_v;
              }
              if (den > 0.0) w_t3 += num / den;
            }
            weights[e] = w_t3;
          } else if (mode == 6) {
            const double q_e = static_cast<double>(std::max<uint32_t>(1u, a.lanes)) / 1.8;
            const double g_e = std::max(1.0, static_cast<double>(a.jam_capacity));
            const double n_crit = std::min(g_e, q_e * t_free);
            tau[e] = std::max(0.0, tau[e] + dt * (occ - n_crit) / g_e);
            weights[e] = t_free + tau[e];
          }
        }
      }
      static const int b3_nofuture_mode = []() {
        const char* env = std::getenv("TRAFFIC_B3_NOFUTURE_MODE");
        return env ? std::atoi(env) : 0;
      }();
      static const double b3_little_h_skip = []() {
        const char* s = std::getenv("TRAFFIC_B3_LITTLE_INTENT_H");
        return s ? std::atof(s) : 0.0;
      }();
      static const bool b3_ynf_barrier_w = []() {
        const char* s = std::getenv("TRAFFIC_B3_YNOFREE_BARRIER");
        return s && std::atoi(s) == 1;
      }();
      if (b3_ynf_barrier_w && traffic::core::g_b3_ema_ynofree.size() == n_edges) {
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double ynf = traffic::core::g_b3_ema_ynofree[e];
          if (ynf > 1e-6) {
            weights[e] += t_free_vec[e] * ynf;
          }
        }
      }
      if (b3_nofuture_mode == 1 && b3_little_h_skip <= 0.0) {
        static const double b3_intent_alpha = []() {
          const char* s = std::getenv("TRAFFIC_B3_INTENT_ALPHA");
          return s ? std::atof(s) : 0.5;
        }();
        namespace tc = traffic::core;
        if (tc::g_b3_intent.size() == n_edges) {
          for (uint32_t e = 0; e < n_edges; ++e) {
            const double cap = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
            weights[e] += t_free_vec[e] * b3_intent_alpha * (tc::g_b3_intent[e] / cap);
          }
        }
      } else if (b3_nofuture_mode == 2) {
        static thread_local double last_dq_t = -1e9;
        static thread_local std::vector<double> occ_prev;
        static thread_local std::vector<double> dq_val;
        if (occ_prev.size() != n_edges) {
          occ_prev.assign(n_edges, 0.0);
          dq_val.assign(n_edges, 0.0);
        }
        if (ctx.current_time_sec - last_dq_t >= 20.0 - 1e-9) {
          last_dq_t = ctx.current_time_sec;
          for (uint32_t e = 0; e < n_edges; ++e) {
            const double occ_now = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
            dq_val[e] = std::max(0.0, (occ_now - occ_prev[e]) / 20.0);
            occ_prev[e] = occ_now;
          }
        }
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double cap = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
          weights[e] += t_free_vec[e] * 15.0 * (dq_val[e] / cap);
        }
      } else if (b3_nofuture_mode == 3) {
        static thread_local std::vector<double> w_ema;
        if (w_ema.size() != n_edges) {
          w_ema = weights;
        } else {
          for (uint32_t e = 0; e < n_edges; ++e) {
            w_ema[e] = 0.7 * w_ema[e] + 0.3 * weights[e];
            weights[e] = w_ema[e];
          }
        }
      }
      static const bool b3_actual_ema = []() {
        const char* env = std::getenv("TRAFFIC_B3_ACTUAL_EMA");
        return env && std::string(env) == "1";
      }();
      if (b3_actual_ema) {
        namespace tc = traffic::core;
        if (tc::g_b3_ema_tt.size() == n_edges) {
          static const double dual_dt_ema = []() {
            const char* s = std::getenv("TRAFFIC_DUAL_DT");
            double v = (s && *s) ? std::atof(s) : 5.0;
            return (v > 0.0) ? v : 5.0;
          }();
          const double alpha_dec = 1.0 - std::exp(-dual_dt_ema / 30.0);
          for (uint32_t e = 0; e < n_edges; ++e) {
            if (ctx.edge_attributes != nullptr) {
              const uint32_t occ_e = (e < live_counts.size()) ? live_counts[e] : 0u;
              const uint32_t vis_c = std::max<uint32_t>(1u, ctx.edge_attributes[e].visual_capacity);
              if (occ_e < vis_c) {
                const double tf_e = (e < t_free_vec.size() && t_free_vec[e] > 0.0)
                    ? t_free_vec[e]
                    : std::max(0.1, static_cast<double>(ctx.edge_attributes[e].t_free_base));
                tc::g_b3_ema_tt[e] += alpha_dec * (tf_e - tc::g_b3_ema_tt[e]);
              }
            }
            weights[e] = std::max(weights[e], tc::g_b3_ema_tt[e]);
          }
        }
      }
      static const bool b3_node_contention = []() {
        const char* env = std::getenv("TRAFFIC_B3_NODE_CONTENTION");
        return env && std::string(env) == "1";
      }();
      if (b3_node_contention && ctx.graph_view != nullptr &&
          ctx.graph_view->row_ptr != nullptr && ctx.graph_view->col_ind != nullptr) {
        static thread_local std::vector<double> in_q_sum;
        in_q_sum.assign(n_edges, 0.0);
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double qe = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          if (qe <= 0.0) continue;
          const uint32_t beg = ctx.graph_view->row_ptr[e];
          const uint32_t end = ctx.graph_view->row_ptr[e + 1];
          for (uint32_t k = beg; k < end; ++k) {
            const uint32_t out_e = ctx.graph_view->col_ind[k];
            if (out_e < n_edges) in_q_sum[out_e] += qe;
          }
        }
        static thread_local std::vector<double> cont_p0, cont_p, cont_next;
        cont_p0.assign(n_edges, 0.0);
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double qe = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          const uint32_t beg = ctx.graph_view->row_ptr[e];
          const uint32_t end = ctx.graph_view->row_ptr[e + 1];
          double max_comp_q = 0.0;
          double total_out_cap = 0.0;
          for (uint32_t k = beg; k < end; ++k) {
            const uint32_t out_e = ctx.graph_view->col_ind[k];
            if (out_e < n_edges) {
              max_comp_q = std::max(max_comp_q, std::max(0.0, in_q_sum[out_e] - qe));
              total_out_cap += static_cast<double>(std::max<uint32_t>(1u, ctx.edge_attributes[out_e].lanes)) / 1.8;
            }
          }
          cont_p0[e] = (max_comp_q > 0.0) ? (max_comp_q / std::max(1.0, total_out_cap)) : 0.0;
        }
        cont_p = cont_p0;
        static const double diff_gamma = []() {
          const char* s = std::getenv("TRAFFIC_B3_CONT_DIFF_GAMMA");
          return s ? std::atof(s) : 0.0;
        }();
        static const int diff_contrast = []() {
          const char* s = std::getenv("TRAFFIC_B3_CONT_DIFF_CONTRAST");
          return s ? std::atoi(s) : 0;
        }();
        static const int diff_iters = []() {
          const char* s = std::getenv("TRAFFIC_B3_CONT_DIFF_ITERS");
          return s ? std::atoi(s) : 2;
        }();
        if (diff_gamma > 0.0) {
          cont_next.resize(n_edges);
          for (int it = 0; it < diff_iters; ++it) {
            for (uint32_t e = 0; e < n_edges; ++e) {
              const uint32_t beg = ctx.graph_view->row_ptr[e];
              const uint32_t end = ctx.graph_view->row_ptr[e + 1];
              double sum_out = 0.0;
              double min_out = 1e18;
              double max_out = 0.0;
              uint32_t cnt_out = 0;
              for (uint32_t k = beg; k < end; ++k) {
                const uint32_t v = ctx.graph_view->col_ind[k];
                if (v < n_edges) {
                  const double pv = cont_p[v];
                  sum_out += pv;
                  if (pv < min_out) min_out = pv;
                  if (pv > max_out) max_out = pv;
                  ++cnt_out;
                }
              }
              const double avg_out = (cnt_out > 0) ? (sum_out / static_cast<double>(cnt_out)) : 0.0;
              double c_factor = 1.0;
              if (diff_contrast == 1 && cnt_out > 0) {
                c_factor = (max_out > 1e-6) ? ((max_out - min_out) / max_out) : 0.0;
              }
              cont_next[e] = cont_p0[e] + diff_gamma * c_factor * avg_out;
            }
            cont_p.swap(cont_next);
          }
        }
        static const double node_cont_w = []() {
          const char* s = std::getenv("TRAFFIC_B3_NODE_CONT_WEIGHT");
          return s ? std::atof(s) : 1.0;
        }();
        for (uint32_t e = 0; e < n_edges; ++e) {
          if (cont_p[e] > 0.0) {
            weights[e] += node_cont_w * cont_p[e];
          }
        }
      }
      static const bool b3_density_cost = []() {
        const char* env = std::getenv("TRAFFIC_B3_DENSITY_COST");
        return env && std::string(env) == "1";
      }();
      if (b3_density_cost) {
        static const double snap_alpha = []() {
          const char* s = std::getenv("TRAFFIC_B3_SNAP_ALPHA");
          return s ? std::atof(s) : 0.3;
        }();
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double occ_live = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          const double pred_p = (e < snap_pred_peak.size()) ? static_cast<double>(snap_pred_peak[e]) : 0.0;
          const double occ = occ_live + snap_alpha * std::max(0.0, pred_p - occ_live);
          const double cap = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
          const double rho = std::min(0.95, occ / cap);
          if (rho > 0.25) {
            const double tf = (e < t_free_vec.size()) ? t_free_vec[e] : 0.0;
            weights[e] += tf * (rho / std::max(0.15, 1.0 - rho));
          }
        }
      }
      static const double b3_marginal_mult = []() {
        const char* env = std::getenv("TRAFFIC_B3_MARGINAL_MULT");
        return env ? std::atof(env) : 1.0;
      }();
      if (std::abs(b3_marginal_mult - 1.0) > 1e-9) {
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double tf = (e < t_free_vec.size()) ? t_free_vec[e] : 0.0;
          weights[e] = tf + b3_marginal_mult * std::max(0.0, weights[e] - tf);
        }
      }
      static const double b3_jam_barrier = []() {
        const char* s = std::getenv("TRAFFIC_B3_JAM_BARRIER_SEC");
        return s ? std::atof(s) : 0.0;
      }();
      if (b3_jam_barrier > 0.0 && ctx.edge_attributes != nullptr) {
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double occ_now = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          const double c_jam = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
          const double rho = occ_now / c_jam;
          if (rho > 0.90) {
            const double x = std::min(1.5, (rho - 0.90) / 0.10);
            weights[e] += b3_jam_barrier * x * x;
          }
        }
      }
      static const bool b3_tau_stall = []() {
        const char* s = std::getenv("TRAFFIC_B3_TAU_STALL");
        return s && std::atoi(s) == 1;
      }();
      if (b3_tau_stall && traffic::core::g_b3_tau_stall_sec.size() == n_edges) {
        for (uint32_t e = 0; e < n_edges; ++e) {
          const uint32_t ts = traffic::core::g_b3_tau_stall_sec[e];
          if (ts > 0u) {
            weights[e] += static_cast<double>(ts);
          }
        }
      }
      static const bool b3_fifo_head_age = []() {
        const char* s = std::getenv("TRAFFIC_B3_FIFO_HEAD_AGE");
        return s && std::atoi(s) == 1;
      }();
      static thread_local std::vector<double> b3_age_def;
      if (b3_fifo_head_age && traffic::core::g_b3_fifo_head_age.size() == n_edges) {
        b3_age_def.assign(n_edges, 0.0);
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double ah = traffic::core::g_b3_fifo_head_age[e];
          if (ah > weights[e]) {
            b3_age_def[e] = ah - weights[e];
            weights[e] = ah;
          }
        }
      }
      static const bool b3_plan_excess = []() {
        const char* s = std::getenv("TRAFFIC_B3_PLAN_EXCESS");
        return s && std::atoi(s) == 1;
      }();
      if (b3_plan_excess && ctx.edge_attributes != nullptr &&
          traffic::core::g_b3_planned_occ.size() == n_edges) {
        const double t_bar = (traffic::core::g_completed_tkin_cnt > 0)
            ? std::max(60.0, traffic::core::g_completed_tkin_sum / static_cast<double>(traffic::core::g_completed_tkin_cnt))
            : 600.0;
        for (uint32_t e = 0; e < n_edges; ++e) {
          const uint32_t p_occ = traffic::core::g_b3_planned_occ[e];
          if (p_occ == 0u) continue;
          const double q_e = std::max(0.1, static_cast<double>(std::max<uint32_t>(1u, ctx.edge_attributes[e].lanes)) / 1.8);
          const double excess = static_cast<double>(p_occ) - q_e * t_bar;
          if (excess > 0.0) {
            weights[e] += excess / q_e;
          }
        }
      }
      static const bool b3_obs_discharge = []() {
        const char* s = std::getenv("TRAFFIC_B3_OBS_DISCHARGE");
        return s && std::atoi(s) == 1;
      }();
      static const double b3_obs_h = []() {
        const char* s = std::getenv("TRAFFIC_B3_LITTLE_INTENT_H");
        double v = s ? std::atof(s) : 30.0;
        return (v > 0.0) ? v : 30.0;
      }();
      static thread_local std::vector<double> b3_obs_def;
      if (b3_obs_discharge && ctx.edge_attributes != nullptr &&
          traffic::core::g_b3_mu_hat.size() == n_edges) {
        b3_obs_def.assign(n_edges, 0.0);
        const double inv_h = 1.0 / b3_obs_h;
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double occ_e = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          const double q_vol = (ctx.queue_volumes != nullptr)
              ? static_cast<double>(ctx.queue_volumes[e].load(std::memory_order_relaxed))
              : 0.0;
          const double c_vis = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].visual_capacity));
          if (occ_e >= c_vis || q_vol > 0.0) {
            const double t_obs = occ_e / std::max(traffic::core::g_b3_mu_hat[e], inv_h);
            if (t_obs > weights[e]) {
              b3_obs_def[e] = t_obs - weights[e];
              weights[e] = t_obs;
            }
          }
        }
      }
      static const int b3_bp_wave = []() {
        const char* s = std::getenv("TRAFFIC_B3_BACK_PRESSURE_WAVE");
        return s ? std::atoi(s) : 0;
      }();
      if (b3_bp_wave > 0 && ctx.edge_attributes != nullptr &&
          ctx.graph_view != nullptr && ctx.graph_view->row_ptr != nullptr &&
          ctx.graph_view->col_ind != nullptr) {
        static std::vector<double> bp_q_cap;
        static std::vector<double> bp_rho;
        static std::vector<double> bp_pi0;
        static std::vector<double> bp_cur;
        static std::vector<double> bp_next;
        bp_q_cap.resize(n_edges);
        bp_rho.resize(n_edges);
        bp_pi0.resize(n_edges);
        bp_cur.resize(n_edges);
        bp_next.resize(n_edges);
        #pragma omp parallel for schedule(static) if(n_edges >= 4096)
        for (uint32_t e = 0; e < n_edges; ++e) {
          const double lanes_e = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].lanes));
          const double q_cap = lanes_e / 1.8;
          const double c_jam = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
          const double tf_e = (e < t_free_vec.size() && t_free_vec[e] > 0.0) ? t_free_vec[e] : 1.0;
          const double n_crit = std::min(c_jam, q_cap * tf_e);
          const double occ_e = (e < live_counts.size()) ? static_cast<double>(live_counts[e]) : 0.0;
          const double q_vol = (ctx.queue_volumes != nullptr)
              ? static_cast<double>(ctx.queue_volumes[e].load(std::memory_order_relaxed))
              : 0.0;
          const double mu_e = (std::max(0.0, occ_e - n_crit) + q_vol) / q_cap;
          bp_q_cap[e] = q_cap;
          bp_rho[e] = std::min(1.0, occ_e / c_jam);
          const double tau_s = (b3_tau_stall && e < traffic::core::g_b3_tau_stall_sec.size())
              ? static_cast<double>(traffic::core::g_b3_tau_stall_sec[e])
              : 0.0;
          const double age_d = (b3_fifo_head_age && e < b3_age_def.size()) ? b3_age_def[e] : 0.0;
          const double obs_d = (b3_obs_discharge && e < b3_obs_def.size()) ? b3_obs_def[e] : 0.0;
          bp_pi0[e] = 2.0 * mu_e + tau_s + age_d + obs_d;
          bp_cur[e] = bp_pi0[e];
        }
        const uint32_t row_cnt = std::min<uint32_t>(n_edges, ctx.graph_view->row_count);
        #pragma omp parallel if(n_edges >= 4096)
        {
          for (int iter = 0; iter < 3; ++iter) {
            #pragma omp for schedule(static)
            for (uint32_t e = 0; e < row_cnt; ++e) {
              const uint32_t beg = ctx.graph_view->row_ptr[e];
              const uint32_t end = ctx.graph_view->row_ptr[e + 1];
              double agg = 0.0;
              if (beg < end) {
                if (b3_bp_wave == 1) {
                  const double q_thresh = 0.5 * bp_q_cap[e];
                  double min_major = 1e30;
                  double min_all = 1e30;
                  bool has_major = false;
                  bool has_any = false;
                  for (uint32_t k = beg; k < end; ++k) {
                    const uint32_t v = ctx.graph_view->col_ind[k];
                    if (v >= n_edges) continue;
                    has_any = true;
                    if (bp_cur[v] < min_all) min_all = bp_cur[v];
                    if (bp_q_cap[v] >= q_thresh) {
                      has_major = true;
                      if (bp_cur[v] < min_major) min_major = bp_cur[v];
                    }
                  }
                  agg = has_major ? min_major : (has_any ? min_all : 0.0);
                } else {
                  double num = 0.0;
                  double den = 0.0;
                  for (uint32_t k = beg; k < end; ++k) {
                    const uint32_t v = ctx.graph_view->col_ind[k];
                    if (v >= n_edges) continue;
                    num += bp_q_cap[v] * bp_cur[v];
                    den += bp_q_cap[v];
                  }
                  agg = (den > 0.0) ? (num / den) : 0.0;
                }
              }
              bp_next[e] = bp_pi0[e] + bp_rho[e] * agg;
            }
            #pragma omp single
            {
              for (uint32_t e = row_cnt; e < n_edges; ++e) {
                bp_next[e] = bp_pi0[e];
              }
              bp_cur.swap(bp_next);
            }
          }
          #pragma omp for schedule(static)
          for (uint32_t e = 0; e < n_edges; ++e) {
            const double delta_pi = bp_cur[e] - bp_pi0[e];
            if (delta_pi > 0.0) {
              weights[e] += delta_pi;
            }
          }
        }
      }
      static const double weight_ema_beta = []() {
        const char* s = std::getenv("TRAFFIC_B3_WEIGHT_EMA_BETA");
        return s ? std::atof(s) : 0.0;
      }();
      static const double weight_ema_beta_up = []() {
        const char* s = std::getenv("TRAFFIC_B3_WEIGHT_EMA_BETA_UP");
        return s ? std::atof(s) : weight_ema_beta;
      }();
      if (weight_ema_beta > 0.0) {
        static std::vector<double> w_ema_final;
        if (w_ema_final.size() != n_edges) {
          w_ema_final = weights;
        } else {
          static const bool b3_xray_wraw = []() {
            const char* s = std::getenv("TRAFFIC_B3_XRAY");
            return s && std::atoi(s) == 1;
          }();
          if (b3_xray_wraw) traffic::core::g_b3_w_raw = weights;
          static const bool b3_weight_lead = []() {
            const char* s = std::getenv("TRAFFIC_B3_WEIGHT_LEAD");
            return s && std::atoi(s) == 1;
          }();
          #pragma omp parallel for schedule(static) if(n_edges >= 4096)
          for (uint32_t e = 0; e < n_edges; ++e) {
            const double w_raw = weights[e];
            const double b = (w_raw > w_ema_final[e]) ? weight_ema_beta_up : weight_ema_beta;
            w_ema_final[e] = b * w_ema_final[e] + (1.0 - b) * w_raw;
            weights[e] = b3_weight_lead
                ? std::max(t_free_vec[e], w_raw + (w_raw - w_ema_final[e]))
                : w_ema_final[e];
          }
        }
      }
      static const bool b3_omd_damp_w = []() {
        const char* s = std::getenv("TRAFFIC_B3_OMD_DAMP");
        return s && std::atoi(s) == 1;
      }();
      if (b3_omd_damp_w) {
        static thread_local std::vector<double> omd_prev_w;
        if (omd_prev_w.size() != n_edges) {
          omd_prev_w = weights;
          traffic::core::g_b3_vol_ema.assign(n_edges, 0.0);
        } else {
          if (traffic::core::g_b3_vol_ema.size() != n_edges) {
            traffic::core::g_b3_vol_ema.assign(n_edges, 0.0);
          }
          for (uint32_t e = 0; e < n_edges; ++e) {
            const double pw = omd_prev_w[e];
            const double dw = std::abs(weights[e] - pw) / std::max(1.0, pw);
            traffic::core::g_b3_vol_ema[e] = 0.8 * traffic::core::g_b3_vol_ema[e] + 0.2 * dw;
            omd_prev_w[e] = weights[e];
          }
        }
      }
      if (use_cch && cch_built) {
        auto tc0 = std::chrono::steady_clock::now();
        const size_t n_arcs = cch_targets.size();
        #pragma omp parallel for schedule(static) if(n_arcs >= 16384)
        for (size_t ei = 0; ei < n_arcs; ++ei) {
          uint32_t v = cch_targets[ei];
          cch_wt_cs[ei] = static_cast<uint32_t>(std::max(1.0, std::min(1e7, weights[v] * 100.0)));
        }
        cch_router.Customize(cch_offsets, cch_targets, cch_wt_cs, omp_get_max_threads());
        if (multi_cch_k > 1 && static_cast<int>(cch_routers_k.size()) == multi_cch_k - 1) {
          static const double b3_probit_alpha = []() {
            const char* s = std::getenv("TRAFFIC_B3_PROBIT_ALPHA");
            return s ? std::atof(s) : 0.0;
          }();
          for (int m = 0; m < multi_cch_k - 1; ++m) {
            auto& wt_m = cch_wt_cs_k[m];
            const uint64_t seed_m = static_cast<uint64_t>(m + 1) * 0x9E3779B97F4A7C15ULL;
            for (uint32_t u = 0; u < n_edges; ++u) {
              for (uint32_t ei = cch_offsets[u]; ei < cch_offsets[u + 1]; ++ei) {
                uint32_t v = cch_targets[ei];
                uint64_t z = static_cast<uint64_t>(v) ^ seed_m;
                z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
                z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
                z = z ^ (z >> 31);
                double w_pert = weights[v];
                if (b3_probit_alpha > 0.0) {
                  // Приближение N(0, 1) из трёх независимых 16-битных кусков z (Irwin-Hall, std=1.0).
                  const double u1 = (static_cast<double>(z & 0xFFFFu) / 32767.5) - 1.0;
                  const double u2 = (static_cast<double>((z >> 16) & 0xFFFFu) / 32767.5) - 1.0;
                  const double u3 = (static_cast<double>((z >> 32) & 0xFFFFu) / 32767.5) - 1.0;
                  const double g = u1 + u2 + u3;
                  w_pert = std::max(0.05, weights[v] + b3_probit_alpha * std::sqrt(std::max(0.01, weights[v])) * g);
                } else {
                  const double h = (static_cast<double>(z >> 11) * (1.0 / static_cast<double>(1ULL << 53))) * 2.0 - 1.0;
                  w_pert = weights[v] * (1.0 + multi_cch_eps * h);
                }
                wt_m[ei] = static_cast<uint32_t>(std::max(1.0, std::min(1e7, w_pert * 100.0)));
              }
            }
            cch_routers_k[m].Customize(cch_offsets, cch_targets, wt_m, omp_get_max_threads());
          }
        }
        ++cch_epoch;
        auto tc1 = std::chrono::steady_clock::now();
        prof_cust_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(tc1 - tc0).count();
      }
      if (use_mld && mld_built) {
        for (uint32_t u = 0; u < n_edges; ++u) {
          uint32_t u_raw = mld_idx.inv_perm[u];
          uint32_t w_cs = static_cast<uint32_t>(std::max(1.0, std::min(1e7, weights[u_raw] * 100.0)));
          for (uint32_t ei = mld_idx.off[u]; ei < mld_idx.off[u + 1]; ++ei) {
            uint32_t v_raw = mld_idx.inv_perm[mld_idx.tgt[ei]];
            mld_idx.wt[ei] = static_cast<uint32_t>(std::max(1.0, std::min(1e7, weights[v_raw] * 100.0)));
          }
          for (uint32_t ei = mld_idx.roff[u]; ei < mld_idx.roff[u + 1]; ++ei) {
            mld_idx.rwt[ei] = w_cs;
          }
        }
        CustomizeAll(mld_idx, omp_get_max_threads());
      }
    }
  }
};
OnlineDualController g_online_dual;

inline double FreeFlowEdgeTicks(double tf, const traffic::data_provider::PhysicsContext& /*ctx*/, uint32_t e,
                                const std::vector<double>& /*unused*/ = {}) noexcept {
  return std::max(1.0, std::ceil(tf));
}

double ComputeWardropGapImpl() {
  const size_t K = g_online_dual.slot_occ_ticks.size();
  if (!g_online_dual.cch_built || g_online_dual.wardrop_trips.empty() || K == 0) {
    std::cout << "[wardrop_diag] cch_built=" << g_online_dual.cch_built
              << " trips=" << g_online_dual.wardrop_trips.size()
              << " slots=" << K << "\n";
    g_online_dual.last_gap_pos = 0.0;
    return 0.0;
  }
  const uint32_t n_edges = static_cast<uint32_t>(g_online_dual.slot_occ_ticks[0].size());
  std::vector<float> hat_t_all(K * static_cast<size_t>(n_edges), 4.0f);
  for (size_t s = 0; s < K; ++s) {
    const auto& occ_vec = g_online_dual.slot_occ_ticks[s];
    const auto& ex_vec = g_online_dual.slot_exits[s];
    float* dst = hat_t_all.data() + s * n_edges;
    for (uint32_t e = 0; e < n_edges; ++e) {
      const double tf = (e < g_online_dual.t_free_vec.size()) ? g_online_dual.t_free_vec[e] : 4.0;
      const uint64_t occ = (e < occ_vec.size()) ? occ_vec[e] : 0ULL;
      const uint64_t ex = (e < ex_vec.size()) ? ex_vec[e] : 0ULL;
      double val = (e < g_online_dual.t1_hyp_vec.size()) ? g_online_dual.t1_hyp_vec[e] : std::max(1.0, std::ceil(tf));
      if (ex > 0) {
        val = std::max(tf, static_cast<double>(occ) / static_cast<double>(ex));
      } else if (occ > 0) {
        val = (static_cast<double>(occ) <= std::ceil(tf))
            ? std::max(1.0, std::ceil(tf))
            : std::max(tf, std::min(OnlineDualController::kSlotSec, static_cast<double>(occ)));
      }
      dst[e] = static_cast<float>(val);
    }
  }
  if (const char* rout = std::getenv("TRAFFIC_DUE_ROUTES_OUT")) {
    std::ofstream ofs(rout, std::ios::binary);
    if (ofs) {
      for (const auto& [aid, path] : g_online_dual.due_routes_out) {
        const uint32_t len = static_cast<uint32_t>(path.size());
        ofs.write(reinterpret_cast<const char*>(&aid), sizeof(uint32_t));
        ofs.write(reinterpret_cast<const char*>(&len), sizeof(uint32_t));
        if (len > 0) ofs.write(reinterpret_cast<const char*>(path.data()), static_cast<std::streamsize>(len * sizeof(uint32_t)));
      }
    }
  }
  if (const char* pout = std::getenv("TRAFFIC_DUE_PROFILE_OUT")) {
    std::ofstream ofs(pout, std::ios::binary);
    if (ofs) {
      const uint32_t k_out = static_cast<uint32_t>(K);
      ofs.write(reinterpret_cast<const char*>(&k_out), sizeof(uint32_t));
      ofs.write(reinterpret_cast<const char*>(&n_edges), sizeof(uint32_t));
      ofs.write(reinterpret_cast<const char*>(hat_t_all.data()),
                static_cast<std::streamsize>(hat_t_all.size() * sizeof(float)));
    }
  }
  std::vector<std::vector<size_t>> trips_by_slot(K);
  for (size_t i = 0; i < g_online_dual.wardrop_trips.size(); ++i) {
    const uint32_t s = std::min(g_online_dual.wardrop_trips[i].dep_slot, static_cast<uint32_t>(K - 1));
    trips_by_slot[s].push_back(i);
  }
  std::ofstream trips_csv;
  if (const char* tcsv = std::getenv("TRAFFIC_WARDROP_TRIPS_CSV")) {
    trips_csv.open(tcsv);
    if (trips_csv) trips_csv << "agent_id,start_step,end_step,actual_time_s,dijkstra_best_s,orig_edge,dest_edge\n";
  }
  double sum_actual = 0.0;
  double sum_gap = 0.0;
  double sum_gap_pos = 0.0;
  auto& ws = g_online_dual.cch_wss[0];
  for (size_t s = 0; s < K; ++s) {
    if (trips_by_slot[s].empty()) continue;
    const float* hat_s = hat_t_all.data() + s * n_edges;
    for (uint32_t u = 0; u < n_edges; ++u) {
      for (uint32_t ei = g_online_dual.cch_offsets[u]; ei < g_online_dual.cch_offsets[u + 1]; ++ei) {
        uint32_t v = g_online_dual.cch_targets[ei];
        g_online_dual.cch_wt_cs[ei] = static_cast<uint32_t>(std::max(1.0, std::min(1e7, static_cast<double>(hat_s[v]) * 100.0)));
      }
    }
    g_online_dual.cch_router.Customize(g_online_dual.cch_offsets, g_online_dual.cch_targets, g_online_dual.cch_wt_cs, omp_get_max_threads());
    for (size_t idx : trips_by_slot[s]) {
      const auto& tr = g_online_dual.wardrop_trips[idx];
      sum_actual += tr.actual_sec;
      uint32_t d_cs = g_online_dual.cch_router.QueryDistance(ws, tr.orig, tr.dest);
      if (d_cs < traffic::router::CchElimTreeRouter::kInfDist) {
        const double t_orig = (tr.orig < n_edges) ? static_cast<double>(hat_s[tr.orig]) : 0.0;
        const double t_min = t_orig + static_cast<double>(d_cs) * 0.01;
        const double diff = tr.actual_sec - t_min;
        sum_gap += diff;
        if (diff > 0.0) sum_gap_pos += diff;
        if (trips_csv) {
          trips_csv << tr.agent_id << "," << static_cast<uint32_t>(tr.dep_sec) << ","
                    << static_cast<uint32_t>(tr.dep_sec + tr.actual_sec) << ","
                    << tr.actual_sec << "," << t_min << "," << tr.orig << "," << tr.dest << "\n";
        }
      }
    }
  }
  const double eps_ue = (sum_actual > 0.0) ? (sum_gap / sum_actual) : 0.0;
  const double eps_ue_pos = (sum_actual > 0.0) ? (sum_gap_pos / sum_actual) : 0.0;
  g_online_dual.last_gap_pos = eps_ue_pos;
  std::cout << "[wardrop_diag] cch_built=" << g_online_dual.cch_built
            << " trips=" << g_online_dual.wardrop_trips.size()
            << " slots=" << K
            << " sum_actual=" << sum_actual
            << " sum_gap=" << sum_gap
            << " sum_gap_pos=" << sum_gap_pos
            << " eps_ue=" << eps_ue
            << " eps_ue_pos=" << eps_ue_pos << "\n";
  return eps_ue;
}

std::vector<traffic::EdgeID> OnlineDualDijkstra(
    uint32_t orig, uint32_t dest,
    const traffic::GraphView* gv,
    uint32_t n_edges,
    uint32_t cap_hold_edge,
    const std::vector<double>& weights) {
  if (!gv || orig >= n_edges || dest >= n_edges) return {};
  if (orig == dest) return {orig};
  thread_local std::vector<double> dist;
  thread_local std::vector<uint32_t> parent;
  thread_local std::vector<uint32_t> stamp;
  thread_local uint32_t cur_stamp = 0;
  if (dist.size() < n_edges) {
    dist.assign(n_edges, 1e18);
    parent.assign(n_edges, UINT32_MAX);
    stamp.assign(n_edges, 0);
  }
  ++cur_stamp;
  if (cur_stamp == 0) {
    std::fill(stamp.begin(), stamp.end(), 0);
    cur_stamp = 1;
  }
  using P = std::pair<double, uint32_t>;
  std::priority_queue<P, std::vector<P>, std::greater<P>> pq;
  dist[orig] = 0.0;
  parent[orig] = UINT32_MAX;
  stamp[orig] = cur_stamp;
  pq.push({0.0, orig});
  bool found = false;
  while (!pq.empty()) {
    auto [d, u] = pq.top();
    pq.pop();
    if (d > dist[u]) continue;
    if (u == dest) { found = true; break; }
    uint32_t beg = gv->row_ptr[u];
    uint32_t end = gv->row_ptr[u + 1];
    for (uint32_t k = beg; k < end; ++k) {
      uint32_t v = gv->col_ind[k];
      if (v >= n_edges || v == cap_hold_edge) continue;
      double nd = d + weights[v];
      if (stamp[v] != cur_stamp || nd < dist[v]) {
        dist[v] = nd;
        parent[v] = u;
        stamp[v] = cur_stamp;
        pq.push({nd, v});
      }
    }
  }
  if (!found) return {};
  std::vector<traffic::EdgeID> path;
  for (uint32_t cur = dest; cur != UINT32_MAX; cur = parent[cur]) {
    path.push_back(cur);
    if (cur == orig) break;
  }
  std::reverse(path.begin(), path.end());
  return path;
}
} // namespace

namespace traffic::core {

#if TRAFFIC_DISABLE_ROUTER_BPR
constexpr bool ROUTER_TRAFFIC_ENABLED = false;
#else
constexpr bool ROUTER_TRAFFIC_ENABLED = true;
#endif


#if TRAFFIC_ENABLE_ROUTER_PROFILE
constexpr bool ROUTER_PROFILE_ENABLED = true;
#else
constexpr bool ROUTER_PROFILE_ENABLED = false;
#endif


using traffic::common::net::RouteRequest;
using traffic::common::net::RouteResponse;

TrafficEngine::TrafficEngine()
    : is_initialized_(false), keep_running_(true), num_agents_(0),
      last_respawn_idx_(0), current_sim_time_(0.0f), last_mpr_tick_sim_sec_(0),
      routes_computed_(0), target_accel_(1000.0f),
      router_pool_(TRAFFIC_ROUTER_THREADS, true),
      kin_system_(agent_pool_, route_arena_) {
  mpr_requests_buffer_.reserve(4096);
  last_telemetry_time_ = std::chrono::steady_clock::now();
}

TrafficEngine::TrafficEngine(const std::vector<int> &router_cores)
    : is_initialized_(false), keep_running_(true), num_agents_(0),
      last_respawn_idx_(0), current_sim_time_(0.0f), last_mpr_tick_sim_sec_(0),
      routes_computed_(0), router_pool_(router_cores),
      kin_system_(agent_pool_, route_arena_) {
  mpr_requests_buffer_.reserve(4096);
}

TrafficEngine::~TrafficEngine() { Stop(); }

std::expected<void, std::string>
TrafficEngine::Init(const std::string &data_path,
                    const std::filesystem::path &scenario_path) {
  if (strict_so_config_.single_fifo_ignore_lanes) {
    if (!strict_so_config_.enabled ||
        strict_so_config_.buffer_mode != router::compute::StrictSoConfig::BufferMode::kCap) {
      return std::unexpected("Режим single_fifo_ignore_lanes требует strict_so=true и strict_so_buffer=cap");
    }
    if (scenario_path.empty()) {
      return std::unexpected("Режим single_fifo_ignore_lanes требует явный scenario_path");
    }
  }

  auto graph_status = router_manager_.LoadGraphs(data_path);
  if (!graph_status) {
    return std::unexpected(graph_status.error());
  }

  if (strict_so_config_.enabled &&
      strict_so_config_.buffer_mode ==
          router::compute::StrictSoConfig::BufferMode::kCap) {
    // Строгий CAP включается только после загрузки явного сценария с hold-ресурсом.
    // До LoadConfig проверка невозможна; блокировка выполняется ниже после парсинга.
  }

  auto mpr_transport = std::make_unique<common::net::InProcTransport>();
  auto router_transport = std::make_unique<common::net::InProcTransport>();

  // Link transports for zero-copy in-process communication
  mpr_transport->SetRemote(router_transport.get());
  router_transport->SetRemote(mpr_transport.get());

  mpr_ep_ =
      std::make_unique<common::net::TypedEndpoint<RouteRequest, RouteResponse>>(
          std::move(mpr_transport));
  router_ep_ =
      std::make_unique<common::net::TypedEndpoint<RouteResponse, RouteRequest>>(
          std::move(router_transport));

  mpr_engine_ = std::make_unique<decision_engine::MprEngine>();

  // Pre-build per-edge occupancy and lengths for PhysicsContext (avoids
  // geometry_store lookup per tick)
  size_t n_edges = static_cast<size_t>(router_manager_.num_edges());
  live_edge_volumes_.assign(n_edges, 0);
  max_live_volumes_.assign(n_edges, 0);
  router_manager_.SetLiveVolumes(live_edge_volumes_.data(), asf_);
  edge_lengths_cache_.resize(n_edges);
  queue_edge_volumes_ = std::make_unique<std::atomic<uint32_t>[]>(n_edges);
  for (size_t i = 0; i < n_edges; ++i) {
    edge_lengths_cache_[i] =
        router_manager_.get_edge_length(static_cast<traffic::EdgeID>(i));
    queue_edge_volumes_[i].store(0, std::memory_order_relaxed);
  }

  if (router_manager_.get_geometry_store()) {
    std::string sc_path = scenario_path.empty()
        ? data_path + "/../configs/simulation/scenario.yaml"
        : scenario_path.string();
    if (!std::filesystem::exists(sc_path) && scenario_path.empty()) {
      sc_path = "/home/lich/dev/bmstu/diplom-iu12/magistracy-diplom-iu12/configs/simulation/scenario.yaml";
    }
    bool loaded = hub_scenario_mgr_.LoadConfig(
        sc_path,
        router_manager_.get_geometry_store(),
        static_cast<uint32_t>(router_manager_.num_edges()));
    if (!loaded) {
      std::cerr << " [TrafficEngine] ВНИМАНИЕ: Сценарий " << sc_path << " НЕ загрузился!" << std::endl;
      if (!scenario_path.empty()) {
        return std::unexpected("Не удалось загрузить явно указанный сценарий: " + sc_path);
      }
    } else {
      std::cout << " [TrafficEngine] Сценарий " << sc_path << " успешно загружен (суточный профиль активен)." << std::endl;
    }
  }

  const auto *edge_attrs_ptr = router_manager_.get_edge_attributes_ptr();
  data_provider::StrictFifoGeometry::SetLaneEdgeAttrs(edge_attrs_ptr);
  static const bool lane_physics_enabled = []() {
    const char* env = std::getenv("TRAFFIC_LANE_PHYSICS");
    return env && std::atoi(env) != 0;
  }();
  const bool brick1_enabled = data_provider::PhysicsContext::IsBrick1PhysicsEnabled();
  if (brick1_enabled) {
    brick1_rate_fp_.resize(n_edges);
    brick1_max_burst_.resize(n_edges);
    brick1_credit_buf_.assign(n_edges, 0u);
    brick1_k_out_buf_.assign(n_edges, 0u);
  }
  edge_gate_capacities_.resize(n_edges);
  for (size_t e = 0; e < n_edges; ++e) {
    if (brick1_enabled && e != hub_scenario_mgr_.GetCapHoldEdge()) {
      const float len = edge_lengths_cache_[e];
      const uint32_t lanes_e = (edge_attrs_ptr != nullptr) ? std::max<uint32_t>(1u, edge_attrs_ptr[e].lanes) : 1u;
      const float t_free = (edge_attrs_ptr != nullptr && edge_attrs_ptr[e].t_free_base > 0.0f)
                               ? edge_attrs_ptr[e].t_free_base
                               : (len / 13.89f);
      const float v_free_ms = (t_free > 0.0f) ? (len / t_free) : 13.89f;
      const float v_free_kmh = v_free_ms * 3.6f;
      const float t_react = (v_free_kmh >= 80.0f) ? 1.6f : ((v_free_kmh >= 50.0f) ? 1.8f : 2.0f);
      const double q_lane = static_cast<double>(v_free_ms) /
                            (static_cast<double>(data_provider::PhysicsContext::kBrick1LJamM) +
                             static_cast<double>(v_free_ms) * static_cast<double>(t_react));
      const uint32_t rate_fp = static_cast<uint32_t>(
          std::llround(static_cast<double>(lanes_e) * q_lane *
                       static_cast<double>(1u << data_provider::PhysicsContext::kBrick1FracShift)));
      brick1_rate_fp_[e] = rate_fp;
      brick1_max_burst_[e] = std::max<uint32_t>(1u << data_provider::PhysicsContext::kBrick1FracShift, rate_fp);
      const uint32_t cap_jam = std::max<uint32_t>(
          1u, static_cast<uint32_t>(std::floor(
                  static_cast<double>(len) * static_cast<double>(lanes_e) /
                  static_cast<double>(data_provider::PhysicsContext::kBrick1LJamM))));
      edge_gate_capacities_[e] = (edge_attrs_ptr != nullptr)
                                     ? std::min(cap_jam, std::max<uint32_t>(1u, edge_attrs_ptr[e].jam_capacity))
                                     : cap_jam;
    } else if (lane_physics_enabled && e != hub_scenario_mgr_.GetCapHoldEdge()) {
      edge_gate_capacities_[e] = (edge_attrs_ptr != nullptr)
                                     ? std::max<uint32_t>(1u, edge_attrs_ptr[e].jam_capacity)
                                     : data_provider::ComputeSingleFifoGateCapacity(edge_lengths_cache_[e]);
    } else if (strict_so_config_.single_fifo_ignore_lanes) {
      const float len = edge_lengths_cache_[e];
      if (!std::isfinite(len) || len < 0.1f ||
          std::floor(static_cast<double>(len) / static_cast<double>(TRAFFIC_CAR_LENGTH_M)) >
              static_cast<double>(std::numeric_limits<uint32_t>::max() - 1u)) {
        return std::unexpected("Недопустимая длина ребра для single_fifo_ignore_lanes");
      }
      edge_gate_capacities_[e] = data_provider::ComputeSingleFifoGateCapacity(len);
    } else {
      edge_gate_capacities_[e] = std::max<uint32_t>(1, edge_attrs_ptr[e].jam_capacity);
    }
  }

  if (strict_so_config_.enabled &&
      strict_so_config_.buffer_mode ==
          router::compute::StrictSoConfig::BufferMode::kCap) {
    if (!hub_scenario_mgr_.GetStrictCapEnabled())
      return std::unexpected("Режим strict_so_buffer=cap требует scenario mode: strict_cap");
    if (!StrictCapDetector::SupportsSingleLane(edge_attrs_ptr,
            &router_manager_.get_view(), n_edges, edge_lengths_cache_.data(),
            strict_so_config_.single_fifo_ignore_lanes))
      return std::unexpected("Строгий CAP требует однополосный граф с допустимой геометрией и CSR");
    if (!hub_scenario_mgr_.HasValidStrictCapHold(
            static_cast<uint32_t>(router_manager_.num_edges()),
            &router_manager_.get_view(),
            router_manager_.get_edge_attributes_ptr(),
            strict_so_config_.single_fifo_ignore_lanes,
            std::span<const uint32_t>(edge_gate_capacities_)))
      return std::unexpected("Строгий CAP требует связанное ребро ожидания и положительную вместимость");
    strict_cap_hold_capacity_ = hub_scenario_mgr_.GetCapHoldCapacity();
    strict_cap_hold_edge_ = hub_scenario_mgr_.GetCapHoldEdge();
    strict_cap_hold_occupancy_ = 0;
    std::cout << " [TrafficEngine] Strict CAP hold resource: scenario="
              << std::filesystem::absolute(scenario_path.empty()
                     ? std::filesystem::path(data_path) / "../configs/simulation/scenario.yaml"
                     : scenario_path).lexically_normal().string()
              << " cap_hold_edge=" << strict_cap_hold_edge_
              << " cap_hold_capacity=" << strict_cap_hold_capacity_ << std::endl;
  }

  is_initialized_ = true;
  StartRouterWorker();
  return {};
}

void TrafficEngine::ResetState() {
  active_agents_.clear();
  active_agent_pos_.clear();
  // Закрываем приём перед отменой: обратные вызовы ещё обращаются к пакету
  // диспетчера, поэтому сначала разрешаем все принятые задачи, затем очищаем транспорт.
  const bool was_running = [&] {
    std::lock_guard<std::mutex> enqueue_lock(router_enqueue_mutex_);
    return keep_running_.exchange(false, std::memory_order_acq_rel);
  }();
  router_pool_.ClearTasks();
  router_pool_.SetPaused(false);
  if (router_worker_.joinable()) router_worker_.join();
  router_pool_.WaitForAll();

  // Allocate при новом выпуске обнуляет эпохи. Сохраняем верхнюю границу
  // предыдущих запросов, чтобы повторное использование ID не приняло старый ответ.
  for (const auto epoch : agent_pool_.route_epoch)
    route_epoch_floor_ = std::max(route_epoch_floor_, epoch);
  std::fill(agent_pool_.route_epoch.begin(), agent_pool_.route_epoch.end(), route_epoch_floor_);
  std::fill(agent_pool_.is_waiting_route.begin(), agent_pool_.is_waiting_route.end(), 0);
  if (router_ep_) router_ep_->Clear();
  if (mpr_ep_) mpr_ep_->Clear();

  route_arena_.agent_spans.clear();
  route_arena_.flat_edges.clear();
  route_arena_.flat_etas_sec.clear();
  route_arena_.flat_exit_sec.clear();

  if constexpr (ROUTER_TRAFFIC_ENABLED) {
    auto* vol_mgr = router_manager_.get_volume_manager();
    if (vol_mgr) {
      router_manager_.ClearForecast();
    }
  }

  num_agents_ = 0;
  last_respawn_idx_ = 0;
  routes_computed_.store(0);
  total_visited_nodes_.store(0);
  total_route_cycles_.store(0);
  profiled_routes_count_.store(0);
  total_completed_routes_ = 0;
  completed_travel_time_sec_ = 0.0;
  completed_travel_time_sq_sec2_ = 0.0;
  completed_travel_time_count_ = 0;
  completed_demand_time_sec_ = 0.0;
  completed_external_wait_sec_ = 0.0;
  requested_trips_ = 0;
  // Конфигурация demand tape задаётся до SpawnAgents и должна пережить сброс
  // физического состояния. Сбрасываем только счётчики и курсоры текущего запуска.
  demand_tape_agent_next_.clear();
  demand_tape_backlog_.clear();
  demand_tape_nonempty_agents_.clear();
  forecast_invalidated_for_single_fifo_ = false;
  demand_tape_recorded_events_ = 0;
  demand_tape_due_events_ = 0;
  demand_tape_dispatched_events_ = 0;
  demand_tape_pending_events_ = demand_tape_replay_ ? demand_tape_loaded_events_ : 0;
  demand_tape_tape_index_ = 0;
  initial_demand_hash_ = 0;
  demand_sequence_hash_ = 14695981039346656037ull;
  teleported_jam_count_ = 0;
  strict_so_cap_cycle_ticks_.store(0, std::memory_order_relaxed);
  strict_so_cap_teleport_ticks_.store(0, std::memory_order_relaxed);
  strict_so_cap_heads_released_ = 0;
  strict_so_cap_returns_ = 0;
  strict_cap_hold_occupancy_ = 0;
  strict_cap_trace_ = {};
  trip_request_sim_time_.clear();
  trip_requested_.clear();
  trip_finished_.clear();
  trip_started_.clear();
  waiting_admission_.clear();
  admission_queue_.clear();
  total_successful_routes_ = 0;
  total_failed_routes_ = 0;
  total_discarded_routes_ = 0;
  total_stale_routes_ = 0;
  total_stale_initial_routes_ = 0;
  total_stale_reroute_routes_ = 0;
  total_reroute_retries_ = 0;
  total_reroute_terminal_failures_ = 0;
  reroute_contexts_.clear();
  suppress_mpr_.clear();
  suppressed_mpr_progress_.clear();
  reroute_count_.store(0);
  total_spawns_.store(0);
  tti_count_.store(0);
  tti_sum_ = 0.0;
  tti_sq_sum_ = 0.0;
  lifetime_tti_count_ = 0;
  lifetime_tti_sum_ = 0.0;
  lifetime_tti_sq_sum_ = 0.0;
  planned_vs_actual_lifetime_sum_ = 0.0;
  planned_vs_actual_sum_ = 0.0;
  forecast_build_count_ = 0;
  forecast_attempt_count_ = 0;
  forecast_valid_count_ = 0;
  forecast_invalid_count_ = 0;
  forecast_limited_count_ = 0;
  forecast_publish_count_ = 0;
  forecast_publish_failure_count_ = 0;
  forecast_approximation_limited_count_ = 0;
  forecast_build_wall_time_ms_ = 0.0;
  forecast_last_invalid_reason_.clear();
  forecast_last_diagnostics_ = {};
  current_sim_time_ = 0.0f;
  last_mpr_tick_sim_sec_ = 0;

  std::fill(live_edge_volumes_.begin(), live_edge_volumes_.end(), 0);
  std::fill(max_live_volumes_.begin(), max_live_volumes_.end(), 0);
  if (queue_edge_volumes_) {
    for (size_t i = 0; i < router_manager_.num_edges(); ++i) {
      queue_edge_volumes_[i].store(0, std::memory_order_relaxed);
    }
  }
  std::fill(agent_pool_.status.begin(), agent_pool_.status.end(), data_provider::AgentStatus::INACTIVE);
  std::fill(agent_pool_.in_queue.begin(), agent_pool_.in_queue.end(), 0);
  std::fill(agent_pool_.spillback_wait_position.begin(), agent_pool_.spillback_wait_position.end(),
            data_provider::AgentPool::kNoSpillbackWaitPosition);
  agent_pool_.spillback_wait_queue.clear();
  agent_pool_.cap_hold_queue.clear();
  agent_pool_.transition_queue.clear();
  agent_pool_.virtual_buffer_queue.clear();
  std::fill(trip_free_flow_sec_.begin(), trip_free_flow_sec_.end(), 0.0f);
  std::fill(trip_planned_sec_.begin(), trip_planned_sec_.end(), 0.0f);
  std::fill(trip_spawn_sim_time_.begin(), trip_spawn_sim_time_.end(), 0.0f);

  if (num_agents_ > 0) {
    const size_t arena_cap = std::min<size_t>(static_cast<size_t>(num_agents_) * 64, 64ULL * 1024 * 1024);
    route_arena_.flat_edges.reserve(arena_cap);
    route_arena_.flat_etas_sec.reserve(arena_cap);
  }

  // Restart router worker if it was running
  if (was_running) {
    keep_running_ = true;
    StartRouterWorker();
  }
}

void TrafficEngine::SpawnAgents(uint32_t num_agents, uint16_t asf,
                                const std::vector<double> &wp_probs,
                                uint32_t seed) {
  if (!is_initialized_)
    return;

  if (demand_tape_replay_) {
    for (const auto &ev : demand_tape_.events) {
      if (ev.agent_id >= num_agents) {
        throw std::runtime_error("logical agent_id demand tape вне пула");
      }
    }
  }

  ResetState();
  if (num_agents != 0 &&
      ((!demand_tape_replay_ && route_epoch_floor_ >= std::numeric_limits<uint32_t>::max() - 1u) ||
       (demand_tape_replay_ && route_epoch_floor_ == std::numeric_limits<uint32_t>::max())))
    throw std::overflow_error("Исчерпаны эпохи маршрутов после сброса");
  num_agents_ = num_agents;
  asf_ = asf;
  router_manager_.SetLiveVolumes(live_edge_volumes_.data(), asf_);

  std::vector<RouteRequest> initial_requests;

  if (demand_tape_replay_) {
    // Воспроизведение не вызывает ScenarioGenerator: все поездки должны
    // происходить только из immutable событий загруженной ленты.
    agent_pool_.Allocate(num_agents);
    demand_tape_agent_next_.assign(num_agents, 0);
    demand_tape_backlog_.assign(num_agents, {});
  } else {
    data_provider::ScenarioGenerator::SpawnRandomAgents(
        agent_pool_, num_agents,
        static_cast<uint32_t>(router_manager_.num_edges()), asf, initial_requests,
        &hub_scenario_mgr_, static_cast<uint32_t>(current_sim_time_), wp_probs,
        seed);
  }

  // Номер первой новой заявки больше всех номеров предыдущего поколения.
  for (auto& epoch : agent_pool_.route_epoch) epoch += route_epoch_floor_;
  for (auto& request : initial_requests) request.epoch = agent_pool_.route_epoch[request.agent_id];
  trip_epoch_.assign(num_agents, 0);
  trip_priority_meta_.assign(num_agents, {});

  // RouteArena resizes automatically in UpdateRoute

  // Allocate per-agent trip tracking buffers
  trip_free_flow_sec_.assign(num_agents, 0.0f);
  trip_planned_sec_.assign(num_agents, 0.0f);
  trip_spawn_sim_time_.assign(num_agents, 0.0f);
  trip_request_sim_time_.assign(num_agents, 0.0f);
  trip_requested_.assign(num_agents, 0);
  trip_finished_.assign(num_agents, 0);
  trip_started_.assign(num_agents, 0);
  suppress_mpr_.assign(num_agents, 0);
  suppressed_mpr_progress_.assign(num_agents, 0);
  waiting_admission_.assign(num_agents, 0);
  admission_queue_.clear();
  admission_queue_.reserve(num_agents);
  respawn_generator_.seed(seed ^ 0x9E3779B9u);
  initial_demand_hash_ = 14695981039346656037ull;

  if (demand_tape_replay_) {
    // В тестовом deterministic-режиме due-записи раскрываются в Step(0/1)
    // model-time фазе; async DispatchReplayDueEvents здесь запрещён.
    if (!deterministic_route_injection_for_test_)
      DispatchReplayDueEvents();
  } else {
    for (const auto &request : initial_requests) {
      RecordDemandRequest(request, static_cast<double>(current_sim_time_));
      trip_requested_[request.agent_id] = 1;
      ++requested_trips_;
      const auto mix = [this](uint32_t value) {
        for (int byte = 0; byte < 4; ++byte) {
          const auto part = static_cast<uint8_t>((value >> (byte * 8)) & 0xffu);
          initial_demand_hash_ ^= part;
          initial_demand_hash_ *= 1099511628211ull;
          demand_sequence_hash_ ^= part;
          demand_sequence_hash_ *= 1099511628211ull;
        }
      };
      mix(request.agent_id);
      mix(request.num_waypoints);
      for (uint8_t w = 0; w < request.num_waypoints; ++w) mix(request.waypoints[w]);
      mix(request.asf);
      mix(static_cast<uint32_t>(current_sim_time_));
    }
  }

  // Первые запросы используют выбранный режим поля при нулевой физической
  // загрузке: агенты ещё не допущены в сеть.
  router_manager_.SetLiveVolumes(live_edge_volumes_.data(), asf_);
  router_manager_.UpdateOracleField(static_cast<uint32_t>(current_sim_time_));
  if (!demand_tape_replay_ && !initial_requests.empty()) {
    mpr_ep_->Send(initial_requests);
    if (demand_tape_writer_)
      demand_tape_dispatched_events_ += initial_requests.size();
  }

  for (uint32_t i = 0; i < num_agents; ++i) {
    float length = router_manager_.get_edge_length(agent_pool_.current_edge[i]);
    agent_pool_.inv_edge_length_m[i] =
        (length > 0.001f) ? (1.0f / length) : 1.0f;
  }
}

void TrafficEngine::Warmup(const std::atomic<bool> *abort_flag) {
  if (!is_initialized_)
    return;

  auto last_progress = std::chrono::steady_clock::now();
  while (GetWaitingSpawnAgents() > 0) {
    if (abort_flag && !abort_flag->load())
      break;

    HandleResponses();
    const auto now = std::chrono::steady_clock::now();
    if (now - last_progress >= std::chrono::seconds(5)) {
      std::cout << "[warmup] вычислено=" << GetRoutesComputed()
                << " ожидают=" << GetWaitingSpawnAgents() << std::endl;
      last_progress = now;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  BuildAndPublishForecast();
  router_manager_.SetLiveVolumes(live_edge_volumes_.data(), asf_);
  router_manager_.UpdateOracleField(static_cast<uint32_t>(current_sim_time_));
}

void TrafficEngine::Warmup(uint32_t num_agents,
                           const std::atomic<bool> *abort_flag) {
  SpawnAgents(num_agents, 50);
  Warmup(abort_flag);
}

void TrafficEngine::Run() {
  keep_running_ = true;
  const float dt = 0.1f; // High-precision 100ms physics steps

  while (keep_running_) {
    auto tick_start = std::chrono::steady_clock::now();

    Step(dt);
    UpdateTelemetry();

    // Throttling Logic
    auto tick_end = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        tick_end - tick_start);

    float accel = target_accel_.load();
    if (accel > 0.0f) {
      auto target_micros = static_cast<long long>((dt / accel) * 1000000.0f);
      if (elapsed.count() < target_micros) {
        std::this_thread::sleep_for(
            std::chrono::microseconds(target_micros - elapsed.count()));
      }
    } else {
      // Paused: idle wait
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
}

void TrafficEngine::UpdateTelemetry() {
  if (!telemetry_worker_)
    return;

  auto now = std::chrono::steady_clock::now();
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      now - last_telemetry_time_);

  // Throttle telemetry collection based on telemetry_fps_
  float interval_ms = 1000.0f / std::max(1.0f, telemetry_fps_.load());
  if (elapsed.count() < interval_ms)
    return;

  auto &buffer = telemetry_worker_->GetInactiveBuffer();
  buffer.clear();

  // Copy only active agents (SoA to AoS conversion for network)
  for (uint32_t i = 0; i < num_agents_; ++i) {
    if (agent_pool_.IsDriving(i)) {
      common::net::AgentState state;
      state.agent_id = i;
      state.current_edge = agent_pool_.current_edge[i];
      state.pos_meters = agent_pool_.pos_meters[i];
      buffer.push_back(state);
    }
  }

  common::net::TelemetryHeader header;
  header.tick_id = static_cast<uint32_t>(current_sim_time_ * 10); // 0.1s ticks
  header.current_sim_time = current_sim_time_;
  header.num_agents = static_cast<uint32_t>(buffer.size());

  // TPS calculation
  header.current_tps = 1000.0f / elapsed.count();

  telemetry_worker_->Publish(header);
  last_telemetry_time_ = now;
}
void TrafficEngine::Step(float dt) {
  if (!is_initialized_)
    return;
  if (!std::isfinite(dt) || dt < 0.0f)
    throw std::invalid_argument("TrafficEngine::Step получил недопустимый dt");
  if (priority_merge_enabled_) PreflightPriorityState();

  float old_sim_time = current_sim_time_;

  // Phase 1: Locomotion with Sub-Stepping (Quantum Teleportation Prevention)
  const float MAX_SAFE_DT = 1.0f;
  int sub_steps = std::max(1, static_cast<int>(std::ceil(dt / MAX_SAFE_DT)));
  float actual_dt = dt / static_cast<float>(sub_steps);

  std::vector<uint32_t> completed_agents_buf;

  static const bool prof_enabled = (std::getenv("TRAFFIC_PROFILE") != nullptr);
  static uint64_t prof_ticks = 0;
  static double prof_kin_ms = 0, prof_v2_ms = 0, prof_rest_ms = 0;
  const auto t_step0 = std::chrono::steady_clock::now();

  for (int i = 0; i < sub_steps; ++i) {
    auto ctx = MakePhysicsContext(static_cast<uint32_t>(current_sim_time_));
    ctx.completed_agents_out = &completed_agents_buf;
    ctx.active_agents = &active_agents_;

    static const bool trace_1000s = []() {
      const char* env = std::getenv("TRAFFIC_TRACE_1000S");
      return env && std::atoi(env) != 0;
    }();
    static std::ofstream trace1000_ofs;
    struct TrSnap { uint32_t id; uint32_t edge; uint32_t next_edge; float pos; uint32_t occ; float speed; };
    std::vector<TrSnap> tr_snaps;
    if (trace_1000s && current_sim_time_ <= 1000.0) {
      if (!trace1000_ofs.is_open()) {
        trace1000_ofs.open("/var/tmp/scratch/so-bugfix-build-wardrop-exact/trace_1pct_1000s.csv");
        trace1000_ofs << "step,agent_id,edge_id,next_edge_id,length_m,t_free_s,occ,t_hyp_occ0,t_hyp_occ,speed_mps,pos_before_m,pos_after_m,in_transition_q,moved_to_next_edge,finished,lane_or_cap_blocked_reason\n";
      }
      tr_snaps.reserve(active_agents_.size());
      for (uint32_t aid : active_agents_) {
        if (aid >= agent_pool_.Size() || !agent_pool_.IsActive(aid)) continue;
        const uint32_t e = agent_pool_.current_edge[aid];
        const auto r = route_arena_.GetRoute(aid);
        const uint32_t prog = agent_pool_.route_progress_idx[aid];
        const uint32_t ne = (prog + 1 < r.size()) ? r[prog + 1] : UINT32_MAX;
        const uint32_t occ = (e < live_edge_volumes_.size()) ? live_edge_volumes_[e] : 0U;
        tr_snaps.push_back({aid, e, ne, agent_pool_.pos_meters[aid], occ, agent_pool_.velocity_mps[aid]});
      }
    }

    static const bool trace_first_trip = []() {
      const char* env = std::getenv("TRAFFIC_TRACE_FIRST_TRIP");
      return env && std::atoi(env) != 0;
    }();
    static uint32_t trace_id = UINT32_MAX;
    static bool trace_done = false;
    static std::ofstream trace_ofs;
    static double trace_start_t = 0.0;
    uint32_t tr_edge_before = UINT32_MAX;
    uint32_t tr_next_edge = UINT32_MAX;
    float tr_pos_before = 0.0f;
    uint32_t tr_occ_before = 0;
    float tr_speed_before = 0.0f;
    if (trace_first_trip && !trace_done) {
      if (trace_id == UINT32_MAX && !active_agents_.empty()) {
        trace_id = active_agents_[0];
        trace_start_t = current_sim_time_;
        trace_ofs.open("/var/tmp/scratch/so-bugfix-build-wardrop-exact/single_trip_trace.csv");
        trace_ofs << "step,agent_id,edge_id,next_edge_id,length_m,t_free_s,occ,t_hyp_occ0,t_hyp_occ,speed_mps,pos_before_m,pos_after_m,in_transition_q,moved_to_next_edge,finished,lane_or_cap_blocked_reason\n";
      }
      if (trace_id != UINT32_MAX && trace_id < agent_pool_.Size() && agent_pool_.IsActive(trace_id)) {
        tr_edge_before = agent_pool_.current_edge[trace_id];
        tr_pos_before = agent_pool_.pos_meters[trace_id];
        tr_occ_before = (tr_edge_before < live_edge_volumes_.size()) ? live_edge_volumes_[tr_edge_before] : 0U;
        tr_speed_before = agent_pool_.velocity_mps[trace_id];
        const auto tr_r = route_arena_.GetRoute(trace_id);
        const uint32_t tr_prog = agent_pool_.route_progress_idx[trace_id];
        if (tr_prog + 1 < tr_r.size()) tr_next_edge = tr_r[tr_prog + 1];
      }
    }

    const auto t_k0 = std::chrono::steady_clock::now();
    if (data_provider::PhysicsContext::IsBrick1PhysicsEnabled() &&
        !brick1_rate_fp_.empty() && brick1_rate_fp_.size() == ctx.edge_count) {
      if (brick1_remaining_dt_buf_.size() != agent_pool_.Size()) {
        brick1_remaining_dt_buf_.assign(agent_pool_.Size(), 0.0f);
      }
      #pragma omp parallel for schedule(static) if(ctx.edge_count >= 4096)
      for (uint32_t e = 0; e < ctx.edge_count; ++e) {
        const uint32_t rate_scaled = (actual_dt == 1.0f)
            ? brick1_rate_fp_[e]
            : static_cast<uint32_t>(std::llround(static_cast<double>(brick1_rate_fp_[e]) * static_cast<double>(actual_dt)));
        const uint32_t c = std::min(brick1_max_burst_[e], brick1_credit_buf_[e] + rate_scaled);
        brick1_credit_buf_[e] = c;
        brick1_k_out_buf_[e] = (c >> data_provider::PhysicsContext::kBrick1FracShift);
      }
      ctx.brick1_physics_enabled = true;
      ctx.brick1_rate_fp = brick1_rate_fp_.data();
      ctx.brick1_max_burst = brick1_max_burst_.data();
      ctx.brick1_credit = brick1_credit_buf_.data();
      ctx.brick1_k_out = brick1_k_out_buf_.data();
      ctx.brick1_remaining_dt = brick1_remaining_dt_buf_.data();
      ctx.brick1_remaining_dt_size = brick1_remaining_dt_buf_.size();
    }
    if (!kin_system_.AdvanceKinematics(actual_dt, ctx))
      throw std::logic_error("Строгий CAP отклонил снимок до физического движения");
    const auto t_k1 = std::chrono::steady_clock::now();
    if (prof_enabled) prof_kin_ms += std::chrono::duration<double, std::milli>(t_k1 - t_k0).count();
    if (ctx.strict_cap_enabled)
      ctx.current_time_sec = static_cast<uint32_t>(current_sim_time_ + actual_dt);
    const auto t_v0 = std::chrono::steady_clock::now();
    static const bool lane_physics_enabled = []() {
      const char* env = std::getenv("TRAFFIC_LANE_PHYSICS");
      return env && std::atoi(env) != 0;
    }();
    if (lane_physics_enabled) {
      if (lane_credit_buf_.size() != ctx.edge_count) {
        lane_credit_buf_.assign(ctx.edge_count, 0.0);
        lane_credit_last_time_.assign(ctx.edge_count, static_cast<double>(current_sim_time_));
      }
      ctx.lane_credit = lane_credit_buf_.data();
      ctx.lane_credit_last_time = lane_credit_last_time_.data();
      ctx.lane_credit_now = static_cast<double>(current_sim_time_) + static_cast<double>(actual_dt);
    }
    if (strict_so_config_.strict_priority_round_v2) {
      StepStrictPriorityRoundV2(ctx);
    } else {
      if (kin_system_.ProcessTransitions(ctx) == data_provider::KinematicsSystem::kInvalidStrictTransition)
        throw std::logic_error("Строгий CAP отклонил снимок перед переходами");
    }
    const auto t_v1 = std::chrono::steady_clock::now();
    if (prof_enabled) prof_v2_ms += std::chrono::duration<double, std::milli>(t_v1 - t_v0).count();
    current_sim_time_ += actual_dt;

    if (trace_1000s && !tr_snaps.empty() && trace1000_ofs.is_open()) {
      const auto* attrs = router_manager_.get_edge_attributes_ptr();
      for (const auto& s : tr_snaps) {
        const bool fin = (std::find(completed_agents_buf.begin(), completed_agents_buf.end(), s.id) != completed_agents_buf.end());
        const uint32_t e_after = agent_pool_.current_edge[s.id];
        const float pos_after = agent_pool_.pos_meters[s.id];
        const bool moved = (!fin && e_after != s.edge);
        const float elen = (s.edge < edge_lengths_cache_.size()) ? edge_lengths_cache_[s.edge] : 0.0f;
        const float tf = (attrs && s.edge < ctx.edge_count) ? attrs[s.edge].t_free_base : 0.0f;
        float th0 = tf, tho = tf;
        if (attrs && s.edge < ctx.edge_count) {
          const auto& a = attrs[s.edge];
          const float jv = traffic::physics::DavidsonJByClass(a.highway_class);
          th0 = traffic::physics::ComputeHyperbolicTravelTime(0.0f, tf, a.visual_capacity, a.jam_capacity, jv);
          tho = traffic::physics::ComputeHyperbolicTravelTime(static_cast<float>(s.occ), tf, a.visual_capacity, a.jam_capacity, jv);
        }
        const int in_tq = (!fin && !moved && pos_after + 1e-4f >= elen) ? 1 : 0;
        trace1000_ofs << static_cast<uint32_t>(current_sim_time_) << "," << s.id << ","
                      << s.edge << "," << s.next_edge << "," << elen << "," << tf << ","
                      << s.occ << "," << th0 << "," << tho << "," << s.speed << ","
                      << s.pos << "," << pos_after << "," << in_tq << ","
                      << (moved ? 1 : 0) << "," << (fin ? 1 : 0) << ",none\n";
      }
      if (current_sim_time_ > 1000.0) trace1000_ofs.close();
    }

    if (trace_first_trip && !trace_done && trace_id != UINT32_MAX && tr_edge_before != UINT32_MAX) {
      const bool tr_fin = (std::find(completed_agents_buf.begin(), completed_agents_buf.end(), trace_id) != completed_agents_buf.end());
      const uint32_t tr_edge_after = agent_pool_.current_edge[trace_id];
      const float tr_pos_after = agent_pool_.pos_meters[trace_id];
      const bool tr_moved = (!tr_fin && tr_edge_after != tr_edge_before);
      const auto* attrs = router_manager_.get_edge_attributes_ptr();
      const float elen = (tr_edge_before < edge_lengths_cache_.size()) ? edge_lengths_cache_[tr_edge_before] : 0.0f;
      const float tf = (attrs && tr_edge_before < ctx.edge_count) ? attrs[tr_edge_before].t_free_base : 0.0f;
      float th0 = tf, tho = tf;
      if (attrs && tr_edge_before < ctx.edge_count) {
        const auto& a = attrs[tr_edge_before];
        const float jv = traffic::physics::DavidsonJByClass(a.highway_class);
        th0 = traffic::physics::ComputeHyperbolicTravelTime(0.0f, tf, a.visual_capacity, a.jam_capacity, jv);
        tho = traffic::physics::ComputeHyperbolicTravelTime(static_cast<float>(tr_occ_before), tf, a.visual_capacity, a.jam_capacity, jv);
      }
      const int in_tq = (!tr_fin && !tr_moved && tr_pos_after + 1e-4f >= elen) ? 1 : 0;
      trace_ofs << static_cast<uint32_t>(current_sim_time_) << "," << trace_id << ","
                << tr_edge_before << "," << tr_next_edge << "," << elen << "," << tf << ","
                << tr_occ_before << "," << th0 << "," << tho << "," << tr_speed_before << ","
                << tr_pos_before << "," << tr_pos_after << "," << in_tq << ","
                << (tr_moved ? 1 : 0) << "," << (tr_fin ? 1 : 0) << ",none\n";
      if (tr_fin) {
        const auto tr_r = route_arena_.GetRoute(trace_id);
        double s_tf = 0.0, s_th1 = 0.0, s_ceil = 0.0;
        for (uint32_t e : tr_r) {
          const float etf = (attrs && e < ctx.edge_count) ? attrs[e].t_free_base : 0.0f;
          s_tf += etf;
          s_ceil += std::max(1.0, std::ceil(static_cast<double>(etf)));
          if (attrs && e < ctx.edge_count) {
            const auto& a = attrs[e];
            s_th1 += traffic::physics::ComputeHyperbolicTravelTime(1.0f, etf, a.visual_capacity, a.jam_capacity,
                traffic::physics::DavidsonJByClass(a.highway_class));
          }
        }
        trace_ofs << "# SUMMARY agent_id=" << trace_id << " num_edges=" << tr_r.size()
                  << " actual_time_s=" << (current_sim_time_ - trace_start_t)
                  << " sum_t_free=" << s_tf << " sum_t_hyp_occ1=" << s_th1
                  << " sum_ceil_t_free=" << s_ceil << "\n";
        trace_ofs.close();
        trace_done = true;
      }
    }

    // Один источник завершений включает и физическую сеть, и виртуальный буфер.
    total_completed_routes_ += completed_agents_buf.size();
    // Process completed agents for TTI calculation
    if (!completed_agents_buf.empty()) {
      double local_tti_sum = 0.0;
      double local_tti_sq_sum = 0.0;
      double local_pva_sum = 0.0;
      uint32_t local_tti_count = 0;

      for (uint32_t agent_id : completed_agents_buf) {
        trip_finished_[agent_id] = 1;
        if (reroute_contexts_.erase(agent_id) != 0) ++total_reroute_terminal_failures_;
        suppress_mpr_[agent_id] = 0;
        completed_demand_time_sec_ += std::max(0.0f, current_sim_time_ - trip_request_sim_time_[agent_id]);
        completed_external_wait_sec_ += std::max(0.0f, trip_spawn_sim_time_[agent_id] - trip_request_sim_time_[agent_id]);
        float free_flow = trip_free_flow_sec_[agent_id];
        float planned = trip_planned_sec_[agent_id];
        float real_time = current_sim_time_ - trip_spawn_sim_time_[agent_id];

        if (real_time > 0.0f) {
          g_online_dual.RecordTripFinishById(agent_id,
                                             static_cast<double>(trip_spawn_sim_time_[agent_id]),
                                             static_cast<double>(real_time));
          const double completed_time = static_cast<double>(real_time);
          completed_travel_time_sec_ += completed_time;
          completed_travel_time_sq_sec2_ += completed_time * completed_time;
          extern std::vector<float> g_completed_trip_sec;
          extern double g_completed_tkin_sum;
          extern uint64_t g_completed_tkin_cnt;
          g_completed_trip_sec.push_back(real_time);
          if (free_flow > 0.0f) {
            g_completed_tkin_sum += static_cast<double>(free_flow);
            ++g_completed_tkin_cnt;
          }
          traffic::core::RecordB3XrayTripFinish(agent_id, real_time, free_flow);
          ++completed_travel_time_count_;
        }

        if (free_flow > 1.0f && real_time > 1.0f) {
          const double trip_tti = static_cast<double>(real_time / free_flow);
          local_tti_sum += trip_tti;
          local_tti_sq_sum += trip_tti * trip_tti;
          float p_denom = (planned > 1.0f) ? planned : free_flow;
          local_pva_sum += static_cast<double>(real_time / p_denom);
          local_tti_count++;
        }
      }

      if (local_tti_count > 0) {
        tti_count_.fetch_add(local_tti_count, std::memory_order_relaxed);
        lifetime_tti_count_ += local_tti_count;
        // Only the engine step thread writes these cumulative travel observations.
        tti_sum_ += local_tti_sum;
        tti_sq_sum_ += local_tti_sq_sum;
        lifetime_tti_sum_ += local_tti_sum;
        lifetime_tti_sq_sum_ += local_tti_sq_sum;
        planned_vs_actual_lifetime_sum_ += local_pva_sum;
        planned_vs_actual_sum_ += local_pva_sum;
      }
      completed_agents_buf.clear();
    }
    // Допуск относится уже к новому времени: выпущенный агент не едет
    // задним числом в только что завершившемся физическом подшаге.
    HandleResponses();
    if (const char* env_sf = std::getenv("TRAFFIC_ORACLE_SINGLE_FIFO_COST"); env_sf && std::atoi(env_sf) > 0) {
    if (auto* or_ptr = router_manager_.GetOracleRouter()) {
      or_ptr->SetSingleFifoCapacities(edge_gate_capacities_.data(), edge_gate_capacities_.size(), true);
    }
  }
  if (!strict_so_config_.strict_priority_round_v2 &&
        ctx.strict_cap_enabled && !test_strict_cap_release_disabled_ &&
        i + 1 == sub_steps && dt > 0.0f) {
      // Проверяем дедлок после обычных переходов и допуска на дорогу.
      ctx.current_time_sec = static_cast<uint32_t>(current_sim_time_);
      ctx.strict_cap_cycle_detected = StrictSoDetectWaitForCycle();
      if (ctx.strict_cap_cycle_detected)
        strict_so_cap_cycle_ticks_.fetch_add(1, std::memory_order_relaxed);
      kin_system_.ProcessStrictCap(dt, ctx);
    }
  }

  if (prof_enabled) {
    const auto t_step1 = std::chrono::steady_clock::now();
    const double total_ms = std::chrono::duration<double, std::milli>(t_step1 - t_step0).count();
    prof_rest_ms += total_ms;
    ++prof_ticks;
    if (prof_ticks % 50 == 0) {
      std::fprintf(stderr, "[PROF] ticks=%llu avg_total=%.2fms avg_kin=%.2fms avg_v2=%.2fms avg_rest=%.2fms active=%zu\n",
                   (unsigned long long)prof_ticks, prof_rest_ms / 50.0, prof_kin_ms / 50.0, prof_v2_ms / 50.0,
                   (prof_rest_ms - prof_kin_ms - prof_v2_ms) / 50.0, active_agents_.size());
      prof_kin_ms = prof_v2_ms = prof_rest_ms = 0.0;
    }
  }
  // Пустой путь физического агента — нарушение состояния, не скрытый финиш.
  for (const uint32_t i : active_agents_) {
    const auto status = agent_pool_.status[i];
    if ((status == data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
         status == data_provider::AgentStatus::ACTIVE_QUEUE) &&
        agent_pool_.is_waiting_route[i] == 0 &&
        route_arena_.GetRoute(i).empty()) {
      throw std::logic_error("Физический агент без маршрута: " + std::to_string(i));
    }
  }

  // Phase 2: Decision Making (MPR - Mesoscopic Path Rerouting)
  uint32_t sim_sec = static_cast<uint32_t>(current_sim_time_);
  while (!test_mpr_disabled_ && sim_sec > last_mpr_tick_sim_sec_) {
    last_mpr_tick_sim_sec_++;
    // Допустим, роутер держит 4000 QPS.
    // ticks_per_real_sec = 25.0f * (accel / 10.0f);
    // tokens_this_tick = 4000 / ticks_per_real_sec;
    float accel = target_accel_.load();
    int reroute_tokens =
        std::max(1, static_cast<int>(4000.0f / (25.0f * (accel / 10.0f))));

    mpr_requests_buffer_.clear();
    CollectRerouteRetries(last_mpr_tick_sim_sec_, reroute_tokens);
    const auto retries = mpr_requests_buffer_.size();
    mpr_engine_->Tick(last_mpr_tick_sim_sec_, agent_pool_, route_arena_,
                      mpr_requests_buffer_, reroute_tokens, suppress_mpr_, suppressed_mpr_progress_);
    auto requests = std::span(mpr_requests_buffer_).subspan(retries);
    RegisterRerouteRequests(requests);

    if (!mpr_requests_buffer_.empty()) {
      // Старый ALT-путь остаётся забронирован до успешной замены: при отказе
      // роутера физический агент продолжает движение по нему.
      mpr_ep_->Send(mpr_requests_buffer_);
    }
  }

  // Сдвигаем окно времени в корзинках, чтобы зачистить прошедший трафик
  if constexpr (ROUTER_TRAFFIC_ENABLED) {
    auto vol_mgr = router_manager_.get_volume_manager();
    if (vol_mgr) {
      vol_mgr->advance_time(static_cast<uint32_t>(old_sim_time),
                            static_cast<uint32_t>(current_sim_time_));
    }
  }

  // Запросы MPR уже отправлены выше. Новый буфер содержит только новый спрос,
  // иначе последний пакет MPR отправлялся повторно даже при respawn=false.
  mpr_requests_buffer_.clear();
  if (demand_tape_replay_) {
    if (!deterministic_route_injection_for_test_) {
      DispatchReplayDueEvents();
    }
  }
  // Phase 2.5: Diurnal Active Volume Control & Zero-Teleportation Trip Chaining
  if (diurnal_profile_enabled_.load() && !demand_tape_replay_ && !test_respawn_disabled_) {
    auto &rec_gen = respawn_generator_;

    uint32_t current_active = GetDrivingAgents() + GetReroutingAgents() + GetWaitingSpawnAgents() + GetWaitingAdmissionAgents() + GetVirtualBufferAgents();
    float target_ratio = hub_scenario_mgr_.GetTargetActiveRatio(static_cast<uint32_t>(current_sim_time_));
    uint32_t target_active = static_cast<uint32_t>(std::round(num_agents_ * target_ratio));

    if (current_active < target_active) {
      uint32_t needed = target_active - current_active;
      uint32_t respawn_quota = std::min(needed, 1000u);
      mpr_requests_buffer_.clear();

      uint32_t i = last_respawn_idx_;
      for (uint32_t count = 0; count < num_agents_ && respawn_quota > 0;
           ++count) {
        if (agent_pool_.status[i] == data_provider::AgentStatus::INACTIVE &&
            agent_pool_.is_waiting_route[i] == 0 && !waiting_admission_[i] &&
            (!trip_requested_[i] || trip_finished_[i]) &&
            agent_pool_.route_epoch[i] != std::numeric_limits<uint32_t>::max() &&
            hub_scenario_mgr_.ShouldWakeupAgent(i, agent_pool_, static_cast<uint32_t>(current_sim_time_), target_ratio, rec_gen)) {
          respawn_quota--;
          auto [start_edge, target_edge] = hub_scenario_mgr_.GeneratePairForAgent(
              i, agent_pool_, static_cast<uint32_t>(current_sim_time_),
              static_cast<uint32_t>(router_manager_.num_edges()), rec_gen);

          if (start_edge == 0) start_edge = (agent_pool_.home_edge[i] != 0) ? agent_pool_.home_edge[i] : 1;
          if (target_edge == 0) target_edge = (agent_pool_.work_edge[i] != 0) ? agent_pool_.work_edge[i] : 2;

          agent_pool_.current_edge[i] = start_edge;
          agent_pool_.pos_meters[i] = 0.0f;
          agent_pool_.velocity_mps[i] = 0.0f;
          // Сброс прогресса маршрута предыдущей поездки.
          // Без этого GetWaitingSpawnAgents() не учитывает агента (route_progress_idx > 0).
          agent_pool_.route_progress_idx[i] = 0;
          // Новая поездка ещё не начата, даже если её маршрут будет готов.
          trip_free_flow_sec_[i] = 0.0f;
          trip_planned_sec_[i] = 0.0f;
          trip_spawn_sim_time_[i] = 0.0f;
          trip_started_[i] = 0;
          waiting_admission_[i] = 0;
          route_arena_.UpdateRoute(i, {}, {}, {});
          trip_request_sim_time_[i] = current_sim_time_;
          trip_requested_[i] = 1;
          trip_finished_[i] = 0;
          ++requested_trips_;
          for (const uint32_t value : {i, start_edge, target_edge,
                                       static_cast<uint32_t>(current_sim_time_), static_cast<uint32_t>(asf_)}) {
            for (int byte = 0; byte < 4; ++byte) {
              demand_sequence_hash_ ^= (value >> (byte * 8)) & 0xffu;
              demand_sequence_hash_ *= 1099511628211ull;
            }
          }

          float length = edge_lengths_cache_.empty()
                             ? router_manager_.get_edge_length(start_edge)
                             : edge_lengths_cache_[start_edge];
          agent_pool_.inv_edge_length_m[i] =
              (length > 0.001f) ? (1.0f / length) : 1.0f;

          // Статус остаётся INACTIVE до получения маршрута — кинематика не двигает машину до спавна.
          agent_pool_.status[i] = data_provider::AgentStatus::INACTIVE;
          agent_pool_.is_waiting_route[i] = 1;
          agent_pool_.route_epoch[i]++;

          agent_pool_.total_waypoints[i] = 2;
          agent_pool_.next_waypoint_idx[i] = 1;
          agent_pool_.waypoints[i][0] = start_edge;
          agent_pool_.waypoints[i][1] = target_edge;

          traffic::common::net::RouteRequest req;
          req.agent_id = i;
          req.epoch = agent_pool_.route_epoch[i];
          req.asf = asf_;
          req.current_time_sec = static_cast<uint32_t>(current_sim_time_);
          req.num_waypoints = 2;
          req.waypoints[0] = start_edge;
          req.waypoints[1] = target_edge;

          RecordDemandRequest(req, static_cast<double>(current_sim_time_));
           mpr_requests_buffer_.push_back(std::move(req));
        }
        i = (i + 1) % num_agents_;
      }
      last_respawn_idx_ = i;
    }
  }
  if (!mpr_requests_buffer_.empty()) {
    if (demand_tape_writer_)
      demand_tape_dispatched_events_ += mpr_requests_buffer_.size();
    mpr_ep_->Send(mpr_requests_buffer_);
  }

  // Phase 3: Route Integration (Apply responses to Route Arena)
  HandleResponses();
  BuildAndPublishForecast();
  ServiceOracleFieldMaintenance(old_sim_time, current_sim_time_);
  // Маршрутизатор читает отдельный неизменяемый снимок, не физический массив.
  router_manager_.SetLiveVolumes(live_edge_volumes_.data(), asf_);
}

void TrafficEngine::ServiceOracleFieldMaintenance(float old_sim_time,
                                                   float new_sim_time) {
  if constexpr (!ROUTER_TRAFFIC_ENABLED) {
    (void)old_sim_time;
    (void)new_sim_time;
    return;
  }
  if (!router_manager_.IsUsingOracle()) return;
  static const bool disable_oracle_refresh = []() {
    const char* v = std::getenv("TRAFFIC_DISABLE_ORACLE_REFRESH");
    return v && std::string(v) == "1";
  }();
  if (disable_oracle_refresh) return;
  static const uint32_t oracle_refresh_sec = []() {
    const char* v = std::getenv("TRAFFIC_ORACLE_REFRESH_SEC");
    if (v && *v) {
      const long val = std::strtol(v, nullptr, 10);
      if (val > 0) return static_cast<uint32_t>(val);
    }
    return static_cast<uint32_t>(router::control::RouterManager::kOracleFieldUpdateIntervalSec);
  }();

  const uint32_t old_slot_120 =
      static_cast<uint32_t>(old_sim_time) / oracle_refresh_sec;
  const uint32_t new_slot_120 =
      static_cast<uint32_t>(new_sim_time) / oracle_refresh_sec;
  if (new_slot_120 <= old_slot_120) return;

  const int chunk_idx = static_cast<int>(new_slot_120 % 8);
  // Вызов выполняется только в потоке симуляции после обработки маршрутов.
  // Он не ставит задачи в router_pool_, поэтому WaitForAll() не блокируется
  // зональным расчётом; RouterManager сам защищает снимок и поле mutex-ом.
  router_manager_.UpdateOracleFieldChunk(
      chunk_idx * 64, 64, static_cast<uint32_t>(new_sim_time));
}

void TrafficEngine::BuildAndPublishForecast() {
  if (!is_initialized_ || live_edge_volumes_.empty()) return;

  ++forecast_build_count_;
  ++forecast_attempt_count_;
  const size_t edge_count = live_edge_volumes_.size();
  if (strict_so_config_.single_fifo_ignore_lanes) {
    ++forecast_invalid_count_;
    forecast_last_invalid_reason_ = "single_fifo_ignore_lanes_forecast_disabled";
    forecast_last_diagnostics_ = {};
    forecast_last_diagnostics_.valid = false;
    forecast_last_diagnostics_.invalid_reason = forecast_last_invalid_reason_;
    if (!forecast_invalidated_for_single_fifo_) {
      router_manager_.InvalidateForecast(forecast_last_invalid_reason_);
      forecast_invalidated_for_single_fifo_ = true;
    }
    return;
  }
  std::vector<router::control::ForecastEdge> edges(edge_count);
  const auto* attrs = router_manager_.get_edge_attributes_ptr();
  if (!attrs) {
    ++forecast_invalid_count_;
    forecast_last_invalid_reason_ = "Отсутствуют обязательные атрибуты физических сегментов";
    if (!forecast_invalidated_for_single_fifo_) {
      router_manager_.InvalidateForecast(forecast_last_invalid_reason_);
      forecast_invalidated_for_single_fifo_ = true;
    }
    return;
  }
  for (size_t edge = 0; edge < edge_count; ++edge) {
    const float length = edge_lengths_cache_.empty()
        ? router_manager_.get_edge_length(static_cast<traffic::EdgeID>(edge))
        : edge_lengths_cache_[edge];
    const float free_time = attrs[edge].t_free_base;
    const float visual_capacity = static_cast<float>(router_manager_.get_edge_capacity(
        static_cast<traffic::EdgeID>(edge)));
    const float jam_capacity = static_cast<float>(router_manager_.get_edge_physical_capacity(
        static_cast<traffic::EdgeID>(edge)));
    const float curvature = traffic::physics::DavidsonJByClass(attrs[edge].highway_class);
    edges[edge] = {length, free_time, visual_capacity, jam_capacity,
                   static_cast<float>(live_edge_volumes_[edge]), curvature};
  }

  std::vector<std::vector<traffic::EdgeID>> paths;
  std::vector<router::control::ForecastVehicle> vehicles;
  paths.reserve(agent_pool_.Size());
  vehicles.reserve(agent_pool_.Size());
  for (uint32_t agent = 0; agent < agent_pool_.Size(); ++agent) {
    const auto status = agent_pool_.status[agent];
    if (status != data_provider::AgentStatus::ACTIVE_FREE_FLOW &&
        status != data_provider::AgentStatus::ACTIVE_QUEUE) continue;

    const auto route = route_arena_.GetRoute(agent);
    const uint16_t progress = agent_pool_.route_progress_idx[agent];
    if (route.empty() || progress >= route.size() ||
        agent_pool_.current_edge[agent] >= edge_count) {
      paths.emplace_back();
      vehicles.push_back({agent, traffic::INVALID_NODE, 0.0, 0.0,
                          status == data_provider::AgentStatus::ACTIVE_QUEUE,
                          paths.back()});
      continue;
    }

    paths.emplace_back(route.begin() + progress, route.end());
    vehicles.push_back({agent, agent_pool_.current_edge[agent],
                        static_cast<double>(agent_pool_.pos_meters[agent]),
                        static_cast<double>(agent_pool_.velocity_mps[agent]),
                        status == data_provider::AgentStatus::ACTIVE_QUEUE ||
                            agent_pool_.in_queue[agent] != 0,
                        paths.back()});
  }

  auto* volume_manager = router_manager_.get_volume_manager();
  if (!volume_manager) {
    forecast_last_invalid_reason_ = "Менеджер прогноза не инициализирован";
    return;
  }
  auto snapshot = volume_manager->BuildForecast(
      vehicles, edges, static_cast<double>(current_sim_time_));
  forecast_build_wall_time_ms_ += snapshot.diagnostics.build_wall_time_ms;
  snapshot.diagnostics.publication_time_sec = static_cast<double>(current_sim_time_);
  snapshot.diagnostics.publication_lag_sec = std::max(0.0,
      snapshot.diagnostics.publication_time_sec - snapshot.diagnostics.observation_time_sec);
  forecast_last_diagnostics_ = snapshot.diagnostics;
  if (snapshot.diagnostics.limited) ++forecast_limited_count_;
  if (snapshot.diagnostics.valid) {
    ++forecast_valid_count_;
    if (snapshot.diagnostics.approximation) ++forecast_approximation_limited_count_;
  } else {
    ++forecast_invalid_count_;
    forecast_last_invalid_reason_ = snapshot.diagnostics.invalid_reason;
    if (!forecast_invalidated_for_single_fifo_) {
      router_manager_.InvalidateForecast(forecast_last_invalid_reason_);
      forecast_invalidated_for_single_fifo_ = true;
    }
    return;
  }
  if (router_manager_.PublishForecast(std::move(snapshot))) {
    ++forecast_publish_count_;
    forecast_last_invalid_reason_.clear();
    router_manager_.ServiceTemporalPolicyMaintenance(static_cast<double>(current_sim_time_));
  } else {
    ++forecast_publish_failure_count_;
    forecast_last_invalid_reason_ = "RouterManager отклонил снимок прогноза";
    if (!forecast_invalidated_for_single_fifo_) {
      router_manager_.InvalidateForecast(forecast_last_invalid_reason_);
      forecast_invalidated_for_single_fifo_ = true;
    }
  }
}

void TrafficEngine::EnableDemandTapeRecording(const std::filesystem::path& path) {
  if (demand_tape_replay_) throw std::logic_error("Нельзя одновременно записывать и воспроизводить demand tape");
  demand_tape_writer_ = std::make_unique<DemandTapeWriter>(path);
  demand_tape_hash_.clear();
}

void TrafficEngine::FinalizeDemandTapeRecording() {
  if (!demand_tape_writer_) return;
  demand_tape_hash_ = demand_tape_writer_->Finalize();
  demand_tape_writer_.reset();
}

void TrafficEngine::LoadDemandTapeForReplay(const std::filesystem::path& path) {
  if (demand_tape_writer_) throw std::logic_error("Нельзя одновременно записывать и воспроизводить demand tape");
  demand_tape_ = LoadDemandTape(path);
  demand_tape_hash_ = demand_tape_.sha256;
  demand_tape_loaded_events_ = demand_tape_.events.size();
  demand_tape_agent_next_.assign(agent_pool_.Size(), 0);
  demand_tape_backlog_.assign(agent_pool_.Size(), {});
  demand_tape_nonempty_agents_.clear();
  demand_tape_replay_ = true;
  diurnal_profile_enabled_.store(false);
}

void TrafficEngine::RecordDemandRequest(const RouteRequest& request, double due_time_sec) {
  if (!demand_tape_writer_) return;
  DemandTapeEvent event;
  event.due_time_sec = due_time_sec;
  event.agent_id = request.agent_id;
  event.asf = request.asf;
  event.waypoints.assign(request.waypoints.begin(), request.waypoints.begin() + request.num_waypoints);
  demand_tape_writer_->Append(event);
  ++demand_tape_recorded_events_;
}

namespace {
std::vector<RouteResponse>& PrecomputedResponsesBuffer() {
  static std::vector<RouteResponse> buf;
  return buf;
}
std::vector<size_t>& PrecomputedEventIndicesBuffer() {
  static std::vector<size_t> buf;
  return buf;
}
}  // namespace

void TrafficEngine::DispatchReplayDueEvents() {
  if (!demand_tape_replay_) return;
  mpr_requests_buffer_.clear();
  PrecomputedEventIndicesBuffer().clear();

  while (demand_tape_tape_index_ < demand_tape_.events.size() &&
         demand_tape_.events[demand_tape_tape_index_].due_time_sec <= current_sim_time_) {
    const size_t event_index = demand_tape_tape_index_++;
    const auto& event = demand_tape_.events[event_index];
    ++demand_tape_due_events_;
    ++requested_trips_;
    if (event.agent_id >= agent_pool_.Size())
      throw std::runtime_error("logical agent_id demand tape вне пула");
    const bool was_empty = demand_tape_backlog_[event.agent_id].empty();
    demand_tape_backlog_[event.agent_id].push_back(event_index);
    if (was_empty) demand_tape_nonempty_agents_.push_back(event.agent_id);
  }

  std::sort(demand_tape_nonempty_agents_.begin(), demand_tape_nonempty_agents_.end());
  demand_tape_nonempty_agents_.erase(
      std::unique(demand_tape_nonempty_agents_.begin(), demand_tape_nonempty_agents_.end()),
      demand_tape_nonempty_agents_.end());
  for (size_t idx = 0; idx < demand_tape_nonempty_agents_.size(); ++idx) {
    const uint32_t id = demand_tape_nonempty_agents_[idx];
    auto& queue = demand_tape_backlog_[id];
    if (queue.empty()) continue;

    // Новый immutable event запускается только после завершения предыдущей
    // поездки этого логического агента. Его due_time никогда не сдвигается.
    const bool busy = agent_pool_.is_waiting_route[id] != 0 ||
        waiting_admission_[id] != 0 || agent_pool_.IsActive(id);
    if (busy) continue;
    if (agent_pool_.route_epoch[id] == std::numeric_limits<uint32_t>::max())
      throw std::overflow_error("Исчерпаны эпохи маршрутов при воспроизведении спроса");
    if (priority_merge_enabled_ &&
        trip_epoch_[id] == std::numeric_limits<uint32_t>::max())
      throw std::overflow_error("Исчерпаны эпохи поездок при воспроизведении спроса");

    const size_t event_index = queue.front();
    const auto& event = demand_tape_.events[event_index];
    queue.pop_front();
    if (demand_tape_pending_events_ > 0) --demand_tape_pending_events_;

    agent_pool_.current_edge[id] = event.waypoints.front();
    agent_pool_.pos_meters[id] = 0.0f;
    agent_pool_.velocity_mps[id] = 0.0f;
    agent_pool_.route_progress_idx[id] = 0;
    agent_pool_.total_waypoints[id] = static_cast<uint8_t>(event.waypoints.size());
    agent_pool_.next_waypoint_idx[id] = 1;
    for (size_t w = 0; w < event.waypoints.size(); ++w)
      agent_pool_.waypoints[id][w] = event.waypoints[w];
    agent_pool_.route_epoch[id]++;
    if (priority_merge_enabled_) {
      trip_epoch_[id]++;
      trip_priority_meta_[id] = {
          event.priority_rank,
          event.due_time_sec,
          event.demand_ordinal,
          trip_epoch_[id],
          true,
      };
    }
    agent_pool_.status[id] = data_provider::AgentStatus::INACTIVE;
    agent_pool_.is_waiting_route[id] = 1;
    agent_pool_.in_queue[id] = 0;
    waiting_admission_[id] = 0;
    trip_free_flow_sec_[id] = 0.0f;
    trip_planned_sec_[id] = 0.0f;
    trip_spawn_sim_time_[id] = 0.0f;
    trip_request_sim_time_[id] = static_cast<float>(event.due_time_sec);
    trip_requested_[id] = 1;
    trip_finished_[id] = 0;
    trip_started_[id] = 0;

    RouteRequest request{};
    request.agent_id = id;
    request.epoch = agent_pool_.route_epoch[id];
    if (priority_merge_enabled_) {
      request.trip_epoch = trip_epoch_[id];
      request.demand_ordinal = event.demand_ordinal;
    }
    request.num_waypoints = static_cast<uint8_t>(event.waypoints.size());
    request.asf = event.asf;
    request.current_time_sec = static_cast<uint32_t>(current_sim_time_);
    for (uint8_t w = 0; w < request.num_waypoints; ++w)
      request.waypoints[w] = event.waypoints[w];
    mpr_requests_buffer_.push_back(request);
    PrecomputedEventIndicesBuffer().push_back(event_index);
    ++demand_tape_dispatched_events_;
  }

    if (!mpr_requests_buffer_.empty()) {
    const char* precomp_env = std::getenv("TRAFFIC_PRECOMPUTED_ROUTES_FILE");
    if (precomp_env && precomp_env[0] != '\0') {
      static bool loaded = false;
      static std::vector<std::vector<traffic::EdgeID>> precomp_paths;
      if (!loaded) {
        std::ifstream pf(precomp_env);
        if (!pf) throw std::runtime_error(std::string("Cannot open precomputed routes: ") + precomp_env);
        uint32_t idx = 0, lkin = 0;
        size_t plen = 0;
        while (pf >> idx >> lkin >> plen) {
          if (idx >= precomp_paths.size()) precomp_paths.resize(idx + 1);
          precomp_paths[idx].resize(plen);
          for (size_t k = 0; k < plen; ++k) pf >> precomp_paths[idx][k];
        }
        loaded = true;
      }
      // Находим event_index по порядку demand_tape_dispatched_events_ - mpr_requests_buffer_.size() + i
      // Но проще: в цикле выше мы уже знаем event_index, однако mpr_requests_buffer_ не хранит его.
      // Поэтому используем request.demand_ordinal (он равен event_index в d1.tape) или просто
      // перебираем mpr_requests_buffer_ и берём precomp_paths[req.demand_ordinal].
      const auto& ev_indices = PrecomputedEventIndicesBuffer();
      for (size_t i = 0; i < mpr_requests_buffer_.size(); ++i) {
        const auto& req = mpr_requests_buffer_[i];
        const size_t ev_idx = ev_indices[i];
        if (ev_idx >= precomp_paths.size() || precomp_paths[ev_idx].empty()) {
          throw std::runtime_error("Missing precomputed route for event " + std::to_string(ev_idx));
        }
        const auto& path = precomp_paths[ev_idx];
        RouteResponse resp{};
        resp.agent_id = req.agent_id;
        resp.epoch = req.epoch;
        resp.trip_epoch = req.trip_epoch;
        resp.demand_ordinal = req.demand_ordinal;
        resp.success = true;
        resp.path_len = static_cast<uint32_t>(path.size());
        resp.eta_len = resp.path_len;
        resp.exit_len = resp.path_len;
        for (uint32_t k = 0; k < resp.path_len; ++k) {
          resp.path[k] = path[k];
          resp.edge_etas_sec[k] = k;
          resp.edge_exits_sec[k] = k + 1U;
        }
        PrecomputedResponsesBuffer().push_back(resp);
      }
      mpr_requests_buffer_.clear();
    } else {
      if (!deterministic_route_injection_for_test_)
        mpr_ep_->Send(mpr_requests_buffer_);
      mpr_requests_buffer_.clear();
    }
  }
  demand_tape_nonempty_agents_.erase(
      std::remove_if(demand_tape_nonempty_agents_.begin(), demand_tape_nonempty_agents_.end(),
                     [&](uint32_t id) { return demand_tape_backlog_[id].empty(); }),
      demand_tape_nonempty_agents_.end());
}

void TrafficEngine::EnableDeterministicRouteInjectionForTest() {
  deterministic_route_injection_for_test_ = true;
  test_admission_order_.clear();
}

void TrafficEngine::ReleaseDueEventsForTest() {
  if (!deterministic_route_injection_for_test_ || !demand_tape_replay_)
    throw std::logic_error("Exact due seam не включён");
  while (demand_tape_tape_index_ < demand_tape_.events.size() &&
         demand_tape_.events[demand_tape_tape_index_].due_time_sec <= current_sim_time_) {
    const size_t event_index = demand_tape_tape_index_++;
    const auto &event = demand_tape_.events[event_index];
    if (event.agent_id >= agent_pool_.Size())
      throw std::runtime_error("logical agent_id demand tape вне пула");
    const bool was_empty = demand_tape_backlog_[event.agent_id].empty();
    demand_tape_backlog_[event.agent_id].push_back(event_index);
    if (was_empty) demand_tape_nonempty_agents_.push_back(event.agent_id);
    ++demand_tape_due_events_;
  }
}

void TrafficEngine::SpawnDemandEventForTest(uint32_t logical_agent) {
  if (!deterministic_route_injection_for_test_)
    throw std::logic_error("Детерминированный маршрутный seam не включён");
  if (logical_agent >= demand_tape_backlog_.size() || demand_tape_backlog_[logical_agent].empty())
    throw std::invalid_argument("Нет ожидающей due-записи для exact-раскрытия");
  const size_t event_index = demand_tape_backlog_[logical_agent].front();
  const auto &event = demand_tape_.events[event_index];
  if (event.due_time_sec > current_sim_time_)
    throw std::logic_error("Due-запись ещё не наступила по модельному времени");
  const uint32_t id = logical_agent;
  if (agent_pool_.IsActive(id) || waiting_admission_[id] || agent_pool_.is_waiting_route[id])
    throw std::logic_error("Пересекающиеся поездки logical agent в exact tape");
  if (agent_pool_.route_epoch[id] == std::numeric_limits<uint32_t>::max())
    throw std::overflow_error("Исчерпаны эпохи маршрутов при exact replay");
  if (id >= trip_epoch_.size()) trip_epoch_.resize(agent_pool_.Size(), 0);
  if (trip_epoch_[id] == std::numeric_limits<uint32_t>::max())
    throw std::overflow_error("Исчерпаны эпохи поездок при exact replay");
  demand_tape_backlog_[logical_agent].pop_front();
  if (demand_tape_pending_events_ > 0) --demand_tape_pending_events_;
  ++trip_epoch_[id];
  ++agent_pool_.route_epoch[id];
  if (id >= trip_priority_meta_.size()) {
    trip_priority_meta_.resize(static_cast<size_t>(id) + 1);
  }
  trip_priority_meta_[id] = {event.priority_rank, event.due_time_sec, event.demand_ordinal,
                             trip_epoch_[id], true};
  agent_pool_.current_edge[id] = event.waypoints.front();
  agent_pool_.pos_meters[id] = 0.0f;
  agent_pool_.velocity_mps[id] = 0.0f;
  agent_pool_.route_progress_idx[id] = 0;
  agent_pool_.total_waypoints[id] = static_cast<uint8_t>(event.waypoints.size());
  agent_pool_.next_waypoint_idx[id] = 1;
  for (size_t w = 0; w < event.waypoints.size(); ++w)
    agent_pool_.waypoints[id][w] = event.waypoints[w];
  agent_pool_.status[id] = data_provider::AgentStatus::INACTIVE;
  agent_pool_.is_waiting_route[id] = 1;
  agent_pool_.in_queue[id] = 0;
  trip_request_sim_time_[id] = static_cast<float>(event.due_time_sec);
  trip_requested_[id] = 1;
  trip_finished_[id] = 0;
  trip_started_[id] = 0;
  ++requested_trips_;
  ++demand_tape_dispatched_events_;
}

void TrafficEngine::InjectRouteForTest(
    uint32_t id, std::span<const traffic::EdgeID> path,
    std::span<const uint32_t> etas, std::span<const uint32_t> exits) {
  if (!deterministic_route_injection_for_test_)
    throw std::logic_error("Детерминированный маршрутный seam не включён");
  if (id >= agent_pool_.Size()) throw std::out_of_range("Test route agent ID out of range");
  InjectRouteResponseForTest(id, agent_pool_.route_epoch[id], path, etas, exits);
}

void TrafficEngine::InjectRouteResponseForTest(
    uint32_t id, uint32_t epoch, std::span<const traffic::EdgeID> path,
    std::span<const uint32_t> etas, std::span<const uint32_t> exits) {
  if (!deterministic_route_injection_for_test_)
    throw std::logic_error("Детерминированный маршрутный seam не включён");
  if (id >= agent_pool_.Size() || epoch != agent_pool_.route_epoch[id] ||
      agent_pool_.is_waiting_route[id] == 0 || trip_started_[id] ||
      path.empty() || path.size() != etas.size() || path.size() != exits.size() ||
      path.size() > std::numeric_limits<uint16_t>::max())
    throw std::invalid_argument("Некорректный ответ маршрута для тестовой выдачи");
  const auto &view = router_manager_.get_view();
  const auto *attrs = router_manager_.get_edge_attributes_ptr();
  const auto waypoint_count = agent_pool_.total_waypoints[id];
  if (!attrs || waypoint_count < 2 || waypoint_count > agent_pool_.waypoints[id].size() ||
      path.front() != agent_pool_.waypoints[id][0] ||
      path.back() != agent_pool_.waypoints[id][waypoint_count - 1])
    throw std::invalid_argument("Маршрут не соответствует исходному/целевому waypoint");
  for (size_t i = 0; i < path.size(); ++i) {
    if (path[i] >= live_edge_volumes_.size() || exits[i] < etas[i])
      throw std::invalid_argument("Маршрут содержит неверное ребро или время");
    if (i + 1 < path.size()) {
      if (etas[i + 1] < exits[i])
        throw std::invalid_argument("Времена маршрута не монотонны");
      bool connected = false;
      for (const auto edge : view.get_edges(path[i]))
        if (edge.to == path[i + 1]) connected = true;
      if (!connected)
        throw std::invalid_argument("Маршрут не соответствует CSR");
    }
  }
  // Common production acceptance/queue path: RouteArena + trip metrics + waiting admission.
  route_arena_.UpdateRoute(id, path, etas, exits);
  agent_pool_.is_waiting_route[id] = 0;
  ++total_successful_routes_;
  float free_flow = 0.0f;
  for (const auto edge : path) free_flow += attrs[edge].t_free_base;
  trip_free_flow_sec_[id] = std::max(0.1f, free_flow);
  trip_planned_sec_[id] = std::max(trip_free_flow_sec_[id],
      static_cast<float>(exits.back() - etas.front()));
  agent_pool_.current_edge[id] = path.front();
  agent_pool_.route_progress_idx[id] = 0;
  agent_pool_.status[id] = data_provider::AgentStatus::INACTIVE;
  agent_pool_.velocity_mps[id] = 0.0f;
  waiting_admission_[id] = 1;
  if (std::find(admission_queue_.begin(), admission_queue_.end(), id) == admission_queue_.end())
    admission_queue_.push_back(id);
}

void TrafficEngine::DecideAdmissionForTest(std::span<const uint32_t> order) {
  if (!deterministic_route_injection_for_test_)
    throw std::logic_error("Детерминированный маршрутный seam не включён");
  if (priority_merge_enabled_)
    throw std::logic_error("DecideAdmissionForTest запрещён при включённом priority_merge_enabled");
  test_admission_order_.assign(order.begin(), order.end());
  test_admission_decision_active_ = true;
  AdmitWaitingAgents();
  test_admission_decision_active_ = false;
  if (!test_admission_order_.empty()) {
    for (const auto id : test_admission_order_)
      if (std::find(admission_queue_.begin(), admission_queue_.end(), id) == admission_queue_.end())
        admission_queue_.push_back(id);
  }
  test_admission_order_.clear();
}

bool TrafficEngine::AdmitOneForTest(uint32_t id) {
  const std::array<uint32_t, 1> order{id};
  const auto before = waiting_admission_.at(id);
  DecideAdmissionForTest(order);
  return before != 0 && waiting_admission_[id] == 0;
}

void TrafficEngine::DisableDeadlockMitigationForTest() {
  test_deadlock_mitigation_disabled_ = true;
}

void TrafficEngine::DisableStrictCapReleaseForTest() {
  test_strict_cap_release_disabled_ = true;
}

void TrafficEngine::DisableMprForTest() {
  test_mpr_disabled_ = true;
}

void TrafficEngine::DisableRespawnForTest() {
  diurnal_profile_enabled_.store(false);
  test_mpr_disabled_ = true;
  test_respawn_disabled_ = true;
}

void TrafficEngine::DecideBoundaryTransitionForTest(uint32_t id, bool transition_now) {
  if (!deterministic_route_injection_for_test_)
    throw std::logic_error("Детерминированный маршрутный seam не включён");
  if (!transition_now) return;
  if (id >= agent_pool_.Size() || !agent_pool_.IsPhysicalDriving(id))
    throw std::invalid_argument("Boundary decision требует физически активного агента");
  if (agent_pool_.pos_meters[id] + 1.0e-4f <
      1.0f / agent_pool_.inv_edge_length_m[id])
    throw std::invalid_argument("Boundary decision разрешён только на границе ребра");
  agent_pool_.transition_queue.push_back(id);
  const auto ctx = MakePhysicsContext(static_cast<uint32_t>(current_sim_time_));
  if (kin_system_.ProcessTransitions(ctx) == data_provider::KinematicsSystem::kInvalidStrictTransition)
    throw std::logic_error("Boundary transition отклонён строгим validator");
}

void TrafficEngine::RegisterRerouteRequests(std::span<RouteRequest> requests) {
  for (auto& req : requests) {
    const uint32_t id = req.agent_id;
    if (priority_merge_enabled_ && id < trip_epoch_.size() &&
        id < trip_priority_meta_.size() && trip_priority_meta_[id].valid) {
      req.trip_epoch = trip_epoch_[id];
      req.demand_ordinal = trip_priority_meta_[id].demand_ordinal;
    }
    req.snapshot_query_time_sec = current_sim_time_;
    req.current_time_sec = static_cast<uint32_t>(current_sim_time_);
    const auto* attrs = router_manager_.get_edge_attributes(req.snapshot_current_edge);
    const double length = attrs ? attrs->length_m : 0.0;
    const double velocity = req.snapshot_velocity_mps;
    const double position = req.snapshot_position_m;
    req.source_remaining_sec = std::numeric_limits<double>::quiet_NaN();
    if (std::isfinite(length) && length > 0.0 && std::isfinite(position) && position >= 0.0 &&
        std::isfinite(velocity) && velocity >= 0.0) {
      const double remaining = std::max(0.0, length - position);
      if (remaining == 0.0) req.source_remaining_sec = 0.0;
      else if (velocity > 0.0) req.source_remaining_sec = remaining / velocity;
      // Для стоящего агента прогноз — время свободного движения по остатку, не по целому сегменту.
      else if (std::isfinite(attrs->t_free_base) && attrs->t_free_base > 0.0f)
        req.source_remaining_sec = remaining / length * attrs->t_free_base;
    }
    auto& ctx = reroute_contexts_[id];
    ctx.snapshot = req;
    ctx.retry_pending = false;
  }
}

void TrafficEngine::QueueRerouteRetry(uint32_t id, uint32_t epoch) {
  agent_pool_.is_waiting_route[id] = 0;
  const auto it = reroute_contexts_.find(id);
  if (it == reroute_contexts_.end() || it->second.snapshot.epoch != epoch) return;
  auto& ctx = it->second;
  const auto now = static_cast<uint32_t>(current_sim_time_);
  if (ctx.retries >= 2 || !agent_pool_.IsPhysicalDriving(id) ||
      epoch == std::numeric_limits<uint32_t>::max() || now == std::numeric_limits<uint32_t>::max()) {
    ++total_reroute_terminal_failures_;
    suppress_mpr_[id] = 1;
    suppressed_mpr_progress_[id] = agent_pool_.route_progress_idx[id];
    reroute_contexts_.erase(it);
    return;
  }
  ctx.next_retry_tick = now + 1;
  ctx.retry_pending = true;
  suppress_mpr_[id] = 1;
  suppressed_mpr_progress_[id] = agent_pool_.route_progress_idx[id];
}

void TrafficEngine::CollectRerouteRetries(uint32_t tick, int& tokens) {
  for (auto it = reroute_contexts_.begin(); it != reroute_contexts_.end();) {
    const auto id = it->first;
    auto& ctx = it->second;
    ++it;
    if (!ctx.retry_pending) continue;
    suppress_mpr_[id] = 1;
    suppressed_mpr_progress_[id] = agent_pool_.route_progress_idx[id];
    if (tick < ctx.next_retry_tick) continue;
    if (!agent_pool_.IsPhysicalDriving(id) || agent_pool_.route_epoch[id] != ctx.snapshot.epoch) {
      ++total_reroute_terminal_failures_;
      suppress_mpr_[id] = 0;
      reroute_contexts_.erase(id);
      continue;
    }
    if (tokens <= 0) continue;
    auto req = decision_engine::MprEngine::Snapshot(agent_pool_, id, current_sim_time_,
                                                  agent_pool_.route_epoch[id] + 1);
    if (req.num_waypoints == 0) {
      ++total_reroute_terminal_failures_;
      reroute_contexts_.erase(id);
      continue;
    }
    ++ctx.retries;
    ++total_reroute_retries_;
    --tokens;
    agent_pool_.is_waiting_route[id] = 1;
    agent_pool_.route_epoch[id] = req.epoch;
    RegisterRerouteRequests(std::span(&req, 1));
    mpr_requests_buffer_.push_back(req);
  }
}

void TrafficEngine::ForceReroute(const std::vector<RouteRequest> &requests) {
  if (!is_initialized_ || requests.empty())
    return;
  mpr_ep_->Send(requests);
}

void TrafficEngine::Stop() {
  FinalizeDemandTapeRecording();
  keep_running_ = false;
  router_pool_.SetPaused(false);
  // Диспетчер может ещё поставить задания в пул, поэтому сначала завершаем
  // его, пока рабочие потоки пула живы; затем останавливаем сам пул.
  if (router_worker_.joinable()) router_worker_.join();
  router_pool_.Stop();
}

void TrafficEngine::StartRouterWorker() {
  router_worker_ = std::thread([this]() {
    router_start_time_ = std::chrono::steady_clock::now();
    router_busy_time_us_ = 0;
#ifdef __linux__
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(TRAFFIC_DISPATCH_AFFINITY, &cpuset);
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
#endif

    std::vector<RouteRequest> req_batch;
    std::vector<RouteResponse> res_batch;
    uint32_t empty_polls = 0;

    while (keep_running_) {
      if (router_ep_->Receive(req_batch)) {
        auto start_time = std::chrono::steady_clock::now();

        // Preserve the earliest queue position but update the actual start
        // position for duplicates
        std::vector<RouteRequest> deduped_batch;
        deduped_batch.reserve(req_batch.size());
        std::unordered_map<uint32_t, size_t> agent_to_index;

        for (const auto &req : req_batch) {
          auto it = agent_to_index.find(req.agent_id);
          if (it != agent_to_index.end()) {
            deduped_batch[it->second] = req;
          } else {
            agent_to_index[req.agent_id] = deduped_batch.size();
            deduped_batch.push_back(req);
          }
        }
        req_batch = std::move(deduped_batch);

        res_batch.resize(req_batch.size());
        for (size_t i = 0; i < req_batch.size(); ++i) {
          auto& response = res_batch[i];
          response = RouteResponse{};
          response.agent_id = req_batch[i].agent_id;
          response.epoch = req_batch[i].epoch;
          response.trip_epoch = req_batch[i].trip_epoch;
          response.demand_ordinal = req_batch[i].demand_ordinal;
          response.success = false;
          bool accepted = false;
          {
            std::lock_guard<std::mutex> enqueue_lock(router_enqueue_mutex_);
            if (!keep_running_.load(std::memory_order_acquire)) {
              response.path_len = 0;
              response.eta_len = 0;
              continue;
            }
            accepted = router_pool_.Enqueue(
                [this, &req = req_batch[i], &res = response]() {
                  try {
                    // Эпоху и состояние агента проверяет поток симуляции при приёме ответа.
                    if (req.num_waypoints == 0 || req.num_waypoints > req.waypoints.size()) return;
                    const bool partial = req.snapshot_current_edge != traffic::INVALID_NODE;
                    if (partial && (req.snapshot_current_edge != req.waypoints[0] ||
                                    !std::isfinite(req.source_remaining_sec) || req.source_remaining_sec < 0.0 ||
                                    req.snapshot_edge_enter_time_sec > req.snapshot_query_time_sec)) return;
                    const double query_time = partial ? req.snapshot_query_time_sec : req.current_time_sec;
                    const double residual = partial ? req.source_remaining_sec : -1.0;

                    std::vector<traffic::NodeID> wp_vec;
                    wp_vec.reserve(req.num_waypoints);
                    for (uint8_t w = 0; w < req.num_waypoints; ++w)
                      wp_vec.push_back(req.waypoints[w]);

                    auto result = [&]() {
                      if constexpr (ROUTER_PROFILE_ENABLED) {
                        const auto route_start = std::chrono::steady_clock::now();
                        auto routed = router_manager_.Route<ROUTER_TRAFFIC_ENABLED,
                            ROUTER_PROFILE_ENABLED>(wp_vec, query_time, residual);
                        const auto route_end = std::chrono::steady_clock::now();
                        const uint32_t route_us = static_cast<uint32_t>(
                            std::chrono::duration_cast<std::chrono::microseconds>(
                                route_end - route_start).count());
                        route_time_sum_us_.fetch_add(route_us, std::memory_order_relaxed);
                        route_time_count_.fetch_add(1, std::memory_order_relaxed);
                        uint32_t current_max = route_time_max_us_.load(std::memory_order_relaxed);
                        while (route_us > current_max &&
                               !route_time_max_us_.compare_exchange_weak(
                                   current_max, route_us, std::memory_order_relaxed)) {}
                        return routed;
                      }
                      return router_manager_.Route<ROUTER_TRAFFIC_ENABLED,
                          ROUTER_PROFILE_ENABLED>(wp_vec, query_time, residual);
                    }();

                    if (!result || !traffic::common::net::IsNodeInclusiveRouteAdmissible(
                            result->path, req.waypoints[0],
                            req.waypoints[req.num_waypoints - 1],
                            router_manager_.num_edges(), result->etas.size(), true) ||
                        result->exits.size() != result->path.size() ||
                        !traffic::common::net::AreRouteTimesAdmissible(result->etas, result->exits)) return;

                    res.path_len = static_cast<uint16_t>(result->path.size());
                    res.eta_len = static_cast<uint16_t>(result->etas.size());
                    res.exit_len = static_cast<uint16_t>(result->exits.size());
                    for (size_t j = 0; j < res.path_len; ++j) {
                      res.path[j] = result->path[j];
                      res.edge_etas_sec[j] = partial && j == 0 ? req.snapshot_edge_enter_time_sec : result->etas[j];
                      res.edge_exits_sec[j] = result->exits[j];
                    }
                    res.success = true;
                    if constexpr (ROUTER_PROFILE_ENABLED) {
                      res.visited_nodes_count = result->visited_nodes_count;
                      res.route_cycles = result->route_cycles;
                    }
                  } catch (...) {
                    res.success = false;
                    res.path_len = 0;
                    res.eta_len = 0;
                    res.exit_len = 0;
                    res.visited_nodes_count = 0;
                    res.route_cycles = 0;
                  }
                },
                [&response, agent_id = req_batch[i].agent_id,
                 epoch = req_batch[i].epoch]() {
                  response.agent_id = agent_id;
                  response.epoch = epoch;
                  response.success = false;
                  response.path_len = 0;
                  response.eta_len = 0;
                  response.exit_len = 0;
                  response.visited_nodes_count = 0;
                  response.route_cycles = 0;
                });
          }
          if (!accepted) {
            response.success = false;
            response.path_len = 0;
            response.eta_len = 0;
          }
        }

        std::chrono::steady_clock::time_point w_start;
        if constexpr (ROUTER_PROFILE_ENABLED) {
          w_start = std::chrono::steady_clock::now();
        }

        router_pool_.WaitForAll();

        if constexpr (ROUTER_PROFILE_ENABLED) {
          auto w_end = std::chrono::steady_clock::now();
          uint64_t w_us = std::chrono::duration_cast<std::chrono::microseconds>(
                              w_end - w_start)
                              .count();
          router_wait_time_us_.fetch_add(w_us, std::memory_order_relaxed);
        }

        size_t added = req_batch.size();
        routes_computed_.fetch_add(static_cast<uint32_t>(added),
                                   std::memory_order_relaxed);

        router_ep_->Send(res_batch);

        auto end_time = std::chrono::steady_clock::now();
        uint64_t elapsed_us =
            std::chrono::duration_cast<std::chrono::microseconds>(end_time -
                                                                  start_time)
                .count();
        router_busy_time_us_.fetch_add(elapsed_us, std::memory_order_relaxed);

        empty_polls = 0;
      } else {
        // Не жжем ядро, если запросов нет (Task: Optimization)
        if (empty_polls < 4000) {
          _mm_pause();
          empty_polls++;
        } else {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
    }
  });
}

void TrafficEngine::HandleResponses() {
  std::vector<RouteResponse> incoming_resps;
  auto drain_precomputed = [&]() {
    auto& buf = PrecomputedResponsesBuffer();
    if (buf.empty()) return false;
    incoming_resps.swap(buf);
    return true;
  };
  while (drain_precomputed() || mpr_ep_->Receive(incoming_resps)) {
    static std::vector<std::vector<uint32_t>> par_spawn_paths;
    static std::vector<uint8_t> par_spawn_ok;
    static std::vector<size_t> par_spawn_idxs;
    par_spawn_idxs.clear();
    if (!incoming_resps.empty() && !g_online_dual.cch_built) {
      g_online_dual.InitFromEnv(static_cast<uint32_t>(live_edge_volumes_.size()),
                                MakePhysicsContext(static_cast<uint32_t>(current_sim_time_)),
                                live_edge_volumes_, edge_gate_capacities_);
    }
    const bool use_par_cch_spawn = (incoming_resps.size() >= 8 && g_online_dual.cch_built &&
        (g_online_dual.mode == 9 || (g_online_dual.mode >= 1 && g_online_dual.use_cch)) &&
        g_online_dual.mode != 9);
    if (use_par_cch_spawn) {
      if (par_spawn_paths.size() < incoming_resps.size()) par_spawn_paths.resize(incoming_resps.size());
      par_spawn_ok.assign(incoming_resps.size(), 0u);
      for (size_t ri = 0; ri < incoming_resps.size(); ++ri) {
        const auto &r = incoming_resps[ri];
        if (r.agent_id < num_agents_ && trip_started_[r.agent_id] == 0 &&
            r.epoch == agent_pool_.route_epoch[r.agent_id] &&
            agent_pool_.is_waiting_route[r.agent_id] != 0 &&
            r.success && r.path_len >= 1 && r.path_len <= r.path.size()) {
          par_spawn_idxs.push_back(ri);
        }
      }
      const int n_sp = static_cast<int>(par_spawn_idxs.size());
      const int max_t_sp = std::max(1, omp_get_max_threads());
      if (static_cast<int>(g_online_dual.cch_wss.size()) < max_t_sp) {
        g_online_dual.cch_wss.resize(static_cast<size_t>(max_t_sp));
      }
      #pragma omp parallel if(n_sp >= 8)
      {
        const int tid = omp_get_thread_num();
        auto& ws_p = g_online_dual.cch_wss[static_cast<size_t>(tid) % g_online_dual.cch_wss.size()];
        #pragma omp for schedule(dynamic, 4)
        for (int k = 0; k < n_sp; ++k) {
          const size_t ri = par_spawn_idxs[static_cast<size_t>(k)];
          const auto &r = incoming_resps[ri];
          const uint32_t id = r.agent_id;
          const uint32_t orig_e = r.path[0];
          const uint32_t dest_e = r.path[r.path_len - 1];
          auto& spawn_router = (g_online_dual.multi_cch_k > 1 && (id % static_cast<uint32_t>(g_online_dual.multi_cch_k)) > 0)
                                   ? g_online_dual.cch_routers_k[(id % static_cast<uint32_t>(g_online_dual.multi_cch_k)) - 1]
                                   : g_online_dual.cch_router;
          auto& p = par_spawn_paths[ri];
          p.clear();
          if (spawn_router.QueryPath(ws_p, orig_e, dest_e, p) &&
              !p.empty() && p.size() <= std::numeric_limits<uint16_t>::max()) {
            par_spawn_ok[ri] = 1u;
          }
        }
      }
    }
    for (size_t ri = 0; ri < incoming_resps.size(); ++ri) {
      const auto &r = incoming_resps[ri];
      if (r.agent_id >= num_agents_ ||
          r.epoch != agent_pool_.route_epoch[r.agent_id] ||
          agent_pool_.is_waiting_route[r.agent_id] == 0 ||
          (priority_merge_enabled_ &&
           (r.trip_epoch != trip_epoch_[r.agent_id] ||
            r.agent_id >= trip_priority_meta_.size() ||
            !trip_priority_meta_[r.agent_id].valid ||
            r.demand_ordinal != trip_priority_meta_[r.agent_id].demand_ordinal))) {
        ++total_stale_routes_;
        if (r.agent_id < num_agents_ && trip_started_[r.agent_id])
          ++total_stale_reroute_routes_;
        else
          ++total_stale_initial_routes_;
        continue;
      }

      const uint32_t id = r.agent_id;
      const bool initial = trip_started_[id] == 0;
      const bool route_valid = r.success && r.path_len > 0 &&
          r.path_len <= r.path.size() && r.eta_len == r.path_len && r.exit_len == r.path_len &&
          traffic::common::net::AreRouteTimesAdmissible(
              {r.edge_etas_sec.data(), r.path_len}, {r.edge_exits_sec.data(), r.path_len}) &&
          agent_pool_.total_waypoints[id] > 0 &&
          agent_pool_.total_waypoints[id] <= agent_pool_.waypoints[id].size() &&
          (!initial || r.path[0] == agent_pool_.waypoints[id][0]) &&
          r.path[r.path_len - 1] ==
              agent_pool_.waypoints[id][agent_pool_.total_waypoints[id] - 1] &&
          std::all_of(r.path.begin(), r.path.begin() + r.path_len,
                      [this](traffic::EdgeID edge) { return edge < live_edge_volumes_.size(); });
      if (!route_valid) {
        ++total_failed_routes_;
        if (initial) {
          agent_pool_.is_waiting_route[id] = 0;
          agent_pool_.status[id] = data_provider::AgentStatus::INACTIVE;
          trip_requested_[id] = 0;
          agent_pool_.current_edge[id] = 0;
          hub_scenario_mgr_.AssignAgentProperties(
              id, agent_pool_, respawn_generator_,
              static_cast<uint32_t>(router_manager_.num_edges()));
        } else {
          QueueRerouteRetry(id, r.epoch);
        }
        continue;
      }

      if (initial && !router_manager_.get_edge_attributes_ptr()) {
        ++total_failed_routes_;
        agent_pool_.is_waiting_route[id] = 0;
        agent_pool_.status[id] = data_provider::AgentStatus::INACTIVE;
        trip_requested_[id] = 0;
        continue;
      }

      if (initial) {
        bool used_cch_spawn = false;
        if (!g_online_dual.cch_built) {
          g_online_dual.InitFromEnv(static_cast<uint32_t>(live_edge_volumes_.size()),
                                    MakePhysicsContext(static_cast<uint32_t>(current_sim_time_)),
                                    live_edge_volumes_, edge_gate_capacities_);
        }
        if (g_online_dual.cch_built &&
            (g_online_dual.mode == 9 || (g_online_dual.mode >= 1 && g_online_dual.use_cch)) &&
            r.path_len >= 1) {
          static thread_local std::vector<uint32_t> cch_path;
          cch_path.clear();
          bool keep_old = false;
          if (use_par_cch_spawn && par_spawn_ok[ri]) {
            cch_path.swap(par_spawn_paths[ri]);
            keep_old = true;
          } else if (g_online_dual.mode == 9 && !g_online_dual.due_routes_in.empty()) {
            auto it_r = g_online_dual.due_routes_in.find(id);
            if (it_r != g_online_dual.due_routes_in.end() && !it_r->second.empty()) {
              uint64_t z = (static_cast<uint64_t>(id) << 32) ^ static_cast<uint64_t>(g_online_dual.due_iter);
              z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
              z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
              z = z ^ (z >> 31);
              const double u = static_cast<double>(z >> 11) * (1.0 / static_cast<double>(1ULL << 53));
              if (u >= g_online_dual.due_swap_prob) {
                cch_path = it_r->second;
                keep_old = true;
              }
            }
          }
          const uint32_t orig_e = r.path[0];
          const uint32_t dest_e = r.path[r.path_len - 1];
          auto& ws = g_online_dual.cch_wss[0];
          auto& spawn_router = (g_online_dual.multi_cch_k > 1 && (id % static_cast<uint32_t>(g_online_dual.multi_cch_k)) > 0)
                                   ? g_online_dual.cch_routers_k[(id % static_cast<uint32_t>(g_online_dual.multi_cch_k)) - 1]
                                   : g_online_dual.cch_router;
          if ((keep_old || spawn_router.QueryPath(ws, orig_e, dest_e, cch_path)) &&
              !cch_path.empty() && cch_path.size() <= std::numeric_limits<uint16_t>::max()) {
            if (g_online_dual.mode == 9 || g_online_dual.mode == 1) g_online_dual.due_routes_out[id] = cch_path;
            static thread_local std::vector<uint32_t> cch_etas;
            static thread_local std::vector<uint32_t> cch_exits;
            cch_etas.resize(cch_path.size());
            cch_exits.resize(cch_path.size());
            double cur_t = static_cast<double>(r.edge_etas_sec[0]);
            for (size_t k = 0; k < cch_path.size(); ++k) {
              cch_etas[k] = static_cast<uint32_t>(cur_t);
              const uint32_t ce = cch_path[k];
              const double w = (ce < g_online_dual.weights.size() && g_online_dual.weights[ce] > 0.0)
                  ? g_online_dual.weights[ce]
                  : ((ce < g_online_dual.t_free_vec.size()) ? g_online_dual.t_free_vec[ce] : 4.0);
              cur_t += w;
              cch_exits[k] = static_cast<uint32_t>(std::max<double>(cch_etas[k], cur_t));
            }
            route_arena_.UpdateRoute(id, cch_path, cch_etas, cch_exits);
            used_cch_spawn = true;
          }
        }
        if (!used_cch_spawn) {
          route_arena_.UpdateRoute(id, {r.path.data(), r.path_len},
              {r.edge_etas_sec.data(), r.path_len}, {r.edge_exits_sec.data(), r.path_len});
        }
      } else {
        const auto it = reroute_contexts_.find(id);
        const auto old_route = route_arena_.GetRoute(id);
        const auto old_entries = route_arena_.GetEtas(id);
        const auto old_exits = route_arena_.GetExits(id);
        const size_t prefix = agent_pool_.route_progress_idx[id];
        const auto& waypoints = agent_pool_.waypoints[id];
        const size_t next_waypoint = agent_pool_.next_waypoint_idx[id];
        const size_t waypoint_count = agent_pool_.total_waypoints[id];
        bool compatible = false;
        if (it != reroute_contexts_.end() && !it->second.retry_pending &&
            agent_pool_.IsPhysicalDriving(id) && prefix < old_route.size() &&
            prefix + r.path_len <= std::numeric_limits<uint16_t>::max() &&
            next_waypoint <= waypoint_count) {
          const auto& req = it->second.snapshot;
          // На том же вхождении агент ещё не перешёл на следующее ребро,
          // даже если уже достиг его границы. Сверяем точное время, не округлённый X из ответа.
          const double predicted_source_exit = req.snapshot_query_time_sec + req.source_remaining_sec;
          const bool forecast_is_current = traffic::physics::CanExportRouteTime(predicted_source_exit) &&
              req.source_remaining_sec >= 0.0 && current_sim_time_ >= req.snapshot_query_time_sec &&
              current_sim_time_ <= predicted_source_exit &&
              r.edge_exits_sec[0] == traffic::physics::ExportRouteTime(predicted_source_exit);
          compatible = forecast_is_current &&
              req.epoch == r.epoch && req.snapshot_route_progress_idx == prefix &&
              req.snapshot_next_waypoint_idx == next_waypoint &&
              req.snapshot_current_edge == agent_pool_.current_edge[id] &&
              req.snapshot_current_edge == old_route[prefix] && req.snapshot_current_edge == r.path[0] &&
              req.snapshot_edge_enter_time_sec == agent_pool_.edge_enter_time_sec[id] &&
              req.snapshot_edge_enter_time_sec == r.edge_etas_sec[0] &&
              req.num_waypoints == 1 + waypoint_count - next_waypoint;
          size_t path_pos = 0;
          for (size_t w = 0; compatible && w < next_waypoint; ++w) {
            while (path_pos <= prefix && old_route[path_pos] != waypoints[w]) ++path_pos;
            compatible = path_pos <= prefix;
          }
          path_pos = 0;
          for (size_t w = next_waypoint; compatible && w < waypoint_count; ++w) {
            const auto expected = req.waypoints[1 + w - next_waypoint];
            while (path_pos < r.path_len && r.path[path_pos] != expected) ++path_pos;
            compatible = path_pos < r.path_len && expected == waypoints[w];
          }
        }
        if (!compatible) {
          ++total_discarded_routes_;
          QueueRerouteRetry(id, r.epoch);
          continue;
        }
        // Сохраняем индекс вхождения: исторический префикс остаётся в арене.
        std::vector<traffic::EdgeID> path(old_route.begin(), old_route.begin() + prefix);
        std::vector<uint32_t> entries(old_entries.begin(), old_entries.begin() + prefix);
        std::vector<uint32_t> exits(old_exits.begin(), old_exits.begin() + prefix);
        path.insert(path.end(), r.path.begin(), r.path.begin() + r.path_len);
        entries.insert(entries.end(), r.edge_etas_sec.begin(), r.edge_etas_sec.begin() + r.path_len);
        exits.insert(exits.end(), r.edge_exits_sec.begin(), r.edge_exits_sec.begin() + r.path_len);
        if (prefix > 0 && exits[prefix - 1] > entries[prefix]) {
          // Корректируем старый прогноз префикса до фактического въезда в стык;
          // эти времена не являются измеренной историей проезда.
          for (size_t p = 0; p < prefix; ++p) {
            entries[p] = std::min(entries[p], entries[prefix]);
            exits[p] = std::min(exits[p], entries[prefix]);
          }
        }
        route_arena_.UpdateRoute(id, path, entries, exits);
        reroute_contexts_.erase(it);
        suppress_mpr_[id] = 0;
      }
      agent_pool_.is_waiting_route[id] = 0;
      ++total_successful_routes_;

      if constexpr (ROUTER_PROFILE_ENABLED) {
        total_visited_nodes_.fetch_add(r.visited_nodes_count, std::memory_order_relaxed);
        total_route_cycles_.fetch_add(r.route_cycles, std::memory_order_relaxed);
        profiled_routes_count_.fetch_add(1, std::memory_order_relaxed);
      }
      if (initial) {
        const auto *attrs = router_manager_.get_edge_attributes_ptr();
        float free_flow = 0.0f;
        for (size_t k = 0; k < r.path_len; ++k) {
          free_flow += attrs[r.path[k]].t_free_base;
        }
        trip_free_flow_sec_[id] = std::max(0.1f, free_flow);
        const float planned = static_cast<float>(r.edge_exits_sec[r.path_len - 1] - r.edge_etas_sec[0]);
        trip_planned_sec_[id] = std::max(trip_free_flow_sec_[id], planned);
        agent_pool_.current_edge[id] = r.path[0];
        agent_pool_.route_progress_idx[id] = 0;
        agent_pool_.status[id] = data_provider::AgentStatus::INACTIVE;
        agent_pool_.velocity_mps[id] = 0.0f;
        if (!waiting_admission_[id]) {
          waiting_admission_[id] = 1;
          admission_queue_.push_back(id);
        }
      } else {
        reroute_count_.fetch_add(1, std::memory_order_relaxed);
        if (telemetry_worker_)
          telemetry_worker_->SendEvent(common::net::EventType::SPAWN, id, route_arena_.GetRoute(id));
      }
    }
  }
  if (!deterministic_route_injection_for_test_) {
    test_admission_order_.clear();
    AdmitWaitingAgents();
  }
}

uint32_t TrafficEngine::ComputeMfdAdmitBudget(uint32_t active_now, double dt, uint32_t waiting_count) {
  static const uint32_t mfd_pi_target_env = []() {
    const char* env = std::getenv("TRAFFIC_MFD_PI_TARGET");
    if (!env) return 0U;
    long v = std::strtol(env, nullptr, 10);
    return v > 0 ? static_cast<uint32_t>(v) : 0U;
  }();
  uint32_t mfd_pi_target = mfd_pi_target_env;
  if (g_online_dual.mode == 5) {
    double excess_sum = 0.0;
    const auto* attrs = router_manager_.get_edge_attributes_ptr();
    const size_t n_e = live_edge_volumes_.size();
    for (size_t e = 0; e < n_e; ++e) {
      const double occ = static_cast<double>(live_edge_volumes_[e]);
      if (occ <= 0.0) continue;
      double n_crit = 1.0;
      if (attrs != nullptr) {
        const double q_e = static_cast<double>(std::max<uint32_t>(1u, attrs[e].lanes)) / 1.8;
        const double g_e = std::max(1.0, static_cast<double>(attrs[e].jam_capacity));
        const double tf = (attrs[e].t_free_base > 0.0f) ? static_cast<double>(attrs[e].t_free_base) : 4.0;
        n_crit = std::min(g_e, q_e * tf);
      }
      if (occ > n_crit) {
        excess_sum += (occ - n_crit);
      }
    }
    const double excess_frac = std::min(1.0, excess_sum / std::max(1.0, static_cast<double>(active_now)));
    return static_cast<uint32_t>(std::floor(static_cast<double>(waiting_count) * (1.0 - excess_frac)));
  }
  if (mfd_pi_target == 0) return UINT32_MAX;
  if (current_sim_time_ <= 1.0) mfd_pi_integral_ = 0.0;
  const double safe_dt = (dt > 0.0) ? dt : 1.0;
  const double err = static_cast<double>(mfd_pi_target) - static_cast<double>(active_now);
  const double max_integ = 0.25 * static_cast<double>(mfd_pi_target);
  const double u_raw = 0.5 * err + mfd_pi_integral_;
  const uint32_t room = (active_now < mfd_pi_target) ? (mfd_pi_target - active_now) : 0U;
  if (waiting_count == 0 && err > 0.0) {
    mfd_pi_integral_ *= std::exp(-0.05 * safe_dt);
  } else {
    const bool sat_high = (u_raw >= static_cast<double>(room)) && (err > 0.0);
    const bool sat_low = (u_raw <= 0.0) && (err < 0.0);
    if (!sat_high && !sat_low) {
      mfd_pi_integral_ = std::clamp(mfd_pi_integral_ + 0.05 * err * safe_dt, 0.0, max_integ);
    }
  }
  const double u = 0.5 * err + mfd_pi_integral_;
  return std::min(room, static_cast<uint32_t>(std::max(0.0, std::floor(u))));
}

void TrafficEngine::AdmitWaitingAgents() {
  if (admission_queue_.empty()) return;
  static const uint32_t mfd_cap_v2 = []() {
    const char* env = std::getenv("TRAFFIC_MFD_CAP");
    if (!env) return 0U;
    long v = std::strtol(env, nullptr, 10);
    return v > 0 ? static_cast<uint32_t>(v) : 0U;
  }();
  static const int spawn_cong_v2 = []() {
    const char* env = std::getenv("TRAFFIC_SPAWN_CONG_ROUTE");
    return env ? std::atoi(env) : 0;
  }();
  static const uint32_t mfd_pi_target_v2 = []() {
    const char* env = std::getenv("TRAFFIC_MFD_PI_TARGET");
    if (!env) return 0U;
    long v = std::strtol(env, nullptr, 10);
    return v > 0 ? static_cast<uint32_t>(v) : 0U;
  }();
  if (strict_so_config_.strict_priority_round_v2 && (mfd_cap_v2 > 0 || spawn_cong_v2 > 0 || mfd_pi_target_v2 > 0 || g_online_dual.mode == 5)) {
    return;
  }
  const auto ctx = MakePhysicsContext(static_cast<uint32_t>(current_sim_time_));
  static const bool fast_val_admit = []() {
    const char* s = std::getenv("TRAFFIC_FAST_VALIDATE");
    return s && std::atoi(s) == 1;
  }();
  const bool use_fast_admit = (ctx.strict_cap_enabled && fast_val_admit &&
                               data_provider::PhysicsContext::IsBrick1PhysicsEnabled());
  static std::vector<float> fast_admit_min_pos;
  static std::vector<uint32_t> fast_admit_mark;
  static uint32_t fast_admit_gen = 0;
  StrictCapDetector::Snapshot strict;
  if (ctx.strict_cap_enabled) {
    if (use_fast_admit) {
      if (data_provider::StrictFifoGeometry::g_lane_edge_attrs == nullptr && ctx.edge_attributes != nullptr) {
        data_provider::StrictFifoGeometry::g_lane_edge_attrs = ctx.edge_attributes;
      }
      if (fast_admit_min_pos.size() < ctx.edge_count) {
        fast_admit_min_pos.assign(ctx.edge_count, 1e30f);
        fast_admit_mark.assign(ctx.edge_count, 0u);
      }
      if (++fast_admit_gen == 0u) {
        std::fill(fast_admit_mark.begin(), fast_admit_mark.end(), 0u);
        fast_admit_gen = 1u;
      }
      bool any_nonempty_target = false;
      for (const uint32_t id : admission_queue_) {
        if (id >= agent_pool_.Size() || id >= waiting_admission_.size())
          throw std::logic_error("Некорректный идентификатор во внешней очереди");
        if (!waiting_admission_[id]) continue;
        const auto route = route_arena_.GetRoute(id);
        if (agent_pool_.status[id] != data_provider::AgentStatus::INACTIVE ||
            route.empty() || route.front() >= ctx.edge_count)
          throw std::logic_error("Некорректный маршрут или статус во внешней очереди");
        const uint32_t fe = route.front();
        if (fast_admit_mark[fe] != fast_admit_gen) {
          fast_admit_mark[fe] = fast_admit_gen;
          fast_admit_min_pos[fe] = 1e30f;
          if (fe < live_edge_volumes_.size() && live_edge_volumes_[fe] > 0u) {
            any_nonempty_target = true;
          }
        }
      }
      if (any_nonempty_target) {
        const uint32_t gen = fast_admit_gen;
        for (const uint32_t aid : active_agents_) {
          if (aid >= agent_pool_.Size()) continue;
          const auto st = agent_pool_.status[aid];
          if (st != data_provider::AgentStatus::ACTIVE_FREE_FLOW &&
              st != data_provider::AgentStatus::ACTIVE_QUEUE) continue;
          const uint32_t e = agent_pool_.current_edge[aid];
          if (e < ctx.edge_count && fast_admit_mark[e] == gen) {
            const float p = agent_pool_.pos_meters[aid];
            if (p < fast_admit_min_pos[e]) fast_admit_min_pos[e] = p;
          }
        }
      }
    } else {
      strict = kin_system_.ValidateStrictState(ctx);
      if (!strict.valid)
        throw std::logic_error("Строгий CAP отклонил снимок перед внешним допуском");
      for (const uint32_t id : admission_queue_) {
        if (id >= agent_pool_.Size() || id >= waiting_admission_.size())
          throw std::logic_error("Некорректный идентификатор во внешней очереди");
        if (!waiting_admission_[id]) continue;
        const auto route = route_arena_.GetRoute(id);
        if (agent_pool_.status[id] != data_provider::AgentStatus::INACTIVE ||
            route.empty() || route.front() >= ctx.edge_count)
          throw std::logic_error("Некорректный маршрут или статус во внешней очереди");
      }
    }
  }
  if (test_admission_decision_active_) {
    if (priority_merge_enabled_)
      throw std::logic_error("test_admission_decision_active_ запрещён при priority_merge_enabled_");
    std::vector<uint32_t> ordered;
    ordered.reserve(test_admission_order_.size());
    for (const auto id : test_admission_order_) {
      if (std::find(admission_queue_.begin(), admission_queue_.end(), id) == admission_queue_.end())
        throw std::invalid_argument("Test admission order references non-waiting agent");
      if (std::find(ordered.begin(), ordered.end(), id) != ordered.end())
        throw std::invalid_argument("Test admission order contains duplicate agent");
      ordered.push_back(id);
    }
    std::vector<uint32_t> held;
    for (const auto id : admission_queue_)
      if (std::find(ordered.begin(), ordered.end(), id) == ordered.end()) held.push_back(id);
    admission_queue_ = std::move(ordered);
    test_admission_order_ = std::move(held);
  } else if (priority_merge_enabled_) {
    std::vector<uint64_t> seen_ordinals;
    seen_ordinals.reserve(admission_queue_.size());
    for (const uint32_t id : admission_queue_) {
      if (id >= trip_priority_meta_.size() || !trip_priority_meta_[id].valid)
        throw std::logic_error("Отсутствуют метаданные приоритета для заявки во внешней очереди");
      const auto &meta = trip_priority_meta_[id];
      if (!std::isfinite(meta.due_time_sec) || id >= trip_epoch_.size() || meta.epoch != trip_epoch_[id])
        throw std::logic_error("Устаревший токен или некорректное due_time_sec во внешней очереди");
      const uint64_t ord = meta.demand_ordinal;
      if (std::find(seen_ordinals.begin(), seen_ordinals.end(), ord) != seen_ordinals.end())
        throw std::logic_error("Дублирующийся demand_ordinal во внешней очереди");
      seen_ordinals.push_back(ord);
    }
    std::sort(admission_queue_.begin(), admission_queue_.end());
    std::vector<traffic::EdgeID> first_edges(admission_queue_.size(), data_provider::StrictFifoGeometry::kNone);
    for (size_t i = 0; i < admission_queue_.size(); ++i) {
      const auto route = route_arena_.GetRoute(admission_queue_[i]);
      if (!route.empty()) first_edges[i] = route.front();
    }
    for (size_t i = 0; i < admission_queue_.size(); ++i) {
      if (first_edges[i] == data_provider::StrictFifoGeometry::kNone) continue;
      std::vector<size_t> conflict_indices;
      for (size_t j = i; j < admission_queue_.size(); ++j) {
        if (first_edges[j] == first_edges[i]) conflict_indices.push_back(j);
      }
      if (conflict_indices.size() >= 2) {
        std::vector<uint32_t> conflict_ids;
        conflict_ids.reserve(conflict_indices.size());
        for (size_t idx : conflict_indices) conflict_ids.push_back(admission_queue_[idx]);
        std::sort(conflict_ids.begin(), conflict_ids.end(), [&](uint32_t a, uint32_t b) {
          const auto &ma = trip_priority_meta_[a];
          const auto &mb = trip_priority_meta_[b];
          if (ma.priority_rank != mb.priority_rank) return ma.priority_rank > mb.priority_rank;
          if (ma.due_time_sec != mb.due_time_sec) return ma.due_time_sec < mb.due_time_sec;
          if (ma.demand_ordinal != mb.demand_ordinal) return ma.demand_ordinal < mb.demand_ordinal;
          return a < b;
        });
        for (size_t k = 0; k < conflict_indices.size(); ++k)
          admission_queue_[conflict_indices[k]] = conflict_ids[k];
      }
      for (size_t idx : conflict_indices) first_edges[idx] = data_provider::StrictFifoGeometry::kNone;
    }
  } else {
    std::sort(admission_queue_.begin(), admission_queue_.end());
  }
  const uint32_t active_now = static_cast<uint32_t>(active_agents_.size());
  const uint32_t mfd_admit_budget = ComputeMfdAdmitBudget(
      active_now, 1.0, static_cast<uint32_t>(admission_queue_.size()));
  uint32_t admitted_this_tick = 0;
  size_t remaining = 0;
  for (const uint32_t id : admission_queue_) {
    if (!waiting_admission_[id]) continue;
    if (admitted_this_tick >= mfd_admit_budget) {
      admission_queue_[remaining++] = id;
      continue;
    }
    const auto route = route_arena_.GetRoute(id);
    if (route.empty() || route.front() >= live_edge_volumes_.size())
      throw std::logic_error("Готовый агент без допустимого начального ребра: " + std::to_string(id));
    const auto first_edge = route.front();
    const auto *attrs = router_manager_.get_edge_attributes_ptr();
    if (!attrs) {
      waiting_admission_[id] = 0;
      ++total_failed_routes_;
      continue;
    }
    const uint32_t capacity = (first_edge < edge_gate_capacities_.size())
        ? edge_gate_capacities_[first_edge]
        : std::max(1u, router_manager_.get_edge_physical_capacity(first_edge));
    if (g_online_dual.mode == 8 || g_online_dual.mode == 17) {
      auto calc_n_crit = [&](uint32_t e_id) -> uint32_t {
        const uint32_t g_e = (e_id < edge_gate_capacities_.size())
            ? edge_gate_capacities_[e_id]
            : std::max(1u, router_manager_.get_edge_physical_capacity(e_id));
        const double q_e = static_cast<double>(std::max<uint32_t>(1u, attrs[e_id].lanes)) / 1.8;
        const double tf = std::max(0.0, static_cast<double>(attrs[e_id].t_free_base));
        const uint32_t crit = static_cast<uint32_t>(std::floor(q_e * tf));
        return std::max<uint32_t>(1u, std::min<uint32_t>(g_e, crit));
      };
      bool allow_local = (live_edge_volumes_[first_edge] < calc_n_crit(first_edge));
      if (allow_local && ctx.graph_view != nullptr && first_edge < ctx.edge_count) {
        const uint32_t beg = ctx.graph_view->row_ptr[first_edge];
        const uint32_t end = ctx.graph_view->row_ptr[first_edge + 1];
        if (beg < end) {
          bool any_out_free = false;
          for (uint32_t k = beg; k < end; ++k) {
            const uint32_t v = ctx.graph_view->col_ind[k];
            if (v < ctx.edge_count && v != ctx.cap_hold_edge_id &&
                live_edge_volumes_[v] < calc_n_crit(v)) {
              any_out_free = true;
              break;
            }
          }
          allow_local = any_out_free;
        }
      }
      if (!allow_local) {
        admission_queue_[remaining++] = id;
        continue;
      }
    }
    bool can_enter_strict = true;
    if (ctx.strict_cap_enabled) {
      if (use_fast_admit) {
        can_enter_strict = (fast_admit_min_pos[first_edge] >= strict.geometry.EdgeGap(first_edge));
      } else {
        can_enter_strict = strict.geometry.CanEnter(
            agent_pool_, first_edge, live_edge_volumes_[first_edge], capacity);
      }
    }
    if (live_edge_volumes_[first_edge] >= capacity || !can_enter_strict) {
      admission_queue_[remaining++] = id;
      continue;
    }

    // ETA вычислялись от времени запроса. До допуска путь не бронировался.
    const auto &span = route_arena_.agent_spans[id];
    const uint32_t start_sec = static_cast<uint32_t>(current_sim_time_);
    const uint32_t original_start = route_arena_.flat_etas_sec[span.offset];
    const uint32_t shift = start_sec > original_start ? start_sec - original_start : 0;
    route_arena_.ShiftTimes(id, shift);

    trip_started_[id] = 1;
    trip_spawn_sim_time_[id] = current_sim_time_;
    if (!route.empty()) {
      g_online_dual.RecordTripStart(id, route.front(), route.back());
    }
    waiting_admission_[id] = 0;
    total_spawns_.fetch_add(1, std::memory_order_relaxed);
    agent_pool_.current_edge[id] = first_edge;
    agent_pool_.route_progress_idx[id] = 0;
    agent_pool_.edge_enter_time_sec[id] = start_sec;
    agent_pool_.pos_meters[id] = 0.0f;
    agent_pool_.in_queue[id] = 0;
    agent_pool_.spillback_start_time_sec[id] = 0;
    agent_pool_.virtual_buffer_entry_time_sec[id] = 0;
    agent_pool_.virtual_buffer_edges_count[id] = 0;

    const float length = std::max(0.1f, edge_lengths_cache_.empty()
        ? router_manager_.get_edge_length(first_edge) : edge_lengths_cache_[first_edge]);
    agent_pool_.inv_edge_length_m[id] = 1.0f / length;
    const float free_time = attrs[first_edge].t_free_base;
    agent_pool_.velocity_mps[id] = length / std::max(0.001f, free_time);
    ++live_edge_volumes_[first_edge];
    max_live_volumes_[first_edge] = std::max(max_live_volumes_[first_edge], live_edge_volumes_[first_edge]);
    agent_pool_.status[id] = data_provider::AgentStatus::ACTIVE_FREE_FLOW;
    MarkAgentActive(id);
    ++admitted_this_tick;
    if (ctx.strict_cap_enabled) {
      if (use_fast_admit) fast_admit_min_pos[first_edge] = 0.0f;
      else strict.geometry.Append(first_edge, id);
    }
    if (telemetry_worker_)
      telemetry_worker_->SendEvent(common::net::EventType::SPAWN, id, route);
  }
  admission_queue_.resize(remaining);
  if (test_admission_decision_active_ && !test_admission_order_.empty()) {
    // IDs omitted by the current action remain eligible for a later tick.
    for (const auto id : test_admission_order_) admission_queue_.push_back(id);
    test_admission_order_.clear();
  }
}

uint32_t TrafficEngine::GetActiveAgents() const {
  uint32_t active = 0;
  for (uint32_t i = 0; i < agent_pool_.status.size(); ++i) {
    if (agent_pool_.IsActive(i))
      active++;
  }
  return active;
}

TrafficEngine::AgentCounts TrafficEngine::GetAgentCounts() const {
  AgentCounts c;
  c.waiting_in_queue = GetWaitingInQueueAgents();

  for (uint32_t i = 0; i < agent_pool_.status.size(); ++i) {
    auto st = agent_pool_.status[i];
    bool waiting_route = (agent_pool_.is_waiting_route[i] == 1);

    if (st == data_provider::AgentStatus::VIRTUAL_BUFFER) {
      // Виртуальный буфер — всегда отдельная категория, независимо от is_waiting_route.
      c.virtual_buffer++;
    } else if (i < waiting_admission_.size() && waiting_admission_[i]) {
      c.waiting_admission++;
    } else if (waiting_route) {
      if (i >= trip_started_.size() || !trip_started_[i]) {
        c.waiting_spawn++;
      } else {
        c.rerouting++;
      }
    } else {
      if (st == data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
          st == data_provider::AgentStatus::ACTIVE_QUEUE ||
          st == data_provider::AgentStatus::CAP_HOLD) {
        c.driving++;
      } else {
        c.idle++;
      }
    }
  }
  return c;
}

std::string TrafficEngine::GetAgentDebugSample(uint32_t requested_count) const {
  std::ostringstream json;
  json << "{\"sim_time\":" << current_sim_time_ << ",\"agents\":[";

  uint32_t total = static_cast<uint32_t>(agent_pool_.status.size());
  if (total == 0) {
    json << "]}";
    return json.str();
  }

  // 1. Фильтруем строго по АКТИВНЫМ агентам, находящимся физически на дорогах или в буфере
  std::vector<uint32_t> active_indices;
  active_indices.reserve(total);
  for (uint32_t i = 0; i < total; ++i) {
    if (agent_pool_.IsDriving(i)) {
      active_indices.push_back(i);
    }
  }

  uint32_t n_active = static_cast<uint32_t>(active_indices.size());
  uint32_t target_count = std::min(requested_count, n_active > 0 ? n_active : total);
  if (target_count == 0) target_count = 200;

  std::vector<uint32_t> sampled_indices;
  sampled_indices.reserve(target_count);

  if (n_active > 0) {
    // Равномерный шаг строго по АКТИВНЫМ агентам на дорогах
    uint32_t step = std::max(1u, n_active / target_count);
    for (uint32_t i = 0; i < n_active && sampled_indices.size() < target_count; i += step) {
      sampled_indices.push_back(active_indices[i]);
    }
    for (uint32_t i = 0; i < n_active && sampled_indices.size() < target_count; ++i) {
      if (i % step != 0) {
        sampled_indices.push_back(active_indices[i]);
      }
    }
  } else {
    uint32_t step = std::max(1u, total / target_count);
    for (uint32_t i = 0; i < total && sampled_indices.size() < target_count; i += step) {
      sampled_indices.push_back(i);
    }
  }

  bool first = true;
  uint32_t curr_sim_sec = static_cast<uint32_t>(current_sim_time_);

  for (uint32_t idx : sampled_indices) {
    if (!first) json << ",";
    first = false;

    const char* status_str = "INACTIVE";
    switch (agent_pool_.status[idx]) {
      case data_provider::AgentStatus::ACTIVE_FREE_FLOW: status_str = "ACTIVE_FREE_FLOW"; break;
      case data_provider::AgentStatus::ACTIVE_QUEUE: status_str = "ACTIVE_QUEUE"; break;
      case data_provider::AgentStatus::VIRTUAL_BUFFER: status_str = "VIRTUAL_BUFFER"; break;
      default: status_str = "INACTIVE"; break;
    }

    uint32_t wait_time = 0;
    if (agent_pool_.status[idx] == data_provider::AgentStatus::ACTIVE_QUEUE &&
        curr_sim_sec >= agent_pool_.spillback_start_time_sec[idx]) {
      wait_time = curr_sim_sec - agent_pool_.spillback_start_time_sec[idx];
    }

    uint32_t buffer_time = 0;
    if (agent_pool_.status[idx] == data_provider::AgentStatus::VIRTUAL_BUFFER &&
        curr_sim_sec >= agent_pool_.virtual_buffer_entry_time_sec[idx]) {
      buffer_time = curr_sim_sec - agent_pool_.virtual_buffer_entry_time_sec[idx];
    }

    float trip_duration = (idx < trip_started_.size() && trip_started_[idx] && !trip_finished_[idx])
                              ? (current_sim_time_ - trip_spawn_sim_time_[idx])
                              : 0.0f;
    if (trip_duration < 0.0f) trip_duration = 0.0f;

    auto route = route_arena_.GetRoute(idx);
    uint32_t route_total_edges = static_cast<uint32_t>(route.size());

    json << "{"
         << "\"id\":" << idx << ","
         << "\"status\":\"" << status_str << "\","
         << "\"edge\":" << agent_pool_.current_edge[idx] << ","
         << "\"pos\":" << agent_pool_.pos_meters[idx] << ","
         << "\"v\":" << agent_pool_.velocity_mps[idx] << ","
         << "\"route_idx\":" << agent_pool_.route_progress_idx[idx] << ","
         << "\"route_total\":" << route_total_edges << ","
         << "\"trip_sec\":" << static_cast<uint32_t>(trip_duration) << ","
         << "\"in_queue\":" << static_cast<uint32_t>(agent_pool_.in_queue[idx]) << ","
         << "\"waiting_route\":" << static_cast<uint32_t>(agent_pool_.is_waiting_route[idx]) << ","
         << "\"spillback_wait_sec\":" << wait_time << ","
         << "\"buffer_in_sec\":" << buffer_time << ","
         << "\"buffer_edges\":" << static_cast<uint32_t>(agent_pool_.virtual_buffer_edges_count[idx]) << ","
         << "\"pop_type\":" << static_cast<uint32_t>(agent_pool_.population_type[idx])
         << "}";
  }

  json << "]}";
  return json.str();
}

uint32_t TrafficEngine::GetDrivingAgents() const {
  uint32_t cnt = 0;
  for (uint32_t i = 0; i < agent_pool_.status.size(); ++i) {
    const auto status = agent_pool_.status[i];
    if ((status == data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
         status == data_provider::AgentStatus::ACTIVE_QUEUE) &&
        agent_pool_.is_waiting_route[i] == 0) {
      cnt++;
    }
  }
  return cnt;
}

uint32_t TrafficEngine::GetReroutingAgents() const {
  uint32_t cnt = 0;
  for (uint32_t i = 0; i < agent_pool_.status.size(); ++i) {
    // Считаем перемаршрутизацию только для физически едущих агентов (не в виртуальном буфере).
    if (agent_pool_.status[i] != data_provider::AgentStatus::VIRTUAL_BUFFER &&
        agent_pool_.IsDriving(i) &&
        agent_pool_.is_waiting_route[i] == 1 &&
        i < trip_started_.size() && trip_started_[i]) {
      cnt++;
    }
  }
  return cnt;
}

uint32_t TrafficEngine::GetWaitingSpawnAgents() const {
  uint32_t cnt = 0;
  for (uint32_t i = 0; i < agent_pool_.status.size(); ++i) {
    if (agent_pool_.is_waiting_route[i] == 1 &&
        (i >= trip_started_.size() || !trip_started_[i])) {
      cnt++;
    }
  }
  return cnt;
}

uint32_t TrafficEngine::GetWaitingAdmissionAgents() const {
  return static_cast<uint32_t>(admission_queue_.size());
}

uint32_t TrafficEngine::GetIdleAgents() const {
  uint32_t cnt = 0;
  for (uint32_t i = 0; i < agent_pool_.status.size(); ++i) {
    if (agent_pool_.status[i] == data_provider::AgentStatus::INACTIVE &&
        agent_pool_.is_waiting_route[i] == 0 &&
        (i >= waiting_admission_.size() || !waiting_admission_[i])) {
      cnt++;
    }
  }
  return cnt;
}

uint32_t TrafficEngine::GetWaitingInQueueAgents() const {
  if (!MakePhysicsContext(0).strict_cap_enabled)
    return static_cast<uint32_t>(agent_pool_.spillback_wait_queue.size());
  return static_cast<uint32_t>(std::count(agent_pool_.in_queue.begin(), agent_pool_.in_queue.end(), uint8_t{1}));
}

uint32_t TrafficEngine::GetVirtualBufferAgents() const {
  uint32_t cnt = 0;
  for (uint32_t i = 0; i < agent_pool_.status.size(); ++i) {
    // Считаем ВСЕХ агентов в виртуальном буфере — в том числе тех, кто ждёт MPR ответа.
    if (agent_pool_.status[i] == data_provider::AgentStatus::VIRTUAL_BUFFER) {
      cnt++;
    }
  }
  return cnt;
}

uint64_t TrafficEngine::GetUnfinishedTrips() const {
  const uint64_t started = GetStartedTrips();
  const uint64_t completed = static_cast<uint64_t>(total_completed_routes_);
  return started > completed ? started - completed : 0;
}

double TrafficEngine::GetActiveTravelTimeSec() const {
  double total = 0.0;
  for (uint32_t i = 0; i < trip_spawn_sim_time_.size(); ++i) {
    if (!trip_started_[i] || !trip_requested_[i] || trip_finished_[i]) {
      continue;
    }
    const float elapsed = current_sim_time_ - trip_spawn_sim_time_[i];
    if (elapsed > 0.0f) total += static_cast<double>(elapsed);
  }
  return total;
}

double TrafficEngine::GetDemandTimeSec() const {
  double total = completed_demand_time_sec_;
  for (size_t i = 0; i < trip_requested_.size(); ++i) {
    if (trip_requested_[i] && !trip_finished_[i])
      total += std::max(0.0f, current_sim_time_ - trip_request_sim_time_[i]);
  }
  if (demand_tape_replay_) {
    for (const auto& queue : demand_tape_backlog_) {
      for (const auto event_index : queue)
        total += std::max(0.0, static_cast<double>(current_sim_time_) - demand_tape_.events[event_index].due_time_sec);
    }
  }
  return total;
}

double TrafficEngine::GetExternalWaitTimeSec() const {
  double total = completed_external_wait_sec_;
  for (size_t i = 0; i < trip_requested_.size(); ++i) {
    if (!trip_requested_[i] || trip_finished_[i]) continue;
    const float end = trip_started_[i] ? trip_spawn_sim_time_[i] : current_sim_time_;
    total += std::max(0.0f, end - trip_request_sim_time_[i]);
  }
  if (demand_tape_replay_) {
    for (const auto& queue : demand_tape_backlog_) {
      for (const auto event_index : queue)
        total += std::max(0.0, static_cast<double>(current_sim_time_) - demand_tape_.events[event_index].due_time_sec);
    }
  }
  return total;
}

float TrafficEngine::GetTrafficFlowPercent() const {
  const size_t agent_count = agent_pool_.Size();
  if (agent_count == 0) return 100.0f;

  double total_v_ratio = 0.0;
  uint32_t active_count = 0;

  for (size_t i = 0; i < agent_count; ++i) {
    if (agent_pool_.IsDriving(i)) {
      active_count++;
      float v_curr = agent_pool_.velocity_mps[i];
      float inv_len = agent_pool_.inv_edge_length_m[i];
      float edge_len = (inv_len > 0.0001f) ? (1.0f / inv_len) : 15.0f;
      float v_free = edge_len / 1.0f;
      if (v_free < 1.0f) v_free = 1.0f;
      float ratio = (v_curr / v_free);
      if (ratio > 1.0f) ratio = 1.0f;
      total_v_ratio += ratio;
    }
  }

  if (active_count == 0) return 100.0f;
  return static_cast<float>((total_v_ratio / active_count) * 100.0);
}

bool TrafficEngine::StrictSoDetectWaitForCycle() const {
  return StrictCapDetector::HasWaitForCycle(
      agent_pool_, route_arena_,
      std::span<const std::uint32_t>(live_edge_volumes_.data(), live_edge_volumes_.size()),
      router_manager_.get_edge_attributes_ptr(), &router_manager_.get_view(),
      strict_cap_hold_edge_, strict_cap_hold_occupancy_, agent_pool_.cap_hold_queue,
      strict_cap_hold_capacity_, queue_edge_volumes_.get(), edge_lengths_cache_.data(),
      strict_so_config_.single_fifo_ignore_lanes,
      std::span<const uint32_t>(edge_gate_capacities_));
}


data_provider::PhysicsContext
TrafficEngine::MakePhysicsContext(uint32_t time_sec) const noexcept {
  data_provider::PhysicsContext ctx;
  ctx.current_time_sec = time_sec;
  ctx.asf = asf_;
  ctx.edge_lengths_m =
      edge_lengths_cache_.empty() ? nullptr : edge_lengths_cache_.data();
  ctx.live_volumes = const_cast<uint32_t *>(live_edge_volumes_.data());
  ctx.max_volumes = const_cast<uint32_t *>(max_live_volumes_.data());
  ctx.queue_volumes = queue_edge_volumes_.get();
  ctx.k_magic = router_manager_.get_kmagic_ptr();
  ctx.edge_attributes = router_manager_.get_edge_attributes_ptr();

  // Expose the static CSR weights (free-flow travel time per edge in seconds)
  const auto &view = router_manager_.get_view();
  ctx.static_weights = view.static_weights;
  ctx.cap_hold_capacity = strict_cap_hold_capacity_;
  ctx.cap_hold_edge_id = strict_cap_hold_edge_;
  ctx.cap_hold_occupancy = &strict_cap_hold_occupancy_;
  ctx.cap_trace_out = &strict_cap_trace_;
  ctx.graph_view = &view;
  ctx.edge_count = static_cast<uint32_t>(router_manager_.num_edges());
  ctx.edge_gate_capacities = edge_gate_capacities_.empty() ? nullptr : edge_gate_capacities_.data();
  ctx.edge_gate_capacities_count = edge_gate_capacities_.size();
  ctx.single_fifo_ignore_lanes = strict_so_config_.single_fifo_ignore_lanes;

  // Подсистема противодействия заторам и дедлокам
  ctx.deadlock_mitigation_enabled = test_deadlock_mitigation_disabled_
      ? false : hub_scenario_mgr_.GetDeadlockMitigationEnabled();
  ctx.deadlock_mitigation_mode = hub_scenario_mgr_.GetDeadlockMitigationMode();
  ctx.time_to_teleport_sec = hub_scenario_mgr_.GetTimeToTeleportSec();
  ctx.min_virtual_speed_mps = hub_scenario_mgr_.GetMinVirtualSpeedMps();
  ctx.meso_jam_threshold_pct = hub_scenario_mgr_.GetMesoJamThresholdPct();
  ctx.teleported_jam_count_out = const_cast<uint64_t *>(&teleported_jam_count_);

  // Strict CAP (по контракту μ): отдельный контур без timeout/teleport.
  // Обнаружение цикла здесь, явный release ровно одной головы — в
  // DeadlockMitigationSystem::ProcessStrictCap.
  if (strict_so_config_.enabled &&
      strict_so_config_.buffer_mode ==
          router::compute::StrictSoConfig::BufferMode::kCap) {
    ctx.strict_cap_enabled = true;
    ctx.cap_heads_released_out = &strict_so_cap_heads_released_;
    ctx.cap_returns_out = &strict_so_cap_returns_;
    ctx.cap_hold_capacity = strict_cap_hold_capacity_;
    ctx.cap_hold_edge_id = strict_cap_hold_edge_;
    ctx.cap_hold_occupancy = &strict_cap_hold_occupancy_;
    ctx.cap_trace_out = &strict_cap_trace_;
    // Teleport-timeout полностью отключён в строгом CAP.
    ctx.time_to_teleport_sec = 1e6f;
  }

  ctx.priority_merge_enabled = priority_merge_enabled_;
  ctx.trip_priority_meta = trip_priority_meta_;
  ctx.trip_epoch = trip_epoch_;

  return ctx;
}

void TrafficEngine::PreflightPriorityState() const {
  auto check_agent = [&](uint32_t id, auto& mark_ordinal) {
    const bool needs_meta = agent_pool_.IsActive(id) ||
                            (id < waiting_admission_.size() && waiting_admission_[id]) ||
                            agent_pool_.is_waiting_route[id];
    if (!needs_meta) return;
    if (id >= trip_priority_meta_.size() || !trip_priority_meta_[id].valid ||
        id >= trip_epoch_.size()) {
      throw std::logic_error("Preflight: отсутствуют метаданные приоритета для активной/ожидающей поездки");
    }
    const auto &meta = trip_priority_meta_[id];
    if (!std::isfinite(meta.due_time_sec) || meta.epoch != trip_epoch_[id]) {
      throw std::logic_error("Preflight: устаревший trip_epoch или некорректное due_time_sec");
    }
    mark_ordinal(meta.demand_ordinal);
  };

  if (agent_pool_.Size() > 4096 && !active_agents_.empty()) {
    static thread_local std::vector<uint32_t> ord_gen;
    static thread_local uint32_t cur_ord_gen = 0;
    ++cur_ord_gen;
    if (cur_ord_gen == 0) { std::fill(ord_gen.begin(), ord_gen.end(), 0); cur_ord_gen = 1; }
    auto mark_ord = [&](uint64_t ord) {
      if (ord >= ord_gen.size()) ord_gen.resize(static_cast<size_t>(ord) + 4096, 0);
      if (ord_gen[ord] == cur_ord_gen) {
        throw std::logic_error("Preflight: дублирующийся demand_ordinal среди активных/ожидающих поездок");
      }
      ord_gen[ord] = cur_ord_gen;
    };
    for (const uint32_t id : active_agents_) check_agent(id, mark_ord);
    for (const uint32_t id : admission_queue_) check_agent(id, mark_ord);
  } else {
    std::unordered_set<uint64_t> seen_ordinals;
    auto mark_ord = [&](uint64_t ord) {
      if (!seen_ordinals.insert(ord).second) {
        throw std::logic_error("Preflight: дублирующийся demand_ordinal среди активных/ожидающих поездок");
      }
    };
    for (uint32_t id = 0; id < agent_pool_.Size(); ++id) check_agent(id, mark_ord);
  }
}

void TrafficEngine::EnablePriorityMergeForTest(bool enabled) {
  priority_merge_enabled_ = enabled;
}

void TrafficEngine::SetTripPriorityMetaForTest(uint32_t id, uint32_t priority_rank,
                                               double due_time_sec, uint64_t demand_ordinal,
                                               uint32_t epoch) {
  if (!std::isfinite(due_time_sec))
    throw std::invalid_argument("Некорректное due_time_sec в SetTripPriorityMetaForTest");
  if (id >= trip_priority_meta_.size()) {
    trip_priority_meta_.resize(static_cast<size_t>(id) + 1);
  }
  trip_priority_meta_[id] = {priority_rank, due_time_sec, demand_ordinal, epoch, true};
}

void TrafficEngine::ApplySettings(float accel, float fps, float chaos) {
  target_accel_.store(accel);
  telemetry_fps_.store(fps);
  chaos_factor_.store(chaos);

  // Signal the Run() loop to reset its timing markers
  settings_changed_ = true;
}

bool TrafficEngine::IsBPREnabled() const noexcept {
  return ROUTER_TRAFFIC_ENABLED;
}

bool TrafficEngine::IsProfilingEnabled() const noexcept {
  return ROUTER_PROFILE_ENABLED;
}

void TrafficEngine::RebuildActiveAgentsCache() {
  const uint32_t n_agents = agent_pool_.Size();
  active_agents_.clear();
  active_agent_pos_.assign(n_agents, UINT32_MAX);
  for (uint32_t id = 0; id < n_agents; ++id) {
    const auto st = agent_pool_.status[id];
    if (st == data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
        st == data_provider::AgentStatus::ACTIVE_QUEUE ||
        st == data_provider::AgentStatus::CAP_HOLD) {
      active_agent_pos_[id] = static_cast<uint32_t>(active_agents_.size());
      active_agents_.push_back(id);
    }
  }
}

void TrafficEngine::MarkAgentActive(uint32_t id) noexcept {
  if (id >= active_agent_pos_.size()) return;
  if (active_agent_pos_[id] != UINT32_MAX) return;
  active_agent_pos_[id] = static_cast<uint32_t>(active_agents_.size());
  active_agents_.push_back(id);
}

void TrafficEngine::MarkAgentInactive(uint32_t id) noexcept {
  if (id >= active_agent_pos_.size()) return;
  const uint32_t pos = active_agent_pos_[id];
  if (pos == UINT32_MAX) return;
  const uint32_t last_id = active_agents_.back();
  active_agents_[pos] = last_id;
  active_agent_pos_[last_id] = pos;
  active_agents_.pop_back();
  active_agent_pos_[id] = UINT32_MAX;
}

std::atomic<uint64_t> g_scc_detected{0};
std::vector<float> g_completed_trip_sec;
double g_completed_tkin_sum = 0.0;
uint64_t g_completed_tkin_cnt = 0;
std::atomic<uint64_t> g_yield_success{0};
std::atomic<uint64_t> g_enroute_detour{0};
std::atomic<uint64_t> g_siphon_blocks{0};
std::vector<double> g_b3_intent;
std::vector<double> g_b3_ema_tt;
std::vector<double> g_b3_ema_ynofree;
std::vector<double> g_b3_w_raw;
std::vector<uint32_t> g_b3_tick_ynofree;
std::vector<uint32_t> g_b3_tau_stall_sec;
std::vector<uint32_t> g_b3_tick_departures;
std::vector<double> g_b3_fifo_head_age;
std::vector<uint32_t> g_b3_planned_occ;
std::vector<double> g_b3_mu_hat;
std::vector<double> g_b3_vol_ema;
std::vector<double> g_b3_lam_out;
std::vector<uint32_t> g_b3_approaching;
std::vector<double> g_b3_lagrange_lam;
std::atomic<uint64_t> g_yield_no_free_exit{0};
std::atomic<uint64_t> g_yield_no_merge{0};
std::atomic<uint64_t> g_spawn_rerouted{0};

struct B3XrayAgent {
  uint32_t last_edge = UINT32_MAX;
  uint32_t prev_edge = UINT32_MAX;
  double enter_t = 0.0;
  double enter_w = 0.0;
  double enter_w_raw = 0.0;
  double last_enroute_t = -1e9;
  uint32_t last_enroute_best_h = UINT32_MAX;
  float trip_ff_sub = 0.0f;
  float trip_ff_super = 0.0f;
  float trip_queue = 0.0f;
  float trip_wait_adm = 0.0f;
  uint16_t trip_enroute = 0;
  uint16_t trip_scc = 0;
  uint16_t trip_ynf = 0;
  uint8_t enter_rho_bin = 0;
};

struct B3XrayTripRec {
  float real_time;
  float free_flow;
  float ff_sub;
  float ff_super;
  float queue;
  float wait_adm;
  uint16_t enroute;
  uint16_t scc;
  uint16_t ynf;
};

struct B3XrayState {
  bool enabled = false;
  bool initialized = false;
  uint64_t tick_cnt = 0;
  std::vector<B3XrayAgent> agents;
  // Блок 1: фазовый бюджет потерь (окно 300с + итог)
  double win_tkin = 0, win_ff_sub = 0, win_ff_super = 0, win_queue = 0, win_wait_adm = 0;
  double tot_tkin = 0, tot_ff_sub = 0, tot_ff_super = 0, tot_queue = 0, tot_wait_adm = 0;
  // Блок 2: калибровка w_cch / t_actual в 5 корзинах rho
  double cal_w_sum[5] = {}, cal_wraw_sum[5] = {}, cal_t_sum[5] = {};
  uint64_t cal_cnt[5] = {};
  double pred_mae_sum = 0.0, pred_bias_sum = 0.0;
  uint64_t pred_cnt = 0;
  // Блок 3: аудит en-route
  uint64_t enr_total = 0, enr_hit_jam_60s = 0, enr_hit_jam_hop1 = 0, enr_hit_jam_ds = 0, osc_aba_cnt = 0, edge_trans_cnt = 0;
  double enr_bin_tti_sum[4] = {};
  uint64_t enr_bin_cnt[4] = {};
  // Блок 4: концентрация потерь Лоренца
  std::vector<double> cum_edge_loss;
  // Блок 5: Fork Headroom
  uint64_t fork_hr_ok = 0, fork_hr_tot = 0;
  // Блок 6: анатомия scc / yield + хвост top-1%
  uint64_t ynf_deg1 = 0, ynf_cap_jam = 0, ynf_pibt_cyc = 0;
  uint64_t scc_size_bins[4] = {}; // 2, 3-5, 6-20, 20+
  uint64_t scc_cur_streak = 0, scc_max_streak = 0, scc_streak_sum = 0, scc_streak_cnt = 0;
  std::vector<B3XrayTripRec> trips;

  bool IsEnabled() {
    if (!initialized) {
      const char* s = std::getenv("TRAFFIC_B3_XRAY");
      enabled = (s && std::atoi(s) == 1);
      initialized = true;
    }
    return enabled;
  }

  void EnsureAgents(uint32_t n_agents) {
    if (agents.size() < n_agents) agents.resize(n_agents);
  }

  void OnEnroute(uint32_t id, double t_now, uint32_t best_h = UINT32_MAX) {
    if (!IsEnabled()) return;
    if (id >= agents.size()) agents.resize(id + 1);
    agents[id].last_enroute_t = t_now;
    agents[id].last_enroute_best_h = best_h;
    ++agents[id].trip_enroute;
    ++enr_total;
  }

  void OnScc(const std::vector<uint32_t>& cyc) {
    if (!IsEnabled()) return;
    if (cyc.empty()) {
      if (scc_cur_streak > 0) {
        scc_streak_sum += scc_cur_streak;
        ++scc_streak_cnt;
        if (scc_cur_streak > scc_max_streak) scc_max_streak = scc_cur_streak;
        scc_cur_streak = 0;
      }
      return;
    }
    ++scc_cur_streak;
    const size_t sz = cyc.size();
    const int b = (sz <= 2) ? 0 : (sz <= 5 ? 1 : (sz <= 20 ? 2 : 3));
    ++scc_size_bins[b];
    for (uint32_t id : cyc) {
      if (id < agents.size()) ++agents[id].trip_scc;
    }
  }

  void OnYieldNoFree(uint32_t id, uint32_t out_deg, bool in_cyc) {
    if (!IsEnabled()) return;
    if (out_deg <= 1) ++ynf_deg1;
    else if (in_cyc) ++ynf_pibt_cyc;
    else ++ynf_cap_jam;
    if (id < agents.size()) ++agents[id].trip_ynf;
  }

  void OnTripFinish(uint32_t id, float real_time, float free_flow) {
    if (!IsEnabled() || id >= agents.size()) return;
    auto& a = agents[id];
    const int eb = (a.trip_enroute == 0) ? 0 : (a.trip_enroute == 1 ? 1 : (a.trip_enroute <= 3 ? 2 : 3));
    if (free_flow > 1.0f && real_time > 1.0f) {
      enr_bin_tti_sum[eb] += static_cast<double>(real_time / free_flow);
      ++enr_bin_cnt[eb];
    }
    trips.push_back(B3XrayTripRec{
        real_time, free_flow, a.trip_ff_sub, a.trip_ff_super,
        a.trip_queue, a.trip_wait_adm, a.trip_enroute, a.trip_scc, a.trip_ynf});
    a = B3XrayAgent{};
  }

  void OnTick(const data_provider::PhysicsContext& ctx,
              const data_provider::AgentPool& pool,
              const std::vector<uint32_t>& active_agents,
              const std::vector<double>& weights,
              const std::vector<double>& t_free_vec) {
    if (!IsEnabled()) return;
    const uint32_t n_edges = ctx.edge_count;
    const uint32_t n_agents = pool.Size();
    EnsureAgents(n_agents);
    const double t_now = ctx.current_time_sec;
    const size_t n_act = active_agents.size();
    double l_win_wait_adm = 0.0, l_win_queue = 0.0, l_win_ff_sub = 0.0, l_win_ff_super = 0.0, l_win_tkin = 0.0;
    uint64_t l_hit60 = 0, l_hit1 = 0, l_hit_ds = 0, l_trans = 0, l_osc = 0, l_pred_cnt = 0;
    double l_pred_mae = 0.0, l_pred_bias = 0.0;
    double l_cal_w[5] = {}, l_cal_wraw[5] = {}, l_cal_t[5] = {};
    uint64_t l_cal_cnt[5] = {};
    #pragma omp parallel if(n_act >= 2048)
    {
      double t_wait = 0.0, t_q = 0.0, t_sub = 0.0, t_sup = 0.0, t_tkin = 0.0;
      uint64_t t_hit60 = 0, t_hit1 = 0, t_hit_ds = 0, t_trans = 0, t_osc = 0, t_pcnt = 0;
      double t_pmae = 0.0, t_pbias = 0.0;
      double t_cw[5] = {}, t_cwraw[5] = {}, t_ct[5] = {};
      uint64_t t_ccnt[5] = {};
      #pragma omp for schedule(static) nowait
      for (size_t idx_a = 0; idx_a < n_act; ++idx_a) {
        const uint32_t id = active_agents[idx_a];
        if (id >= n_agents) continue;
        auto& ag = agents[id];
        const auto st = pool.status[id];
        if (st == data_provider::AgentStatus::VIRTUAL_BUFFER) {
          t_wait += 1.0; ag.trip_wait_adm += 1.0f;
          continue;
        }
        const uint32_t e = pool.current_edge[id];
        if (e >= n_edges) continue;
        const double cap = (ctx.edge_attributes) ? std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity)) : 1.0;
        const double occ = (ctx.live_volumes) ? static_cast<double>(ctx.live_volumes[e]) : 0.0;
        const double rho = occ / cap;
        if (st == data_provider::AgentStatus::ACTIVE_QUEUE) {
          t_q += 1.0; ag.trip_queue += 1.0f;
          if (t_now - ag.last_enroute_t <= 60.0) {
            ++t_hit60;
            if (e == ag.last_enroute_best_h) ++t_hit1; else ++t_hit_ds;
            ag.last_enroute_t = -1e9;
          }
        } else if (st == data_provider::AgentStatus::ACTIVE_FREE_FLOW) {
          if (rho < 0.5) { t_sub += 1.0; ag.trip_ff_sub += 1.0f; }
          else { t_sup += 1.0; ag.trip_ff_super += 1.0f; }
          if (rho >= 0.8 && t_now - ag.last_enroute_t <= 60.0) {
            ++t_hit60;
            if (e == ag.last_enroute_best_h) ++t_hit1; else ++t_hit_ds;
            ag.last_enroute_t = -1e9;
          }
          if (ctx.edge_attributes && e < t_free_vec.size() && t_free_vec[e] > 0.1) {
            const auto& ea = ctx.edge_attributes[e];
            const float j_val = traffic::physics::DavidsonJByClass(ea.highway_class);
            const double t_hyp = std::max(t_free_vec[e], static_cast<double>(
                traffic::physics::ComputeHyperbolicTravelTime(static_cast<float>(occ), static_cast<float>(t_free_vec[e]),
                                                              ea.visual_capacity, ea.jam_capacity, j_val)));
            t_tkin += t_free_vec[e] / t_hyp;
          }
        }
        if (e != ag.last_edge) {
          if (ag.last_edge != UINT32_MAX) {
            const double t_act = std::max(0.0, t_now - ag.enter_t);
            if (t_act > 0.0 && ag.enter_w > 0.0 && ag.enter_rho_bin < 5) {
              t_cw[ag.enter_rho_bin] += ag.enter_w;
              t_cwraw[ag.enter_rho_bin] += (ag.enter_w_raw > 0.0 ? ag.enter_w_raw : ag.enter_w);
              t_ct[ag.enter_rho_bin] += t_act;
              ++t_ccnt[ag.enter_rho_bin];
              t_pmae += std::abs(ag.enter_w - t_act);
              t_pbias += (ag.enter_w / t_act);
              ++t_pcnt;
            }
            ++t_trans;
            if (e == ag.prev_edge) ++t_osc;
          }
          ag.prev_edge = ag.last_edge;
          ag.last_edge = e;
          ag.enter_t = t_now;
          ag.enter_w = (e < weights.size()) ? weights[e] : 0.0;
          ag.enter_w_raw = (e < g_b3_w_raw.size()) ? g_b3_w_raw[e] : ag.enter_w;
          ag.enter_rho_bin = static_cast<uint8_t>(std::min(4, static_cast<int>(rho * 5.0)));
        }
      }
      #pragma omp critical
      {
        l_win_wait_adm += t_wait; l_win_queue += t_q; l_win_ff_sub += t_sub;
        l_win_ff_super += t_sup; l_win_tkin += t_tkin;
        l_hit60 += t_hit60; l_hit1 += t_hit1; l_hit_ds += t_hit_ds;
        l_trans += t_trans; l_osc += t_osc; l_pred_cnt += t_pcnt;
        l_pred_mae += t_pmae; l_pred_bias += t_pbias;
        for (int b = 0; b < 5; ++b) {
          l_cal_w[b] += t_cw[b]; l_cal_wraw[b] += t_cwraw[b];
          l_cal_t[b] += t_ct[b]; l_cal_cnt[b] += t_ccnt[b];
        }
      }
    }
    win_wait_adm += l_win_wait_adm; tot_wait_adm += l_win_wait_adm;
    win_queue += l_win_queue; tot_queue += l_win_queue;
    win_ff_sub += l_win_ff_sub; tot_ff_sub += l_win_ff_sub;
    win_ff_super += l_win_ff_super; tot_ff_super += l_win_ff_super;
    win_tkin += l_win_tkin; tot_tkin += l_win_tkin;
    enr_hit_jam_60s += l_hit60; enr_hit_jam_hop1 += l_hit1; enr_hit_jam_ds += l_hit_ds;
    edge_trans_cnt += l_trans; osc_aba_cnt += l_osc;
    pred_mae_sum += l_pred_mae; pred_bias_sum += l_pred_bias; pred_cnt += l_pred_cnt;
    for (int b = 0; b < 5; ++b) {
      cal_w_sum[b] += l_cal_w[b]; cal_wraw_sum[b] += l_cal_wraw[b];
      cal_t_sum[b] += l_cal_t[b]; cal_cnt[b] += l_cal_cnt[b];
    }
    ++tick_cnt;
    if (tick_cnt % 300 == 0 && ctx.edge_attributes && ctx.live_volumes) {
      if (cum_edge_loss.size() != n_edges) cum_edge_loss.assign(n_edges, 0.0);
      std::vector<double> win_loss;
      win_loss.reserve(4096);
      double win_loss_sum = 0.0;
      uint64_t w_hr_ok = 0, w_hr_tot = 0;
      for (uint32_t e = 0; e < n_edges; ++e) {
        const double occ = static_cast<double>(ctx.live_volumes[e]);
        if (occ <= 0.0) continue;
        const auto& ea = ctx.edge_attributes[e];
        const double cap = std::max(1.0, static_cast<double>(ea.jam_capacity));
        const double rho = occ / cap;
        const double tf = (e < t_free_vec.size() && t_free_vec[e] > 0.1) ? t_free_vec[e] : 1.0;
        const float j_val = traffic::physics::DavidsonJByClass(ea.highway_class);
        const double t_hyp = std::max(tf, static_cast<double>(
            traffic::physics::ComputeHyperbolicTravelTime(static_cast<float>(occ), static_cast<float>(tf),
                                                          ea.visual_capacity, ea.jam_capacity, j_val)));
        const double loss = occ * (1.0 - tf / t_hyp);
        if (loss > 0.0) {
          cum_edge_loss[e] += loss;
          win_loss.push_back(loss);
          win_loss_sum += loss;
        }
        const bool is_q = (ctx.queue_volumes && ctx.queue_volumes[e] > 0);
        if ((rho > 0.7 || is_q) && ctx.graph_view) {
          const uint32_t beg = ctx.graph_view->row_ptr[e], end = ctx.graph_view->row_ptr[e + 1];
          if (end > beg + 1) {
            ++w_hr_tot; ++fork_hr_tot;
            bool has_free = false;
            for (uint32_t k = beg; k < end; ++k) {
              const uint32_t v = ctx.graph_view->col_ind[k];
              if (v < n_edges) {
                const double cv = std::max(1.0, static_cast<double>(ctx.edge_attributes[v].jam_capacity));
                if (static_cast<double>(ctx.live_volumes[v]) / cv < 0.4) { has_free = true; break; }
              }
            }
            if (has_free) { ++w_hr_ok; ++fork_hr_ok; }
          }
        }
      }
      std::sort(win_loss.begin(), win_loss.end(), std::greater<double>());
      auto top_share = [&](double pct) -> double {
        if (win_loss_sum <= 1e-9 || win_loss.empty()) return 0.0;
        const size_t k = std::min(win_loss.size(), std::max<size_t>(1, static_cast<size_t>(n_edges * pct)));
        double s = 0.0;
        for (size_t i = 0; i < k; ++i) s += win_loss[i];
        return s / win_loss_sum;
      };
      const double hr_frac = (w_hr_tot > 0) ? (static_cast<double>(w_hr_ok) / static_cast<double>(w_hr_tot)) : 0.0;
      const double p_mae = (pred_cnt > 0) ? (pred_mae_sum / static_cast<double>(pred_cnt)) : 0.0;
      const double p_bias = (pred_cnt > 0) ? (pred_bias_sum / static_cast<double>(pred_cnt)) : 0.0;
      std::printf("[XRAY] t=%.0f phase_kin=%.0f ff_sub=%.0f ff_sup=%.0f q=%.0f wadm=%.0f lorenz_1_5_10=%.3f/%.3f/%.3f fork_hr=%.3f pred_mae=%.2f pred_bias=%.3f\n",
                  t_now, win_tkin, win_ff_sub, win_ff_super, win_queue, win_wait_adm,
                  top_share(0.01), top_share(0.05), top_share(0.10), hr_frac, p_mae, p_bias);
      win_tkin = win_ff_sub = win_ff_super = win_queue = win_wait_adm = 0.0;
    }
  }

  std::string FormatJson() {
    if (!IsEnabled()) return "";
    if (scc_cur_streak > 0) {
      scc_streak_sum += scc_cur_streak;
      ++scc_streak_cnt;
      if (scc_cur_streak > scc_max_streak) scc_max_streak = scc_cur_streak;
      scc_cur_streak = 0;
    }
    std::ostringstream os;
    os << std::fixed << std::setprecision(4);
    os << "{\n";
    os << "    \"phase_budget\": {\"t_kin\": " << tot_tkin << ", \"t_ff_sub\": " << tot_ff_sub
       << ", \"t_ff_super\": " << tot_ff_super << ", \"t_queue\": " << tot_queue
       << ", \"t_wait_adm\": " << tot_wait_adm << "},\n";
    os << "    \"weight_calibration_w_over_t\": [";
    for (int i = 0; i < 5; ++i) {
      const double r = (cal_t_sum[i] > 1e-6) ? (cal_w_sum[i] / cal_t_sum[i]) : 0.0;
      os << (i ? ", " : "") << r;
    }
    os << "],\n";
    os << "    \"weight_calibration_wraw_over_t\": [";
    for (int i = 0; i < 5; ++i) {
      const double r = (cal_t_sum[i] > 1e-6) ? (cal_wraw_sum[i] / cal_t_sum[i]) : 0.0;
      os << (i ? ", " : "") << r;
    }
    os << "],\n";
    os << "    \"pred_mae_sec\": " << ((pred_cnt > 0) ? (pred_mae_sum / static_cast<double>(pred_cnt)) : 0.0) << ",\n";
    os << "    \"pred_bias\": " << ((pred_cnt > 0) ? (pred_bias_sum / static_cast<double>(pred_cnt)) : 0.0) << ",\n";
    os << "    \"weight_calibration_cnt\": [";
    for (int i = 0; i < 5; ++i) os << (i ? ", " : "") << cal_cnt[i];
    os << "],\n";
    const double hit_jam_rate = (enr_total > 0) ? (static_cast<double>(enr_hit_jam_60s) / static_cast<double>(enr_total)) : 0.0;
    const double osc_rate = (edge_trans_cnt > 0) ? (static_cast<double>(osc_aba_cnt) / static_cast<double>(edge_trans_cnt)) : 0.0;
    os << "    \"enroute_audit\": {\"total\": " << enr_total << ", \"hit_jam_60s\": " << enr_hit_jam_60s
       << ", \"hit_jam_hop1\": " << enr_hit_jam_hop1 << ", \"hit_jam_downstream\": " << enr_hit_jam_ds
       << ", \"hit_jam_rate\": " << hit_jam_rate << ", \"osc_aba\": " << osc_aba_cnt
       << ", \"osc_rate\": " << osc_rate << ", \"tti_by_enr_0_1_23_4p\": [";
    for (int i = 0; i < 4; ++i) {
      const double m = (enr_bin_cnt[i] > 0) ? (enr_bin_tti_sum[i] / static_cast<double>(enr_bin_cnt[i])) : 0.0;
      os << (i ? ", " : "") << m;
    }
    os << "]},\n";
    double cum_sum = 0.0;
    std::vector<double> nz;
    for (double v : cum_edge_loss) { if (v > 0.0) { cum_sum += v; nz.push_back(v); } }
    std::sort(nz.begin(), nz.end(), std::greater<double>());
    auto cum_share = [&](double pct) -> double {
      if (cum_sum <= 1e-9 || nz.empty()) return 0.0;
      const size_t k = std::min(nz.size(), std::max<size_t>(1, static_cast<size_t>(cum_edge_loss.size() * pct)));
      double s = 0.0;
      for (size_t i = 0; i < k; ++i) s += nz[i];
      return s / cum_sum;
    };
    os << "    \"lorenz_edge_loss\": {\"top1pct\": " << cum_share(0.01)
       << ", \"top5pct\": " << cum_share(0.05) << ", \"top10pct\": " << cum_share(0.10) << "},\n";
    const double hr_all = (fork_hr_tot > 0) ? (static_cast<double>(fork_hr_ok) / static_cast<double>(fork_hr_tot)) : 0.0;
    os << "    \"fork_headroom\": {\"ok\": " << fork_hr_ok << ", \"tot\": " << fork_hr_tot << ", \"ratio\": " << hr_all << "},\n";
    const double mean_streak = (scc_streak_cnt > 0) ? (static_cast<double>(scc_streak_sum) / static_cast<double>(scc_streak_cnt)) : 0.0;
    os << "    \"scc_yield_anatomy\": {\"ynf_deg1\": " << ynf_deg1 << ", \"ynf_cap_jam\": " << ynf_cap_jam
       << ", \"ynf_pibt_cyc\": " << ynf_pibt_cyc << ", \"scc_bins_2_5_20_20p\": ["
       << scc_size_bins[0] << ", " << scc_size_bins[1] << ", " << scc_size_bins[2] << ", " << scc_size_bins[3]
       << "], \"scc_mean_life\": " << mean_streak << ", \"scc_max_life\": " << scc_max_streak << "},\n";
    double t1_rt = 0, t1_fk = 0, t1_sub = 0, t1_sup = 0, t1_q = 0, t1_wa = 0, t1_enr = 0, t1_scc = 0, t1_ynf = 0;
    size_t t1_n = 0;
    if (!trips.empty()) {
      t1_n = std::max<size_t>(1, trips.size() / 100);
      std::nth_element(trips.begin(), trips.begin() + t1_n, trips.end(),
                       [](const B3XrayTripRec& a, const B3XrayTripRec& b) { return a.real_time > b.real_time; });
      for (size_t i = 0; i < t1_n; ++i) {
        const auto& r = trips[i];
        t1_rt += r.real_time; t1_fk += r.free_flow; t1_sub += r.ff_sub; t1_sup += r.ff_super;
        t1_q += r.queue; t1_wa += r.wait_adm; t1_enr += r.enroute; t1_scc += r.scc; t1_ynf += r.ynf;
      }
      const double inv = 1.0 / static_cast<double>(t1_n);
      t1_rt *= inv; t1_fk *= inv; t1_sub *= inv; t1_sup *= inv;
      t1_q *= inv; t1_wa *= inv; t1_enr *= inv; t1_scc *= inv; t1_ynf *= inv;
    }
    os << "    \"top1pct_tail_portrait\": {\"n\": " << t1_n << ", \"real_time\": " << t1_rt
       << ", \"t_kin\": " << t1_fk << ", \"ff_sub\": " << t1_sub << ", \"ff_super\": " << t1_sup
       << ", \"queue\": " << t1_q << ", \"wait_adm\": " << t1_wa
       << ", \"enroute\": " << t1_enr << ", \"scc\": " << t1_scc << ", \"ynf\": " << t1_ynf << "}\n";
    os << "  }";
    return os.str();
  }
};

B3XrayState g_b3_xray;
std::string FormatB3XrayJson() { return g_b3_xray.FormatJson(); }
void RecordB3XrayTripFinish(uint32_t id, float real_time, float free_flow) {
  g_b3_xray.OnTripFinish(id, real_time, free_flow);
}

void TrafficEngine::StepStrictPriorityRoundV2(data_provider::PhysicsContext &ctx) {
  auto t_step0 = std::chrono::steady_clock::now();
  static uint64_t fast_pibt_ns = 0;
  static uint64_t fast_enroute_ns = 0;
  static uint64_t fast_init_ns = 0;
  static uint64_t fast_wardrop_ns = 0;
  const uint32_t n_edges = ctx.edge_count;
  const uint32_t n_agents = agent_pool_.Size();
  if (active_agent_pos_.size() != n_agents) {
    RebuildActiveAgentsCache();
  }
  g_b3_xray.OnTick(ctx, agent_pool_, active_agents_, g_online_dual.weights, g_online_dual.t_free_vec);
  {
    struct B3HeatmapWriter {
      int step_sec = 0;
      std::string out_path;
      std::ofstream ofs;
      std::vector<uint8_t> buf;
      uint32_t last_tick = UINT32_MAX;
      bool initialized = false;

      void Init() {
        if (initialized) return;
        initialized = true;
        const char* s = std::getenv("TRAFFIC_HEATMAP_STEP_SEC");
        step_sec = s ? std::atoi(s) : 0;
        const char* p = std::getenv("TRAFFIC_HEATMAP_OUT");
        if (p) out_path = p;
        if (step_sec > 0 && !out_path.empty()) {
          ofs.open(out_path, std::ios::binary | std::ios::trunc);
          buf.reserve(512 * 1024);
        }
      }

      void Flush() {
        if (!buf.empty() && ofs.is_open()) {
          ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
          buf.clear();
        }
      }

      void OnTick(const data_provider::PhysicsContext& c) {
        if (!initialized) Init();
        if (step_sec <= 0 || !ofs.is_open() || c.live_volumes == nullptr || c.edge_attributes == nullptr) return;
        const uint32_t tick_u32 = c.current_time_sec;
        if (tick_u32 == last_tick || (tick_u32 % static_cast<uint32_t>(step_sec)) != 0u) return;
        last_tick = tick_u32;

        static std::vector<std::pair<uint32_t, uint8_t>> active_edges;
        active_edges.clear();
        for (uint32_t e = 0; e < c.edge_count; ++e) {
          const uint32_t occ = c.live_volumes[e];
          if (occ == 0u) continue;
          const double c_jam = std::max(1.0, static_cast<double>(c.edge_attributes[e].jam_capacity));
          const int load_i = static_cast<int>(std::lround(255.0 * static_cast<double>(occ) / c_jam));
          const uint8_t load_u8 = static_cast<uint8_t>(std::clamp(load_i, 1, 255));
          active_edges.emplace_back(e, load_u8);
        }
        const uint32_t cnt_u32 = static_cast<uint32_t>(active_edges.size());
        const size_t frame_bytes = 8u + static_cast<size_t>(cnt_u32) * 5u;
        if (buf.size() + frame_bytes > 512u * 1024u) {
          Flush();
        }
        const size_t pos = buf.size();
        buf.resize(pos + frame_bytes);
        uint8_t* dst = buf.data() + pos;
        std::memcpy(dst, &tick_u32, 4);
        std::memcpy(dst + 4, &cnt_u32, 4);
        dst += 8;
        for (const auto& kv : active_edges) {
          std::memcpy(dst, &kv.first, 4);
          dst[4] = kv.second;
          dst += 5;
        }
      }

      ~B3HeatmapWriter() {
        Flush();
        if (ofs.is_open()) ofs.close();
      }
    };
    static B3HeatmapWriter g_b3_heatmap;
    g_b3_heatmap.OnTick(ctx);
  }
  static const int b3_nofuture_mode_step = []() {
    const char* env = std::getenv("TRAFFIC_B3_NOFUTURE_MODE");
    return env ? std::atoi(env) : 0;
  }();
  static const double b3_little_h_step = []() {
    const char* s = std::getenv("TRAFFIC_B3_LITTLE_INTENT_H");
    return s ? std::atof(s) : 0.0;
  }();
  static const bool b3_tau_stall_step = []() {
    const char* s1 = std::getenv("TRAFFIC_B3_TAU_STALL");
    const char* s2 = std::getenv("TRAFFIC_B3_STALL_FIRST_MERGE");
    return (s1 && std::atoi(s1) == 1) || (s2 && std::atoi(s2) == 1);
  }();
  static const bool b3_obs_discharge_step = []() {
    const char* s = std::getenv("TRAFFIC_B3_OBS_DISCHARGE");
    return s && std::atoi(s) == 1;
  }();
  static const int b3_ctm_balance_step = []() {
    const char* s = std::getenv("TRAFFIC_B3_CTM_BALANCE");
    return s ? std::atoi(s) : 0;
  }();
  if (b3_ctm_balance_step > 0) {
    if (g_b3_tick_departures.size() != n_edges) g_b3_tick_departures.assign(n_edges, 0u);
    if (g_b3_lam_out.size() != n_edges) g_b3_lam_out.assign(n_edges, 0.0);
    const double h_ctm = (b3_little_h_step > 0.0) ? b3_little_h_step : 30.0;
    const double alpha_ctm = 1.0 / h_ctm;
    const double keep_ctm = 1.0 - alpha_ctm;
    for (uint32_t e = 0; e < n_edges; ++e) {
      g_b3_lam_out[e] = keep_ctm * g_b3_lam_out[e] + alpha_ctm * static_cast<double>(g_b3_tick_departures[e]);
    }
    if (!b3_tau_stall_step && !b3_obs_discharge_step) {
      std::fill(g_b3_tick_departures.begin(), g_b3_tick_departures.end(), 0u);
    }
  }
  if (b3_obs_discharge_step) {
    if (g_b3_tick_departures.size() != n_edges) g_b3_tick_departures.assign(n_edges, 0u);
    if (g_b3_mu_hat.size() != n_edges) {
      g_b3_mu_hat.resize(n_edges);
      for (uint32_t e = 0; e < n_edges; ++e) {
        const double lanes_e = (ctx.edge_attributes != nullptr)
            ? std::max(1.0, static_cast<double>(ctx.edge_attributes[e].lanes))
            : 1.0;
        g_b3_mu_hat[e] = std::max(0.1, lanes_e / 1.8);
      }
    }
    const double h_obs = (b3_little_h_step > 0.0) ? b3_little_h_step : 30.0;
    const double alpha_obs = 1.0 / h_obs;
    const double keep_obs = 1.0 - alpha_obs;
    for (uint32_t e = 0; e < n_edges; ++e) {
      const uint32_t occ_e = (ctx.live_volumes != nullptr) ? ctx.live_volumes[e] : 0u;
      const uint32_t q_e = (ctx.queue_volumes != nullptr)
          ? ctx.queue_volumes[e].load(std::memory_order_relaxed)
          : 0u;
      double sample = static_cast<double>(g_b3_tick_departures[e]);
      if (occ_e == 0u && q_e == 0u) {
        const double lanes_e = (ctx.edge_attributes != nullptr)
            ? std::max(1.0, static_cast<double>(ctx.edge_attributes[e].lanes))
            : 1.0;
        sample = std::max(0.1, lanes_e / 1.8);
      }
      g_b3_mu_hat[e] = keep_obs * g_b3_mu_hat[e] + alpha_obs * sample;
    }
    if (!b3_tau_stall_step) {
      std::fill(g_b3_tick_departures.begin(), g_b3_tick_departures.end(), 0u);
    }
  }
  if (b3_tau_stall_step) {
    if (g_b3_tau_stall_sec.size() != n_edges) g_b3_tau_stall_sec.assign(n_edges, 0u);
    if (g_b3_tick_departures.size() != n_edges) g_b3_tick_departures.assign(n_edges, 0u);
    for (uint32_t e = 0; e < n_edges; ++e) {
      const uint32_t q_e = (ctx.queue_volumes != nullptr)
          ? ctx.queue_volumes[e].load(std::memory_order_relaxed)
          : 0u;
      const uint32_t occ_e = (ctx.live_volumes != nullptr) ? ctx.live_volumes[e] : 0u;
      const uint32_t c_jam = (ctx.edge_attributes != nullptr)
          ? std::max<uint32_t>(1u, ctx.edge_attributes[e].jam_capacity)
          : 1u;
      if ((q_e > 0u || occ_e >= c_jam) && g_b3_tick_departures[e] == 0u) {
        ++g_b3_tau_stall_sec[e];
      } else {
        g_b3_tau_stall_sec[e] = 0u;
      }
      g_b3_tick_departures[e] = 0u;
    }
  }
  static const bool b3_fifo_head_age_step = []() {
    const char* s = std::getenv("TRAFFIC_B3_FIFO_HEAD_AGE");
    return s && std::atoi(s) == 1;
  }();
  if (b3_fifo_head_age_step) {
    static thread_local std::vector<double> max_q_age;
    static thread_local std::vector<double> max_ff_age;
    max_q_age.assign(n_edges, 0.0);
    max_ff_age.assign(n_edges, 0.0);
    g_b3_fifo_head_age.assign(n_edges, 0.0);
    const double t_now = static_cast<double>(ctx.current_time_sec);
    for (uint32_t id : active_agents_) {
      if (id >= agent_pool_.current_edge.size()) continue;
      const uint32_t e = agent_pool_.current_edge[id];
      if (e >= n_edges) continue;
      const double age = std::max(0.0, t_now - static_cast<double>(agent_pool_.edge_enter_time_sec[id]));
      if (agent_pool_.in_queue[id] != 0) {
        if (age > max_q_age[e]) max_q_age[e] = age;
      } else {
        if (age > max_ff_age[e]) max_ff_age[e] = age;
      }
    }
    for (uint32_t e = 0; e < n_edges; ++e) {
      if (max_q_age[e] > 0.0) {
        g_b3_fifo_head_age[e] = max_q_age[e];
      } else if (ctx.live_volumes != nullptr && ctx.edge_attributes != nullptr &&
                 ctx.live_volumes[e] >= std::max<uint32_t>(1u, ctx.edge_attributes[e].jam_capacity) &&
                 max_ff_age[e] > 0.0) {
        g_b3_fifo_head_age[e] = max_ff_age[e];
      }
    }
  }
  static const bool b3_plan_excess_step = []() {
    const char* s = std::getenv("TRAFFIC_B3_PLAN_EXCESS");
    return s && std::atoi(s) == 1;
  }();
  if (b3_plan_excess_step) {
    static uint32_t last_plan_epoch = UINT32_MAX;
    const uint32_t cur_plan_epoch = ctx.current_time_sec / 5u;
    if (g_b3_planned_occ.size() != n_edges || cur_plan_epoch != last_plan_epoch) {
      last_plan_epoch = cur_plan_epoch;
      g_b3_planned_occ.assign(n_edges, 0u);
      for (uint32_t id : active_agents_) {
        const auto r = route_arena_.GetRoute(id);
        const uint32_t prog = (id < agent_pool_.route_progress_idx.size()) ? agent_pool_.route_progress_idx[id] : 0u;
        for (uint32_t k = prog; k < r.size(); ++k) {
          const uint32_t e = r[k];
          if (e < n_edges) ++g_b3_planned_occ[e];
        }
      }
    }
  }
  static const double b3_approach_h_step = []() {
    const char* s = std::getenv("TRAFFIC_B3_APPROACH_INTENT_H");
    return (s && *s) ? std::atof(s) : 0.0;
  }();
  if (b3_approach_h_step > 0.0) {
    static uint32_t last_app_epoch = UINT32_MAX;
    const uint32_t cur_app_epoch = ctx.current_time_sec / 5u;
    if (g_b3_approaching.size() != n_edges || cur_app_epoch != last_app_epoch) {
      last_app_epoch = cur_app_epoch;
      g_b3_approaching.assign(n_edges, 0u);
      for (uint32_t id : active_agents_) {
        if (id >= agent_pool_.current_edge.size()) continue;
        const uint32_t cur_e = agent_pool_.current_edge[id];
        if (cur_e >= n_edges) continue;
        const auto r = route_arena_.GetRoute(id);
        const uint32_t prog = agent_pool_.route_progress_idx[id];
        if (prog + 1 >= r.size()) continue;
        const uint32_t next_e = r[prog + 1];
        if (next_e >= n_edges) continue;
        const float len_m = (cur_e < edge_lengths_cache_.size()) ? edge_lengths_cache_[cur_e] : 0.0f;
        const float rem_m = std::max(0.0f, len_m - agent_pool_.pos_meters[id]);
        const float spd = std::max(1.0f, agent_pool_.velocity_mps[id]);
        const double rem_sec = (agent_pool_.in_queue[id] != 0) ? 0.0 : static_cast<double>(rem_m / spd);
        if (rem_sec <= b3_approach_h_step) {
          ++g_b3_approaching[next_e];
        }
      }
    }
  }
  static const double b3_lagrange_eta_step = []() {
    const char* s = std::getenv("TRAFFIC_B3_LAGRANGE_ETA");
    return (s && *s) ? std::atof(s) : 0.0;
  }();
  static const double b3_lagrange_decay_step = []() {
    const char* s = std::getenv("TRAFFIC_B3_LAGRANGE_DECAY");
    double v = (s && *s) ? std::atof(s) : 0.0;
    return std::clamp(v, 0.0, 1.0);
  }();
  static const bool b3_lagrange_norm_step = []() {
    const char* s = std::getenv("TRAFFIC_B3_LAGRANGE_NORM");
    return s && std::atoi(s) == 1;
  }();
  if (b3_lagrange_eta_step > 0.0 && ctx.live_volumes != nullptr && ctx.edge_attributes != nullptr) {
    if (g_b3_lagrange_lam.size() != n_edges) g_b3_lagrange_lam.assign(n_edges, 0.0);
    const double w_mps = 7.5 / 1.8;
    const double keep_lam = 1.0 - b3_lagrange_decay_step;
    #pragma omp parallel for schedule(static) if(n_edges >= 4096)
    for (uint32_t e = 0; e < n_edges; ++e) {
      const double tf_e = (e < g_online_dual.t_free_vec.size() && g_online_dual.t_free_vec[e] > 0.05)
          ? g_online_dual.t_free_vec[e]
          : std::max(0.05, static_cast<double>(ctx.edge_attributes[e].t_free_base));
      const double len_m = (ctx.edge_lengths_m != nullptr && ctx.edge_lengths_m[e] > 0.0f)
          ? static_cast<double>(ctx.edge_lengths_m[e])
          : (13.89 * tf_e);
      const double vf_mps = std::max(1.0, len_m / tf_e);
      const double rho_c = w_mps / (vf_mps + w_mps);
      const double c_jam = std::max(1.0, static_cast<double>(ctx.edge_attributes[e].jam_capacity));
      const double c_crit = std::max(0.25, rho_c * c_jam);
      const double occ_e = static_cast<double>(ctx.live_volumes[e]);
      const double resid = b3_lagrange_norm_step
          ? std::max(0.0, (occ_e - c_crit) / c_jam)
          : (occ_e - c_crit);
      g_b3_lagrange_lam[e] = std::clamp(keep_lam * g_b3_lagrange_lam[e] + b3_lagrange_eta_step * resid, 0.0, 3600.0);
    }
  }
  static const bool b3_ynf_barrier_step = []() {
    const char* s = std::getenv("TRAFFIC_B3_YNOFREE_BARRIER");
    return s && std::atoi(s) == 1;
  }();
  if (b3_ynf_barrier_step) {
    if (g_b3_ema_ynofree.size() != n_edges) g_b3_ema_ynofree.assign(n_edges, 0.0);
    if (g_b3_tick_ynofree.size() != n_edges) g_b3_tick_ynofree.assign(n_edges, 0u);
    const double h_ynf = (b3_little_h_step > 0.0) ? b3_little_h_step : 30.0;
    const double eta_ynf = std::clamp(1.0 / h_ynf, 0.01, 1.0);
    const double keep_ynf = 1.0 - eta_ynf;
    for (uint32_t e = 0; e < n_edges; ++e) {
      g_b3_ema_ynofree[e] = keep_ynf * g_b3_ema_ynofree[e] + eta_ynf * static_cast<double>(g_b3_tick_ynofree[e]);
      g_b3_tick_ynofree[e] = 0u;
    }
  }
  if (b3_little_h_step > 0.0) {
    static uint64_t little_step = 0;
    static const uint64_t little_period = []() {
      const char* s = std::getenv("TRAFFIC_B3_INTENT_PERIOD");
      const int v = s ? std::atoi(s) : 5;
      return static_cast<uint64_t>(std::max(1, v));
    }();
    static const bool b3_little_eta = []() {
      const char* s = std::getenv("TRAFFIC_B3_LITTLE_ETA");
      return s && std::atoi(s) == 1;
    }();
    if (little_step++ % little_period == 0) {
      static std::vector<float> cur_lambda;
      cur_lambda.assign(n_edges, 0.0f);
      const double inv_h = 1.0 / b3_little_h_step;
      const double max_tau = 3.0 * b3_little_h_step;
      const auto& tf_vec = g_online_dual.t_free_vec;
      const bool has_tf = (tf_vec.size() == n_edges);
      const auto* q_vols = b3_little_eta ? queue_edge_volumes_.get() : nullptr;
      const auto* e_attrs = b3_little_eta ? router_manager_.get_edge_attributes_ptr() : nullptr;
      for (uint32_t id : active_agents_) {
        const auto r = route_arena_.GetRoute(id);
        const uint32_t prog = agent_pool_.route_progress_idx[id];
        double tau = 0.0;
        if (b3_little_eta && q_vols && e_attrs && prog < r.size() && r[prog] < n_edges) {
          const uint32_t e0 = r[prog];
          const double q0 = static_cast<double>(q_vols[e0].load(std::memory_order_relaxed));
          if (q0 > 0.0) {
            const double cap_q0 = static_cast<double>(std::max<uint32_t>(1u, e_attrs[e0].lanes)) / 1.8;
            tau += 0.5 * q0 / cap_q0;
          }
        }
        for (uint32_t k = 1; prog + k < r.size(); ++k) {
          const uint32_t e = r[prog + k];
          if (e >= n_edges) break;
          double te = has_tf ? tf_vec[e] : 5.0;
          if (b3_little_eta && q_vols && e_attrs) {
            const double qv = static_cast<double>(q_vols[e].load(std::memory_order_relaxed));
            if (qv > 0.0) {
              const double cap_qe = static_cast<double>(std::max<uint32_t>(1u, e_attrs[e].lanes)) / 1.8;
              te += qv / cap_qe;
            }
          }
          tau += std::max(0.5, te);
          if (tau > max_tau) break;
          cur_lambda[e] += static_cast<float>(inv_h * std::exp(-tau * inv_h));
        }
      }
      const double eta = std::clamp(static_cast<double>(little_period) * inv_h, 0.01, 1.0);
      if (g_b3_intent.size() != n_edges) {
        g_b3_intent.resize(n_edges, 0.0);
        for (uint32_t e = 0; e < n_edges; ++e) {
          g_b3_intent[e] = static_cast<double>(cur_lambda[e]);
        }
      } else {
        const double keep = 1.0 - eta;
        for (uint32_t e = 0; e < n_edges; ++e) {
          g_b3_intent[e] = keep * g_b3_intent[e] + eta * static_cast<double>(cur_lambda[e]);
        }
      }
    }
  } else if (b3_nofuture_mode_step == 1) {
    static uint64_t intent_step = 0;
    static const uint64_t intent_period = []() {
      const char* s = std::getenv("TRAFFIC_B3_INTENT_PERIOD");
      const int v = s ? std::atoi(s) : 10;
      return static_cast<uint64_t>(std::max(1, v));
    }();
    static const uint32_t intent_hops = []() {
      const char* s = std::getenv("TRAFFIC_B3_INTENT_HOPS");
      const int v = s ? std::atoi(s) : 8;
      return static_cast<uint32_t>(std::max(1, v));
    }();
    static const double intent_ema_alpha = []() {
      const char* s = std::getenv("TRAFFIC_B3_INTENT_EMA_ALPHA");
      return s ? std::atof(s) : 0.0;
    }();
    if (intent_step++ % intent_period == 0) {
      if (intent_ema_alpha > 0.0 && intent_ema_alpha < 1.0) {
        static std::vector<float> cur_intent;
        cur_intent.assign(n_edges, 0.0f);
        for (uint32_t id : active_agents_) {
          const auto r = route_arena_.GetRoute(id);
          const uint32_t prog = agent_pool_.route_progress_idx[id];
          float w = 0.8f;
          for (uint32_t k = 1; k <= intent_hops && prog + k < r.size(); ++k) {
            const uint32_t e = r[prog + k];
            if (e < n_edges) cur_intent[e] += w;
            w *= 0.8f;
          }
        }
        if (g_b3_intent.size() != n_edges) {
          g_b3_intent.resize(n_edges, 0.0);
          for (uint32_t e = 0; e < n_edges; ++e) {
            g_b3_intent[e] = static_cast<double>(cur_intent[e]);
          }
        } else {
          const double keep = 1.0 - intent_ema_alpha;
          for (uint32_t e = 0; e < n_edges; ++e) {
            g_b3_intent[e] = keep * g_b3_intent[e] + intent_ema_alpha * static_cast<double>(cur_intent[e]);
          }
        }
      } else {
        g_b3_intent.assign(n_edges, 0.0);
        for (uint32_t id : active_agents_) {
          const auto r = route_arena_.GetRoute(id);
          const uint32_t prog = agent_pool_.route_progress_idx[id];
          double w = 0.8;
          for (uint32_t k = 1; k <= intent_hops && prog + k < r.size(); ++k) {
            const uint32_t e = r[prog + k];
            if (e < n_edges) g_b3_intent[e] += w;
            w *= 0.8;
          }
        }
      }
    }
  }
  // Общий флаг на весь подшаг (P1 -> release -> retry), не сбрасывается.
  if (moved_gen_.size() < n_agents) moved_gen_.assign(n_agents, 0);
  ++current_moved_gen_;
  if (current_moved_gen_ == 0) {
    std::fill(moved_gen_.begin(), moved_gen_.end(), 0);
    current_moved_gen_ = 1;
  }
  const uint32_t mgen = current_moved_gen_;
  struct MovedProxy {
    std::vector<uint32_t>& gen;
    uint32_t mgen;
    struct Ref {
      uint32_t& slot;
      uint32_t mgen;
      operator bool() const noexcept { return slot == mgen; }
      Ref& operator=(uint8_t v) noexcept { slot = v ? mgen : 0; return *this; }
    };
    Ref operator[](uint32_t id) noexcept { return {gen[id], mgen}; }
  } moved{moved_gen_, mgen};

  // Работаем на месте с agent_pool_ без копирования 2.78M INACTIVE агентов.
  // На случай исключения поддерживаем лёгкий откат только затронутых очередей/контекста.
  data_provider::AgentPool &draft_pool = agent_pool_;
  std::span<const uint32_t> draft_live(ctx.live_volumes, n_edges);
  static thread_local std::vector<uint32_t> draft_admission;
  draft_admission.assign(admission_queue_.begin(), admission_queue_.end());
  auto &draft_waiting_adm = waiting_admission_;
  auto &draft_trip_spawn_time = trip_spawn_sim_time_;
  uint64_t draft_spawn_delta = 0;
  uint32_t draft_hold_occ = strict_cap_hold_occupancy_;
  bool draft_cycle_detected = ctx.strict_cap_cycle_detected;
  static thread_local std::vector<uint32_t> draft_completed;
  draft_completed.clear();
  if (ctx.completed_agents_out != nullptr) {
    draft_completed.assign(ctx.completed_agents_out->begin(), ctx.completed_agents_out->end());
  }

  data_provider::PhysicsContext draft_ctx = ctx;
  draft_ctx.cap_hold_occupancy = &draft_hold_occ;
  draft_ctx.completed_agents_out = ctx.completed_agents_out ? &draft_completed : nullptr;

  auto compute_state_hash = [&]() -> uint64_t {
    return 0ULL;
  };

  auto has_csr_edge = [&](uint32_t u, uint32_t v) -> bool {
    if (draft_ctx.graph_view == nullptr ||
        draft_ctx.graph_view->row_ptr == nullptr || draft_ctx.graph_view->col_ind == nullptr ||
        u >= draft_ctx.graph_view->row_count) {
      return true;
    }
    const uint32_t beg = draft_ctx.graph_view->row_ptr[u];
    const uint32_t end = draft_ctx.graph_view->row_ptr[u + 1];
    for (uint32_t k = beg; k < end; ++k) {
      if (draft_ctx.graph_view->col_ind[k] == v) return true;
    }
    return false;
  };
  std::vector<std::pair<uint32_t, uint32_t>> draft_finish_events;
  auto run_p1_round = [&](bool is_retry) -> uint32_t {
    // S0: pure-validate & frozen snapshot
    const uint64_t s0_hash = compute_state_hash();
    static thread_local std::vector<uint32_t> frozen_occ;
    frozen_occ.assign(draft_ctx.live_volumes, draft_ctx.live_volumes + n_edges);
    static thread_local std::vector<uint32_t> frozen_cap_buf;
    static const double b3_meter_ratio = []() {
      const char* s = std::getenv("TRAFFIC_B3_METER_RATIO");
      return s ? std::atof(s) : 0.0;
    }();
    static const uint32_t b3_meter_min_cap = []() {
      const char* s = std::getenv("TRAFFIC_B3_METER_MIN_CAP");
      return s ? static_cast<uint32_t>(std::atoi(s)) : 15u;
    }();
    if (frozen_cap_buf.size() != n_edges) {
      frozen_cap_buf.resize(n_edges);
      for (uint32_t e = 0; e < n_edges && e < edge_gate_capacities_.size(); ++e) {
        uint32_t cap = edge_gate_capacities_[e];
        // Светофорное дозирование въезда (Ramp Metering / ALINEA) на крупных магистралях против capacity drop
        if (b3_meter_ratio > 0.0 && b3_meter_ratio < 1.0 && cap >= b3_meter_min_cap) {
          cap = std::max<uint32_t>(1u, static_cast<uint32_t>(std::floor(static_cast<double>(cap) * b3_meter_ratio)));
        }
        frozen_cap_buf[e] = cap;
      }
    }
    uint32_t* frozen_cap = frozen_cap_buf.data();

    // Финиширующие головы (idx + 1 >= route.size())
    static thread_local std::vector<std::pair<uint32_t, uint32_t>> finishing_heads;
    finishing_heads.clear();
    struct P1Cand {
      uint32_t target = 0;
      uint32_t agent = 0;
      uint8_t kind = 0;  // 0=admit, 1=internal, 2=cap_return
      uint32_t origin = 0;
    };
    for (uint32_t id : active_agents_) {
      const auto st = draft_pool.status[id];
      if (st == data_provider::AgentStatus::ACTIVE_FREE_FLOW ||
          st == data_provider::AgentStatus::ACTIVE_QUEUE ||
          st == data_provider::AgentStatus::CAP_HOLD) {
        if (draft_pool.current_edge[id] >= n_edges || !std::isfinite(draft_pool.pos_meters[id])) {
          throw std::logic_error("strict_priority_round_v2: invalid active agent edge or position before S0");
        }
      }
    }
    static thread_local std::vector<P1Cand> all_cands;
    all_cands.clear();
    static thread_local std::vector<std::pair<uint32_t, uint32_t>> blocked_full_heads;
    blocked_full_heads.clear();
    const data_provider::StrictFifoGeometry* s0_geom_ptr = nullptr;
    static thread_local data_provider::StrictFifoGeometry s0_geom_fallback;
    static const bool fast_validate = []() {
      const char* env = std::getenv("TRAFFIC_FAST_VALIDATE");
      return env && std::string(env) == "1";
    }();
    if (draft_ctx.strict_cap_enabled && !fast_validate) {
      const auto& s0_snap = StrictCapDetector::ValidateCapSnapshot(
          draft_pool, route_arena_, draft_live, draft_ctx.edge_attributes, draft_ctx.graph_view,
          draft_ctx.cap_hold_edge_id, draft_hold_occ, draft_pool.cap_hold_queue,
          draft_ctx.cap_hold_capacity, draft_ctx.queue_volumes,
          draft_ctx.edge_lengths_m, draft_ctx.single_fifo_ignore_lanes,
          edge_gate_capacities_, active_agents_);
      if (!s0_snap.valid) {
        throw std::logic_error("strict_priority_round_v2: invalid S0 CAP snapshot");
      }
      s0_geom_ptr = &s0_snap.geometry;
    } else if (const auto* cached_geom = kin_system_.TakeStrictGeomIfValid()) {
      s0_geom_ptr = cached_geom;
    } else {
      if (!s0_geom_fallback.Build(draft_pool, n_edges, active_agents_)) {
        throw std::logic_error("strict_priority_round_v2: invalid S0 geometry");
      }
      s0_geom_ptr = &s0_geom_fallback;
    }
    const auto& s0_geom = *s0_geom_ptr;
    const_cast<data_provider::StrictFifoGeometry&>(s0_geom).edge_attrs_ = draft_ctx.edge_attributes;
    auto can_enter = [&](uint32_t e, uint32_t departing_id) -> bool {
      return e < n_edges && frozen_occ[e] < frozen_cap[e] &&
             s0_geom.CanEnter(draft_pool, e, frozen_occ[e], frozen_cap[e], departing_id);
    };

    static const bool siphon_shield_enabled = []() {
      const char* env = std::getenv("TRAFFIC_SIPHON_SHIELD");
      return env && std::string(env) == "1";
    }();
    auto would_close_occupied_cycle = [&](uint32_t orig, uint32_t dst) -> bool {
      if (!siphon_shield_enabled || dst >= n_edges || frozen_occ[dst] + 1 != frozen_cap[dst]) {
        return false;
      }
      static thread_local std::vector<uint32_t> siphon_vis;
      static thread_local uint32_t cur_siphon_stamp = 0;
      static thread_local std::vector<uint32_t> bfs_q;
      if (siphon_vis.size() < n_edges) siphon_vis.assign(n_edges, 0);
      ++cur_siphon_stamp;
      if (cur_siphon_stamp == 0) {
        std::fill(siphon_vis.begin(), siphon_vis.end(), 0);
        cur_siphon_stamp = 1;
      }
      bfs_q.clear();
      siphon_vis[dst] = cur_siphon_stamp;
      bfs_q.push_back(dst);
      for (size_t qi = 0; qi < bfs_q.size() && qi < 2048; ++qi) {
        const uint32_t u = bfs_q[qi];
        const uint32_t hid = s0_geom.head[u];
        if (hid == data_provider::StrictFifoGeometry::kNone || hid >= n_agents) continue;
        const auto h_route = route_arena_.GetRoute(hid);
        const uint32_t h_prog = draft_pool.route_progress_idx[hid];
        if (h_prog + 1 >= h_route.size()) continue;
        const uint32_t next_e = h_route[h_prog + 1];
        if (next_e == orig) return true;
        if (next_e < n_edges && siphon_vis[next_e] != cur_siphon_stamp &&
            frozen_occ[next_e] >= frozen_cap[next_e]) {
          siphon_vis[next_e] = cur_siphon_stamp;
          bfs_q.push_back(next_e);
        }
      }
      return false;
    };

    // 1. Internal candidates & finishing heads
    if (!is_retry) {
      static const bool fast_validate = []() {
      const char* env = std::getenv("TRAFFIC_FAST_VALIDATE");
      return env && std::string(env) == "1";
    }();
    if (draft_ctx.strict_cap_enabled && !fast_validate) {
        static thread_local std::vector<uint32_t> seen_tq_gen;
        static thread_local uint32_t cur_tq_gen = 0;
        if (seen_tq_gen.size() != n_agents) seen_tq_gen.assign(n_agents, 0);
        ++cur_tq_gen;
        uint32_t prev_orig = 0;
        bool has_prev_orig = false;
        for (const uint32_t id : draft_pool.transition_queue) {
          if (id >= n_agents || seen_tq_gen[id] == cur_tq_gen) {
            throw std::logic_error("strict_priority_round_v2: invalid or duplicate agent_id in transition_queue");
          }
          seen_tq_gen[id] = cur_tq_gen;
          const auto st = draft_pool.status[id];
          if (st != data_provider::AgentStatus::ACTIVE_FREE_FLOW &&
              st != data_provider::AgentStatus::ACTIVE_QUEUE) {
            throw std::logic_error("strict_priority_round_v2: invalid status in transition_queue");
          }
          const uint32_t orig = draft_pool.current_edge[id];
          if (orig >= n_edges || s0_geom.head[orig] != id) {
            throw std::logic_error("strict_priority_round_v2: transition_queue agent is not physical head");
          }
          if (has_prev_orig && orig <= prev_orig) {
            throw std::logic_error("strict_priority_round_v2: transition_queue not strictly ordered by origin edge");
          }
          prev_orig = orig;
          has_prev_orig = true;
          const float elen = draft_ctx.edge_lengths_m && draft_ctx.edge_lengths_m[orig] > 0.0f ? draft_ctx.edge_lengths_m[orig] : 0.0f;
          if (elen <= 0.0f || !std::isfinite(draft_pool.pos_meters[id]) || draft_pool.pos_meters[id] + 1e-4f < elen) {
            throw std::logic_error("strict_priority_round_v2: transition_queue agent not at edge boundary");
          }
          const auto route = route_arena_.GetRoute(id);
          const uint16_t ridx = draft_pool.route_progress_idx[id];
          if (ridx >= route.size() || route[ridx] != orig) {
            throw std::logic_error("strict_priority_round_v2: invalid route_progress_idx or route[idx]!=orig in transition_queue");
          }
        }
      }
      for (const uint32_t id : draft_pool.transition_queue) {
        if (id >= n_agents) {
          throw std::logic_error("strict_priority_round_v2: invalid agent_id in transition_queue");
        }
        if (moved[id]) continue;
        const auto st = draft_pool.status[id];
        if (st != data_provider::AgentStatus::ACTIVE_FREE_FLOW &&
            st != data_provider::AgentStatus::ACTIVE_QUEUE) continue;
        const uint32_t orig = draft_pool.current_edge[id];
        if (orig >= n_edges) continue;
        const auto route = route_arena_.GetRoute(id);
        const uint16_t idx = draft_pool.route_progress_idx[id];
        if (idx + 1 >= route.size()) {
          finishing_heads.push_back({id, orig});
          continue;
        }
        if (draft_ctx.lane_credit && orig < draft_ctx.edge_count) {
          if (draft_ctx.lane_credit_last_time && draft_ctx.lane_credit_now > draft_ctx.lane_credit_last_time[orig]) {
            const uint32_t lanes_e = (draft_ctx.edge_attributes != nullptr) ? std::max<uint32_t>(1u, draft_ctx.edge_attributes[orig].lanes) : 1u;
            const double max_burst = static_cast<double>(lanes_e);
            draft_ctx.lane_credit[orig] = std::min(max_burst, draft_ctx.lane_credit[orig] + (static_cast<double>(lanes_e) / 1.8) * (draft_ctx.lane_credit_now - draft_ctx.lane_credit_last_time[orig]));
            draft_ctx.lane_credit_last_time[orig] = draft_ctx.lane_credit_now;
          }
          if (draft_ctx.lane_credit[orig] < 1.0) {
            continue;
          }
        }
        const uint32_t dst = route[idx + 1];
        if (!can_enter(dst, id)) {
          if (draft_ctx.strict_cap_enabled && dst != orig && dst < n_edges &&
              draft_ctx.edge_gate_capacities != nullptr &&
              !s0_geom.CanEnter(draft_pool, dst, draft_live[dst], draft_ctx.edge_gate_capacities[dst], id)) {
            blocked_full_heads.push_back({id, orig});
          }
          continue;
        }
        if (draft_ctx.brick1_physics_enabled && draft_ctx.brick1_k_out &&
            orig < draft_ctx.edge_count && draft_ctx.brick1_k_out[orig] == 0) {
          continue;
        }
        if (would_close_occupied_cycle(orig, dst)) {
          ++g_siphon_blocks;
          continue;
        }
        all_cands.push_back({dst, id, 1, orig});
      }
    } else {
      for (const uint32_t id : draft_pool.spillback_wait_queue) {
        if (id >= n_agents || moved[id]) continue;
        if (id >= draft_pool.spillback_wait_position.size() ||
            draft_pool.spillback_wait_position[id] == UINT32_MAX) {
          continue;
        }
        if (draft_pool.status[id] != data_provider::AgentStatus::ACTIVE_QUEUE ||
            draft_pool.in_queue[id] == 0) {
          continue;
        }
        const uint32_t orig = draft_pool.current_edge[id];
        if (orig >= n_edges) continue;
        const float elen = (draft_ctx.edge_lengths_m && draft_ctx.edge_lengths_m[orig] > 0.0f)
                               ? draft_ctx.edge_lengths_m[orig]
                               : 10.0f;
        if (draft_pool.pos_meters[id] + 1e-4f < elen) continue;
        const auto route = route_arena_.GetRoute(id);
        const uint16_t idx = draft_pool.route_progress_idx[id];
        if (idx + 1 >= route.size()) {
          finishing_heads.push_back({id, orig});
          continue;
        }
        if (draft_ctx.lane_credit && orig < draft_ctx.edge_count) {
          if (draft_ctx.lane_credit_last_time && draft_ctx.lane_credit_now > draft_ctx.lane_credit_last_time[orig]) {
            const uint32_t lanes_e = (draft_ctx.edge_attributes != nullptr) ? std::max<uint32_t>(1u, draft_ctx.edge_attributes[orig].lanes) : 1u;
            const double max_burst = static_cast<double>(lanes_e);
            draft_ctx.lane_credit[orig] = std::min(max_burst, draft_ctx.lane_credit[orig] + (static_cast<double>(lanes_e) / 1.8) * (draft_ctx.lane_credit_now - draft_ctx.lane_credit_last_time[orig]));
            draft_ctx.lane_credit_last_time[orig] = draft_ctx.lane_credit_now;
          }
          if (draft_ctx.lane_credit[orig] < 1.0) {
            continue;
          }
        }
        const uint32_t dst = route[idx + 1];
        if (!can_enter(dst, id)) continue;
        if (draft_ctx.brick1_physics_enabled && draft_ctx.brick1_k_out &&
            orig < draft_ctx.edge_count && draft_ctx.brick1_k_out[orig] == 0) {
          continue;
        }
        if (would_close_occupied_cycle(orig, dst)) {
          ++g_siphon_blocks;
          continue;
        }
        all_cands.push_back({dst, id, 1, orig});
      }
    }

    // 2. CAP-return candidate (FIFO-head CAP_HOLD + physical boundary + AllowsReturnByOccupancy)
    if (!draft_pool.cap_hold_queue.empty()) {
      const uint32_t id = draft_pool.cap_hold_queue.front();
      const uint32_t hold_edge = draft_ctx.cap_hold_edge_id;
      const float hlen = (hold_edge < n_edges && draft_ctx.edge_lengths_m != nullptr)
                             ? draft_ctx.edge_lengths_m[hold_edge]
                             : 0.0f;
      if (id < n_agents && !moved[id] && hold_edge < n_edges &&
          draft_pool.status[id] == data_provider::AgentStatus::CAP_HOLD &&
          s0_geom.head[hold_edge] == id &&
          hlen > 0.0f && std::isfinite(draft_pool.pos_meters[id]) &&
          draft_pool.pos_meters[id] + 1e-4f >= hlen) {
        const auto route = route_arena_.GetRoute(id);
        const uint16_t idx = draft_pool.route_progress_idx[id];
        if (idx + 1 < route.size()) {
          const uint32_t dst = route[idx + 1];
          if (has_csr_edge(hold_edge, dst) && can_enter(dst, id) &&
              traffic::router::compute::CapBufferPolicy::AllowsReturnByOccupancy(
                  frozen_occ[dst], frozen_cap[dst])) {
            all_cands.push_back({dst, id, 2, hold_edge});
          }
        }
      }
    }

    static const uint32_t mfd_cap_v2 = []() {
      const char* env = std::getenv("TRAFFIC_MFD_CAP");
      if (!env) return 0U;
      long v = std::strtol(env, nullptr, 10);
      return v > 0 ? static_cast<uint32_t>(v) : 0U;
    }();

    // 3. External FIFO heads: один frozen pass по draft_admission, первый на каждый dst
    const uint32_t mfd_admit_budget = ComputeMfdAdmitBudget(
        static_cast<uint32_t>(active_agents_.size()),
        1.0,
        static_cast<uint32_t>(draft_admission.size()));
    if ((mfd_cap_v2 == 0 || active_agents_.size() < mfd_cap_v2) && mfd_admit_budget > 0) {
      static thread_local std::vector<uint32_t> seen_ext_dst_gen;
      static thread_local uint32_t cur_ext_dst_gen = 0;
      if (seen_ext_dst_gen.size() != n_edges) seen_ext_dst_gen.assign(n_edges, 0);
      ++cur_ext_dst_gen;
      uint32_t ext_cands_added = 0;
      for (const uint32_t id : draft_admission) {
        if (ext_cands_added >= mfd_admit_budget) break;
        if (id >= n_agents || moved[id]) continue;
        if (id >= draft_waiting_adm.size() || !draft_waiting_adm[id]) continue;
        if (id < trip_epoch_.size() && id < trip_priority_meta_.size() &&
            trip_priority_meta_[id].valid &&
            trip_priority_meta_[id].epoch != trip_epoch_[id]) continue;
        const auto route = route_arena_.GetRoute(id);
        if (route.empty()) continue;
        const uint32_t dst = route[0];
        if (dst >= n_edges || seen_ext_dst_gen[dst] == cur_ext_dst_gen) continue;
        seen_ext_dst_gen[dst] = cur_ext_dst_gen;
        if (!can_enter(dst, UINT32_MAX)) continue;
        all_cands.push_back({dst, id, 0, UINT32_MAX});
        ++ext_cands_added;
      }
    }

    auto better = [&](const P1Cand &a, const P1Cand &b) -> bool {
      static const bool b3_stall_first_merge = []() {
        const char* env = std::getenv("TRAFFIC_B3_STALL_FIRST_MERGE");
        return env && std::atoi(env) == 1;
      }();
      if (b3_stall_first_merge && a.kind == 1 && b.kind == 1 &&
          a.origin < g_b3_tau_stall_sec.size() && b.origin < g_b3_tau_stall_sec.size()) {
        const uint32_t sa = g_b3_tau_stall_sec[a.origin];
        const uint32_t sb = g_b3_tau_stall_sec[b.origin];
        if (sa != sb) return sa > sb;
      }
      static const bool b3_lyapunov_merge = []() {
        const char* env = std::getenv("TRAFFIC_B3_LYAPUNOV_MERGE");
        return env && std::atoi(env) == 1;
      }();
      if (b3_lyapunov_merge && a.kind == 1 && b.kind == 1 &&
          a.origin < n_edges && b.origin < n_edges &&
          a.target < n_edges && b.target < n_edges) {
        auto calc_mu = [&](uint32_t e) -> double {
          const double lanes_e = (draft_ctx.edge_attributes != nullptr)
              ? std::max(1.0, static_cast<double>(draft_ctx.edge_attributes[e].lanes))
              : 1.0;
          const double q_e = lanes_e / 1.8;
          const double c_vis_e = std::max(1.0, static_cast<double>(frozen_cap[e]));
          const double tf_e = (e < g_online_dual.t_free_vec.size() && g_online_dual.t_free_vec[e] > 0.0)
              ? g_online_dual.t_free_vec[e]
              : 1.0;
          const double n_crit_e = std::min(c_vis_e, q_e * tf_e);
          const double occ_e = static_cast<double>(frozen_occ[e]);
          const double q_vol_e = (draft_ctx.queue_volumes != nullptr)
              ? static_cast<double>(draft_ctx.queue_volumes[e].load(std::memory_order_relaxed))
              : 0.0;
          return (std::max(0.0, occ_e - n_crit_e) + q_vol_e) / q_e;
        };
        const double p_a = calc_mu(a.origin) - calc_mu(a.target);
        const double p_b = calc_mu(b.origin) - calc_mu(b.target);
        if (std::abs(p_a - p_b) > 1e-9) return p_a > p_b;
        const float ta = (a.agent < draft_pool.edge_enter_time_sec.size()) ? draft_pool.edge_enter_time_sec[a.agent] : 0.0f;
        const float tb = (b.agent < draft_pool.edge_enter_time_sec.size()) ? draft_pool.edge_enter_time_sec[b.agent] : 0.0f;
        if (std::abs(ta - tb) > 1e-6f) return ta < tb;
        return a.agent < b.agent;
      }
      static const int b3_maxpressure = []() {
        const char* env = std::getenv("TRAFFIC_B3_MAXPRESSURE");
        return env ? std::atoi(env) : 0;
      }();
      if (b3_maxpressure > 0 && a.kind == 1 && b.kind == 1 &&
          a.origin < n_edges && b.origin < n_edges) {
        static const bool b3_mp_headroom2 = []() {
          const char* s = std::getenv("TRAFFIC_B3_MP_HEADROOM2");
          return s && std::atoi(s) == 1;
        }();
        if (b3_mp_headroom2) {
          auto has_hr2 = [&](uint32_t ag) -> bool {
            const auto r = route_arena_.GetRoute(ag);
            const uint32_t pr = (ag < draft_pool.route_progress_idx.size()) ? draft_pool.route_progress_idx[ag] : 0u;
            if (pr + 2 >= r.size()) return true;
            const uint32_t n2 = r[pr + 2];
            if (n2 >= n_edges) return true;
            return frozen_occ[n2] < frozen_cap[n2];
          };
          const bool hr_a = has_hr2(a.agent);
          const bool hr_b = has_hr2(b.agent);
          if (hr_a != hr_b) return hr_a;
        }
        const double cap_a = std::max(1.0, static_cast<double>(frozen_cap[a.origin]));
        const double cap_b = std::max(1.0, static_cast<double>(frozen_cap[b.origin]));
        const double cap_out = std::max(1.0, static_cast<double>(frozen_cap[a.target]));
        const double ratio_a = static_cast<double>(frozen_occ[a.origin]) / cap_a;
        const double ratio_b = static_cast<double>(frozen_occ[b.origin]) / cap_b;
        const bool tail_a = ratio_a >= 0.85;
        const bool tail_b = ratio_b >= 0.85;
        if (tail_a != tail_b) return tail_a;
        const double free_out_ratio = std::max(0.0, cap_out - static_cast<double>(frozen_occ[a.target])) / cap_out;
        double p_a = ratio_a * (1.0 + free_out_ratio) - (static_cast<double>(frozen_occ[a.target]) / cap_out);
        double p_b = ratio_b * (1.0 + free_out_ratio) - (static_cast<double>(frozen_occ[b.target]) / cap_out);
        static const int b3_gating_mp = []() {
          const char* s = std::getenv("TRAFFIC_B3_GATING_MP");
          return s ? std::atoi(s) : 0;
        }();
        if (b3_gating_mp > 0) {
          const double gating = free_out_ratio * free_out_ratio;
          p_a *= gating;
          p_b *= gating;
        }
        static const double srpt_w = []() {
          const char* s = std::getenv("TRAFFIC_B3_SRPT_WEIGHT");
          return s ? std::atof(s) : 0.0;
        }();
        if (srpt_w > 0.0 && free_out_ratio > 0.0) {
          const auto ra = route_arena_.GetRoute(a.agent);
          const auto rb = route_arena_.GetRoute(b.agent);
          const double rem_a = (a.agent < draft_pool.route_progress_idx.size() && ra.size() > draft_pool.route_progress_idx[a.agent])
                                   ? static_cast<double>(ra.size() - draft_pool.route_progress_idx[a.agent])
                                   : 100.0;
          const double rem_b = (b.agent < draft_pool.route_progress_idx.size() && rb.size() > draft_pool.route_progress_idx[b.agent])
                                   ? static_cast<double>(rb.size() - draft_pool.route_progress_idx[b.agent])
                                   : 100.0;
          p_a += srpt_w / (rem_a + 1.0);
          p_b += srpt_w / (rem_b + 1.0);
        }
        if (std::abs(p_a - p_b) > 1e-9) return p_a > p_b;
      }
      const bool va = a.agent < trip_priority_meta_.size() && trip_priority_meta_[a.agent].valid;
      const bool vb = b.agent < trip_priority_meta_.size() && trip_priority_meta_[b.agent].valid;
      if (va && vb) {
        const auto &ma = trip_priority_meta_[a.agent];
        const auto &mb = trip_priority_meta_[b.agent];
        static const int max_pressure_merge = []() {
          const char* mp = std::getenv("TRAFFIC_MAX_PRESSURE_MERGE");
          return mp ? std::atoi(mp) : 0;
        }();
        if (max_pressure_merge > 0 && a.kind == 1 && b.kind == 1 &&
            a.origin < n_edges && b.origin < n_edges) {
          if (max_pressure_merge == 2) {
            const uint32_t qa = draft_live[a.origin];
            const uint32_t qb = draft_live[b.origin];
            if (qa != qb) return qa > qb;
          } else {
            const double pa = static_cast<double>(draft_live[a.origin]) /
                std::max(1.0, static_cast<double>(draft_ctx.edge_attributes[a.origin].jam_capacity));
            const double pb = static_cast<double>(draft_live[b.origin]) /
                std::max(1.0, static_cast<double>(draft_ctx.edge_attributes[b.origin].jam_capacity));
            if (std::abs(pa - pb) > 1e-9) return pa > pb;
          }
        }
        if (ma.priority_rank != mb.priority_rank) return ma.priority_rank > mb.priority_rank;
        if (ma.due_time_sec != mb.due_time_sec) return ma.due_time_sec < mb.due_time_sec;
        if (ma.demand_ordinal != mb.demand_ordinal) return ma.demand_ordinal < mb.demand_ordinal;
      }
      return a.agent < b.agent;
    };

    // ValidateShadowAndCommit: pure validation + preallocation до первой live-мутации
    for (const auto &[fid, forig] : finishing_heads) {
      if (forig >= n_edges || s0_geom.head[forig] != fid) {
        throw std::logic_error("strict_priority_round_v2: finish agent is not geometry head");
      }
    }

    struct CommitItem {
      P1Cand cand;
      float entry_speed = 0.0f;
      float inv_len = 0.01f;
    };
    static thread_local std::vector<CommitItem> commit_items;
    commit_items.clear();
    if (commit_items.capacity() < n_edges) commit_items.reserve(n_edges);
    uint32_t ext_admitted_this_round = 0;
    static thread_local std::vector<uint32_t> remove_adm_gen;
    static thread_local uint32_t cur_remove_adm_gen = 0;
    if (remove_adm_gen.size() < n_agents) remove_adm_gen.assign(n_agents, 0);
    ++cur_remove_adm_gen;
    static thread_local std::vector<uint32_t> remove_hold_gen;
    static thread_local uint32_t cur_remove_hold_gen = 0;
    if (remove_hold_gen.size() < n_agents) remove_hold_gen.assign(n_agents, 0);
    ++cur_remove_hold_gen;

    std::sort(all_cands.begin(), all_cands.end(), [&](const P1Cand &a, const P1Cand &b) {
      if (a.target != b.target) return a.target < b.target;
      return better(a, b);
    });
    uint32_t last_committed_target = UINT32_MAX;
    for (size_t ci = 0; ci < all_cands.size(); ++ci) {
      if (all_cands[ci].target == last_committed_target) continue;
      const P1Cand winner = all_cands[ci];
      const uint32_t dst = winner.target;
      if (winner.kind == 1) {
        if (winner.origin >= n_edges || s0_geom.head[winner.origin] != winner.agent) {
          throw std::logic_error("strict_priority_round_v2: internal winner is not geometry head");
        }
      } else if (winner.kind == 2) {
        if (draft_pool.cap_hold_queue.empty() || draft_pool.cap_hold_queue.front() != winner.agent) {
          throw std::logic_error("strict_priority_round_v2: cap_return winner is not hold head");
        }
        remove_hold_gen[winner.agent] = cur_remove_hold_gen;
      } else {
        if (winner.agent >= draft_waiting_adm.size() || !draft_waiting_adm[winner.agent]) {
          throw std::logic_error("strict_priority_round_v2: external winner not waiting_admission");
        }
        if (mfd_cap_v2 > 0 && active_agents_.size() + ext_admitted_this_round >= mfd_cap_v2) {
          continue;
        }
        ++ext_admitted_this_round;
        remove_adm_gen[winner.agent] = cur_remove_adm_gen;
      }
      last_committed_target = dst;
      const float dlen = draft_ctx.edge_lengths_m && draft_ctx.edge_lengths_m[dst] > 0.0f ? draft_ctx.edge_lengths_m[dst] : 100.0f;
      const float espeed = data_provider::ComputeEdgeEntrySpeed(dst, draft_ctx, dlen);
      commit_items.push_back({winner, espeed, 1.0f / dlen});
    }

    // Проверка уникальности агента между finishing_heads и commit_items до первой live-мутации
    static thread_local std::vector<uint32_t> planned_agent_gen;
    static thread_local uint32_t cur_planned_gen = 0;
    if (planned_agent_gen.size() < n_agents) planned_agent_gen.assign(n_agents, 0);
    ++cur_planned_gen;
    for (const auto &[fid, forig] : finishing_heads) {
      if (fid >= n_agents || planned_agent_gen[fid] == cur_planned_gen) {
        throw std::logic_error("strict_priority_round_v2: duplicate finishing agent");
      }
      planned_agent_gen[fid] = cur_planned_gen;
    }
    for (const auto &ci : commit_items) {
      if (ci.cand.agent >= n_agents || planned_agent_gen[ci.cand.agent] == cur_planned_gen) {
        throw std::logic_error("strict_priority_round_v2: duplicate commit agent");
      }
      planned_agent_gen[ci.cand.agent] = cur_planned_gen;
    }

    // Все аллокации очередей выполняются до первой live-мутации
    static thread_local std::vector<uint32_t> next_admission_queue;
    next_admission_queue.clear();
    if (next_admission_queue.capacity() < draft_admission.size()) {
      next_admission_queue.reserve(draft_admission.size());
    }
    for (const uint32_t id : draft_admission) {
      if (id < n_agents && remove_adm_gen[id] != cur_remove_adm_gen) next_admission_queue.push_back(id);
    }
    static thread_local std::vector<uint32_t> next_cap_hold_queue;
    next_cap_hold_queue.clear();
    if (next_cap_hold_queue.capacity() < draft_pool.cap_hold_queue.size()) {
      next_cap_hold_queue.reserve(draft_pool.cap_hold_queue.size());
    }
    for (const uint32_t id : draft_pool.cap_hold_queue) {
      if (id < n_agents && remove_hold_gen[id] != cur_remove_hold_gen) next_cap_hold_queue.push_back(id);
    }
    if (draft_ctx.completed_agents_out) {
      draft_ctx.completed_agents_out->reserve(draft_ctx.completed_agents_out->size() + finishing_heads.size());
    }

    if (compute_state_hash() != s0_hash) {
      throw std::logic_error("strict_priority_round_v2: stale state hash before commit");
    }

    // --- ТОЧКА НЕВОЗВРАТА: только небросающие live-записи ---
    draft_pool.transition_queue.clear();
    draft_admission.swap(next_admission_queue);
    draft_pool.cap_hold_queue.swap(next_cap_hold_queue);

    for (const auto &[fid, forig] : finishing_heads) {
      if (forig < g_b3_tick_departures.size()) ++g_b3_tick_departures[forig];
      moved[fid] = 1;
      (void)draft_pool.RemoveSpillbackWait(fid);
      if (draft_pool.in_queue[fid] != 0) {
        draft_pool.in_queue[fid] = 0;
        if (draft_ctx.queue_volumes && draft_ctx.queue_volumes[forig] > 0) draft_ctx.queue_volumes[forig] -= 1;
      }
      if (draft_ctx.live_volumes[forig] > 0) draft_ctx.live_volumes[forig] -= 1;
      draft_pool.status[fid] = data_provider::AgentStatus::INACTIVE;
      MarkAgentInactive(fid);
      route_arena_.ReleaseRoute(fid);
      if (draft_ctx.completed_agents_out) draft_ctx.completed_agents_out->push_back(fid);
      draft_finish_events.push_back({fid, forig});
    }

    uint32_t commits = 0;
    for (const auto &item : commit_items) {
      const P1Cand &winner = item.cand;
      const uint32_t dst = winner.target;
      moved[winner.agent] = 1;
      ++commits;
      if (winner.kind == 0) {
        draft_pool.status[winner.agent] = data_provider::AgentStatus::ACTIVE_FREE_FLOW;
        MarkAgentActive(winner.agent);
        const uint32_t orig_e = draft_pool.current_edge[winner.agent];
        if (draft_ctx.lane_credit && orig_e < draft_ctx.edge_count) {
          draft_ctx.lane_credit[orig_e] -= 1.0;
        }
        draft_pool.current_edge[winner.agent] = dst;
        draft_pool.pos_meters[winner.agent] = 0.0f;
        draft_pool.velocity_mps[winner.agent] = item.entry_speed;
        draft_pool.route_progress_idx[winner.agent] = 0;
        draft_pool.is_waiting_route[winner.agent] = 0;
        draft_pool.edge_enter_time_sec[winner.agent] = draft_ctx.current_time_sec;
        draft_pool.inv_edge_length_m[winner.agent] = item.inv_len;
        draft_ctx.live_volumes[dst] += 1;
        draft_waiting_adm[winner.agent] = 0;
        if (winner.agent < draft_trip_spawn_time.size()) {
          draft_trip_spawn_time[winner.agent] = current_sim_time_;
        }
        draft_spawn_delta += 1;
        static const int spawn_cong_v4 = []() {
          const char* env = std::getenv("TRAFFIC_SPAWN_CONG_ROUTE");
          return env ? std::atoi(env) : 0;
        }();
        if (spawn_cong_v4 == 2 && draft_ctx.graph_view != nullptr) {
          const auto route = route_arena_.GetRoute(winner.agent);
          size_t first_cong_ri = route.size(), last_cong_ri = 0;
          for (size_t ri = 1; ri < route.size(); ++ri) {
            const uint32_t re = route[ri];
            if (re < n_edges) {
              const uint32_t cap_re = (re < edge_gate_capacities_.size()) ? std::max(1U, edge_gate_capacities_[re]) : 1U;
              if (draft_ctx.live_volumes[re] * 3 >= cap_re) {
                if (first_cong_ri == route.size()) first_cong_ri = ri;
                if (ri <= first_cong_ri + 25) last_cong_ri = ri;
              }
            }
          }
          if (first_cong_ri < route.size() && route.size() >= 3) {
            const size_t target_after_cong = std::min(route.size() - 1, std::max(first_cong_ri + 1, last_cong_ri + 1));
            static thread_local std::vector<uint32_t> sc_t_stamp, sc_v_stamp, sc_t_idx, sc_par;
            static thread_local std::vector<float> sc_dist;
            static thread_local uint32_t sc_cur = 0;
            if (sc_t_stamp.size() < n_edges) {
              sc_t_stamp.assign(n_edges, 0); sc_v_stamp.assign(n_edges, 0);
              sc_t_idx.assign(n_edges, 0); sc_par.assign(n_edges, UINT32_MAX);
              sc_dist.assign(n_edges, 0.0f);
            }
            ++sc_cur;
            if (sc_cur == 0) { std::fill(sc_t_stamp.begin(), sc_t_stamp.end(), 0); std::fill(sc_v_stamp.begin(), sc_v_stamp.end(), 0); sc_cur = 1; }
            for (uint32_t ri = static_cast<uint32_t>(target_after_cong); ri < route.size(); ++ri) {
              const uint32_t re = route[ri];
              if (re < n_edges && sc_t_stamp[re] != sc_cur) { sc_t_stamp[re] = sc_cur; sc_t_idx[re] = ri; }
            }
            auto cong_cost = [&](uint32_t v) -> float {
              const float len = draft_ctx.edge_lengths_m ? draft_ctx.edge_lengths_m[v] : 10.0f;
              const float cap_v = static_cast<float>((v < edge_gate_capacities_.size()) ? std::max(1U, edge_gate_capacities_[v]) : 1U);
              const float rho = static_cast<float>(draft_ctx.live_volumes[v]) / cap_v;
              return len * (1.0f + 6.0f * rho + 20.0f * rho * rho * rho);
            };
            using PNode = std::pair<float, uint32_t>;
            std::priority_queue<PNode, std::vector<PNode>, std::greater<PNode>> pq;
            sc_v_stamp[dst] = sc_cur; sc_par[dst] = UINT32_MAX; sc_dist[dst] = 0.0f;
            pq.push({0.0f, dst});
            uint32_t hit = UINT32_MAX, exp = 0;
            while (!pq.empty() && exp < 4096) {
              const auto [d, u] = pq.top(); pq.pop();
              if (d > sc_dist[u]) continue;
              if (sc_t_stamp[u] == sc_cur) { hit = u; break; }
              ++exp;
              const uint32_t ubeg = draft_ctx.graph_view->row_ptr[u], uend = draft_ctx.graph_view->row_ptr[u + 1];
              for (uint32_t k = ubeg; k < uend; ++k) {
                const uint32_t v = draft_ctx.graph_view->col_ind[k];
                if (v >= n_edges || v == draft_ctx.cap_hold_edge_id) continue;
                const float nd = d + cong_cost(v);
                if (sc_v_stamp[v] != sc_cur || nd < sc_dist[v]) {
                  sc_v_stamp[v] = sc_cur; sc_dist[v] = nd; sc_par[v] = u; pq.push({nd, v});
                }
              }
            }
            if (hit != UINT32_MAX) {
              const uint32_t hit_ri = sc_t_idx[hit];
              float orig_cost = 0.0f;
              for (uint32_t ri = 1; ri <= hit_ri; ++ri) {
                if (route[ri] < n_edges) orig_cost += cong_cost(route[ri]);
              }
              if (sc_dist[hit] + 1e-3f < orig_cost) {
                std::vector<traffic::EdgeID> detour;
                for (uint32_t cur = hit; cur != UINT32_MAX; cur = sc_par[cur]) detour.push_back(cur);
                std::reverse(detour.begin(), detour.end());
                const size_t new_len = detour.size() + (route.size() - hit_ri - 1);
                if (new_len <= TRAFFIC_MAX_ROUTE_PATH && !detour.empty() && detour[0] == dst) {
                  bool changed = (new_len != route.size());
                  if (!changed) {
                    for (size_t i = 0; i < detour.size(); ++i) {
                      if (detour[i] != route[i]) { changed = true; break; }
                    }
                  }
                  if (changed) {
                    std::vector<traffic::EdgeID> new_route;
                    new_route.reserve(new_len);
                    for (const auto e : detour) new_route.push_back(e);
                    for (uint32_t ri = hit_ri + 1; ri < route.size(); ++ri) new_route.push_back(route[ri]);
                    std::vector<uint32_t> dummy_etas(new_route.size(), 0);
                    route_arena_.UpdateRoute(winner.agent, new_route, dummy_etas);
                    ++g_spawn_rerouted;
                  }
                }
              }
            }
          }
        }
      } else if (winner.kind == 1) {
        if (winner.origin < g_b3_tick_departures.size()) {
          ++g_b3_tick_departures[winner.origin];
        }
        static const bool b3_actual_ema_step = []() {
          const char* env = std::getenv("TRAFFIC_B3_ACTUAL_EMA");
          return env && std::string(env) == "1";
        }();
        if (b3_actual_ema_step && winner.origin < n_edges) {
          if (g_b3_ema_tt.size() != n_edges) {
            g_b3_ema_tt.resize(n_edges);
            for (uint32_t e = 0; e < n_edges; ++e) {
              g_b3_ema_tt[e] = (draft_ctx.edge_attributes) ? std::max(0.1, static_cast<double>(draft_ctx.edge_attributes[e].t_free_base)) : 4.0;
            }
          }
          const double actual_tt = std::max(0.1, static_cast<double>(draft_ctx.current_time_sec) - static_cast<double>(draft_pool.edge_enter_time_sec[winner.agent]));
          g_b3_ema_tt[winner.origin] = 0.85 * g_b3_ema_tt[winner.origin] + 0.15 * std::min(actual_tt, 600.0);
        }
        if (draft_pool.in_queue[winner.agent] != 0) {
          draft_pool.in_queue[winner.agent] = 0;
          if (draft_ctx.queue_volumes && draft_ctx.queue_volumes[winner.origin] > 0) draft_ctx.queue_volumes[winner.origin] -= 1;
        }
        (void)draft_pool.RemoveSpillbackWait(winner.agent);
        if (winner.agent < draft_pool.spillback_start_time_sec.size()) {
          draft_pool.spillback_start_time_sec[winner.agent] = 0.0f;
        }
        if (draft_ctx.live_volumes[winner.origin] > 0) draft_ctx.live_volumes[winner.origin] -= 1;
        const uint32_t orig_e = draft_pool.current_edge[winner.agent];
        if (draft_ctx.lane_credit && orig_e < draft_ctx.edge_count) {
          draft_ctx.lane_credit[orig_e] -= 1.0;
        }
        draft_pool.current_edge[winner.agent] = dst;
        draft_pool.pos_meters[winner.agent] = 0.0f;
        draft_pool.velocity_mps[winner.agent] = item.entry_speed;
        draft_pool.route_progress_idx[winner.agent] += 1;
        draft_pool.edge_enter_time_sec[winner.agent] = draft_ctx.current_time_sec;
        draft_pool.inv_edge_length_m[winner.agent] = item.inv_len;
        draft_pool.status[winner.agent] = data_provider::AgentStatus::ACTIVE_FREE_FLOW;
        draft_ctx.live_volumes[dst] += 1;
        if (draft_ctx.brick1_physics_enabled) {
          if (draft_ctx.brick1_k_out && winner.origin < draft_ctx.edge_count &&
              draft_ctx.brick1_k_out[winner.origin] > 0) {
            --draft_ctx.brick1_k_out[winner.origin];
            const uint32_t one_tok = 1u << data_provider::PhysicsContext::kBrick1FracShift;
            if (draft_ctx.brick1_credit && draft_ctx.brick1_credit[winner.origin] >= one_tok) {
              draft_ctx.brick1_credit[winner.origin] -= one_tok;
            }
          }
          if (draft_ctx.brick1_remaining_dt && winner.agent < draft_ctx.brick1_remaining_dt_size &&
              draft_ctx.live_volumes[dst] == 1) {
            float dt_left = draft_ctx.brick1_remaining_dt[winner.agent];
            draft_ctx.brick1_remaining_dt[winner.agent] = 0.0f;
            uint32_t cur_e = dst;
            const auto route = route_arena_.GetRoute(winner.agent);
            for (uint32_t hop = 0; hop < data_provider::PhysicsContext::kBrick1MaxHops && dt_left > 0.0f; ++hop) {
              const float len_cur = (draft_ctx.edge_lengths_m && cur_e < draft_ctx.edge_count && draft_ctx.edge_lengths_m[cur_e] > 0.0f)
                                        ? draft_ctx.edge_lengths_m[cur_e]
                                        : 100.0f;
              const float speed_cur = data_provider::ComputeEdgeEntrySpeed(cur_e, draft_ctx, len_cur);
              if (speed_cur <= 0.0f) {
                dt_left = 0.0f;
                break;
              }
              const float dist = dt_left * speed_cur;
              if (dist < len_cur) {
                if (hop > 0) {
                  draft_pool.pos_meters[winner.agent] = dist;
                }
                dt_left = 0.0f;
                break;
              }
              const uint16_t cur_idx = draft_pool.route_progress_idx[winner.agent];
              if (cur_idx + 1 >= route.size()) {
                if (draft_ctx.live_volumes[cur_e] > 0) --draft_ctx.live_volumes[cur_e];
                draft_pool.status[winner.agent] = data_provider::AgentStatus::INACTIVE;
                MarkAgentInactive(winner.agent);
                route_arena_.ReleaseRoute(winner.agent);
                if (draft_ctx.completed_agents_out) draft_ctx.completed_agents_out->push_back(winner.agent);
                draft_finish_events.push_back({winner.agent, cur_e});
                dt_left = 0.0f;
                break;
              }
              const uint32_t next_e = route[cur_idx + 1];
              const uint32_t cap_next = (next_e < edge_gate_capacities_.size())
                                            ? std::max(1u, edge_gate_capacities_[next_e])
                                            : 1u;
              const bool has_quota = (draft_ctx.brick1_k_out == nullptr ||
                                      next_e >= draft_ctx.edge_count ||
                                      draft_ctx.brick1_k_out[cur_e] > 0);
              const float dt_after_cur = dt_left - (len_cur / speed_cur);
              const float len_next = (draft_ctx.edge_lengths_m && next_e < draft_ctx.edge_count && draft_ctx.edge_lengths_m[next_e] > 0.0f)
                                         ? draft_ctx.edge_lengths_m[next_e]
                                         : 100.0f;
              const float speed_next = data_provider::ComputeEdgeEntrySpeed(next_e, draft_ctx, len_next);
              const float dist_next = dt_after_cur * speed_next;
              const bool safe_gap_on_next = (dist_next >= len_next) || (dist_next >= data_provider::PhysicsContext::kBrick1LJamM);
              const auto lb = std::lower_bound(
                  commit_items.begin(), commit_items.end(), next_e,
                  [](const auto& it, uint32_t val) { return it.cand.target < val; });
              const bool has_pending_commit = (lb != commit_items.end() && lb->cand.target == next_e);
              if (has_quota && next_e < n_edges && !has_pending_commit &&
                  draft_ctx.live_volumes[next_e] == 0 &&
                  safe_gap_on_next && draft_ctx.live_volumes[next_e] < cap_next) {
                if (draft_ctx.brick1_k_out && cur_e < draft_ctx.edge_count && draft_ctx.brick1_k_out[cur_e] > 0) {
                  --draft_ctx.brick1_k_out[cur_e];
                  const uint32_t one_tok = 1u << data_provider::PhysicsContext::kBrick1FracShift;
                  if (draft_ctx.brick1_credit && draft_ctx.brick1_credit[cur_e] >= one_tok) {
                    draft_ctx.brick1_credit[cur_e] -= one_tok;
                  }
                }
                if (draft_ctx.live_volumes[cur_e] > 0) --draft_ctx.live_volumes[cur_e];
                ++draft_ctx.live_volumes[next_e];
                draft_pool.current_edge[winner.agent] = next_e;
                draft_pool.route_progress_idx[winner.agent] = cur_idx + 1;
                draft_pool.pos_meters[winner.agent] = 0.0f;
                draft_pool.inv_edge_length_m[winner.agent] = 1.0f / ((draft_ctx.edge_lengths_m && next_e < draft_ctx.edge_count && draft_ctx.edge_lengths_m[next_e] > 0.0f) ? draft_ctx.edge_lengths_m[next_e] : 100.0f);
                draft_pool.velocity_mps[winner.agent] = data_provider::ComputeEdgeEntrySpeed(next_e, draft_ctx, 1.0f / draft_pool.inv_edge_length_m[winner.agent]);
                dt_left -= (len_cur / speed_cur);
                cur_e = next_e;
              } else {
                draft_pool.pos_meters[winner.agent] = len_cur;
                dt_left = 0.0f;
                break;
              }
            }
          }
        }
      } else {
        if (draft_hold_occ > 0) draft_hold_occ -= 1;
        if (draft_ctx.cap_hold_edge_id < n_edges &&
            draft_ctx.live_volumes[draft_ctx.cap_hold_edge_id] > 0) {
          draft_ctx.live_volumes[draft_ctx.cap_hold_edge_id] -= 1;
        }
        draft_pool.in_queue[winner.agent] = 0;
        (void)draft_pool.RemoveSpillbackWait(winner.agent);
        if (winner.agent < draft_pool.cap_hold_edge.size()) {
          draft_pool.cap_hold_edge[winner.agent] = 0;
        }
        if (winner.agent < draft_pool.cap_hold_source_edge.size()) {
          draft_pool.cap_hold_source_edge[winner.agent] = 0;
        }
        if (winner.agent < draft_pool.cap_hold_entry_time_sec.size()) {
          draft_pool.cap_hold_entry_time_sec[winner.agent] = 0;
        }
        if (winner.agent < draft_pool.cap_hold_route_inserted.size()) {
          draft_pool.cap_hold_route_inserted[winner.agent] = 0;
        }
        const uint32_t orig_e = draft_pool.current_edge[winner.agent];
        if (draft_ctx.lane_credit && orig_e < draft_ctx.edge_count) {
          draft_ctx.lane_credit[orig_e] -= 1.0;
        }
        draft_pool.current_edge[winner.agent] = dst;
        draft_pool.pos_meters[winner.agent] = 0.0f;
        draft_pool.velocity_mps[winner.agent] = item.entry_speed;
        draft_pool.route_progress_idx[winner.agent] += 1;
        draft_pool.edge_enter_time_sec[winner.agent] = draft_ctx.current_time_sec;
        draft_pool.inv_edge_length_m[winner.agent] = item.inv_len;
        draft_pool.status[winner.agent] = data_provider::AgentStatus::ACTIVE_FREE_FLOW;
        draft_ctx.live_volumes[dst] += 1;
        if (draft_ctx.brick1_physics_enabled) {
          if (draft_ctx.brick1_k_out && winner.origin < draft_ctx.edge_count &&
              draft_ctx.brick1_k_out[winner.origin] > 0) {
            --draft_ctx.brick1_k_out[winner.origin];
            const uint32_t one_tok = 1u << data_provider::PhysicsContext::kBrick1FracShift;
            if (draft_ctx.brick1_credit && draft_ctx.brick1_credit[winner.origin] >= one_tok) {
              draft_ctx.brick1_credit[winner.origin] -= one_tok;
            }
          }
          if (draft_ctx.brick1_remaining_dt && winner.agent < draft_ctx.brick1_remaining_dt_size &&
              draft_ctx.live_volumes[dst] == 1) {
            float dt_left = draft_ctx.brick1_remaining_dt[winner.agent];
            draft_ctx.brick1_remaining_dt[winner.agent] = 0.0f;
            uint32_t cur_e = dst;
            const auto route = route_arena_.GetRoute(winner.agent);
            for (uint32_t hop = 0; hop < data_provider::PhysicsContext::kBrick1MaxHops && dt_left > 0.0f; ++hop) {
              const float len_cur = (draft_ctx.edge_lengths_m && cur_e < draft_ctx.edge_count && draft_ctx.edge_lengths_m[cur_e] > 0.0f)
                                        ? draft_ctx.edge_lengths_m[cur_e]
                                        : 100.0f;
              const float speed_cur = data_provider::ComputeEdgeEntrySpeed(cur_e, draft_ctx, len_cur);
              if (speed_cur <= 0.0f) {
                dt_left = 0.0f;
                break;
              }
              const float dist = dt_left * speed_cur;
              if (dist < len_cur) {
                if (hop > 0) {
                  draft_pool.pos_meters[winner.agent] = dist;
                }
                dt_left = 0.0f;
                break;
              }
              const uint16_t cur_idx = draft_pool.route_progress_idx[winner.agent];
              if (cur_idx + 1 >= route.size()) {
                if (draft_ctx.live_volumes[cur_e] > 0) --draft_ctx.live_volumes[cur_e];
                draft_pool.status[winner.agent] = data_provider::AgentStatus::INACTIVE;
                MarkAgentInactive(winner.agent);
                route_arena_.ReleaseRoute(winner.agent);
                if (draft_ctx.completed_agents_out) draft_ctx.completed_agents_out->push_back(winner.agent);
                draft_finish_events.push_back({winner.agent, cur_e});
                dt_left = 0.0f;
                break;
              }
              const uint32_t next_e = route[cur_idx + 1];
              const uint32_t cap_next = (next_e < edge_gate_capacities_.size())
                                            ? std::max(1u, edge_gate_capacities_[next_e])
                                            : 1u;
              const bool has_quota = (draft_ctx.brick1_k_out == nullptr ||
                                      next_e >= draft_ctx.edge_count ||
                                      draft_ctx.brick1_k_out[cur_e] > 0);
              const float dt_after_cur = dt_left - (len_cur / speed_cur);
              const float len_next = (draft_ctx.edge_lengths_m && next_e < draft_ctx.edge_count && draft_ctx.edge_lengths_m[next_e] > 0.0f)
                                         ? draft_ctx.edge_lengths_m[next_e]
                                         : 100.0f;
              const float speed_next = data_provider::ComputeEdgeEntrySpeed(next_e, draft_ctx, len_next);
              const float dist_next = dt_after_cur * speed_next;
              const bool safe_gap_on_next = (dist_next >= len_next) || (dist_next >= data_provider::PhysicsContext::kBrick1LJamM);
              const auto lb = std::lower_bound(
                  commit_items.begin(), commit_items.end(), next_e,
                  [](const auto& it, uint32_t val) { return it.cand.target < val; });
              const bool has_pending_commit = (lb != commit_items.end() && lb->cand.target == next_e);
              if (has_quota && next_e < n_edges && !has_pending_commit &&
                  draft_ctx.live_volumes[next_e] == 0 &&
                  safe_gap_on_next && draft_ctx.live_volumes[next_e] < cap_next) {
                if (draft_ctx.brick1_k_out && cur_e < draft_ctx.edge_count && draft_ctx.brick1_k_out[cur_e] > 0) {
                  --draft_ctx.brick1_k_out[cur_e];
                  const uint32_t one_tok = 1u << data_provider::PhysicsContext::kBrick1FracShift;
                  if (draft_ctx.brick1_credit && draft_ctx.brick1_credit[cur_e] >= one_tok) {
                    draft_ctx.brick1_credit[cur_e] -= one_tok;
                  }
                }
                if (draft_ctx.live_volumes[cur_e] > 0) --draft_ctx.live_volumes[cur_e];
                ++draft_ctx.live_volumes[next_e];
                draft_pool.current_edge[winner.agent] = next_e;
                draft_pool.route_progress_idx[winner.agent] = cur_idx + 1;
                draft_pool.pos_meters[winner.agent] = 0.0f;
                draft_pool.inv_edge_length_m[winner.agent] = 1.0f / ((draft_ctx.edge_lengths_m && next_e < draft_ctx.edge_count && draft_ctx.edge_lengths_m[next_e] > 0.0f) ? draft_ctx.edge_lengths_m[next_e] : 100.0f);
                draft_pool.velocity_mps[winner.agent] = data_provider::ComputeEdgeEntrySpeed(next_e, draft_ctx, 1.0f / draft_pool.inv_edge_length_m[winner.agent]);
                dt_left -= (len_cur / speed_cur);
                cur_e = next_e;
              } else {
                draft_pool.pos_meters[winner.agent] = len_cur;
                dt_left = 0.0f;
                break;
              }
            }
          }
        }
      }
    }
    if (!is_retry && draft_ctx.strict_cap_enabled) {
      for (const auto &[id, orig] : blocked_full_heads) {
        if (id >= n_agents || moved[id]) continue;
        if (draft_pool.status[id] != data_provider::AgentStatus::ACTIVE_QUEUE) {
          draft_pool.status[id] = data_provider::AgentStatus::ACTIVE_QUEUE;
          draft_pool.spillback_start_time_sec[id] = draft_ctx.current_time_sec;
          if (draft_pool.in_queue[id] != 0) {
            throw std::logic_error("strict_priority_round_v2: non-queue agent has in_queue!=0");
          }
          draft_pool.in_queue[id] = 1;
          if (draft_ctx.queue_volumes && orig < n_edges) {
            draft_ctx.queue_volumes[orig].fetch_add(1U, std::memory_order_relaxed);
          }
          if (id >= draft_pool.spillback_wait_position.size() ||
              draft_pool.spillback_wait_position[id] != data_provider::AgentPool::kNoSpillbackWaitPosition ||
              !draft_pool.EnqueueSpillbackWait(id)) {
            throw std::logic_error("strict_priority_round_v2: EnqueueSpillbackWait failed");
          }
        } else {
          if (draft_pool.in_queue[id] == 0 ||
              id >= draft_pool.spillback_wait_position.size() ||
              draft_pool.spillback_wait_position[id] >= draft_pool.spillback_wait_queue.size() ||
              draft_pool.spillback_wait_queue[draft_pool.spillback_wait_position[id]] != id) {
            throw std::logic_error("strict_priority_round_v2: invalid spillback_wait membership");
          }
        }
        draft_pool.velocity_mps[id] = 0.0f;
      }
    }
    return commits;
  };

  static const bool prof_v2 = (std::getenv("TRAFFIC_PROFILE") != nullptr);
  static uint64_t pv2_n = 0;
  static double pv2_s0 = 0, pv2_p1 = 0, pv2_s1 = 0, pv2_fin = 0;
  const auto tv_start = std::chrono::steady_clock::now();

  // Фаза P1 (без каскада)
  const uint32_t p1_commits = run_p1_round(false);
  const auto tv_p1 = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point tv_s1_val = tv_p1, tv_s1_wfg = tv_p1, tv_fin_val0 = tv_p1;
  if (strict_cap_fail_after_p1_for_test_) {
    if (p1_commits == 0) {
      throw std::logic_error("strict_v2: expected commits > 0 before injected late failure");
    }
    throw std::logic_error("strict_v2: injected late failure after P1 commits=" + std::to_string(p1_commits));
  }

  // Фаза S1 -> detector + V(S1) -> CAP release / NO_RELEASE -> S2 retry только при фактическом release
  std::vector<std::vector<std::size_t>> draft_s1_forward;
  std::vector<std::vector<std::size_t>> draft_s1_reverse;
  std::vector<uint32_t> draft_s1_v_candidates;
  std::vector<uint8_t> draft_s1_in_cycle;
  bool draft_s1_no_release = false;
  bool s1_modified = false;
  if (draft_ctx.strict_cap_enabled) {
    const auto& cap_snap = StrictCapDetector::ValidateCapSnapshot(
        draft_pool, route_arena_, draft_live, draft_ctx.edge_attributes, draft_ctx.graph_view,
        draft_ctx.cap_hold_edge_id, draft_hold_occ, draft_pool.cap_hold_queue,
        draft_ctx.cap_hold_capacity, draft_ctx.queue_volumes,
        draft_ctx.edge_lengths_m, draft_ctx.single_fifo_ignore_lanes,
        edge_gate_capacities_, active_agents_, !draft_pool.spillback_wait_queue.empty());
    if (!cap_snap.valid) {
      throw std::logic_error("strict_v2: invalid CAP snapshot in S1");
    }
    tv_s1_val = std::chrono::steady_clock::now();
    draft_s1_no_release = true;
    const auto &s1_geom = cap_snap.geometry;
    const uint32_t hold_edge = draft_ctx.cap_hold_edge_id;
    const uint32_t hold_cap = cap_snap.effective_hold_capacity;
    std::vector<uint32_t> cycle_agents;
    if (!draft_pool.spillback_wait_queue.empty()) {
      traffic::router::compute::CapBufferPolicy::BuildWaitForGraph(
          cap_snap.agents, draft_pool.spillback_wait_queue, &draft_s1_forward, &draft_s1_reverse);
      cycle_agents = traffic::router::compute::CapBufferPolicy::MarkCycleAgentIds(
          cap_snap.agents, draft_pool.spillback_wait_queue, &draft_s1_forward, &draft_s1_reverse);
      for (const uint32_t id : cycle_agents) {
        const uint32_t orig = cap_snap.agents[id].current_edge;
        const float olen = (orig < n_edges && draft_ctx.edge_lengths_m != nullptr)
                               ? draft_ctx.edge_lengths_m[orig]
                               : 0.0f;
        if (id < n_agents && !moved[id] && orig < n_edges && hold_edge < n_edges &&
            orig != hold_edge && draft_hold_occ < hold_cap &&
            s1_geom.head[orig] == id &&
            data_provider::IsAtEdgeBoundary(draft_pool.pos_meters[id], olen) &&
            s1_geom.CanEnter(draft_pool, hold_edge, draft_live[hold_edge], hold_cap, id)) {
          const auto route = route_arena_.GetRoute(id);
          const uint16_t ridx = draft_pool.route_progress_idx[id];
          const bool csr_ok = (ridx + 1 < route.size()) &&
                              has_csr_edge(orig, hold_edge) &&
                              has_csr_edge(hold_edge, route[ridx + 1]);
          if (csr_ok) {
            draft_s1_v_candidates.push_back(id);
          }
        }
      }
    }
    if (!cycle_agents.empty()) ++g_scc_detected;
    g_b3_xray.OnScc(cycle_agents);
    draft_cycle_detected = !cycle_agents.empty();
    if (draft_cycle_detected) {
      static const bool guided_pibt_enabled = []() {
        const char* env = std::getenv("TRAFFIC_GUIDED_PIBT");
        return env && (std::string(env) == "cong" || std::string(env) == "1");
      }();
      if (guided_pibt_enabled && !cycle_agents.empty()) {
        draft_s1_in_cycle.assign(n_agents, 0);
        for (const uint32_t cid : cycle_agents) {
          if (cid < n_agents) draft_s1_in_cycle[cid] = 1;
        }
        auto t_p0 = std::chrono::steady_clock::now();
        GuidedPibtYieldOnS1(draft_ctx, draft_pool, cap_snap, draft_s1_forward, draft_s1_in_cycle);
        fast_pibt_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_p0).count();
        s1_modified = true;
        static thread_local std::vector<traffic::router::compute::CapBufferPolicy::AgentView> post_snap_agents;
        post_snap_agents = cap_snap.agents;
        for (const uint32_t wid : draft_pool.spillback_wait_queue) {
          if (wid < post_snap_agents.size()) {
            const auto route = route_arena_.GetRoute(wid);
            const uint16_t ridx = draft_pool.route_progress_idx[wid];
            post_snap_agents[wid].next_edge =
                (ridx + 1 < route.size()) ? route[ridx + 1] : data_provider::StrictFifoGeometry::kNone;
          }
        }
        const auto post_cycle_agents = traffic::router::compute::CapBufferPolicy::MarkCycleAgentIds(
            post_snap_agents, draft_pool.spillback_wait_queue);
        draft_cycle_detected = !post_cycle_agents.empty();
        draft_s1_in_cycle.assign(n_agents, 0);
        for (const uint32_t cid : post_cycle_agents) {
          if (cid < n_agents) draft_s1_in_cycle[cid] = 1;
        }
      }
    }
    static const double detour_wait_sec = []() {
      const char* env = std::getenv("TRAFFIC_ENROUTE_DETOUR_SEC");
      return env ? std::strtod(env, nullptr) : 0.0;
    }();
    if (detour_wait_sec > 0.0 && draft_ctx.graph_view && !draft_pool.spillback_wait_queue.empty()) {
      static const double snap_horizon = []() {
    const char* s = std::getenv("TRAFFIC_B3_SNAP_HORIZON_SEC");
    return s ? std::atof(s) : 0.0;
  }();
  static const double snap_bin = []() {
    const char* s = std::getenv("TRAFFIC_B3_SNAP_BIN_SEC");
    const double v = s ? std::atof(s) : 15.0;
    return (v > 0.1) ? v : 15.0;
  }();
  if (snap_horizon > 0.0 && n_edges > 0) {
    const int num_bins = std::min(16, std::max(1, static_cast<int>(std::ceil(snap_horizon / snap_bin))));
    static std::vector<uint16_t> pred_bins;
    pred_bins.assign(static_cast<size_t>(n_edges) * static_cast<size_t>(num_bins), 0u);
    for (const uint32_t aid : active_agents_) {
      if (aid >= n_agents) continue;
      const auto route = route_arena_.GetRoute(aid);
      const uint32_t prog = draft_pool.route_progress_idx[aid];
      if (prog + 1 >= route.size()) continue;
      double t_cum = 0.0;
      for (uint32_t idx = prog + 1; idx < route.size() && t_cum < snap_horizon; ++idx) {
        const uint32_t e = route[idx];
        if (e >= n_edges) break;
        const double tf = std::max(0.5, static_cast<double>(draft_ctx.edge_attributes[e].t_free_base));
        const int b0 = std::min(num_bins - 1, std::max(0, static_cast<int>(t_cum / snap_bin)));
        const int b1 = std::min(num_bins - 1, std::max(b0, static_cast<int>((t_cum + tf) / snap_bin)));
        for (int b = b0; b <= b1; ++b) {
          uint16_t& cell = pred_bins[static_cast<size_t>(e) * static_cast<size_t>(num_bins) + static_cast<size_t>(b)];
          if (cell < 65000u) ++cell;
        }
        t_cum += tf;
      }
    }
    g_online_dual.snap_pred_peak.assign(n_edges, 0u);
    for (uint32_t e = 0; e < n_edges; ++e) {
      uint16_t mx = 0;
      const size_t base = static_cast<size_t>(e) * static_cast<size_t>(num_bins);
      for (int b = 0; b < num_bins; ++b) {
        if (pred_bins[base + static_cast<size_t>(b)] > mx) mx = pred_bins[base + static_cast<size_t>(b)];
      }
      g_online_dual.snap_pred_peak[e] = mx;
    }
  }
  g_online_dual.InitFromEnv(n_edges, draft_ctx, draft_live, edge_gate_capacities_);
      auto* or_ptr = router_manager_.GetOracleRouter();
      {
        static std::vector<double> last_detour_sec;
        if (last_detour_sec.size() < n_agents) last_detour_sec.assign(n_agents, -1e9);
        static std::vector<uint8_t> in_cyc_map;
        if (in_cyc_map.size() < n_agents) in_cyc_map.assign(n_agents, 0);
        for (const uint32_t cid : cycle_agents) {
          if (cid < n_agents) in_cyc_map[cid] = 1;
        }
        uint32_t detoured_this_tick = 0;
        uint32_t checked_this_tick = 0;
        static const int proactive_hops = []() {
          if (const char* h = std::getenv("TRAFFIC_PROACTIVE_ENROUTE_HOPS")) {
            if (std::string(h) == "full" || std::string(h) == "-1") return 1000000;
            int v = std::atoi(h);
            return v > 0 ? v : 0;
          }
          const char* e = std::getenv("TRAFFIC_PROACTIVE_ENROUTE");
          if (!e) return 0;
          if (std::string(e) == "2") return 2;
          return std::string(e) == "1" ? 1 : 0;
        }();
        static const bool proactive_unlimited = []() {
          const char* u = std::getenv("TRAFFIC_PROACTIVE_UNLIMITED");
          return u && std::string(u) == "1";
        }();
        static const bool zero_thresh = []() {
          const char* z = std::getenv("TRAFFIC_PROACTIVE_ZERO_THRESH");
          return z && std::string(z) == "1";
        }();
        auto t_en0 = std::chrono::steady_clock::now();
        if (proactive_hops > 0 && g_online_dual.use_cch && g_online_dual.cch_built &&
            g_online_dual.weights.size() >= n_edges && draft_ctx.edge_attributes != nullptr) {
          struct AgentCchDistCache {
            uint64_t epoch = 0;
            uint32_t cur_e = UINT32_MAX;
            uint32_t orig_next = UINT32_MAX;
            uint32_t d_orig = UINT32_MAX;
            uint32_t d_cur_e = UINT32_MAX;
            uint8_t rtr_idx = 0;
            uint8_t has_d_cur = 0;
            uint8_t cnt = 0;
            uint8_t no_detour = 0;
            uint32_t h[8]{};
            uint32_t d[8]{};
            uint32_t d_lim[8]{};
          };
          static std::vector<AgentCchDistCache> agent_cch_cache;
          if (agent_cch_cache.size() < n_agents) {
            agent_cch_cache.resize(n_agents);
          }
          const uint64_t cur_epoch = g_online_dual.cch_epoch;
          static const bool queue_fork_reroute = []() {
            const char* qf = std::getenv("TRAFFIC_QUEUE_FORK_REROUTE");
            return qf && std::string(qf) == "1";
          }();
          static const int virtual_res = []() {
            const char* vr = std::getenv("TRAFFIC_VIRTUAL_RESERVATION");
            return vr ? std::atoi(vr) : 0;
          }();
          static const bool use_comp = (std::getenv("TRAFFIC_USE_CCH_COMPRESSED") != nullptr);
          if (proactive_unlimited) {
            struct DetourCand {
              uint32_t id;
              uint32_t cur_e;
              uint32_t best_h;
              uint32_t dest;
            };
            const int n_act = static_cast<int>(active_agents_.size());
            const int max_t = std::max(1, omp_get_max_threads());
            if (static_cast<int>(g_online_dual.cch_wss.size()) < max_t) {
              const size_t old_sz = g_online_dual.cch_wss.size();
              g_online_dual.cch_wss.resize(static_cast<size_t>(max_t));
              for (size_t ti = old_sz; ti < g_online_dual.cch_wss.size(); ++ti) {
                g_online_dual.cch_wss[ti].Init(n_edges);
              }
            }
            static std::vector<std::vector<DetourCand>> thr_cands;
            if (static_cast<int>(thr_cands.size()) < max_t) thr_cands.resize(static_cast<size_t>(max_t));
            for (auto& vc : thr_cands) vc.clear();
            static const double b3_regret_rmax = []() {
              const char* s = std::getenv("TRAFFIC_B3_REGRET_RMAX");
              return s ? std::atof(s) : 0.0;
            }();
            static const double b3_regret_rho0 = []() {
              const char* s = std::getenv("TRAFFIC_B3_REGRET_RHO0");
              return s ? std::atof(s) : 0.3;
            }();
            static const double b3_waterfill_alpha = []() {
              const char* s = std::getenv("TRAFFIC_B3_WATERFILL_ALPHA");
              return s ? std::atof(s) : -1.0;
            }();
            static const int b3_wf_hops = []() {
              const char* s = std::getenv("TRAFFIC_B3_WF_HOPS");
              return s ? std::atoi(s) : 0;
            }();
            const bool b3_use_fork_ctrl = (n_edges > 100 && (b3_regret_rmax > 0.0 || b3_waterfill_alpha >= 0.0));
            static std::vector<float> b3_ds_rho;
            static std::vector<float> b3_ds_tmp;
            if (b3_waterfill_alpha >= 0.0 && b3_wf_hops > 0 && draft_ctx.graph_view) {
              if (b3_ds_rho.size() != n_edges) {
                b3_ds_rho.resize(n_edges, 0.0f);
                b3_ds_tmp.resize(n_edges, 0.0f);
              }
              static const bool b3_little_wf = []() {
                const char* s = std::getenv("TRAFFIC_B3_LITTLE_WF");
                return s && std::atoi(s) == 1;
              }();
              static const double b3_little_h_wf = []() {
                const char* s = std::getenv("TRAFFIC_B3_LITTLE_INTENT_H");
                return s ? std::atof(s) : 0.0;
              }();
              const bool use_little_wf = (b3_little_wf && b3_little_h_wf > 0.0 &&
                                          traffic::core::g_b3_intent.size() == n_edges &&
                                          g_online_dual.t_free_vec.size() == n_edges);
              #pragma omp parallel for schedule(static)
              for (uint32_t ei = 0; ei < n_edges; ++ei) {
                const float cj = std::max(1.0f, static_cast<float>(draft_ctx.edge_attributes[ei].jam_capacity));
                float occ_wf = static_cast<float>(draft_live[ei]);
                if (use_little_wf) {
                  occ_wf += static_cast<float>(traffic::core::g_b3_intent[ei] * g_online_dual.t_free_vec[ei]);
                }
                b3_ds_rho[ei] = std::min(1.0f, occ_wf / cj);
              }
              const auto* rp = draft_ctx.graph_view->row_ptr;
              const auto* ci = draft_ctx.graph_view->col_ind;
              for (int it = 0; it < b3_wf_hops; ++it) {
                #pragma omp parallel for schedule(static)
                for (uint32_t ei = 0; ei < n_edges; ++ei) {
                  const uint32_t b = rp[ei], e_end = rp[ei + 1];
                  if (b < e_end) {
                    float min_out = 1e9f;
                    for (uint32_t k = b; k < e_end; ++k) {
                      const uint32_t v = ci[k];
                      if (v < n_edges) min_out = std::min(min_out, b3_ds_rho[v]);
                    }
                    b3_ds_tmp[ei] = (min_out < 1e8f) ? std::max(b3_ds_rho[ei], 0.90f * min_out) : b3_ds_rho[ei];
                  } else {
                    b3_ds_tmp[ei] = b3_ds_rho[ei];
                  }
                }
                b3_ds_rho.swap(b3_ds_tmp);
              }
            }
            static std::unique_ptr<std::atomic<uint32_t>[]> b3_admitted_tick;
            static size_t b3_admitted_cap = 0;
            if (b3_use_fork_ctrl) {
              if (b3_admitted_cap < n_edges) {
                b3_admitted_tick = std::make_unique<std::atomic<uint32_t>[]>(n_edges);
                b3_admitted_cap = n_edges;
              }
              #pragma omp parallel for schedule(static)
              for (uint32_t ei = 0; ei < n_edges; ++ei) {
                b3_admitted_tick[ei].store(0u, std::memory_order_relaxed);
              }
            }
            static std::unique_ptr<std::atomic<uint32_t>[]> b3_divert_epoch;
            static size_t b3_divert_epoch_cap = 0;
            static uint64_t b3_divert_last_epoch = UINT64_MAX;
            static const bool b3_epoch_live_cost = []() {
              const char* s = std::getenv("TRAFFIC_B3_EPOCH_LIVE_COST");
              return s && std::atoi(s) == 1;
            }();
            if (b3_epoch_live_cost) {
              if (b3_divert_epoch_cap < n_edges) {
                b3_divert_epoch = std::make_unique<std::atomic<uint32_t>[]>(n_edges);
                b3_divert_epoch_cap = n_edges;
                b3_divert_last_epoch = UINT64_MAX;
              }
              if (cur_epoch != b3_divert_last_epoch) {
                for (uint32_t ei = 0; ei < n_edges; ++ei) {
                  b3_divert_epoch[ei].store(0u, std::memory_order_relaxed);
                }
                b3_divert_last_epoch = cur_epoch;
              }
            }
            static std::vector<uint32_t> b3_virt_occ;
            static const bool b3_enroute_virt_occ = []() {
              const char* s = std::getenv("TRAFFIC_B3_ENROUTE_VIRT_OCC");
              return s && std::atoi(s) == 1;
            }();
            if (b3_enroute_virt_occ) {
              if (b3_virt_occ.size() != n_edges) b3_virt_occ.assign(n_edges, 0u);
              else for (auto& v : b3_virt_occ) v >>= 1;
            }
            static std::vector<uint32_t> b3_last_left_next;
            static std::vector<double> b3_last_left_t;
            static const bool b3_enroute_no_aba = []() {
              const char* s = std::getenv("TRAFFIC_B3_ENROUTE_NO_ABA");
              return s && std::atoi(s) == 1;
            }();
            static const bool b3_fork_bypass_cd = []() {
              const char* s = std::getenv("TRAFFIC_B3_FORK_BYPASS_CD");
              return s && std::atoi(s) == 1;
            }();
            if (b3_enroute_no_aba && b3_last_left_next.size() < n_agents) {
              b3_last_left_next.resize(n_agents, UINT32_MAX);
              b3_last_left_t.resize(n_agents, -1e9);
            }
            static const int anchor_pct = []() {
              const char* s = std::getenv("TRAFFIC_B3_ANCHOR_PCT");
              return s ? std::atoi(s) : 0;
            }();
            static const double b3_enroute_cd_sec = []() {
              const char* s = std::getenv("TRAFFIC_B3_ENROUTE_CD_SEC");
              return (s && *s) ? std::atof(s) : 30.0;
            }();
            static const float dual_dt_sec = []() {
              const char* s = std::getenv("TRAFFIC_DUAL_DT");
              if (!s || !*s) return 5.0f;
              const float v = std::strtof(s, nullptr);
              return (v > 0.0f) ? v : 5.0f;
            }();
            static const float enr_near_end_env = []() {
              const char* s = std::getenv("TRAFFIC_ENROUTE_NEAR_END_SEC");
              if (!s || !*s) return -1.0f;
              const float v = std::strtof(s, nullptr);
              return (v > 0.0f) ? v : -1.0f;
            }();
            const float enr_rem_lim = (enr_near_end_env > 0.0f) ? enr_near_end_env : std::max(5.0f, dual_dt_sec);
            static std::vector<std::pair<uint64_t, uint32_t>> enr_items;
            enr_items.clear();
            enr_items.reserve(static_cast<size_t>(n_act) / 3 + 64);
            for (int ai = 0; ai < n_act; ++ai) {
              const uint32_t id = active_agents_[static_cast<size_t>(ai)];
              if (id >= n_agents || in_cyc_map[id]) continue;
              if (anchor_pct > 0 && static_cast<int>(id % 100u) < anchor_pct) continue;
              const bool is_q_agent = (draft_pool.status[id] == data_provider::AgentStatus::ACTIVE_QUEUE);
              const bool in_enr_cd = ((!queue_fork_reroute || !is_q_agent) &&
                  draft_ctx.current_time_sec - last_detour_sec[id] < b3_enroute_cd_sec);
              if (in_enr_cd && !b3_fork_bypass_cd) continue;
              const uint32_t cur_e = draft_pool.current_edge[id];
              if (cur_e >= n_edges) continue;
              if (!is_q_agent) {
                const float len_m = (cur_e < edge_lengths_cache_.size()) ? edge_lengths_cache_[cur_e] : 0.0f;
                const float rem_m = std::max(0.0f, len_m - draft_pool.pos_meters[id]);
                const float spd = std::max(1.0f, draft_pool.velocity_mps[id]);
                if (rem_m / spd > enr_rem_lim) continue;
              }
              const uint32_t beg = draft_ctx.graph_view->row_ptr[cur_e];
              const uint32_t end = draft_ctx.graph_view->row_ptr[cur_e + 1];
              if (end - beg < 2) continue;
              const auto route = route_arena_.GetRoute(id);
              const uint32_t prog = draft_pool.route_progress_idx[id];
              if (prog + 1 >= route.size()) continue;
              const uint32_t dest = route.back();
              const uint8_t rtr_idx = (g_online_dual.multi_cch_k > 1 &&
                  static_cast<int>(g_online_dual.cch_routers_k.size()) == g_online_dual.multi_cch_k - 1 &&
                  (id % static_cast<uint32_t>(g_online_dual.multi_cch_k)) > 0)
                  ? static_cast<uint8_t>(id % static_cast<uint32_t>(g_online_dual.multi_cch_k))
                  : 0u;
              enr_items.emplace_back((static_cast<uint64_t>(rtr_idx) << 32) | static_cast<uint64_t>(dest), id);
            }
            std::sort(enr_items.begin(), enr_items.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
            const int n_enr_items = static_cast<int>(enr_items.size());
            #pragma omp parallel if(n_enr_items >= 64)
            {
              const int tid = omp_get_thread_num();
              auto& ws = g_online_dual.cch_wss[static_cast<size_t>(tid) % g_online_dual.cch_wss.size()];
              auto& local_cands = thr_cands[static_cast<size_t>(tid) % thr_cands.size()];
              uint32_t last_bwd_dest = UINT32_MAX;
              uint8_t last_bwd_rtr = 255u;
              #pragma omp for schedule(dynamic, 32) nowait
              for (int ei_idx = 0; ei_idx < n_enr_items; ++ei_idx) {
                const uint32_t id = enr_items[static_cast<size_t>(ei_idx)].second;
                const bool is_q_agent = (draft_pool.status[id] == data_provider::AgentStatus::ACTIVE_QUEUE);
                const bool in_enr_cd = ((!queue_fork_reroute || !is_q_agent) &&
                    draft_ctx.current_time_sec - last_detour_sec[id] < b3_enroute_cd_sec);
                const uint32_t cur_e = draft_pool.current_edge[id];
                const auto route = route_arena_.GetRoute(id);
                const uint32_t prog = draft_pool.route_progress_idx[id];
                const uint32_t orig_next = route[prog + 1];
                if (orig_next >= n_edges) continue;
                const uint32_t beg = draft_ctx.graph_view->row_ptr[cur_e];
                const uint32_t end = draft_ctx.graph_view->row_ptr[cur_e + 1];
                static const bool b3_omd_damp = []() {
                  const char* s = std::getenv("TRAFFIC_B3_OMD_DAMP");
                  return s && std::atoi(s) == 1;
                }();
                if (b3_omd_damp && orig_next < g_b3_vol_ema.size()) {
                  static const double k_omd = []() {
                    const char* s = std::getenv("TRAFFIC_B3_OMD_K");
                    double v = (s && *s) ? std::atof(s) : 25.0;
                    return (v >= 0.0) ? v : 25.0;
                  }();
                  const double v = g_b3_vol_ema[orig_next];
                  const double p_sw = 1.0 / std::sqrt(1.0 + k_omd * v * v);
                  uint64_t h = (static_cast<uint64_t>(id) * 0x9E3779B97F4A7C15ULL) ^
                               (static_cast<uint64_t>(cur_epoch) * 0xBF58476D1CE4E5B9ULL);
                  h ^= (h >> 30);
                  h *= 0xBF58476D1CE4E5B9ULL;
                  h ^= (h >> 27);
                  h *= 0x94D049BB133111EBULL;
                  h ^= (h >> 31);
                  const double u = static_cast<double>(h >> 11) * (1.0 / 9007199254740992.0);
                  if (u >= p_sw) continue;
                }
                if (in_enr_cd && b3_fork_bypass_cd) {
                  const double cj_on = std::max(1.0, static_cast<double>(draft_ctx.edge_attributes[orig_next].jam_capacity));
                  if (static_cast<double>(draft_live[orig_next]) / cj_on < 0.7) continue;
                  bool has_free_alt = false;
                  for (uint32_t k = beg; k < end; ++k) {
                    const uint32_t v = draft_ctx.graph_view->col_ind[k];
                    if (v < n_edges && v != orig_next && v != draft_ctx.cap_hold_edge_id) {
                      const double cj_v = std::max(1.0, static_cast<double>(draft_ctx.edge_attributes[v].jam_capacity));
                      if (static_cast<double>(draft_live[v]) / cj_v < 0.4) { has_free_alt = true; break; }
                    }
                  }
                  if (!has_free_alt) continue;
                }
                double sum_w = 0.0;
                double sum_tf = 0.0;
                for (int hop = 1; hop <= proactive_hops && (prog + static_cast<uint32_t>(hop)) < route.size(); ++hop) {
                  const uint32_t eh = route[prog + static_cast<uint32_t>(hop)];
                  if (eh >= n_edges) break;
                  sum_w += g_online_dual.weights[eh];
                  sum_tf += std::max(0.1, static_cast<double>(draft_ctx.edge_attributes[eh].t_free_base));
                }
                static const bool b3_longq_shift = []() {
              const char* lq = std::getenv("TRAFFIC_B3_LONGQ_SHIFT");
              return lq && std::string(lq) == "1";
            }();
            const bool is_longq_head = b3_longq_shift && is_q_agent && (id % 100 != 0) &&
                (s1_geom.head[cur_e] == id) &&
                (draft_ctx.current_time_sec - draft_pool.edge_enter_time_sec[id] >
                 2.0 * std::max(0.1, static_cast<double>(draft_ctx.edge_attributes[cur_e].t_free_base)));
            static const double enr_detour_min_sec = []() {
              const char* s = std::getenv("TRAFFIC_ENROUTE_DETOUR_SEC");
              return (s && *s) ? std::max(0.0, std::atof(s)) : 0.0;
            }();
            if (!is_longq_head && sum_w <= (zero_thresh ? (sum_tf + enr_detour_min_sec) : 2.0 * sum_tf)) continue;
                const uint32_t dest = route.back();
                const bool use_k_rtr = (g_online_dual.multi_cch_k > 1 &&
                    static_cast<int>(g_online_dual.cch_routers_k.size()) == g_online_dual.multi_cch_k - 1 &&
                    (id % static_cast<uint32_t>(g_online_dual.multi_cch_k)) > 0);
                const uint8_t rtr_idx = use_k_rtr
                    ? static_cast<uint8_t>(id % static_cast<uint32_t>(g_online_dual.multi_cch_k))
                    : 0u;
                auto& ac = agent_cch_cache[id];
                const bool cache_hit = (ac.epoch == cur_epoch && ac.rtr_idx == rtr_idx &&
                                        ac.cur_e == cur_e && ac.orig_next == orig_next && (end - beg) <= 8);
                if (cache_hit && ac.no_detour) continue;
                uint32_t valid_h[8];
                uint8_t n_valid = 0;
                if ((end - beg) <= 8) {
                  for (uint32_t k = beg; k < end; ++k) {
                    const uint32_t h = draft_ctx.graph_view->col_ind[k];
                    if (h >= n_edges || h == draft_ctx.cap_hold_edge_id || h == orig_next) continue;
                    const uint32_t cap_h = (h < edge_gate_capacities_.size()) ? edge_gate_capacities_[h] : 1u;
                    if (!s1_geom.CanEnter(draft_pool, h, draft_live[h], cap_h, UINT32_MAX)) continue;
                    valid_h[n_valid++] = h;
                  }
                  if (n_valid == 0) continue;
                }
                auto& rtr_id = use_k_rtr
                    ? g_online_dual.cch_routers_k[static_cast<size_t>(rtr_idx) - 1]
                    : g_online_dual.cch_router;
                static const double b3_dial_tau = []() {
                  const char* s = std::getenv("TRAFFIC_B3_DIAL_TAU");
                  return s ? std::atof(s) : 0.0;
                }();
                const bool collect_all = (b3_dial_tau > 0.0 || b3_use_fork_ctrl);
                uint32_t d_orig = traffic::router::CchElimTreeRouter::kInfDist;
                static const bool b3_enroute_progress_only = []() {
                  const char* s = std::getenv("TRAFFIC_B3_ENROUTE_PROGRESS_ONLY");
                  return s && std::atoi(s) == 1;
                }();
                const uint32_t prev_e = (prog > 0) ? route[prog - 1] : UINT32_MAX;
                uint32_t d_cur_e = traffic::router::CchElimTreeRouter::kInfDist;
                const bool need_d_cur = b3_enroute_progress_only;
                auto ensure_bwd = [&]() {
                  if (last_bwd_dest != dest || last_bwd_rtr != rtr_idx) {
                    rtr_id.PrepareBackward(ws, dest);
                    last_bwd_dest = dest;
                    last_bwd_rtr = rtr_idx;
                  }
                };
                if (cache_hit) {
                  d_orig = ac.d_orig;
                  if (need_d_cur) {
                    if (ac.has_d_cur) {
                      d_cur_e = ac.d_cur_e;
                    } else {
                      ensure_bwd();
                      d_cur_e = rtr_id.QueryFromPreparedBackward(ws, cur_e);
                      ac.d_cur_e = d_cur_e;
                      ac.has_d_cur = 1;
                    }
                  }
                } else {
                  ensure_bwd();
                  uint32_t d_h0_pair = traffic::router::CchElimTreeRouter::kInfDist;
                  bool did_pair = false;
                  if ((end - beg) <= 8 && n_valid >= 1) {
                    rtr_id.QueryFromPreparedBackward2(ws, orig_next, valid_h[0], d_orig, d_h0_pair);
                    did_pair = true;
                  } else {
                    d_orig = rtr_id.QueryFromPreparedBackward(ws, orig_next);
                  }
                  if (need_d_cur) {
                    d_cur_e = rtr_id.QueryFromPreparedBackward(ws, cur_e);
                  }
                  if ((end - beg) <= 8) {
                    ac.epoch = cur_epoch;
                    ac.rtr_idx = rtr_idx;
                    ac.cur_e = cur_e;
                    ac.orig_next = orig_next;
                    ac.d_orig = d_orig;
                    ac.d_cur_e = d_cur_e;
                    ac.has_d_cur = need_d_cur ? 1 : 0;
                    if (did_pair) {
                      ac.h[0] = valid_h[0];
                      ac.d[0] = d_h0_pair;
                      ac.d_lim[0] = traffic::router::CchElimTreeRouter::kInfDist;
                      ac.cnt = 1;
                      if (n_valid >= 3) {
                        uint32_t d_h1_pair = traffic::router::CchElimTreeRouter::kInfDist;
                        uint32_t d_h2_pair = traffic::router::CchElimTreeRouter::kInfDist;
                        rtr_id.QueryFromPreparedBackward2(ws, valid_h[1], valid_h[2], d_h1_pair, d_h2_pair);
                        ac.h[1] = valid_h[1];
                        ac.d[1] = d_h1_pair;
                        ac.d_lim[1] = traffic::router::CchElimTreeRouter::kInfDist;
                        ac.h[2] = valid_h[2];
                        ac.d[2] = d_h2_pair;
                        ac.d_lim[2] = traffic::router::CchElimTreeRouter::kInfDist;
                        ac.cnt = 3;
                      }
                    } else {
                      ac.cnt = 0;
                    }
                    ac.no_detour = 0;
                  }
                }
                double best_cost = (d_orig < traffic::router::CchElimTreeRouter::kInfDist)
                                       ? (static_cast<double>(d_orig) * 0.01 + g_online_dual.weights[orig_next])
                                       : 1e18;
                const double orig_cost = best_cost;
                uint32_t best_h = UINT32_MAX;
                bool any_vpen = false;
                uint32_t dial_h[9];
                double dial_c[9];
                uint32_t dial_d[9];
                uint8_t dial_n = 0;
                if (collect_all && d_orig < traffic::router::CchElimTreeRouter::kInfDist) {
                  dial_h[dial_n] = orig_next;
                  dial_c[dial_n] = orig_cost;
                  dial_d[dial_n] = d_orig;
                  ++dial_n;
                }
                const uint32_t loop_n = ((end - beg) <= 8) ? n_valid : (end - beg);
                for (uint32_t idx_k = 0; idx_k < loop_n; ++idx_k) {
                  const uint32_t h = ((end - beg) <= 8) ? valid_h[idx_k] : draft_ctx.graph_view->col_ind[beg + idx_k];
                  if ((end - beg) > 8) {
                    if (h >= n_edges || h == draft_ctx.cap_hold_edge_id || h == orig_next) continue;
                    const uint32_t cap_h = (h < edge_gate_capacities_.size()) ? edge_gate_capacities_[h] : 1u;
                    if (!s1_geom.CanEnter(draft_pool, h, draft_live[h], cap_h, UINT32_MAX)) continue;
                  }
                  uint32_t d_cs = traffic::router::CchElimTreeRouter::kInfDist;
                  double budget_ref = best_cost;
                  if (b3_regret_rmax > 0.0) budget_ref = best_cost + b3_regret_rmax;
                  else if (b3_waterfill_alpha >= 0.0) budget_ref = best_cost * 1.50 + 120.0;
                  else if (b3_dial_tau > 0.0) budget_ref = best_cost * 1.12;
                  const double rem_budget_sec = budget_ref - g_online_dual.weights[h];
                  if (rem_budget_sec <= 0.0) continue;
                  const uint32_t limit_cs = (rem_budget_sec < 4.0e7)
                      ? static_cast<uint32_t>(std::ceil(rem_budget_sec * 100.0))
                      : traffic::router::CchElimTreeRouter::kInfDist;
                  bool found_in_cache = false;
                  int8_t cache_slot = -1;
                  if ((end - beg) <= 8) {
                    for (uint8_t ci = 0; ci < ac.cnt; ++ci) {
                      if (ac.h[ci] == h) {
                        cache_slot = static_cast<int8_t>(ci);
                        if (ac.d[ci] < ac.d_lim[ci] || ac.d_lim[ci] >= limit_cs) {
                          d_cs = (ac.d[ci] < limit_cs) ? ac.d[ci] : limit_cs;
                          found_in_cache = true;
                        }
                        break;
                      }
                    }
                  }
                  if (!found_in_cache) {
                    ensure_bwd();
                    d_cs = rtr_id.QueryFromPreparedBackward(ws, h, limit_cs);
                    if ((end - beg) <= 8) {
                      if (cache_slot >= 0) {
                        ac.d[cache_slot] = d_cs;
                        ac.d_lim[cache_slot] = limit_cs;
                      } else if (ac.cnt < 8) {
                        ac.h[ac.cnt] = h;
                        ac.d[ac.cnt] = d_cs;
                        ac.d_lim[ac.cnt] = limit_cs;
                        ++ac.cnt;
                      }
                    }
                  }
                  if (d_cs < traffic::router::CchElimTreeRouter::kInfDist) {
                    double v_pen = 0.0;
                    if (virtual_res > 0 && h < g_online_dual.divert_cnt.size() && h < g_online_dual.q_eff_vec.size() &&
                        g_online_dual.q_eff_vec[h] > 0.0) {
                      const double v_coeff = (virtual_res == 2) ? 1.0 : 2.0;
                      v_pen = v_coeff * static_cast<double>(g_online_dual.divert_cnt[h]) / g_online_dual.q_eff_vec[h];
                      if (v_pen > 0.0) any_vpen = true;
                    }
                    double w_h_use = g_online_dual.weights[h];
                    if (b3_epoch_live_cost && draft_ctx.edge_attributes != nullptr) {
                      static const bool b3_unclip_pigou_lc = []() {
                        const char* s = std::getenv("TRAFFIC_B3_UNCLIP_PIGOU");
                        return s && std::atoi(s) == 1;
                      }();
                      static const bool b3_unclip_ncrit_lc = []() {
                        const char* s = std::getenv("TRAFFIC_B3_UNCLIP_NCRIT");
                        return s && std::atoi(s) == 1;
                      }();
                      const auto& ea_h = draft_ctx.edge_attributes[h];
                      const double occ_h_live = static_cast<double>(
                          draft_live[h] + b3_divert_epoch[h].load(std::memory_order_relaxed));
                      const double tf_h = (h < g_online_dual.t_free_vec.size()) ? g_online_dual.t_free_vec[h]
                                                                                : std::max(0.1, static_cast<double>(ea_h.t_free_base));
                      const float j_h = traffic::physics::DavidsonJByClass(ea_h.highway_class);
                      double w_h_live = static_cast<double>(
                          traffic::physics::ComputeHyperbolicEdgeCost(
                              static_cast<float>(occ_h_live), static_cast<float>(tf_h),
                              ea_h.visual_capacity, ea_h.jam_capacity, j_h).cost_so_sec);
                      if (b3_unclip_pigou_lc) {
                        const double c_vis_h = static_cast<double>(ea_h.visual_capacity);
                        const double q_eh = static_cast<double>(std::max<uint32_t>(1u, ea_h.lanes)) / 1.8;
                        const double c_thr_h = b3_unclip_ncrit_lc ? std::min(c_vis_h, q_eh * tf_h) : c_vis_h;
                        const double q_vol_h = (draft_ctx.queue_volumes != nullptr) ? static_cast<double>(draft_ctx.queue_volumes[h]) : 0.0;
                        if (occ_h_live > c_thr_h || q_vol_h > 0.0) {
                          const auto cv_h = traffic::physics::ComputeHyperbolicEdgeCost(
                              static_cast<float>(std::min(occ_h_live, c_thr_h)), static_cast<float>(tf_h),
                              ea_h.visual_capacity, ea_h.jam_capacity, j_h);
                          w_h_live = static_cast<double>(cv_h.cost_so_sec)
                                   + 2.0 * std::max(0.0, occ_h_live - c_thr_h) / q_eh
                                   + 2.0 * q_vol_h / q_eh;
                        }
                      }
                      if (w_h_live > w_h_use) w_h_use = w_h_live;
                    }
                    double cost = static_cast<double>(d_cs) * 0.01 + w_h_use + v_pen;
                    if (collect_all && dial_n < 9) {
                      dial_h[dial_n] = h;
                      dial_c[dial_n] = cost;
                      dial_d[dial_n] = d_cs;
                      ++dial_n;
                    }
                    if (cost < best_cost &&
                        (!b3_enroute_progress_only || collect_all || (h != prev_e && d_cs < d_cur_e))) {
                      best_cost = cost;
                      best_h = h;
                    }
                  }
                }
                if (collect_all && dial_n > 1) {
                  const double d_cur_est_sec = best_cost;
                  uint8_t write_n = (dial_h[0] == orig_next) ? 1u : 0u;
                  for (uint8_t i = write_n; i < dial_n; ++i) {
                    if (static_cast<double>(dial_d[i]) * 0.01 < d_cur_est_sec) {
                      dial_h[write_n] = dial_h[i];
                      dial_c[write_n] = dial_c[i];
                      ++write_n;
                    }
                  }
                  dial_n = write_n;
                }
                if (b3_use_fork_ctrl && dial_n >= 1) {
                  // Сортировка кандидатов на развилке по возрастанию стоимости
                  for (uint8_t i = 0; i < dial_n; ++i) {
                    for (uint8_t j = i + 1; j < dial_n; ++j) {
                      if (dial_c[j] < dial_c[i]) {
                        std::swap(dial_c[i], dial_c[j]);
                        std::swap(dial_h[i], dial_h[j]);
                      }
                    }
                  }
                  auto get_eff_occ = [&](uint32_t eh) -> double {
                    const uint32_t vo = (b3_enroute_virt_occ && eh < b3_virt_occ.size()) ? b3_virt_occ[eh] : 0u;
                    return static_cast<double>(draft_live[eh] + b3_admitted_tick[eh].load(std::memory_order_relaxed) + vo);
                  };
                  auto get_rho = [&](uint32_t eh) -> double {
                    const double cj = std::max(1.0, static_cast<double>(draft_ctx.edge_attributes[eh].jam_capacity));
                    return get_eff_occ(eh) / cj;
                  };
                  uint32_t picked = dial_h[0];
                  if (dial_n > 1) {
                    const double rho1 = get_rho(dial_h[0]);
                    if (b3_regret_rmax > 0.0) {
                      if (rho1 > b3_regret_rho0) {
                        const double x = std::min(1.0, (rho1 - b3_regret_rho0) / std::max(0.05, 1.0 - b3_regret_rho0));
                        const double thresh = b3_regret_rmax * x * x;
                        for (uint8_t k = 1; k < dial_n; ++k) {
                          if ((dial_c[k] - dial_c[0]) >= thresh) break;
                          if (get_rho(dial_h[k]) < rho1) {
                            picked = dial_h[k];
                            break;
                          }
                        }
                      }
                    } else if (b3_waterfill_alpha >= 0.0) {
                      auto get_wf_rho = [&](uint32_t eh) -> double {
                        const double r_loc = get_rho(eh);
                        if (b3_wf_hops > 0 && eh < b3_ds_rho.size()) {
                          return std::max(r_loc, static_cast<double>(b3_ds_rho[eh]));
                        }
                        return r_loc;
                      };
                      static const bool b3_wf_bounded = []() {
                        const char* s = std::getenv("TRAFFIC_B3_WF_BOUNDED");
                        return s && std::atoi(s) == 1;
                      }();
                      const double wf_rho1 = get_wf_rho(dial_h[0]);
                      bool wf_found = false;
                      uint32_t best_min_rho_h = dial_h[0];
                      double best_min_rho = wf_rho1;
                      for (uint8_t k = 0; k < dial_n; ++k) {
                        if (b3_wf_bounded && k >= 1 && dial_c[k] > 1.25 * dial_c[0]) continue;
                        const uint32_t eh = dial_h[k];
                        const auto& ea = draft_ctx.edge_attributes[eh];
                        const double c_vis = static_cast<double>(ea.visual_capacity);
                        const double c_jam = std::max(1.0, std::max(c_vis, static_cast<double>(ea.jam_capacity)));
                        const double target_rho = (c_vis + b3_waterfill_alpha * (c_jam - c_vis)) / c_jam;
                        const double r_eh = get_wf_rho(eh);
                        if (r_eh < best_min_rho) {
                          best_min_rho = r_eh;
                          best_min_rho_h = eh;
                        }
                        if (r_eh < target_rho && (k == 0 || r_eh < wf_rho1)) {
                          picked = eh;
                          wf_found = true;
                          break;
                        }
                      }
                      if (b3_wf_bounded && !wf_found) {
                        picked = best_min_rho_h;
                      }
                    }
                  }
                  static const bool b3_enroute_hyst = []() {
                    const char* s = std::getenv("TRAFFIC_B3_ENROUTE_HYST");
                    return s && std::atoi(s) == 1;
                  }();
                  if (b3_enroute_hyst && !is_q_agent && picked != orig_next &&
                      cur_e < g_online_dual.t_free_vec.size()) {
                    double orig_c = 1e18;
                    double pick_c = 1e18;
                    for (uint8_t k = 0; k < dial_n; ++k) {
                      if (dial_h[k] == orig_next) orig_c = dial_c[k];
                      if (dial_h[k] == picked) pick_c = dial_c[k];
                    }
                    if (orig_c < 1e17 && pick_c + g_online_dual.t_free_vec[cur_e] >= orig_c) {
                      picked = orig_next;
                    }
                  }
                  static const bool b3_smith_switch = []() {
                    const char* s = std::getenv("TRAFFIC_B3_SMITH_SWITCH");
                    return s && std::atoi(s) == 1;
                  }();
                  if (b3_smith_switch && !is_q_agent && picked != orig_next) {
                    double orig_c = 1e18;
                    double pick_c = 1e18;
                    for (uint8_t k = 0; k < dial_n; ++k) {
                      if (dial_h[k] == orig_next) orig_c = dial_c[k];
                      if (dial_h[k] == picked) pick_c = dial_c[k];
                    }
                    if (orig_c < 1e17 && orig_c > 1e-6 && pick_c < orig_c) {
                      const double p_sw = (orig_c - pick_c) / orig_c;
                      uint64_t z = (static_cast<uint64_t>(id) * 0x9E3779B97F4A7C15ULL) ^
                                   (static_cast<uint64_t>(draft_ctx.current_time_sec) * 0xBF58476D1CE4E5B9ULL);
                      z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
                      z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
                      z = z ^ (z >> 31);
                      const double u = static_cast<double>(z >> 11) * (1.0 / static_cast<double>(1ULL << 53));
                      if (u >= p_sw) {
                        picked = orig_next;
                      }
                    }
                  }
                  if (b3_enroute_no_aba && picked != orig_next && id < b3_last_left_next.size() &&
                      picked == b3_last_left_next[id] &&
                      (draft_ctx.current_time_sec - b3_last_left_t[id]) < 30.0) {
                    picked = orig_next;
                  }
                  b3_admitted_tick[picked].fetch_add(1u, std::memory_order_relaxed);
                  if (picked != orig_next) {
                    if (b3_epoch_live_cost) b3_divert_epoch[picked].fetch_add(1u, std::memory_order_relaxed);
                    local_cands.push_back(DetourCand{id, cur_e, picked, dest});
                  }
                } else if (b3_dial_tau > 0.0 && dial_n > 1) {
                  double c_min = 1e18;
                  for (uint8_t di = 0; di < dial_n; ++di) c_min = std::min(c_min, dial_c[di]);
                  const double beta_d = 1.0 / (b3_dial_tau * std::max(30.0, c_min));
                  double w_sum = 0.0;
                  double dw[9];
                  for (uint8_t di = 0; di < dial_n; ++di) {
                    if (dial_c[di] <= 1.12 * c_min) {
                      dw[di] = std::exp(-beta_d * (dial_c[di] - c_min));
                      w_sum += dw[di];
                    } else {
                      dw[di] = 0.0;
                    }
                  }
                  if (w_sum > 0.0) {
                    uint64_t z = (static_cast<uint64_t>(id) * 0x9E3779B97F4A7C15ULL) ^
                                 (static_cast<uint64_t>(cur_e) * 0xBF58476D1CE4E5B9ULL) ^
                                 (static_cast<uint64_t>(dest) * 0x94D049BB133111EBULL);
                    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
                    z = z ^ (z >> 31);
                    double u_pick = (static_cast<double>(z >> 11) * (1.0 / static_cast<double>(1ULL << 53))) * w_sum;
                    uint32_t picked = orig_next;
                    for (uint8_t di = 0; di < dial_n; ++di) {
                      if (dw[di] <= 0.0) continue;
                      if (u_pick <= dw[di]) { picked = dial_h[di]; break; }
                      u_pick -= dw[di];
                    }
                    if (picked != orig_next) {
                      local_cands.push_back(DetourCand{id, cur_e, picked, dest});
                    }
                  }
                } else {
                  static const double b3_enroute_gain_pct = []() {
                    const char* s = std::getenv("TRAFFIC_B3_ENROUTE_GAIN_PCT");
                    return s ? std::atof(s) : 0.0;
                  }();
                  const bool gain_ok = (b3_enroute_gain_pct <= 0.0) ||
                      (best_cost < orig_cost * (1.0 - b3_enroute_gain_pct / 100.0) && (orig_cost - best_cost) >= 10.0);
                  if (b3_enroute_no_aba && best_h != UINT32_MAX && id < b3_last_left_next.size() &&
                      best_h == b3_last_left_next[id] &&
                      (draft_ctx.current_time_sec - b3_last_left_t[id]) < 30.0) {
                    best_h = UINT32_MAX;
                  }
                  if (best_h != UINT32_MAX && gain_ok) {
                    if (b3_epoch_live_cost) b3_divert_epoch[best_h].fetch_add(1u, std::memory_order_relaxed);
                    local_cands.push_back(DetourCand{id, cur_e, best_h, dest});
                  } else if (!any_vpen && !b3_epoch_live_cost && (end - beg) <= 8) {
                    ac.no_detour = 1;
                  }
                }
              }
            }
            static std::vector<DetourCand> all_cands;
            all_cands.clear();
            for (auto& vc : thr_cands) {
              for (auto& c : vc) all_cands.push_back(c);
            }
            std::sort(all_cands.begin(), all_cands.end(), [](const DetourCand& a, const DetourCand& b) { return a.id < b.id; });
            static std::vector<std::vector<uint32_t>> cand_paths;
            if (cand_paths.size() < all_cands.size()) cand_paths.resize(all_cands.size());
            const int n_cands = static_cast<int>(all_cands.size());
            #pragma omp parallel if(n_cands >= 8)
            {
              const int tid = omp_get_thread_num();
              auto& ws_c = g_online_dual.cch_wss[static_cast<size_t>(tid) % g_online_dual.cch_wss.size()];
              static thread_local std::vector<uint64_t> stack_c;
              #pragma omp for schedule(dynamic, 4)
              for (int ci = 0; ci < n_cands; ++ci) {
                const auto& c = all_cands[static_cast<size_t>(ci)];
                const bool use_k_c = (g_online_dual.multi_cch_k > 1 &&
                    static_cast<int>(g_online_dual.cch_routers_k.size()) == g_online_dual.multi_cch_k - 1 &&
                    (c.id % static_cast<uint32_t>(g_online_dual.multi_cch_k)) > 0);
                auto& rtr_c = use_k_c
                    ? g_online_dual.cch_routers_k[(c.id % static_cast<uint32_t>(g_online_dual.multi_cch_k)) - 1]
                    : g_online_dual.cch_router;
                auto& p = cand_paths[static_cast<size_t>(ci)];
                p.clear();
                if (use_comp) {
                  stack_c.clear();
                  rtr_c.QueryCompressedPath(ws_c, c.best_h, c.dest, stack_c);
                  p.push_back(c.best_h);
                  while (!stack_c.empty()) {
                    uint32_t nxt = rtr_c.PopNextHop(stack_c);
                    if (nxt == UINT32_MAX) break;
                    p.push_back(nxt);
                    if (nxt == c.dest || p.size() >= TRAFFIC_MAX_ROUTE_PATH) break;
                  }
                } else {
                  rtr_c.QueryPath(ws_c, c.best_h, c.dest, p);
                }
              }
            }
            static thread_local std::vector<traffic::EdgeID> best_path;
            static thread_local std::vector<uint32_t> dummy_etas;
            for (int ci = 0; ci < n_cands; ++ci) {
              const auto& c = all_cands[static_cast<size_t>(ci)];
              const auto& p = cand_paths[static_cast<size_t>(ci)];
              if (!p.empty() && p.front() == c.best_h && p.back() == c.dest && 1 + p.size() <= TRAFFIC_MAX_ROUTE_PATH) {
                best_path.clear();
                best_path.push_back(c.cur_e);
                best_path.insert(best_path.end(), p.begin(), p.end());
                dummy_etas.assign(best_path.size(), 0u);
                if (b3_enroute_no_aba && c.id < b3_last_left_next.size()) {
                  const auto old_r = route_arena_.GetRoute(c.id);
                  const uint32_t old_p = draft_pool.route_progress_idx[c.id];
                  if (old_p + 1 < old_r.size()) {
                    b3_last_left_next[c.id] = old_r[old_p + 1];
                    b3_last_left_t[c.id] = draft_ctx.current_time_sec;
                  }
                }
                route_arena_.UpdateRoute(c.id, best_path, dummy_etas);
                static const int b3_epoch_live_hops = []() {
                  const char* s = std::getenv("TRAFFIC_B3_EPOCH_LIVE_HOPS");
                  return s ? std::max(1, std::atoi(s)) : 1;
                }();
                if (b3_epoch_live_cost && b3_epoch_live_hops > 1) {
                  const size_t hlim = std::min<size_t>(static_cast<size_t>(b3_epoch_live_hops) + 1, best_path.size());
                  for (size_t k = 2; k < hlim; ++k) {
                    const uint32_t pe = best_path[k];
                    if (pe < n_edges) b3_divert_epoch[pe].fetch_add(1u, std::memory_order_relaxed);
                  }
                }
                if (b3_enroute_virt_occ) {
                  const size_t lim = std::min<size_t>(4, best_path.size());
                  for (size_t k = 1; k < lim; ++k) {
                    const uint32_t pe = best_path[k];
                    if (pe < b3_virt_occ.size()) ++b3_virt_occ[pe];
                  }
                }
                draft_pool.route_progress_idx[c.id] = 0;
                last_detour_sec[c.id] = draft_ctx.current_time_sec;
                ++g_enroute_detour;
                g_b3_xray.OnEnroute(c.id, draft_ctx.current_time_sec, c.best_h);
                ++detoured_this_tick;
                if (virtual_res == 1 && c.best_h < g_online_dual.divert_cnt.size()) {
                  ++g_online_dual.divert_cnt[c.best_h];
                }
              }
            }
          } else {
          for (const uint32_t id : active_agents_) {
            if (detoured_this_tick >= 16 || checked_this_tick >= 64) break;
            if (id >= n_agents || in_cyc_map[id]) continue;
            static const bool queue_fork_reroute = []() {
              const char* qf = std::getenv("TRAFFIC_QUEUE_FORK_REROUTE");
              return qf && std::string(qf) == "1";
            }();
            const bool is_q_agent = (draft_pool.status[id] == data_provider::AgentStatus::ACTIVE_QUEUE);
            if ((!queue_fork_reroute || !is_q_agent) &&
                draft_ctx.current_time_sec - last_detour_sec[id] < 30.0) continue;
            const uint32_t cur_e = draft_pool.current_edge[id];
            if (cur_e >= n_edges) continue;
            const auto route = route_arena_.GetRoute(id);
            const uint32_t prog = draft_pool.route_progress_idx[id];
            if (prog + 1 >= route.size()) continue;
            const uint32_t orig_next = route[prog + 1];
            if (orig_next >= n_edges) continue;
            const uint32_t beg = draft_ctx.graph_view->row_ptr[cur_e];
            const uint32_t end = draft_ctx.graph_view->row_ptr[cur_e + 1];
            if (end - beg < 2) continue;
            double sum_w = 0.0;
            double sum_tf = 0.0;
            for (int hop = 1; hop <= proactive_hops && (prog + static_cast<uint32_t>(hop)) < route.size(); ++hop) {
              const uint32_t eh = route[prog + static_cast<uint32_t>(hop)];
              if (eh >= n_edges) break;
              sum_w += g_online_dual.weights[eh];
              sum_tf += std::max(0.1, static_cast<double>(draft_ctx.edge_attributes[eh].t_free_base));
            }
            static const bool b3_longq_shift = []() {
              const char* lq = std::getenv("TRAFFIC_B3_LONGQ_SHIFT");
              return lq && std::string(lq) == "1";
            }();
            const bool is_longq_head = b3_longq_shift && is_q_agent && (id % 100 != 0) &&
                (s1_geom.head[cur_e] == id) &&
                (draft_ctx.current_time_sec - draft_pool.edge_enter_time_sec[id] >
                 2.0 * std::max(0.1, static_cast<double>(draft_ctx.edge_attributes[cur_e].t_free_base)));
            static const double enr_detour_min_sec = []() {
              const char* s = std::getenv("TRAFFIC_ENROUTE_DETOUR_SEC");
              return (s && *s) ? std::max(0.0, std::atof(s)) : 0.0;
            }();
            if (!is_longq_head && sum_w <= (zero_thresh ? (sum_tf + enr_detour_min_sec) : 2.0 * sum_tf)) continue;
            ++checked_this_tick;
            const uint32_t dest = route.back();
            auto& ws = g_online_dual.cch_wss[omp_get_thread_num() % g_online_dual.cch_wss.size()];
            uint32_t d_orig = g_online_dual.cch_router.QueryDistance(ws, orig_next, dest);
            double best_cost = (d_orig < traffic::router::CchElimTreeRouter::kInfDist && !is_longq_head)
                                   ? (static_cast<double>(d_orig) * 0.01 + g_online_dual.weights[orig_next])
                                   : 1e18;
            static thread_local std::vector<traffic::EdgeID> best_path;
            best_path.clear();
            for (uint32_t k = beg; k < end; ++k) {
              const uint32_t h = draft_ctx.graph_view->col_ind[k];
              if (h >= n_edges || h == draft_ctx.cap_hold_edge_id || h == orig_next) continue;
              const uint32_t cap_h = (h < edge_gate_capacities_.size()) ? edge_gate_capacities_[h] : 1u;
              if (!s1_geom.CanEnter(draft_pool, h, draft_live[h], cap_h, UINT32_MAX)) continue;
              uint32_t d_cs = g_online_dual.cch_router.QueryDistance(ws, h, dest);
              if (d_cs < traffic::router::CchElimTreeRouter::kInfDist) {
                static const int virtual_res = []() {
                  const char* vr = std::getenv("TRAFFIC_VIRTUAL_RESERVATION");
                  return vr ? std::atoi(vr) : 0;
                }();
                double v_pen = 0.0;
                if (virtual_res > 0 && h < g_online_dual.divert_cnt.size() && h < g_online_dual.q_eff_vec.size() &&
                    g_online_dual.q_eff_vec[h] > 0.0) {
                  const double v_coeff = (virtual_res == 2) ? 1.0 : 2.0;
                  v_pen = v_coeff * static_cast<double>(g_online_dual.divert_cnt[h]) / g_online_dual.q_eff_vec[h];
                }
                double cost = static_cast<double>(d_cs) * 0.01 + g_online_dual.weights[h] + v_pen;
                if (cost < best_cost) {
                  static thread_local std::vector<uint32_t> p;
                  p.clear();
                  static const bool use_comp = (std::getenv("TRAFFIC_USE_CCH_COMPRESSED") != nullptr);
                  if (use_comp) {
                    static thread_local std::vector<uint64_t> stack;
                    stack.clear();
                    g_online_dual.cch_router.QueryCompressedPath(ws, h, dest, stack);
                    p.push_back(h);
                    while (!stack.empty()) {
                      uint32_t nxt = g_online_dual.cch_router.PopNextHop(stack);
                      if (nxt == UINT32_MAX) break;
                      p.push_back(nxt);
                      if (nxt == dest || p.size() >= TRAFFIC_MAX_ROUTE_PATH) break;
                    }
                  } else {
                    g_online_dual.cch_router.QueryPath(ws, h, dest, p);
                  }
                  if (!p.empty() && p.front() == h && p.back() == dest && 1 + p.size() <= TRAFFIC_MAX_ROUTE_PATH) {
                    best_cost = cost;
                    best_path.clear();
                    best_path.push_back(cur_e);
                    best_path.insert(best_path.end(), p.begin(), p.end());
                  }
                }
              }
            }
            if (!best_path.empty()) {
              static thread_local std::vector<uint32_t> dummy_etas;
              dummy_etas.assign(best_path.size(), 0u);
              route_arena_.UpdateRoute(id, best_path, dummy_etas);
              draft_pool.route_progress_idx[id] = 0;
              last_detour_sec[id] = draft_ctx.current_time_sec;
              ++g_enroute_detour;
              ++detoured_this_tick;
              static const int virtual_res = []() {
                const char* vr = std::getenv("TRAFFIC_VIRTUAL_RESERVATION");
                return vr ? std::atoi(vr) : 0;
              }();
              if (virtual_res == 1 && best_path.front() < g_online_dual.divert_cnt.size()) {
                ++g_online_dual.divert_cnt[best_path.front()];
              }
            }
          }
          }
        }
        for (const uint32_t id : draft_pool.spillback_wait_queue) {
          if (detoured_this_tick >= 16 || checked_this_tick >= 64) break;
          if (id >= n_agents || in_cyc_map[id]) continue;
          if (draft_pool.status[id] != data_provider::AgentStatus::ACTIVE_QUEUE) continue;
          if (id >= draft_pool.spillback_start_time_sec.size()) continue;
          const double wait_s = draft_ctx.current_time_sec - draft_pool.spillback_start_time_sec[id];
          if (wait_s < detour_wait_sec) continue;
          if (draft_ctx.current_time_sec - last_detour_sec[id] < 120.0) continue;
          ++checked_this_tick;
            const uint32_t cur_e = draft_pool.current_edge[id];
            if (cur_e >= n_edges) continue;
            const auto route = route_arena_.GetRoute(id);
            const uint32_t prog = draft_pool.route_progress_idx[id];
            if (prog + 1 >= route.size()) continue;
            const uint32_t orig_next = route[prog + 1];
            const uint32_t dest = route.back();
            const uint32_t beg = draft_ctx.graph_view->row_ptr[cur_e];
            const uint32_t end = draft_ctx.graph_view->row_ptr[cur_e + 1];
            double best_cost = 1e18;
            static thread_local std::vector<traffic::EdgeID> best_path;
            best_path.clear();
            for (uint32_t k = beg; k < end; ++k) {
              const uint32_t h = draft_ctx.graph_view->col_ind[k];
              if (h >= n_edges || h == orig_next || h == draft_ctx.cap_hold_edge_id) continue;
              const uint32_t cap_h = (h < edge_gate_capacities_.size()) ? edge_gate_capacities_[h] : 1U;
              if (draft_live[h] * 4 >= cap_h * 3) continue;
              if (!s1_geom.CanEnter(draft_pool, h, draft_live[h], cap_h, UINT32_MAX)) continue;
              if (g_online_dual.mode != 9 && g_online_dual.use_cch && g_online_dual.cch_built) {
                auto tq0 = std::chrono::steady_clock::now();
                auto& ws = g_online_dual.cch_wss[omp_get_thread_num() % g_online_dual.cch_wss.size()];
                uint32_t d_cs = g_online_dual.cch_router.QueryDistance(ws, h, dest);
                auto tq1 = std::chrono::steady_clock::now();
                g_online_dual.prof_query_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(tq1 - tq0).count();
                if (d_cs < traffic::router::CchElimTreeRouter::kInfDist) {
                  double cost = static_cast<double>(d_cs) * 0.01 +
                      ((h < g_online_dual.weights.size()) ? g_online_dual.weights[h] : 0.0);
                  if (cost < best_cost) {
                    static thread_local std::vector<uint32_t> p;
                    p.clear();
                    auto tp0 = std::chrono::steady_clock::now();
                    static const bool use_comp = (std::getenv("TRAFFIC_USE_CCH_COMPRESSED") != nullptr);
                    if (use_comp) {
                      std::vector<uint64_t> stack;
                      g_online_dual.cch_router.QueryCompressedPath(ws, h, dest, stack);
                      p.push_back(h);
                      while (!stack.empty()) {
                        uint32_t nxt = g_online_dual.cch_router.PopNextHop(stack);
                        if (nxt == UINT32_MAX) break;
                        p.push_back(nxt);
                        if (nxt == dest || p.size() >= TRAFFIC_MAX_ROUTE_PATH) break;
                      }
                    } else {
                      g_online_dual.cch_router.QueryPath(ws, h, dest, p);
                    }
                    auto tp1 = std::chrono::steady_clock::now();
                    g_online_dual.prof_query_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(tp1 - tp0).count();
                    if (!p.empty() && p.front() == h && p.back() == dest && 1 + p.size() <= TRAFFIC_MAX_ROUTE_PATH) {
                      best_cost = cost;
                      best_path = std::move(p);
                    }
                  }
                }
                continue;
              }
              if (g_online_dual.mode > 0) {
                auto p = OnlineDualDijkstra(h, dest, draft_ctx.graph_view, n_edges,
                                            draft_ctx.cap_hold_edge_id, g_online_dual.weights);
                if (p.empty() || p.front() != h || p.back() != dest) continue;
                if (1 + p.size() > TRAFFIC_MAX_ROUTE_PATH) continue;
                double cost = 0.0;
                for (auto pe : p) cost += g_online_dual.weights[pe];
                if (cost < best_cost) {
                  best_cost = cost;
                  best_path = std::move(p);
                }
                continue;
              }
              auto res_exp = or_ptr
                                 ? std::expected<traffic::RoutingResult, std::string>(
                                       or_ptr->Route(h, dest, draft_ctx.current_time_sec))
                                 : router_manager_.Route(h, dest, draft_ctx.current_time_sec);
              if (!res_exp.has_value()) continue;
              auto res = std::move(*res_exp);
              if (res.total_weight >= traffic::INF_WEIGHT || res.path.empty() || res.path.front() != h || res.path.back() != dest) continue;
              if (1 + res.path.size() > TRAFFIC_MAX_ROUTE_PATH) continue;
              bool valid_csr = true;
              for (size_t pi = 0; pi < res.path.size(); ++pi) {
                const uint32_t pe = res.path[pi];
                if (pe >= n_edges || pe == draft_ctx.cap_hold_edge_id) { valid_csr = false; break; }
                if (pi + 1 < res.path.size() && !has_csr_edge(pe, res.path[pi + 1])) { valid_csr = false; break; }
              }
              if (valid_csr && static_cast<double>(res.total_weight) < best_cost) {
                best_cost = static_cast<double>(res.total_weight);
                best_path = std::move(res.path);
              }
            }
            if (!best_path.empty()) {
              static const double min_gain_pct = []() {
                const char* env = std::getenv("TRAFFIC_ENROUTE_MIN_GAIN_PCT");
                return env ? std::strtod(env, nullptr) : 0.0;
              }();
              bool accept_detour = true;
              if (min_gain_pct > 0.0) {
                double cur_remaining_cost = 0.0;
                const bool use_dual_w = (g_online_dual.mode > 0 && g_online_dual.weights.size() >= n_edges);
                for (uint32_t ri = prog + 1; ri < route.size(); ++ri) {
                  const uint32_t re = route[ri];
                  if (use_dual_w && re < n_edges) {
                    cur_remaining_cost += g_online_dual.weights[re];
                  } else if (re < n_edges && draft_ctx.edge_attributes != nullptr) {
                    cur_remaining_cost += static_cast<double>(draft_ctx.edge_attributes[re].t_free_base);
                  }
                }
                if (best_cost > (1.0 - min_gain_pct) * cur_remaining_cost) {
                  accept_detour = false;
                }
              }
              if (accept_detour) {
                std::vector<traffic::EdgeID> new_route;
                new_route.reserve(1 + best_path.size());
                new_route.push_back(cur_e);
                new_route.insert(new_route.end(), best_path.begin(), best_path.end());
                std::vector<uint32_t> dummy_etas(new_route.size(), 0);
                route_arena_.UpdateRoute(id, new_route, dummy_etas);
                draft_pool.route_progress_idx[id] = 0;
                last_detour_sec[id] = draft_ctx.current_time_sec;
                ++g_enroute_detour;
                ++detoured_this_tick;
              static const int virtual_res = []() {
                const char* vr = std::getenv("TRAFFIC_VIRTUAL_RESERVATION");
                return vr ? std::atoi(vr) : 0;
              }();
              if (virtual_res == 1 && best_path.front() < g_online_dual.divert_cnt.size()) {
                ++g_online_dual.divert_cnt[best_path.front()];
              }
                s1_modified = true;
              } else {
                last_detour_sec[id] = draft_ctx.current_time_sec - 45.0;
              }
            } else {
              last_detour_sec[id] = draft_ctx.current_time_sec - 45.0;
            }
          }
        for (const uint32_t cid : cycle_agents) {
          if (cid < n_agents) in_cyc_map[cid] = 0;
        }
        fast_enroute_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_en0).count();
      }
    }
    if (!strict_cap_no_release_for_test_ && strict_cap_force_release_agent_for_test_ != UINT32_MAX) {
      if (!draft_cycle_detected || draft_hold_occ >= draft_ctx.cap_hold_capacity ||
          std::find(draft_s1_v_candidates.begin(), draft_s1_v_candidates.end(),
                    strict_cap_force_release_agent_for_test_) == draft_s1_v_candidates.end()) {
        throw std::logic_error("strict_v2: forced release agent not in V(S1)");
      }
    }
    if (draft_cycle_detected && !strict_cap_no_release_for_test_ &&
        draft_hold_occ < draft_ctx.cap_hold_capacity) {
      bool released = false;
      const uint32_t chosen_id = (strict_cap_force_release_agent_for_test_ != UINT32_MAX)
                                     ? strict_cap_force_release_agent_for_test_
                                     : (draft_s1_v_candidates.empty() ? UINT32_MAX : draft_s1_v_candidates.front());
      if (chosen_id != UINT32_MAX) {
        const uint32_t head_id = chosen_id;
        const uint32_t e = draft_pool.current_edge[head_id];
        if (!moved[head_id] && e < n_edges && hold_edge < n_edges && e != hold_edge &&
            draft_hold_occ < hold_cap && draft_live[hold_edge] < hold_cap &&
            s1_geom.CanEnter(draft_pool, hold_edge, draft_live[hold_edge], hold_cap, head_id) &&
            draft_pool.status[head_id] == data_provider::AgentStatus::ACTIVE_QUEUE) {
          if (draft_ctx.live_volumes[e] > 0) draft_ctx.live_volumes[e] -= 1;
          if (draft_pool.in_queue[head_id] != 0) {
            draft_pool.in_queue[head_id] = 0;
            if (draft_ctx.queue_volumes && draft_ctx.queue_volumes[e] > 0) {
              draft_ctx.queue_volumes[e] -= 1;
            }
          }
          (void)draft_pool.RemoveSpillbackWait(head_id);
          draft_pool.status[head_id] = data_provider::AgentStatus::CAP_HOLD;
          if (draft_ctx.cap_hold_edge_id < n_edges) {
            draft_pool.current_edge[head_id] = draft_ctx.cap_hold_edge_id;
            draft_pool.pos_meters[head_id] = 0.0f;
            const float hlen = (draft_ctx.edge_lengths_m && draft_ctx.edge_lengths_m[draft_ctx.cap_hold_edge_id] > 0.0f)
                                   ? draft_ctx.edge_lengths_m[draft_ctx.cap_hold_edge_id]
                                   : 10.0f;
            draft_pool.inv_edge_length_m[head_id] = 1.0f / hlen;
            if (head_id < draft_pool.cap_hold_edge.size()) draft_pool.cap_hold_edge[head_id] = draft_ctx.cap_hold_edge_id;
            if (head_id < draft_pool.cap_hold_source_edge.size()) draft_pool.cap_hold_source_edge[head_id] = e;
            if (head_id < draft_pool.cap_hold_entry_time_sec.size()) draft_pool.cap_hold_entry_time_sec[head_id] = draft_ctx.current_time_sec;
            if (head_id < draft_pool.cap_hold_route_inserted.size()) draft_pool.cap_hold_route_inserted[head_id] = 0;
            draft_ctx.live_volumes[draft_ctx.cap_hold_edge_id] += 1;
          }
          draft_pool.cap_hold_queue.push_back(head_id);
          draft_hold_occ += 1;
          moved[head_id] = 1;
          released = true;
          s1_modified = true;
        }
      }
      if (released) {
        const auto& s2_snap = StrictCapDetector::ValidateCapSnapshot(
            draft_pool, route_arena_, draft_live, draft_ctx.edge_attributes, draft_ctx.graph_view,
            draft_ctx.cap_hold_edge_id, draft_hold_occ, draft_pool.cap_hold_queue,
            draft_ctx.cap_hold_capacity, draft_ctx.queue_volumes,
            draft_ctx.edge_lengths_m, draft_ctx.single_fifo_ignore_lanes,
            edge_gate_capacities_, active_agents_);
        if (!s2_snap.valid) {
          throw std::logic_error("strict_v2: invalid S2 CAP snapshot before retry");
        }
        const uint32_t retry_commits = run_p1_round(true);
        if (strict_cap_fail_after_retry_for_test_) {
          if (retry_commits == 0) {
            throw std::logic_error("strict_v2: expected retry_commits > 0 before injected failure");
          }
          throw std::logic_error("strict_v2: injected late failure after release+retry commits=" +
                                 std::to_string(retry_commits));
        }
      }
    }
    tv_fin_val0 = std::chrono::steady_clock::now();
    static const bool fast_validate_fin = []() {
      const char* env = std::getenv("TRAFFIC_FAST_VALIDATE");
      return env && std::string(env) == "1";
    }();
    if (s1_modified && (!fast_validate_fin || draft_hold_occ > 0 || (static_cast<uint64_t>(current_sim_time_) % 60 == 0))) {
      const auto& final_snap = StrictCapDetector::ValidateCapSnapshot(
          draft_pool, route_arena_, draft_live, draft_ctx.edge_attributes, draft_ctx.graph_view,
          draft_ctx.cap_hold_edge_id, draft_hold_occ, draft_pool.cap_hold_queue,
          draft_ctx.cap_hold_capacity, draft_ctx.queue_volumes,
          draft_ctx.edge_lengths_m, draft_ctx.single_fifo_ignore_lanes,
          edge_gate_capacities_, active_agents_, false);
      if (!final_snap.valid) {
        throw std::logic_error("strict_v2: invalid final CAP snapshot before PublishRound");
      }
    }
  }
  const auto tv_fin = std::chrono::steady_clock::now();
  if (prof_v2) {
    static double pv2_s1v = 0.0, pv2_fv = 0.0;
    pv2_p1 += std::chrono::duration<double, std::milli>(tv_p1 - tv_start).count();
    pv2_fin += std::chrono::duration<double, std::milli>(tv_fin - tv_p1).count();
    pv2_s1v += std::chrono::duration<double, std::milli>(tv_s1_val - tv_p1).count();
    pv2_fv += std::chrono::duration<double, std::milli>(tv_fin - tv_fin_val0).count();
    if (++pv2_n % 50 == 0) {
      std::fprintf(stderr, "[PROF_V2] n=%llu p1=%.2fms s1_and_final=%.2fms (s1_val=%.2fms fin_val=%.2fms)\n",
                   (unsigned long long)pv2_n, pv2_p1 / 50.0, pv2_fin / 50.0, pv2_s1v / 50.0, pv2_fv / 50.0);
      pv2_p1 = pv2_fin = pv2_s1v = pv2_fv = 0.0;
    }
  }

  // Единственная небросающая точка публикации (PublishRound)
  [&]() noexcept {
    agent_pool_.status.swap(draft_pool.status);
    agent_pool_.current_edge.swap(draft_pool.current_edge);
    agent_pool_.pos_meters.swap(draft_pool.pos_meters);
    agent_pool_.velocity_mps.swap(draft_pool.velocity_mps);
    agent_pool_.route_progress_idx.swap(draft_pool.route_progress_idx);
    agent_pool_.edge_enter_time_sec.swap(draft_pool.edge_enter_time_sec);
    agent_pool_.inv_edge_length_m.swap(draft_pool.inv_edge_length_m);
    agent_pool_.in_queue.swap(draft_pool.in_queue);
    agent_pool_.is_waiting_route.swap(draft_pool.is_waiting_route);
    agent_pool_.next_waypoint_idx.swap(draft_pool.next_waypoint_idx);
    agent_pool_.spillback_start_time_sec.swap(draft_pool.spillback_start_time_sec);
    agent_pool_.transition_queue.swap(draft_pool.transition_queue);
    agent_pool_.spillback_wait_queue.swap(draft_pool.spillback_wait_queue);
    agent_pool_.spillback_wait_position.swap(draft_pool.spillback_wait_position);
    agent_pool_.cap_hold_queue.swap(draft_pool.cap_hold_queue);
    agent_pool_.cap_hold_edge.swap(draft_pool.cap_hold_edge);
    agent_pool_.cap_hold_source_edge.swap(draft_pool.cap_hold_source_edge);
    agent_pool_.cap_hold_entry_time_sec.swap(draft_pool.cap_hold_entry_time_sec);
    agent_pool_.cap_hold_route_inserted.swap(draft_pool.cap_hold_route_inserted);

    admission_queue_.swap(draft_admission);
    // waiting_admission_ and trip_spawn_sim_time_ updated in-place
    total_spawns_ += draft_spawn_delta;
    strict_cap_hold_occupancy_ = draft_hold_occ;
    ctx.strict_cap_cycle_detected = draft_cycle_detected;
    if (ctx.completed_agents_out != nullptr) {
      ctx.completed_agents_out->swap(draft_completed);
    }
    last_s1_forward_.swap(draft_s1_forward);
    last_s1_reverse_.swap(draft_s1_reverse);
    last_s1_v_candidates_.swap(draft_s1_v_candidates);
    last_s1_in_cycle_.swap(draft_s1_in_cycle);
    last_s1_no_release_ = draft_s1_no_release;
    last_finish_events_.swap(draft_finish_events);
  }();
  ++g_online_dual.prof_ticks;
  auto t_step1 = std::chrono::steady_clock::now();
  auto t_ie0 = std::chrono::steady_clock::now();
  static const double snap_horizon = []() {
    const char* s = std::getenv("TRAFFIC_B3_SNAP_HORIZON_SEC");
    return s ? std::atof(s) : 0.0;
  }();
  static const double snap_bin = []() {
    const char* s = std::getenv("TRAFFIC_B3_SNAP_BIN_SEC");
    const double v = s ? std::atof(s) : 15.0;
    return (v > 0.1) ? v : 15.0;
  }();
  if (snap_horizon > 0.0 && n_edges > 0) {
    const int num_bins = std::min(16, std::max(1, static_cast<int>(std::ceil(snap_horizon / snap_bin))));
    static std::vector<uint16_t> pred_bins;
    pred_bins.assign(static_cast<size_t>(n_edges) * static_cast<size_t>(num_bins), 0u);
    for (const uint32_t aid : active_agents_) {
      if (aid >= n_agents) continue;
      const auto route = route_arena_.GetRoute(aid);
      const uint32_t prog = draft_pool.route_progress_idx[aid];
      if (prog + 1 >= route.size()) continue;
      double t_cum = 0.0;
      for (uint32_t idx = prog + 1; idx < route.size() && t_cum < snap_horizon; ++idx) {
        const uint32_t e = route[idx];
        if (e >= n_edges) break;
        const double tf = std::max(0.5, static_cast<double>(draft_ctx.edge_attributes[e].t_free_base));
        const int b0 = std::min(num_bins - 1, std::max(0, static_cast<int>(t_cum / snap_bin)));
        const int b1 = std::min(num_bins - 1, std::max(b0, static_cast<int>((t_cum + tf) / snap_bin)));
        for (int b = b0; b <= b1; ++b) {
          uint16_t& cell = pred_bins[static_cast<size_t>(e) * static_cast<size_t>(num_bins) + static_cast<size_t>(b)];
          if (cell < 65000u) ++cell;
        }
        t_cum += tf;
      }
    }
    g_online_dual.snap_pred_peak.assign(n_edges, 0u);
    for (uint32_t e = 0; e < n_edges; ++e) {
      uint16_t mx = 0;
      const size_t base = static_cast<size_t>(e) * static_cast<size_t>(num_bins);
      for (int b = 0; b < num_bins; ++b) {
        if (pred_bins[base + static_cast<size_t>(b)] > mx) mx = pred_bins[base + static_cast<size_t>(b)];
      }
      g_online_dual.snap_pred_peak[e] = mx;
    }
  }
  g_online_dual.InitFromEnv(n_edges, draft_ctx, draft_live, edge_gate_capacities_);
  auto t_ie1 = std::chrono::steady_clock::now();
  fast_init_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(t_ie1 - t_ie0).count();
  g_online_dual.RecordWardropTick(n_edges, live_edge_volumes_, agent_pool_, route_arena_, current_sim_time_);
  fast_wardrop_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_ie1).count();
  static const bool head_wait_floor = []() {
    const char* hw = std::getenv("TRAFFIC_HEAD_WAIT_FLOOR");
    return hw && std::string(hw) == "1";
  }();
  if (head_wait_floor) {
    static std::vector<double> ag_q_enter_t;
    if (ag_q_enter_t.size() < n_agents) ag_q_enter_t.assign(n_agents, -1.0);
    if (g_online_dual.max_q_age_vec.size() != n_edges) g_online_dual.max_q_age_vec.assign(n_edges, 0.0);
    else std::fill(g_online_dual.max_q_age_vec.begin(), g_online_dual.max_q_age_vec.end(), 0.0);
    for (const uint32_t id : active_agents_) {
      if (id >= n_agents) continue;
      if (agent_pool_.status[id] == data_provider::AgentStatus::ACTIVE_QUEUE) {
        if (ag_q_enter_t[id] < 0.0) ag_q_enter_t[id] = current_sim_time_;
        const uint32_t ce = agent_pool_.current_edge[id];
        if (ce < n_edges) {
          const double age = std::max(0.0, current_sim_time_ - ag_q_enter_t[id]);
          if (age > g_online_dual.max_q_age_vec[ce]) g_online_dual.max_q_age_vec[ce] = age;
        }
      } else {
        ag_q_enter_t[id] = -1.0;
      }
    }
  }
  g_online_dual.prof_step_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(t_step1 - t_step0).count();
  if (g_online_dual.prof_ticks % 900 == 0) {
    double tot_ms = g_online_dual.prof_step_ns * 1e-6;
    double cust_ms = g_online_dual.prof_cust_ns * 1e-6;
    double pibt_ms = fast_pibt_ns * 1e-6;
    double enr_ms = fast_enroute_ns * 1e-6;
    double init_ms = fast_init_ns * 1e-6;
    double ward_ms = fast_wardrop_ns * 1e-6;
    std::cout << "[FAST_PROF] ticks=" << g_online_dual.prof_ticks
              << " v2_tot_ms=" << tot_ms
              << " enroute_ms=" << enr_ms
              << " pibt_ms=" << pibt_ms
              << " init_env_ms=" << init_ms
              << " cch_cust_ms=" << cust_ms
              << " wardrop_ms=" << ward_ms << "\n" << std::flush;
  }
  if (g_online_dual.use_cch && (g_online_dual.prof_ticks % 10000 == 0)) {
    double tot_ms = g_online_dual.prof_step_ns * 1e-6;
    double cust_ms = g_online_dual.prof_cust_ns * 1e-6;
    double qry_ms = g_online_dual.prof_query_ns * 1e-6;
    double pibt_ms = std::max(0.0, tot_ms - cust_ms - qry_ms);
    std::cout << "[CCH_PROF] ticks=" << g_online_dual.prof_ticks
              << " total_ms=" << tot_ms
              << " cch_cust_ms=" << cust_ms
              << " cch_query_ms=" << qry_ms
              << " pibt_v5_ms=" << pibt_ms << "\n" << std::flush;
  }
}

void TrafficEngine::GuidedPibtYieldOnS1(
    data_provider::PhysicsContext &ctx,
    data_provider::AgentPool &pool,
    const StrictCapDetector::Snapshot &snap,
    const std::vector<std::vector<std::size_t>> &s1_forward,
    const std::vector<uint8_t> &in_cycle) {
  (void)s1_forward;
  const uint32_t n_edges = ctx.edge_count;
  if (ctx.graph_view == nullptr || ctx.graph_view->row_ptr == nullptr ||
      ctx.graph_view->col_ind == nullptr || n_edges == 0) {
    return;
  }

  // Переиспользуемые stamp-буферы для 160k рёбер (без O(V) аллокаций на каждый вызов).
  static thread_local std::vector<uint32_t> target_stamp;
  static thread_local std::vector<uint32_t> target_idx;
  static thread_local std::vector<uint32_t> vis_stamp;
  static thread_local std::vector<uint32_t> parent_edge;
  static thread_local std::vector<float> dist_arr;
  static thread_local uint32_t cur_stamp = 1;
  if (target_stamp.size() < n_edges) {
    target_stamp.assign(n_edges, 0);
    target_idx.assign(n_edges, 0);
    vis_stamp.assign(n_edges, 0);
    parent_edge.assign(n_edges, UINT32_MAX);
    dist_arr.assign(n_edges, 0.0f);
  }

  static const bool b3_pibt_block_yield = []() {
    const char* p = std::getenv("TRAFFIC_B3_PIBT_BLOCK_YIELD");
    return p && std::string(p) == "1";
  }();
  // Параллельный предрасчёт 1-hop Dijkstra для всех eligible агентов в spillback_wait_queue (100% бит-в-бит).
  const int n_q = static_cast<int>(pool.spillback_wait_queue.size());
  struct Pibt1HopRes {
    uint8_t status = 0; // 0=skip/unhandled, 1=dijkstra_ok, 2=need_seq_1hop, 3=no_free_exit
    std::vector<traffic::EdgeID> new_route;
  };
  struct PibtFailCache {
    uint32_t cur_e = UINT32_MAX;
    uint32_t orig_next = UINT32_MAX;
    uint32_t dest = UINT32_MAX;
    uint64_t free_mask = 0;
    double last_fail_sec = -1e9;
  };
  static std::vector<PibtFailCache> pibt_fail_cache;
  if (pibt_fail_cache.size() < pool.Size()) pibt_fail_cache.resize(pool.Size());
  static std::vector<Pibt1HopRes> pibt_res;
  if (static_cast<int>(pibt_res.size()) < n_q) pibt_res.resize(static_cast<size_t>(n_q));
  #pragma omp parallel if(n_q >= 8)
  {
    static thread_local std::vector<uint32_t> t_target_stamp;
    static thread_local std::vector<uint32_t> t_target_idx;
    static thread_local std::vector<uint32_t> t_vis_stamp;
    static thread_local std::vector<uint32_t> t_parent_edge;
    static thread_local std::vector<float> t_dist_arr;
    static thread_local uint32_t t_cur_stamp = 1;
    static thread_local std::vector<std::pair<float, uint32_t>> t_pq;
    static thread_local std::vector<traffic::EdgeID> t_detour;
    if (t_target_stamp.size() < n_edges) {
      t_target_stamp.assign(n_edges, 0);
      t_target_idx.assign(n_edges, 0);
      t_vis_stamp.assign(n_edges, 0);
      t_parent_edge.assign(n_edges, UINT32_MAX);
      t_dist_arr.assign(n_edges, 0.0f);
    }
    const auto pq_cmp = [](const std::pair<float, uint32_t>& a, const std::pair<float, uint32_t>& b) {
      return a.first > b.first;
    };
    #pragma omp for schedule(dynamic, 4)
    for (int qi = 0; qi < n_q; ++qi) {
      auto& res = pibt_res[static_cast<size_t>(qi)];
      res.status = 0;
      res.new_route.clear();
      const uint32_t id = pool.spillback_wait_queue[static_cast<size_t>(qi)];
      const bool in_cyc = (id < in_cycle.size() && in_cycle[id]);
      if (!in_cyc && (!b3_pibt_block_yield || (id % 100u == 0u))) continue;
      const uint32_t cur_e = pool.current_edge[id];
      if (cur_e >= n_edges) continue;
      const auto route = route_arena_.GetRoute(id);
      const uint32_t prog = pool.route_progress_idx[id];
      if (prog + 1 >= route.size()) continue;
      const uint32_t orig_next = route[prog + 1];
      if (!in_cyc) {
        const uint32_t cap_next = (orig_next < edge_gate_capacities_.size()) ? edge_gate_capacities_[orig_next] : 1u;
        if (orig_next >= n_edges || ctx.live_volumes == nullptr || ctx.live_volumes[orig_next] < cap_next) continue;
      }
      const uint32_t beg = ctx.graph_view->row_ptr[cur_e];
      const uint32_t end = ctx.graph_view->row_ptr[cur_e + 1];
      uint64_t free_mask = 0;
      for (uint32_t k = beg; k < end && (k - beg) < 64u; ++k) {
        const uint32_t v = ctx.graph_view->col_ind[k];
        if (v >= n_edges || v == orig_next || v == ctx.cap_hold_edge_id) continue;
        const uint32_t cap_v = (v < edge_gate_capacities_.size()) ? edge_gate_capacities_[v] : 1U;
        if (ctx.live_volumes[v] < cap_v && snap.geometry.CanEnter(pool, v, ctx.live_volumes[v], cap_v, UINT32_MAX)) {
          free_mask |= (1ULL << (k - beg));
        }
      }
      auto& fc = pibt_fail_cache[id];
      if (fc.cur_e == cur_e && fc.orig_next == orig_next && fc.dest == route.back() &&
          fc.free_mask == free_mask && (ctx.current_time_sec - fc.last_fail_sec) < 30.0) {
        continue;
      }
      bool had_free = false;
      bool done = false;
      for (uint32_t k = beg; k < end; ++k) {
        const uint32_t v = ctx.graph_view->col_ind[k];
        if (v >= n_edges || v == orig_next || v == ctx.cap_hold_edge_id) continue;
        const uint32_t cap_v = (v < edge_gate_capacities_.size()) ? edge_gate_capacities_[v] : 1U;
        if (ctx.live_volumes[v] < cap_v && snap.geometry.CanEnter(pool, v, ctx.live_volumes[v], cap_v, UINT32_MAX)) {
          had_free = true;
          ++t_cur_stamp;
          if (t_cur_stamp == 0) {
            std::fill(t_target_stamp.begin(), t_target_stamp.end(), 0);
            std::fill(t_vis_stamp.begin(), t_vis_stamp.end(), 0);
            t_cur_stamp = 1;
          }
          const uint32_t t_stamp = t_cur_stamp;
          for (uint32_t idx = prog + 1; idx < route.size(); ++idx) {
            const uint32_t re = route[idx];
            if (re < n_edges && t_target_stamp[re] != t_stamp) {
              t_target_stamp[re] = t_stamp;
              t_target_idx[re] = idx;
            }
          }
          t_pq.clear();
          t_vis_stamp[v] = t_stamp;
          t_parent_edge[v] = UINT32_MAX;
          t_dist_arr[v] = 0.0f;
          t_pq.push_back({0.0f, v});
          std::push_heap(t_pq.begin(), t_pq.end(), pq_cmp);
          uint32_t hit_edge = UINT32_MAX;
          uint32_t expansions = 0;
          while (!t_pq.empty() && expansions < 4096) {
            std::pop_heap(t_pq.begin(), t_pq.end(), pq_cmp);
            const auto [d, u] = t_pq.back();
            t_pq.pop_back();
            if (d > t_dist_arr[u]) continue;
            if (t_target_stamp[u] == t_stamp) { hit_edge = u; break; }
            ++expansions;
            const uint32_t ubeg = ctx.graph_view->row_ptr[u];
            const uint32_t uend = ctx.graph_view->row_ptr[u + 1];
            for (uint32_t kk = ubeg; kk < uend; ++kk) {
              const uint32_t vv = ctx.graph_view->col_ind[kk];
              if (vv >= n_edges || vv == ctx.cap_hold_edge_id) continue;
              const float len = ctx.edge_lengths_m ? ctx.edge_lengths_m[vv] : 10.0f;
              const float cap_vv = static_cast<float>((vv < edge_gate_capacities_.size()) ? std::max(1U, edge_gate_capacities_[vv]) : 1U);
              const float rho = static_cast<float>(ctx.live_volumes[vv]) / cap_vv;
              const float nd = d + len * (1.0f + 4.0f * rho * rho);
              if (t_vis_stamp[vv] != t_stamp || nd < t_dist_arr[vv]) {
                t_vis_stamp[vv] = t_stamp;
                t_dist_arr[vv] = nd;
                t_parent_edge[vv] = u;
                t_pq.push_back({nd, vv});
                std::push_heap(t_pq.begin(), t_pq.end(), pq_cmp);
              }
            }
          }
          if (hit_edge == UINT32_MAX) {
            if (g_online_dual.cch_built && !g_online_dual.cch_wss.empty()) {
              const int tid_p = omp_get_thread_num();
              auto& ws_p = g_online_dual.cch_wss[static_cast<size_t>(tid_p) % g_online_dual.cch_wss.size()];
              t_detour.clear();
              if (g_online_dual.cch_router.QueryPath(ws_p, v, route.back(), t_detour) < traffic::router::CchElimTreeRouter::kInfDist &&
                  !t_detour.empty() && t_detour.front() == v && t_detour.back() == route.back() &&
                  1 + t_detour.size() <= TRAFFIC_MAX_ROUTE_PATH) {
                bool valid_cch = true;
                for (size_t pi = 0; pi < t_detour.size(); ++pi) {
                  const uint32_t pe = t_detour[pi];
                  if (pe >= n_edges || pe == ctx.cap_hold_edge_id) { valid_cch = false; break; }
                }
                if (valid_cch) {
                  res.new_route.reserve(1 + t_detour.size());
                  res.new_route.push_back(route[prog]);
                  res.new_route.insert(res.new_route.end(), t_detour.begin(), t_detour.end());
                  res.status = 1;
                  done = true;
                  break;
                }
              }
            }
            continue;
          }
          t_detour.clear();
          for (uint32_t cur = hit_edge; cur != UINT32_MAX; cur = t_parent_edge[cur]) t_detour.push_back(cur);
          std::reverse(t_detour.begin(), t_detour.end());
          const uint32_t hit_ridx = t_target_idx[hit_edge];
          const std::size_t new_len = 1 + t_detour.size() + (route.size() - hit_ridx - 1);
          if (new_len > TRAFFIC_MAX_ROUTE_PATH) {
            res.status = 2;
            done = true;
            break;
          }
          res.new_route.reserve(new_len);
          res.new_route.push_back(route[prog]);
          for (const auto e : t_detour) res.new_route.push_back(e);
          for (uint32_t i = hit_ridx + 1; i < route.size(); ++i) res.new_route.push_back(route[i]);
          res.status = 1;
          done = true;
          break;
        }
      }
      if (!done) res.status = had_free ? 2 : 3;
    }
  }
  static thread_local std::vector<uint32_t> pibt_dummy_etas;
  for (int qi = 0; qi < n_q; ++qi) {
    const uint32_t id = pool.spillback_wait_queue[static_cast<size_t>(qi)];
    const auto& pres = pibt_res[static_cast<size_t>(qi)];
    if (pres.status == 1) {
      pibt_dummy_etas.assign(pres.new_route.size(), 0u);
      route_arena_.UpdateRoute(id, pres.new_route, pibt_dummy_etas);
      pool.route_progress_idx[id] = 0;
      ++g_yield_success;
      continue;
    }
    if (pres.status == 0) continue;
    const bool in_cyc = (id < in_cycle.size() && in_cycle[id]);
    if (!in_cyc && (!b3_pibt_block_yield || (id % 100u == 0u))) continue;
    const uint32_t cur_e = pool.current_edge[id];
    if (cur_e >= n_edges) continue;
    const auto route = route_arena_.GetRoute(id);
    const uint32_t prog = pool.route_progress_idx[id];
    if (prog + 1 >= route.size()) continue;
    const uint32_t orig_next = route[prog + 1];
    if (!in_cyc) {
      const uint32_t cap_next = (orig_next < edge_gate_capacities_.size()) ? edge_gate_capacities_[orig_next] : 1u;
      if (orig_next >= n_edges || ctx.live_volumes == nullptr || ctx.live_volumes[orig_next] < cap_next) continue;
    }

    // Ищем свободного соседа h для cur_e (свободное место и не cap_hold_edge_id).
    const uint32_t beg = ctx.graph_view->row_ptr[cur_e];
    const uint32_t end = ctx.graph_view->row_ptr[cur_e + 1];
    auto oracle_fallback_via = [&](uint32_t target_id, uint32_t via_edge,
                                   const auto& t_route, uint32_t t_prog) -> bool {
      static thread_local std::vector<traffic::EdgeID> fb_path;
      fb_path.clear();
      if (g_online_dual.cch_built && !g_online_dual.cch_wss.empty()) {
        if (g_online_dual.cch_router.QueryPath(g_online_dual.cch_wss[0], via_edge, t_route.back(), fb_path) >= traffic::router::CchElimTreeRouter::kInfDist ||
            fb_path.empty() || fb_path.front() != via_edge || fb_path.back() != t_route.back()) {
          return false;
        }
      } else {
        auto* or_ptr = router_manager_.GetOracleRouter();
        if (!or_ptr) return false;
        auto res = or_ptr->Route(via_edge, t_route.back(), ctx.current_time_sec);
        if (res.total_weight >= traffic::INF_WEIGHT || res.path.empty() ||
            res.path.front() != via_edge || res.path.back() != t_route.back()) {
          return false;
        }
        fb_path = std::move(res.path);
      }
      if (1 + fb_path.size() > TRAFFIC_MAX_ROUTE_PATH) return false;
      for (size_t pi = 0; pi < fb_path.size(); ++pi) {
        const uint32_t pe = fb_path[pi];
        if (pe >= n_edges || pe == ctx.cap_hold_edge_id) return false;
        if (pi + 1 < fb_path.size()) {
          bool ok = false;
          const uint32_t pb = ctx.graph_view->row_ptr[pe], pe_end = ctx.graph_view->row_ptr[pe + 1];
          for (uint32_t pk = pb; pk < pe_end; ++pk) {
            if (ctx.graph_view->col_ind[pk] == fb_path[pi + 1]) { ok = true; break; }
          }
          if (!ok) return false;
        }
      }
      static thread_local std::vector<traffic::EdgeID> new_route;
      new_route.clear();
      new_route.reserve(1 + fb_path.size());
      new_route.push_back(t_route[t_prog]);
      new_route.insert(new_route.end(), fb_path.begin(), fb_path.end());
      pibt_dummy_etas.assign(new_route.size(), 0u);
      route_arena_.UpdateRoute(target_id, new_route, pibt_dummy_etas);
      pool.route_progress_idx[target_id] = 0;
      ++g_yield_success;
      return true;
    };
    auto try_reroute_via = [&](uint32_t target_id, uint32_t via_edge) -> bool {
      const auto t_route = route_arena_.GetRoute(target_id);
      const uint32_t t_prog = pool.route_progress_idx[target_id];
      if (t_prog + 1 >= t_route.size()) return false;

      ++cur_stamp;
      if (cur_stamp == 0) {
        std::fill(target_stamp.begin(), target_stamp.end(), 0);
        std::fill(vis_stamp.begin(), vis_stamp.end(), 0);
        cur_stamp = 1;
      }
      const uint32_t t_stamp = cur_stamp;
      for (uint32_t idx = t_prog + 1; idx < t_route.size(); ++idx) {
        const uint32_t re = t_route[idx];
        if (re < n_edges && target_stamp[re] != t_stamp) {
          target_stamp[re] = t_stamp;
          target_idx[re] = idx;
        }
      }

      using PNode = std::pair<float, uint32_t>;
      static thread_local std::vector<PNode> pq;
      pq.clear();
      const auto pq_cmp = [](const PNode& a, const PNode& b) { return a.first > b.first; };
      vis_stamp[via_edge] = t_stamp;
      parent_edge[via_edge] = UINT32_MAX;
      dist_arr[via_edge] = 0.0f;
      pq.push_back({0.0f, via_edge});
      std::push_heap(pq.begin(), pq.end(), pq_cmp);

      uint32_t hit_edge = UINT32_MAX;
      uint32_t expansions = 0;
      while (!pq.empty() && expansions < 4096) {
        std::pop_heap(pq.begin(), pq.end(), pq_cmp);
        const auto [d, u] = pq.back();
        pq.pop_back();
        if (d > dist_arr[u]) continue;
        if (target_stamp[u] == t_stamp) {
          hit_edge = u;
          break;
        }
        ++expansions;
        const uint32_t ubeg = ctx.graph_view->row_ptr[u];
        const uint32_t uend = ctx.graph_view->row_ptr[u + 1];
        for (uint32_t k = ubeg; k < uend; ++k) {
          const uint32_t v = ctx.graph_view->col_ind[k];
          if (v >= n_edges || v == ctx.cap_hold_edge_id) continue;
          const float len = ctx.edge_lengths_m ? ctx.edge_lengths_m[v] : 10.0f;
          const float cap_v = static_cast<float>((v < edge_gate_capacities_.size()) ? std::max(1U, edge_gate_capacities_[v]) : 1U);
          const float rho = static_cast<float>(ctx.live_volumes[v]) / cap_v;
          const float w = len * (1.0f + 4.0f * rho * rho);
          const float nd = d + w;
          if (vis_stamp[v] != t_stamp || nd < dist_arr[v]) {
            vis_stamp[v] = t_stamp;
            dist_arr[v] = nd;
            parent_edge[v] = u;
            pq.push_back({nd, v});
            std::push_heap(pq.begin(), pq.end(), pq_cmp);
          }
        }
      }
      if (hit_edge == UINT32_MAX) {
        return oracle_fallback_via(target_id, via_edge, t_route, t_prog);
      }

      static thread_local std::vector<traffic::EdgeID> detour;
      detour.clear();
      for (uint32_t cur = hit_edge; cur != UINT32_MAX; cur = parent_edge[cur]) {
        detour.push_back(cur);
      }
      std::reverse(detour.begin(), detour.end());
      const uint32_t hit_ridx = target_idx[hit_edge];
      const std::size_t new_len = 1 + detour.size() + (t_route.size() - hit_ridx - 1);
      if (new_len > TRAFFIC_MAX_ROUTE_PATH) {
        return oracle_fallback_via(target_id, via_edge, t_route, t_prog);
      }

      std::vector<traffic::EdgeID> new_route;
      new_route.reserve(new_len);
      new_route.push_back(t_route[t_prog]);
      for (const auto e : detour) new_route.push_back(e);
      for (uint32_t i = hit_ridx + 1; i < t_route.size(); ++i) new_route.push_back(t_route[i]);

      std::vector<uint32_t> dummy_etas(new_route.size(), 0);
      route_arena_.UpdateRoute(target_id, new_route, dummy_etas);
      pool.route_progress_idx[target_id] = 0;
      ++g_yield_success;
      return true;
    };

    bool had_free_exit = false;
    bool yield_ok = false;
    for (uint32_t k = beg; k < end; ++k) {
      const uint32_t v = ctx.graph_view->col_ind[k];
      if (v >= n_edges || v == orig_next || v == ctx.cap_hold_edge_id) continue;
      const uint32_t cap_v = (v < edge_gate_capacities_.size()) ? edge_gate_capacities_[v] : 1U;
      if (ctx.live_volumes[v] < cap_v && snap.geometry.CanEnter(pool, v, ctx.live_volumes[v], cap_v, UINT32_MAX)) {
        had_free_exit = true;
        if (try_reroute_via(id, v)) {
          yield_ok = true;
          break;
        }
      }
    }
    if (yield_ok) continue;

    if (!had_free_exit) {
      // 2-шаговый PIBT: пробуем освободить соседа h, если его голова hid в ACTIVE_QUEUE может уступить на свободный h2 с локальным слиянием.
      bool pushed_2hop = false;
      for (uint32_t k = beg; k < end && !pushed_2hop; ++k) {
        const uint32_t h = ctx.graph_view->col_ind[k];
        if (h >= n_edges || h == orig_next || h == ctx.cap_hold_edge_id) continue;
        const uint32_t hid = snap.geometry.head[h];
        if (hid == data_provider::StrictFifoGeometry::kNone || hid >= pool.Size() ||
            pool.status[hid] != data_provider::AgentStatus::ACTIVE_QUEUE) continue;
        const auto h_route = route_arena_.GetRoute(hid);
        const uint32_t h_prog = pool.route_progress_idx[hid];
        if (h_prog + 1 >= h_route.size()) continue;
        const uint32_t h_next = h_route[h_prog + 1];
        const uint32_t hbeg = ctx.graph_view->row_ptr[h], hend = ctx.graph_view->row_ptr[h + 1];
        for (uint32_t k2 = hbeg; k2 < hend; ++k2) {
          const uint32_t h2 = ctx.graph_view->col_ind[k2];
          if (h2 >= n_edges || h2 == h_next || h2 == ctx.cap_hold_edge_id) continue;
          const uint32_t cap_h2 = (h2 < edge_gate_capacities_.size()) ? edge_gate_capacities_[h2] : 1U;
          if (ctx.live_volumes[h2] < cap_h2 && snap.geometry.CanEnter(pool, h2, ctx.live_volumes[h2], cap_h2, UINT32_MAX)) {
            if (try_reroute_via(hid, h2)) {
              pushed_2hop = true;
              break;
            }
          }
        }
      }
      if (!pushed_2hop) {
        ++g_yield_no_free_exit;
        g_b3_xray.OnYieldNoFree(id, end - beg, in_cyc);
        pibt_fail_cache[id] = {cur_e, orig_next, route.back(), 0ULL, ctx.current_time_sec};
        static const bool b3_ynf_en = []() {
          const char* s = std::getenv("TRAFFIC_B3_YNOFREE_BARRIER");
          return s && std::atoi(s) == 1;
        }();
        if (b3_ynf_en && cur_e < n_edges) {
          if (g_b3_tick_ynofree.size() != n_edges) g_b3_tick_ynofree.assign(n_edges, 0u);
          ++g_b3_tick_ynofree[cur_e];
        }
      }
      continue;
    }

    uint64_t fail_mask = 0;
    for (uint32_t k = beg; k < end && (k - beg) < 64u; ++k) {
      const uint32_t v = ctx.graph_view->col_ind[k];
      if (v >= n_edges || v == orig_next || v == ctx.cap_hold_edge_id) continue;
      const uint32_t cap_v = (v < edge_gate_capacities_.size()) ? edge_gate_capacities_[v] : 1U;
      if (ctx.live_volumes[v] < cap_v && snap.geometry.CanEnter(pool, v, ctx.live_volumes[v], cap_v, UINT32_MAX)) {
        fail_mask |= (1ULL << (k - beg));
      }
    }
    pibt_fail_cache[id] = {cur_e, orig_next, route.back(), fail_mask, ctx.current_time_sec};
    ++g_yield_no_merge;
  }
}

double ComputeWardropRelativeGap() { return ComputeWardropGapImpl(); }
double ComputeWardropRelativeGapPos() { return g_online_dual.last_gap_pos; }

namespace {
struct CheckpointHeader {
  uint64_t magic;
  uint32_t version;
  uint32_t max_route_path;
  uint32_t num_buckets;
  uint32_t n_edges;
  uint32_t n_agents;
  uint32_t step;
  float current_sim_time;
  uint64_t demand_tape_loaded_events;
  uint64_t demand_tape_tape_index;
};

constexpr uint64_t kCkptMagic = 0x434B505454524146ULL;
constexpr uint32_t kCkptVersion = 1U;

template <typename T>
bool WritePod(FILE* f, const T& val) {
  return std::fwrite(&val, sizeof(T), 1, f) == 1;
}

template <typename T>
bool ReadPod(FILE* f, T& val) {
  return std::fread(&val, sizeof(T), 1, f) == 1;
}

template <typename T>
bool WriteVec(FILE* f, const std::vector<T>& v) {
  const uint64_t sz = static_cast<uint64_t>(v.size());
  if (!WritePod(f, sz)) return false;
  if (sz > 0) {
    return std::fwrite(v.data(), sizeof(T), sz, f) == sz;
  }
  return true;
}

template <typename T>
bool ReadVec(FILE* f, std::vector<T>& v) {
  uint64_t sz = 0;
  if (!ReadPod(f, sz)) return false;
  v.resize(static_cast<size_t>(sz));
  if (sz > 0) {
    return std::fread(v.data(), sizeof(T), sz, f) == sz;
  }
  return true;
}
}  // namespace

bool TrafficEngine::SaveCheckpoint(const std::string& path, uint32_t step) const {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;

  const uint32_t n_edges = static_cast<uint32_t>(live_edge_volumes_.size());
  CheckpointHeader hdr{};
  hdr.magic = kCkptMagic;
  hdr.version = kCkptVersion;
#ifdef TRAFFIC_MAX_ROUTE_PATH
  hdr.max_route_path = static_cast<uint32_t>(TRAFFIC_MAX_ROUTE_PATH);
#else
  hdr.max_route_path = 0U;
#endif
#ifdef TRAFFIC_NUM_BUCKETS
  hdr.num_buckets = static_cast<uint32_t>(TRAFFIC_NUM_BUCKETS);
#else
  hdr.num_buckets = 0U;
#endif
  hdr.n_edges = n_edges;
  hdr.n_agents = num_agents_;
  hdr.step = step;
  hdr.current_sim_time = current_sim_time_;
  hdr.demand_tape_loaded_events = demand_tape_loaded_events_;
  hdr.demand_tape_tape_index = static_cast<uint64_t>(demand_tape_tape_index_);

  bool ok = WritePod(f, hdr);
  ok = ok && WritePod(f, total_completed_routes_);
  ok = ok && WritePod(f, completed_travel_time_sec_);
  ok = ok && WritePod(f, completed_travel_time_sq_sec2_);
  ok = ok && WritePod(f, completed_travel_time_count_);
  ok = ok && WritePod(f, completed_demand_time_sec_);
  ok = ok && WritePod(f, completed_external_wait_sec_);
  ok = ok && WritePod(f, requested_trips_);
  ok = ok && WritePod(f, teleported_jam_count_);
  ok = ok && WritePod(f, mfd_pi_integral_);
  ok = ok && WritePod(f, last_mpr_tick_sim_sec_);
  ok = ok && WritePod(f, route_epoch_floor_);
  ok = ok && WritePod(f, last_respawn_idx_);
  ok = ok && WritePod(f, demand_tape_due_events_);
  ok = ok && WritePod(f, demand_tape_dispatched_events_);
  ok = ok && WritePod(f, demand_tape_pending_events_);
  ok = ok && WritePod(f, g_scc_detected.load());
  ok = ok && WritePod(f, g_yield_success.load());
  ok = ok && WritePod(f, g_enroute_detour.load());
  ok = ok && WritePod(f, g_yield_no_free_exit.load());
  ok = ok && WritePod(f, g_yield_no_merge.load());
  ok = ok && WritePod(f, g_spawn_rerouted.load());

  ok = ok && WriteVec(f, trip_free_flow_sec_);
  ok = ok && WriteVec(f, trip_planned_sec_);
  ok = ok && WriteVec(f, trip_spawn_sim_time_);
  ok = ok && WriteVec(f, trip_request_sim_time_);
  ok = ok && WriteVec(f, trip_requested_);
  ok = ok && WriteVec(f, trip_finished_);
  ok = ok && WriteVec(f, trip_started_);
  ok = ok && WriteVec(f, waiting_admission_);
  ok = ok && WriteVec(f, admission_queue_);
  ok = ok && WriteVec(f, lane_credit_buf_);
  ok = ok && WriteVec(f, lane_credit_last_time_);
  ok = ok && WriteVec(f, trip_priority_meta_);
  ok = ok && WriteVec(f, trip_epoch_);
  ok = ok && WriteVec(f, demand_tape_agent_next_);
  ok = ok && WriteVec(f, demand_tape_nonempty_agents_);

  const uint64_t backlog_sz = static_cast<uint64_t>(demand_tape_backlog_.size());
  ok = ok && WritePod(f, backlog_sz);
  for (uint64_t i = 0; i < backlog_sz && ok; ++i) {
    const uint64_t dq_sz = static_cast<uint64_t>(demand_tape_backlog_[i].size());
    ok = ok && WritePod(f, dq_sz);
    for (size_t val : demand_tape_backlog_[i]) {
      ok = ok && WritePod(f, val);
    }
  }

  ok = ok && WriteVec(f, live_edge_volumes_);
  ok = ok && WriteVec(f, max_live_volumes_);
  for (uint32_t e = 0; e < n_edges && ok; ++e) {
    const uint32_t qv = queue_edge_volumes_ ? queue_edge_volumes_[e].load(std::memory_order_relaxed) : 0U;
    ok = ok && WritePod(f, qv);
  }

  // AgentPool
  ok = ok && WriteVec(f, agent_pool_.pos_meters);
  ok = ok && WriteVec(f, agent_pool_.velocity_mps);
  ok = ok && WriteVec(f, agent_pool_.inv_edge_length_m);
  ok = ok && WriteVec(f, agent_pool_.current_edge);
  ok = ok && WriteVec(f, agent_pool_.route_progress_idx);
  ok = ok && WriteVec(f, agent_pool_.edge_enter_time_sec);
  ok = ok && WriteVec(f, agent_pool_.waypoints);
  ok = ok && WriteVec(f, agent_pool_.total_waypoints);
  ok = ok && WriteVec(f, agent_pool_.next_waypoint_idx);
  ok = ok && WriteVec(f, agent_pool_.status);
  ok = ok && WriteVec(f, agent_pool_.is_waiting_route);
  ok = ok && WriteVec(f, agent_pool_.in_queue);
  ok = ok && WriteVec(f, agent_pool_.route_epoch);
  ok = ok && WriteVec(f, agent_pool_.home_edge);
  ok = ok && WriteVec(f, agent_pool_.work_edge);
  ok = ok && WriteVec(f, agent_pool_.population_type);
  ok = ok && WriteVec(f, agent_pool_.schedule_offset_sec);
  ok = ok && WriteVec(f, agent_pool_.spillback_start_time_sec);
  ok = ok && WriteVec(f, agent_pool_.virtual_buffer_entry_time_sec);
  ok = ok && WriteVec(f, agent_pool_.virtual_buffer_edges_count);
  ok = ok && WriteVec(f, agent_pool_.spillback_wait_queue);
  ok = ok && WriteVec(f, agent_pool_.spillback_wait_position);
  ok = ok && WriteVec(f, agent_pool_.virtual_buffer_queue);
  ok = ok && WriteVec(f, agent_pool_.cap_hold_queue);
  ok = ok && WriteVec(f, agent_pool_.cap_hold_edge);
  ok = ok && WriteVec(f, agent_pool_.cap_hold_source_edge);
  ok = ok && WriteVec(f, agent_pool_.cap_hold_route_inserted);
  ok = ok && WriteVec(f, agent_pool_.cap_hold_entry_time_sec);
  ok = ok && WriteVec(f, agent_pool_.transition_queue);

  // RouteArena
  ok = ok && WriteVec(f, route_arena_.flat_edges);
  ok = ok && WriteVec(f, route_arena_.flat_etas_sec);
  ok = ok && WriteVec(f, route_arena_.flat_exit_sec);
  ok = ok && WriteVec(f, route_arena_.agent_spans);
  for (size_t b = 0; b < 12 && ok; ++b) {
    ok = ok && WriteVec(f, route_arena_.free_lists_[b]);
  }

  // OnlineDual weights
  ok = ok && WritePod(f, g_online_dual.cch_epoch);
  ok = ok && WriteVec(f, g_online_dual.weights);

  if (ok) {
    ok = (std::fflush(f) == 0);
    if (ok) {
      ::fsync(fileno(f));
    }
  }
  std::fclose(f);
  return ok;
}

bool TrafficEngine::LoadCheckpoint(const std::string& path, uint32_t& out_step) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;

  CheckpointHeader hdr{};
  if (!ReadPod(f, hdr) || hdr.magic != kCkptMagic || hdr.version != kCkptVersion) {
    std::fclose(f);
    return false;
  }
#ifdef TRAFFIC_MAX_ROUTE_PATH
  if (hdr.max_route_path != static_cast<uint32_t>(TRAFFIC_MAX_ROUTE_PATH)) {
    std::fclose(f);
    return false;
  }
#endif
#ifdef TRAFFIC_NUM_BUCKETS
  if (hdr.num_buckets != static_cast<uint32_t>(TRAFFIC_NUM_BUCKETS)) {
    std::fclose(f);
    return false;
  }
#endif
  if (hdr.n_edges != live_edge_volumes_.size() || hdr.n_agents != num_agents_) {
    std::fclose(f);
    return false;
  }

  out_step = hdr.step;
  current_sim_time_ = hdr.current_sim_time;
  demand_tape_loaded_events_ = hdr.demand_tape_loaded_events;
  demand_tape_tape_index_ = static_cast<size_t>(hdr.demand_tape_tape_index);

  uint64_t v_scc = 0, v_yok = 0, v_enr = 0, v_ynf = 0, v_ynm = 0, v_scr = 0;
  bool ok = true;
  ok = ok && ReadPod(f, total_completed_routes_);
  ok = ok && ReadPod(f, completed_travel_time_sec_);
  ok = ok && ReadPod(f, completed_travel_time_sq_sec2_);
  ok = ok && ReadPod(f, completed_travel_time_count_);
  ok = ok && ReadPod(f, completed_demand_time_sec_);
  ok = ok && ReadPod(f, completed_external_wait_sec_);
  ok = ok && ReadPod(f, requested_trips_);
  ok = ok && ReadPod(f, teleported_jam_count_);
  ok = ok && ReadPod(f, mfd_pi_integral_);
  ok = ok && ReadPod(f, last_mpr_tick_sim_sec_);
  ok = ok && ReadPod(f, route_epoch_floor_);
  ok = ok && ReadPod(f, last_respawn_idx_);
  ok = ok && ReadPod(f, demand_tape_due_events_);
  ok = ok && ReadPod(f, demand_tape_dispatched_events_);
  ok = ok && ReadPod(f, demand_tape_pending_events_);
  ok = ok && ReadPod(f, v_scc);
  ok = ok && ReadPod(f, v_yok);
  ok = ok && ReadPod(f, v_enr);
  ok = ok && ReadPod(f, v_ynf);
  ok = ok && ReadPod(f, v_ynm);
  ok = ok && ReadPod(f, v_scr);
  if (ok) {
    g_scc_detected.store(v_scc);
    g_yield_success.store(v_yok);
    g_enroute_detour.store(v_enr);
    g_yield_no_free_exit.store(v_ynf);
    g_yield_no_merge.store(v_ynm);
    g_spawn_rerouted.store(v_scr);
  }

  ok = ok && ReadVec(f, trip_free_flow_sec_);
  ok = ok && ReadVec(f, trip_planned_sec_);
  ok = ok && ReadVec(f, trip_spawn_sim_time_);
  ok = ok && ReadVec(f, trip_request_sim_time_);
  ok = ok && ReadVec(f, trip_requested_);
  ok = ok && ReadVec(f, trip_finished_);
  ok = ok && ReadVec(f, trip_started_);
  ok = ok && ReadVec(f, waiting_admission_);
  ok = ok && ReadVec(f, admission_queue_);
  ok = ok && ReadVec(f, lane_credit_buf_);
  ok = ok && ReadVec(f, lane_credit_last_time_);
  ok = ok && ReadVec(f, trip_priority_meta_);
  ok = ok && ReadVec(f, trip_epoch_);
  ok = ok && ReadVec(f, demand_tape_agent_next_);
  ok = ok && ReadVec(f, demand_tape_nonempty_agents_);

  uint64_t backlog_sz = 0;
  ok = ok && ReadPod(f, backlog_sz);
  if (ok) {
    demand_tape_backlog_.resize(static_cast<size_t>(backlog_sz));
    for (uint64_t i = 0; i < backlog_sz && ok; ++i) {
      demand_tape_backlog_[i].clear();
      uint64_t dq_sz = 0;
      ok = ok && ReadPod(f, dq_sz);
      for (uint64_t j = 0; j < dq_sz && ok; ++j) {
        size_t val = 0;
        ok = ok && ReadPod(f, val);
        demand_tape_backlog_[i].push_back(val);
      }
    }
  }

  ok = ok && ReadVec(f, live_edge_volumes_);
  ok = ok && ReadVec(f, max_live_volumes_);
  for (uint32_t e = 0; e < hdr.n_edges && ok; ++e) {
    uint32_t qv = 0;
    ok = ok && ReadPod(f, qv);
    if (queue_edge_volumes_) {
      queue_edge_volumes_[e].store(qv, std::memory_order_relaxed);
    }
  }

  // AgentPool
  ok = ok && ReadVec(f, agent_pool_.pos_meters);
  ok = ok && ReadVec(f, agent_pool_.velocity_mps);
  ok = ok && ReadVec(f, agent_pool_.inv_edge_length_m);
  ok = ok && ReadVec(f, agent_pool_.current_edge);
  ok = ok && ReadVec(f, agent_pool_.route_progress_idx);
  ok = ok && ReadVec(f, agent_pool_.edge_enter_time_sec);
  ok = ok && ReadVec(f, agent_pool_.waypoints);
  ok = ok && ReadVec(f, agent_pool_.total_waypoints);
  ok = ok && ReadVec(f, agent_pool_.next_waypoint_idx);
  ok = ok && ReadVec(f, agent_pool_.status);
  ok = ok && ReadVec(f, agent_pool_.is_waiting_route);
  ok = ok && ReadVec(f, agent_pool_.in_queue);
  ok = ok && ReadVec(f, agent_pool_.route_epoch);
  ok = ok && ReadVec(f, agent_pool_.home_edge);
  ok = ok && ReadVec(f, agent_pool_.work_edge);
  ok = ok && ReadVec(f, agent_pool_.population_type);
  ok = ok && ReadVec(f, agent_pool_.schedule_offset_sec);
  ok = ok && ReadVec(f, agent_pool_.spillback_start_time_sec);
  ok = ok && ReadVec(f, agent_pool_.virtual_buffer_entry_time_sec);
  ok = ok && ReadVec(f, agent_pool_.virtual_buffer_edges_count);
  ok = ok && ReadVec(f, agent_pool_.spillback_wait_queue);
  ok = ok && ReadVec(f, agent_pool_.spillback_wait_position);
  ok = ok && ReadVec(f, agent_pool_.virtual_buffer_queue);
  ok = ok && ReadVec(f, agent_pool_.cap_hold_queue);
  ok = ok && ReadVec(f, agent_pool_.cap_hold_edge);
  ok = ok && ReadVec(f, agent_pool_.cap_hold_source_edge);
  ok = ok && ReadVec(f, agent_pool_.cap_hold_route_inserted);
  ok = ok && ReadVec(f, agent_pool_.cap_hold_entry_time_sec);
  ok = ok && ReadVec(f, agent_pool_.transition_queue);

  // RouteArena
  ok = ok && ReadVec(f, route_arena_.flat_edges);
  ok = ok && ReadVec(f, route_arena_.flat_etas_sec);
  ok = ok && ReadVec(f, route_arena_.flat_exit_sec);
  ok = ok && ReadVec(f, route_arena_.agent_spans);
  for (size_t b = 0; b < 12 && ok; ++b) {
    ok = ok && ReadVec(f, route_arena_.free_lists_[b]);
  }

  // OnlineDual weights
  ok = ok && ReadPod(f, g_online_dual.cch_epoch);
  ok = ok && ReadVec(f, g_online_dual.weights);

  std::fclose(f);
  if (ok) {
    g_online_dual.last_update_t = -1e9;
  }
  return ok;
}

} // namespace traffic::core
