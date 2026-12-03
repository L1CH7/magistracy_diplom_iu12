#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <queue>
#include <sstream>
#include <string>
#include <vector>
#include <omp.h>

#include "data_provider/strict_fifo_geometry.hpp"
using traffic::ExtendedAttributes;

struct GraphData {
  uint32_t n_seg = 0, m_man = 0;
  std::vector<uint32_t> offsets, targets;
  std::vector<uint32_t> roff, rsrc;
  std::vector<double> w_kin, cap;
};

static GraphData LoadGraph(const std::string& data_dir) {
  GraphData g;
  {
    std::ifstream f(data_dir + "/csr.bin", std::ios::binary);
    f.read(reinterpret_cast<char*>(&g.n_seg), 4);
    f.read(reinterpret_cast<char*>(&g.m_man), 4);
    g.offsets.resize(g.n_seg + 1);
    g.targets.resize(g.m_man);
    f.read(reinterpret_cast<char*>(g.offsets.data()), static_cast<std::streamsize>((g.n_seg + 1) * 4));
    f.read(reinterpret_cast<char*>(g.targets.data()), static_cast<std::streamsize>(g.m_man * 4));
  }
  g.roff.assign(g.n_seg + 1, 0);
  g.rsrc.resize(g.m_man);
  for (uint32_t u = 0; u < g.n_seg; ++u)
    for (uint32_t e = g.offsets[u]; e < g.offsets[u + 1]; ++e) g.roff[g.targets[e] + 1]++;
  for (uint32_t v = 0; v < g.n_seg; ++v) g.roff[v + 1] += g.roff[v];
  {
    std::vector<uint32_t> cur = g.roff;
    for (uint32_t u = 0; u < g.n_seg; ++u)
      for (uint32_t e = g.offsets[u]; e < g.offsets[u + 1]; ++e) g.rsrc[cur[g.targets[e]]++] = u;
  }

  std::vector<float> seg_len(g.n_seg, 0.0f);
  {
    std::ifstream f(data_dir + "/geometry_flat.bin", std::ios::binary);
    uint32_t gn = 0, gpts = 0;
    f.read(reinterpret_cast<char*>(&gn), 4);
    f.read(reinterpret_cast<char*>(&gpts), 4);
    std::vector<uint32_t> ends(g.n_seg + 1);
    f.read(reinterpret_cast<char*>(ends.data()), static_cast<std::streamsize>((g.n_seg + 1) * 4));
    if (((2U + g.n_seg + 1U) % 2U) != 0U) { uint32_t pad = 0; f.read(reinterpret_cast<char*>(&pad), 4); }
    f.seekg(static_cast<std::streamoff>(gpts) * 8, std::ios::cur);
    std::vector<float> accum_lens(gpts);
    f.read(reinterpret_cast<char*>(accum_lens.data()), static_cast<std::streamsize>(gpts * 4));
    for (uint32_t e = 0; e < g.n_seg; ++e) seg_len[e] = accum_lens[ends[e + 1] - 1];
  }
  std::vector<ExtendedAttributes> attrs(g.n_seg);
  {
    std::ifstream f(data_dir + "/attributes.bin", std::ios::binary);
    uint32_t an = 0, am = 0;
    f.read(reinterpret_cast<char*>(&an), 4);
    f.read(reinterpret_cast<char*>(&am), 4);
    f.read(reinterpret_cast<char*>(attrs.data()), static_cast<std::streamsize>(g.n_seg * sizeof(ExtendedAttributes)));
  }
  g.w_kin.assign(g.n_seg, 1.0);
  g.cap.assign(g.n_seg, 1.0 / 1.8);
  for (uint32_t e = 0; e < g.n_seg; ++e) {
    const float L = seg_len[e];
    const float tf_raw = attrs[e].t_free_base;
    const double tf = (std::isfinite(tf_raw) && tf_raw > 0.0f) ? static_cast<double>(tf_raw) : (L / 15.0);
    g.w_kin[e] = std::max(1.0, std::ceil(tf));
    double lanes = std::max(1.0, static_cast<double>(attrs[e].lanes));
    g.cap[e] = lanes / 1.8;
  }
  return g;
}

static double RatioAt(double t_sec) {
  static const std::pair<double, double> pts[] = {
      {3, 0.125}, {7, 0.500}, {10, 0.875}, {13, 0.500}, {16, 0.750}, {19, 1.000}, {22, 0.250}};
  double h = std::fmod(t_sec / 3600.0, 24.0);
  if (h < 0.0) h += 24.0;
  std::vector<std::pair<double, double>> ext;
  ext.push_back({pts[6].first - 24.0, pts[6].second});
  for (auto& p : pts) ext.push_back(p);
  ext.push_back({pts[0].first + 24.0, pts[0].second});
  for (size_t i = 0; i + 1 < ext.size(); ++i) {
    double h0 = ext[i].first, r0 = ext[i].second;
    double h1 = ext[i + 1].first, r1 = ext[i + 1].second;
    if (h0 <= h && h <= h1) {
      double u = (h - h0) / (h1 - h0);
      double s = u * u * (3.0 - 2.0 * u);
      return r0 + (r1 - r0) * s;
    }
  }
  return 0.5;
}

int main(int argc, char** argv) {
  if (argc < 6) {
    std::cerr << "Usage: " << argv[0] << " <data_dir> <K> <B_comp> <iters_per_hour> <out_json>\n";
    return 1;
  }
  auto g = LoadGraph(argv[1]);
  const uint32_t N = g.n_seg;
  const int K = std::stoi(argv[2]);
  const double B_comp = std::stod(argv[3]);
  const int iters_h = std::stoi(argv[4]);
  const std::string out_json = argv[5];

  std::vector<int> zone_of(N);
  for (uint32_t u = 0; u < N; ++u) zone_of[u] = static_cast<int>((static_cast<uint64_t>(u) * K) / N);

  std::vector<double> p_uz(static_cast<size_t>(N) * K, 0.0);
  for (uint32_t u = 0; u < N; ++u)
    for (int z = 0; z < K; ++z)
      if (zone_of[u] != z) p_uz[static_cast<size_t>(u) * K + z] = 1.0 / (static_cast<double>(N) * K);

  // Compute hourly budgets B_h from diurnal profile
  double B_h[24];
  double B_raw_sum = 0.0;
  for (int h = 0; h < 24; ++h) {
    double s = 0.0;
    for (int m = 0; m < 60; ++m) s += RatioAt(h * 3600.0 + (m + 0.5) * 60.0) * 60.0;
    B_h[h] = s;
    B_raw_sum += s;
  }
  for (int h = 0; h < 24; ++h) B_h[h] = B_comp * (B_h[h] / B_raw_sum);

  std::vector<double> mu(N, 0.0);
  double total_Cmax_24h = 0.0;
  double U_h_best[24];
  auto t0 = std::chrono::steady_clock::now();

  for (int h = 0; h < 24; ++h) {
    int n_it = (h == 0) ? std::max(150, iters_h) : iters_h;
    double best_U = 1e18;
    for (int it = 0; it < n_it; ++it) {
      std::vector<double> w(N);
      double sum_mu_cap = 0.0;
      for (uint32_t u = 0; u < N; ++u) {
        w[u] = g.w_kin[u] + mu[u];
        sum_mu_cap += mu[u] * g.cap[u];
      }

      double D_mu = 0.0;
      std::vector<double> flow(N, 0.0);
      #pragma omp parallel reduction(+:D_mu)
      {
        std::vector<double> loc_flow(N, 0.0);
        std::vector<double> dist(N);
        std::vector<int32_t> next_hop(N);
        using P = std::pair<double, uint32_t>;
        std::priority_queue<P, std::vector<P>, std::greater<P>> pq;
        #pragma omp for schedule(dynamic, 1)
        for (int z = 0; z < K; ++z) {
          std::fill(dist.begin(), dist.end(), 1e18);
          std::fill(next_hop.begin(), next_hop.end(), -1);
          for (uint32_t u = 0; u < N; ++u) {
            if (zone_of[u] == z) { dist[u] = 0.0; pq.push({0.0, u}); }
          }
          while (!pq.empty()) {
            auto [d, v] = pq.top(); pq.pop();
            if (d > dist[v]) continue;
            for (uint32_t r = g.roff[v]; r < g.roff[v + 1]; ++r) {
              uint32_t u = g.rsrc[r];
              double nd = d + w[u];
              if (nd < dist[u]) {
                dist[u] = nd;
                next_hop[u] = static_cast<int32_t>(v);
                pq.push({nd, u});
              }
            }
          }
          std::vector<uint32_t> order;
          order.reserve(N);
          std::vector<double> node_dem(N, 0.0);
          for (uint32_t u = 0; u < N; ++u) {
            double p = p_uz[static_cast<size_t>(u) * K + z];
            if (p > 0.0 && dist[u] < 1e17) {
              D_mu += p * dist[u];
              node_dem[u] = p;
            }
            if (zone_of[u] != z && dist[u] < 1e17) order.push_back(u);
          }
          std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return dist[a] > dist[b]; });
          for (uint32_t u : order) {
            double f = node_dem[u];
            if (f <= 0.0) continue;
            loc_flow[u] += f;
            int32_t nh = next_hop[u];
            if (nh >= 0 && zone_of[nh] != z) node_dem[nh] += f;
          }
        }
        #pragma omp critical
        for (uint32_t u = 0; u < N; ++u) flow[u] += loc_flow[u];
      }

      double U_val = (B_h[h] + 3600.0 * sum_mu_cap) / std::max(1.0, D_mu);
      if (U_val < best_U) best_U = U_val;

      double lam = U_val / 3600.0;
      double step = 2.0 / std::sqrt(static_cast<double>(it + 1));
      for (uint32_t u = 0; u < N; ++u) {
        double g_u = lam * flow[u] - g.cap[u];
        mu[u] = std::max(0.0, mu[u] + step * g_u / std::max(1.0, g.cap[u]));
      }
    }
    U_h_best[h] = best_U;
    total_Cmax_24h += best_U;
    double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::cout << "[hour " << h << "/23] t=" << std::fixed << std::setprecision(2) << sec
              << "s B_h=" << std::setprecision(0) << B_h[h]
              << " U_h=" << std::setprecision(1) << best_U
              << " cum_Cmax=" << total_Cmax_24h << "\n" << std::flush;
  }

  std::ofstream jf(out_json);
  jf << std::fixed << std::setprecision(1);
  jf << "{\n  \"N_seg\": " << N << ",\n  \"K_zones\": " << K << ",\n  \"B_comp\": " << B_comp
     << ",\n  \"C_max_24h_strict\": " << total_Cmax_24h << ",\n  \"hourly\": [\n";
  for (int h = 0; h < 24; ++h) {
    jf << "    {\"hour\": " << h << ", \"B_h\": " << B_h[h] << ", \"U_h\": " << U_h_best[h] << "}"
       << (h + 1 < 24 ? "," : "") << "\n";
  }
  jf << "  ]\n}\n";
  return 0;
}
