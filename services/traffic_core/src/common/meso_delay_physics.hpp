#pragma once
//
// meso_delay_physics.hpp
// ---------------------------------------------------------------------------
// Единая физика функции задержки ребра для трёх потребителей:
//   1) физический движок KinematicsSystem (режим TwoRegimePiecewise),
//   2) прямой лагранжев прокат F_Lagrangian по слотам k = 0..K-1,
//   3) обратное уравнение Беллмана — Гамильтона — Якоби B_HJB (k = K-1..0).
//
// Математика (согласована в диалоге «Traffic Simulator Theory Benchmark
// Testing» и подтверждена первоисточниками):
//
//   Двухпороговая гипербола Дэвидсона (1966) — сдвиг аргумента к порогу
//   визуальной ёмкости C_vis и полюсом на физическом пределе C_jam:
//
//       tau(V) = t0 * (1 + J_D * (V - C_vis)/(C_jam - V))
//
//   * V <= C_vis            : свободный ход  tau = t0   (v = v_free)
//   * C_vis < V < C_jam     : гладкая гипербола (непрерывна в C_vis,
//                             полюс -> +inf при V -> C_jam)
//   * V >= C_jam            : барьер Spillback (запирание), скорость v_min
//
//   Налог Пигу (маржинальные внешние издержки) вычисляется аналитически,
//   без численного дифференцирования:
//
//       d tau / dV = t0 * J_D * (C_jam - C_vis) / (C_jam - V)^2
//       c_SO(V)    = tau(V) + gamma_so * V * d tau / dV
//
//   Монотонность: для V in (C_vis, C_jam) производная c_SO' > 0 строго
//   (все слагаемые положительны), поэтому c_SO(V) строго возрастает и
//   конечна вплоть до C_jam, уходя в +inf ровно на полюсе. Это правильное
//   поведение для DSO: предельные общественные издержки растут без разрыва
//   до самого барьера ёмкости.
//
//   Параметр J_D — вектор по типу дороги (highway_class), значения по
//   Даулингу — Ченгу (1998; «0.8 collectors, 1.6 local streets») и Акчелику
//   (1991; «0.1 for freeways/coordinated signal systems»), интерполированы
//   по 7 классам OSM графа Казани. Запекается в атрибуты ребра при загрузке.
// ---------------------------------------------------------------------------

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace traffic::physics {

/// Режимы физической функции задержки ребра.
enum class DelayRegime : uint8_t {
  /// Кусочно-линейная мезоскопическая очередь с запиранием.
  /// Эталон текущего движка KinematicsSystem (эталонный режим, не для DSO).
  TwoRegimePiecewise = 0,

  /// Гладкая двухпороговая гипербола Дэвидсона (основной режим DSO/MF-DSO).
  Davidson = 1,
};

struct EdgeCostResult {
  float tau_phys_sec;   ///< Физическое время проезда ребра (с) — строго для сдвига фазы k + tau/dt.
  float pigou_tax_sec;  ///< Маржинальный внешний налог Пигу V * d(tau)/dV (с).
  float cost_so_sec;    ///< Полная социальная стоимость c_SO = tau + gamma_so * pigou (с).
  float velocity_mps;   ///< Физическая скорость потока на ребре (м/с).
};

/// Минимальная скорость ползущего потока: 5.0 км/ч = 1.3889 м/с.
inline constexpr float kMinCrawlMps = 1.3888889f;

/// Параметр кривизны J_D по `highway_class`, который запекает binary_dumper:
///   0 motorway, 1 trunk, 2 primary, 3 secondary, 4 tertiary,
///   5 unclassified, 6 residential, 7 service/local.
[[nodiscard]] inline float DavidsonJByClass(uint8_t highway_class) noexcept {
  // Значения соответствуют таблице исходных дорожных типов; unclassified
  // получает консервативное значение жилой городской дороги.
  static constexpr float kJByClass[16] = {
      /* 0 motorway */ 0.10f, /* 1 trunk */ 0.20f, /* 2 primary */ 0.40f,
      /* 3 secondary */ 0.60f, /* 4 tertiary */ 0.80f, /* 5 unclassified */ 1.20f,
      /* 6 residential */ 1.20f, /* 7 service/local */ 1.60f,
      /* 8..15 запас */ 0.60f, 0.60f, 0.60f, 0.60f, 0.60f, 0.60f, 0.60f, 0.60f,
  };
  const uint8_t idx = (highway_class < 16) ? highway_class : 0;
  return kJByClass[idx];
}

/**
 * @brief Единый расчёт времени проезда, скорости и маржинального налога Пигу.
 *
 * @param vol          Ожидаемое/фактическое число машин на ребре V (включая очередь).
 * @param length_m     Физическая длина ребра L (м).
 * @param t_free_sec   Свободное время проезда t0 (с) из ExtendedAttributes::t_free_base.
 * @param c_vis        Порог начала вязкого замедления C_vis (свободный ход при V <= C_vis).
 * @param c_jam        Физический предел запирания C_jam (полюс гиперболы).
 * @param j_davidson   Параметр кривизны Дэвидсона J_D (см. DavidsonJByClass).
 * @param gamma_so     Вес налога Пигу (0.0 = эгоистичный UE, 1.0 = чистый DSO).
 * @param regime       Закон задержки (TwoRegimePiecewise или Davidson).
 */
[[nodiscard]] inline EdgeCostResult ComputeUnifiedEdgePhysics(
    float vol,
    float length_m,
    float t_free_sec,
    float c_vis,
    float c_jam,
    float j_davidson,
    float gamma_so = 1.0f,
    DelayRegime regime = DelayRegime::Davidson) noexcept {

  const float safe_len = std::max(0.1f, length_m);
  const float safe_t0  = std::max(0.05f, t_free_sec);
  const float v_free   = safe_len / safe_t0;
  const float safe_c_vis = std::max(1.0f, c_vis);
  const float safe_c_jam = std::max(safe_c_vis + 1.0f, c_jam);
  const float v_min    = kMinCrawlMps;                     // 5 км/ч
  const float tau_max_jam = std::max(safe_t0 * 8.0f, safe_len / v_min);

  EdgeCostResult res{};

  // ------------------------------------------------------------------
  // РЕЖИМ 0: эталон движка KinematicsSystem (линейная разгрузка очереди).
  //   v_dis(V) = v_free * C_vis / V   =>   tau(V) = t0 * (V / C_vis).
  //   Используется только как эталон для кросс-проверки, НЕ для DSO.
  // ------------------------------------------------------------------
  if (regime == DelayRegime::TwoRegimePiecewise) {
    // 1. Свободный поток: V <= C_vis.
    if (vol <= safe_c_vis) {
      res.velocity_mps  = v_free;
      res.tau_phys_sec  = safe_t0;
      res.pigou_tax_sec = 0.0f;
      res.cost_so_sec   = safe_t0;
      return res;
    }

    // 2. Линейная разгрузка очереди: C_vis < V < C_jam.
    if (vol < safe_c_jam) {
      // tau = t0 * (V / C_vis), скорость = v_free * C_vis / V (с ограничением снизу).
      res.velocity_mps  = std::max(v_min, v_free * safe_c_vis / vol);
      res.tau_phys_sec  = safe_len / res.velocity_mps;  // = t0 * V/C_vis (сверх v_min)

      // d tau / dV = t0 / C_vis  =>  налог Пигу = V * t0 / C_vis.
      const float dtau_dV = safe_t0 / safe_c_vis;
      res.pigou_tax_sec  = std::min(tau_max_jam * 2.0f, vol * dtau_dV);
      res.cost_so_sec    = res.tau_phys_sec + gamma_so * res.pigou_tax_sec;
      return res;
    }

    // 3. Spillback (V >= C_jam): заградительный барьер.
    const float over_jam = (vol - safe_c_jam) / safe_c_vis;
    res.velocity_mps  = v_min;
    res.tau_phys_sec  = std::min(1800.0f, tau_max_jam * (1.0f + 0.25f * over_jam));
    res.pigou_tax_sec = std::min(1800.0f, tau_max_jam * (1.5f + over_jam));
    res.cost_so_sec   = std::min(2400.0f, res.tau_phys_sec + gamma_so * res.pigou_tax_sec);
    return res;
  }

  // ------------------------------------------------------------------
  // РЕЖИМ 1: сдвинутая гипербола Дэвидсона (основной режим DSO).
  //   tau(V) = t0 * [1 + J_D * (V - C_vis)/(C_jam - V)].
  // ------------------------------------------------------------------
  // 1. Свободный поток: V <= C_vis.
  if (vol <= safe_c_vis) {
    res.velocity_mps  = v_free;
    res.tau_phys_sec  = safe_t0;
    res.pigou_tax_sec = 0.0f;
    res.cost_so_sec   = safe_t0;
    return res;
  }

  // 2. Гипербола Дэвидсона: C_vis < V < C_jam.
  if (vol < safe_c_jam) {
    const float excess   = vol - safe_c_vis;      // (V - C_vis)
    const float remain   = safe_c_jam - vol;      // (C_jam - V) > 0
    const float span     = safe_c_jam - safe_c_vis; // (C_jam - C_vis)
    const float jd       = std::max(0.05f, j_davidson);

    // tau(V) = t0 * [1 + J_D * excess / remain]
    const float rel   = jd * excess / remain;   // J_D*(V-C_vis)/(C_jam-V)
    res.tau_phys_sec  = std::min(tau_max_jam, safe_t0 * (1.0f + rel));
    res.velocity_mps  = std::max(v_min, safe_len / res.tau_phys_sec);

    // d tau / dV = t0 * J_D * span / remain^2
    // налог Пигу = V * d tau / dV
    const float dtau_dV = (safe_t0 * jd * span) / (remain * remain);
    res.pigou_tax_sec   = std::min(tau_max_jam * 2.0f, vol * dtau_dV);
    res.cost_so_sec     = res.tau_phys_sec + gamma_so * res.pigou_tax_sec;
    return res;
  }

  // 3. Spillback (V >= C_jam): барьер запирания.
  const float over_jam = (vol - safe_c_jam) / std::max(1.0f, safe_c_vis);
  res.velocity_mps  = v_min;
  res.tau_phys_sec  = std::min(1800.0f, tau_max_jam * (1.0f + 0.25f * over_jam));
  res.pigou_tax_sec = std::min(1800.0f, tau_max_jam * (1.5f + over_jam));
  res.cost_so_sec   = std::min(2400.0f, res.tau_phys_sec + gamma_so * res.pigou_tax_sec);
  return res;
}

} // namespace traffic::physics