#include <cmath>
#include <cstdint>
#include <iostream>
#include <string_view>

#include "common/hyperbolic_cost.hpp"
#include "data_provider/deadlock_mitigation_system.hpp"

namespace {

constexpr float kLengthM = 14.0f;
constexpr float kFreeTimeSec = 4.0f;
constexpr double kCurvature = 0.60;
constexpr uint8_t kHighwayClass = 3;

struct TestCase {
  std::string_view name;
  uint16_t visual_capacity;
  uint16_t jam_capacity;
  uint32_t occupancy;
  double expected_tau_sec;
};

// Для V=9: 4*(1+0.6*7/7)=6.4; для V=13: 4*(1+0.6*11/3)=12.8.
// Для V=15 исходная формула даёт 35.2 с, поэтому ограничение должно
// сработать до достижения C_jam. Случаи выше C_jam проверяют только
// формулу и расчёт скорости, а не допустимость такого состояния на ребре.
constexpr TestCase kCases[]{
    {"свободный ход", 2, 16, 0, 4.0},
    {"порог C_vis", 2, 16, 2, 4.0},
    {"гиперболический участок", 2, 16, 9, 6.4},
    {"гиперболический участок ближе к C_jam", 2, 16, 13, 12.8},
    {"ограничение до C_jam", 2, 16, 15, 32.0},
    {"порог C_jam", 2, 16, 16, 32.0},
    {"выше C_jam", 2, 16, 17, 32.0},
    {"ребро E из повтора, V=C_vis", 1, 2, 1, 4.0},
    {"ребро E из повтора, V=C_jam", 1, 2, 2, 32.0},
};

bool CheckCase(const TestCase &test) {
  const double tau_sec = traffic::physics::ComputeHyperbolicTravelTime(
      test.occupancy, kFreeTimeSec, test.visual_capacity, test.jam_capacity, kCurvature);

  traffic::ExtendedAttributes attrs{};
  attrs.length_m = kLengthM;
  attrs.t_free_base = kFreeTimeSec;
  attrs.highway_class = kHighwayClass;
  attrs.visual_capacity = test.visual_capacity;
  attrs.jam_capacity = test.jam_capacity;
  uint32_t live = test.occupancy;
  traffic::data_provider::PhysicsContext ctx{};
  ctx.edge_attributes = &attrs;
  ctx.edge_count = 1;
  ctx.live_volumes = &live;
  ctx.asf = 1;
  const double speed_mps = traffic::data_provider::ComputeHyperbolicEdgeSpeed(0, ctx, kLengthM);
  const double expected_speed_mps = kLengthM / test.expected_tau_sec;

  const bool matches = std::isfinite(tau_sec) &&
                       std::fabs(tau_sec - test.expected_tau_sec) <= 1e-9 &&
                       std::isfinite(speed_mps) &&
                       std::fabs(speed_mps - expected_speed_mps) <= 1e-6;
  auto &out = matches ? std::cout : std::cerr;
  out << (matches ? "Пройдено: " : "Расхождение: ") << test.name
      << "; V=" << test.occupancy << ", C_vis=" << test.visual_capacity
      << ", C_jam=" << test.jam_capacity << ", tau=" << tau_sec
      << " с (ожидалось " << test.expected_tau_sec << "), v=" << speed_mps
      << " м/с (ожидалось " << expected_speed_mps << ")\n";
  return matches;
}

}  // namespace

int main() {
  bool all_passed = true;
  for (const auto &test : kCases) {
    if (!CheckCase(test)) all_passed = false;
  }
  return all_passed ? 0 : 1;
}
