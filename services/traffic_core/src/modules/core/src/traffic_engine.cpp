#include "core/traffic_engine.hpp"
#include "core/strict_cap_detector.hpp"
#include "common/net/inproc_transport.hpp"
#include "data_provider/scenario_generator.hpp"

#include "core/telemetry_worker.hpp"
#include <algorithm>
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

  is_initialized_ = true;
  StartRouterWorker();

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

  if (strict_so_config_.enabled &&
      strict_so_config_.buffer_mode ==
          router::compute::StrictSoConfig::BufferMode::kCap) {
    if (!hub_scenario_mgr_.GetStrictCapEnabled())
      return std::unexpected("Режим strict_so_buffer=cap требует scenario mode: strict_cap");
    if (!hub_scenario_mgr_.HasValidStrictCapHold(
            static_cast<uint32_t>(router_manager_.num_edges()),
            &router_manager_.get_view(),
            router_manager_.get_edge_attributes_ptr()))
      return std::unexpected("Strict CAP requires existing connected cap_hold_edge and positive cap_hold_capacity");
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

  return {};
}

void TrafficEngine::ResetState() {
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
  std::fill(trip_free_flow_sec_.begin(), trip_free_flow_sec_.end(), 0.0f);
  std::fill(trip_planned_sec_.begin(), trip_planned_sec_.end(), 0.0f);
  std::fill(trip_spawn_sim_time_.begin(), trip_spawn_sim_time_.end(), 0.0f);

  if (num_agents_ > 0) {
    route_arena_.flat_edges.reserve(static_cast<size_t>(num_agents_) * 600);
    route_arena_.flat_etas_sec.reserve(static_cast<size_t>(num_agents_) * 600);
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
    // События с due_time=0 получают запрос сразу; остальные остаются в
    // курсоре до наступления модельного времени.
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

  float old_sim_time = current_sim_time_;

  // Phase 1: Locomotion with Sub-Stepping (Quantum Teleportation Prevention)
  const float MAX_SAFE_DT = 1.0f;
  int sub_steps = std::max(1, static_cast<int>(std::ceil(dt / MAX_SAFE_DT)));
  float actual_dt = dt / static_cast<float>(sub_steps);

  std::vector<uint32_t> completed_agents_buf;

  for (int i = 0; i < sub_steps; ++i) {
    auto ctx = MakePhysicsContext(static_cast<uint32_t>(current_sim_time_));
    ctx.completed_agents_out = &completed_agents_buf;

    kin_system_.AdvanceKinematics(actual_dt, ctx);
    kin_system_.ProcessTransitions(ctx);
    current_sim_time_ += actual_dt;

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
          const double completed_time = static_cast<double>(real_time);
          completed_travel_time_sec_ += completed_time;
          completed_travel_time_sq_sec2_ += completed_time * completed_time;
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
    if (ctx.strict_cap_enabled && i + 1 == sub_steps && dt > 0.0f) {
      // Проверяем дедлок после обычных переходов и допуска на дорогу.
      ctx.current_time_sec = static_cast<uint32_t>(current_sim_time_);
      ctx.strict_cap_cycle_detected = StrictSoDetectWaitForCycle();
      if (ctx.strict_cap_cycle_detected)
        strict_so_cap_cycle_ticks_.fetch_add(1, std::memory_order_relaxed);
      kin_system_.ProcessStrictCap(dt, ctx);
    }
  }

  // Пустой путь физического агента — нарушение состояния, не скрытый финиш.
  uint32_t total_pool = static_cast<uint32_t>(agent_pool_.status.size());
  for (uint32_t i = 0; i < total_pool; ++i) {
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
  while (sim_sec > last_mpr_tick_sim_sec_) {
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
    DispatchReplayDueEvents();
  }
  // Phase 2.5: Diurnal Active Volume Control & Zero-Teleportation Trip Chaining
  if (diurnal_profile_enabled_.load() && !demand_tape_replay_) {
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

  const uint32_t old_slot_120 =
      static_cast<uint32_t>(old_sim_time) /
      router::control::RouterManager::kOracleFieldUpdateIntervalSec;
  const uint32_t new_slot_120 =
      static_cast<uint32_t>(new_sim_time) /
      router::control::RouterManager::kOracleFieldUpdateIntervalSec;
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
  std::vector<router::control::ForecastEdge> edges(edge_count);
  const auto* attrs = router_manager_.get_edge_attributes_ptr();
  if (!attrs) {
    ++forecast_invalid_count_;
    forecast_last_invalid_reason_ = "Отсутствуют обязательные атрибуты физических сегментов";
    router_manager_.InvalidateForecast(forecast_last_invalid_reason_);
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
    router_manager_.InvalidateForecast(forecast_last_invalid_reason_);
    return;
  }
  if (router_manager_.PublishForecast(std::move(snapshot))) {
    ++forecast_publish_count_;
    forecast_last_invalid_reason_.clear();
    router_manager_.ServiceTemporalPolicyMaintenance(static_cast<double>(current_sim_time_));
  } else {
    ++forecast_publish_failure_count_;
    forecast_last_invalid_reason_ = "RouterManager отклонил снимок прогноза";
    router_manager_.InvalidateForecast(forecast_last_invalid_reason_);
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

void TrafficEngine::DispatchReplayDueEvents() {
  if (!demand_tape_replay_) return;
  mpr_requests_buffer_.clear();

  while (demand_tape_tape_index_ < demand_tape_.events.size() &&
         demand_tape_.events[demand_tape_tape_index_].due_time_sec <= current_sim_time_) {
    const size_t event_index = demand_tape_tape_index_++;
    const auto& event = demand_tape_.events[event_index];
    ++demand_tape_due_events_;
    ++requested_trips_;
    if (event.agent_id >= agent_pool_.Size())
      throw std::runtime_error("logical agent_id demand tape вне пула");
    demand_tape_backlog_[event.agent_id].push_back(event_index);
  }

  for (uint32_t id = 0; id < agent_pool_.Size(); ++id) {
    auto& queue = demand_tape_backlog_[id];
    if (queue.empty()) continue;

    // Новый immutable event запускается только после завершения предыдущей
    // поездки этого логического агента. Его due_time никогда не сдвигается.
    const bool busy = agent_pool_.is_waiting_route[id] != 0 ||
        waiting_admission_[id] != 0 || agent_pool_.IsActive(id);
    if (busy) continue;
    if (agent_pool_.route_epoch[id] == std::numeric_limits<uint32_t>::max())
      throw std::overflow_error("Исчерпаны эпохи маршрутов при воспроизведении спроса");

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
    request.num_waypoints = static_cast<uint8_t>(event.waypoints.size());
    request.asf = event.asf;
    request.current_time_sec = static_cast<uint32_t>(current_sim_time_);
    for (uint8_t w = 0; w < request.num_waypoints; ++w)
      request.waypoints[w] = event.waypoints[w];
    mpr_requests_buffer_.push_back(request);
    ++demand_tape_dispatched_events_;
  }

  if (!mpr_requests_buffer_.empty()) {
    mpr_ep_->Send(mpr_requests_buffer_);
    mpr_requests_buffer_.clear();
  }
}

void TrafficEngine::RegisterRerouteRequests(std::span<RouteRequest> requests) {
  for (auto& req : requests) {
    const uint32_t id = req.agent_id;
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
  while (mpr_ep_->Receive(incoming_resps)) {
    for (const auto &r : incoming_resps) {
      if (r.agent_id >= num_agents_ ||
          r.epoch != agent_pool_.route_epoch[r.agent_id] ||
          agent_pool_.is_waiting_route[r.agent_id] == 0) {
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
        } else {
          QueueRerouteRetry(id, r.epoch);
        }
        continue;
      }

      if (initial && !router_manager_.get_edge_attributes_ptr()) {
        ++total_failed_routes_;
        agent_pool_.is_waiting_route[id] = 0;
        agent_pool_.status[id] = data_provider::AgentStatus::INACTIVE;
        continue;
      }

      if (initial) {
        route_arena_.UpdateRoute(id, {r.path.data(), r.path_len},
            {r.edge_etas_sec.data(), r.path_len}, {r.edge_exits_sec.data(), r.path_len});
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
  AdmitWaitingAgents();
}

void TrafficEngine::AdmitWaitingAgents() {
  // Порядок ID воспроизводим внутри очереди. Занятый origin не блокирует другие.
  std::sort(admission_queue_.begin(), admission_queue_.end());
  size_t remaining = 0;
  for (const uint32_t id : admission_queue_) {
    if (!waiting_admission_[id]) continue;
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
    const uint32_t capacity = std::max(1u, router_manager_.get_edge_physical_capacity(first_edge));
    if (live_edge_volumes_[first_edge] >= capacity) {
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
    if (telemetry_worker_)
      telemetry_worker_->SendEvent(common::net::EventType::SPAWN, id, route);
  }
  admission_queue_.resize(remaining);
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
  c.waiting_in_queue = static_cast<uint32_t>(agent_pool_.spillback_wait_queue.size());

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
          st == data_provider::AgentStatus::ACTIVE_QUEUE) {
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
  return static_cast<uint32_t>(agent_pool_.spillback_wait_queue.size());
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
      strict_cap_hold_capacity_, queue_edge_volumes_.get());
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

  // Подсистема противодействия заторам и дедлокам
  ctx.deadlock_mitigation_enabled = hub_scenario_mgr_.GetDeadlockMitigationEnabled();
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

  return ctx;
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

} // namespace traffic::core
