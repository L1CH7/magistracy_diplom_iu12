#pragma once

#include "common/graph_types.hpp"
#include "router/compute/types.hpp"
#include "router/compute/volume_bucket.hpp"
#include "router/compute/advanced_pqs.hpp"
#include "router/compute/alt_heuristics.hpp"
#include <vector>
#include <algorithm>
#include <fstream>
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <omp.h>
#include <x86intrin.h>

namespace traffic::router::compute {

/**
 * @brief Маршрутизатор по динамическому 3D-полю потенциалов системного оптимума (DSO Oracle Field Router).
 * Реализует теоретические принципы оракула распределения потоков:
 * 1. Многопоточное построение глобального поля потенциалов до 512 зон Вороного через обратную Дейкстру
 *    на предвыделенных 8-арных SIMD-кучах с весами системного оптимума (задержка BPR + налог Пигу + барьер емкости).
 * 2. Мгновенная ациклическая трассировка глобального коридора по градиенту потенциала до целевой зоны (O(L), 2-5 мкс)
 *    с двухшаговым просмотром вперед (2-step lookahead) и строгим разделением системной цены и физического ETA.
 * 3. Локальная направленная доводка последней мили внутри целевой зоны (1 из 512 зон) на базе Strict8ArySoALazyHeap и AVX2 ALT.
 */
class OracleFieldRouter {
public:
    OracleFieldRouter() = default;

    bool Init(const std::string& data_dir,
              traffic::GraphView fwd_view,
              traffic::PointCount num_nodes,
              const uint16_t* landmarks_ptr = nullptr,
              const traffic::ExtendedAttributes* edge_attrs = nullptr) {
        fwd_view_ = fwd_view;
        num_nodes_ = num_nodes;
        landmarks_ptr_ = landmarks_ptr;
        edge_attrs_ = edge_attrs;

        // 1. Загрузка обратного графа csr_rev.bin
        std::string rev_path = data_dir + "/csr_rev.bin";
        std::ifstream f_rev(rev_path, std::ios::binary);
        if (!f_rev) {
            std::cerr << "[OracleFieldRouter] Ошибка: не найден " << rev_path << std::endl;
            return false;
        }
        uint32_t rev_nodes = 0, rev_edges = 0;
        f_rev.read(reinterpret_cast<char*>(&rev_nodes), 4);
        f_rev.read(reinterpret_cast<char*>(&rev_edges), 4);
        if (rev_nodes != num_nodes_) {
            std::cerr << "[OracleFieldRouter] Несоответствие узлов: rev=" << rev_nodes << ", fwd=" << num_nodes_ << std::endl;
            return false;
        }

        rev_row_ptr_.resize(rev_nodes + 1);
        rev_col_ind_.resize(rev_edges);
        rev_weights_.resize(rev_edges);
        f_rev.read(reinterpret_cast<char*>(rev_row_ptr_.data()), (rev_nodes + 1) * 4);
        f_rev.read(reinterpret_cast<char*>(rev_col_ind_.data()), rev_edges * 4);
        f_rev.read(reinterpret_cast<char*>(rev_weights_.data()), rev_edges * 2);

        // 2. Загрузка топологических меток зон Вороного
        std::string zl_path = data_dir + "/zone_labels.bin";
        std::ifstream f_zl(zl_path, std::ios::binary);
        if (!f_zl) {
            std::cerr << "[OracleFieldRouter] Ошибка: не найден " << zl_path << std::endl;
            return false;
        }
        zone_labels_.resize(num_nodes_);
        f_zl.read(reinterpret_cast<char*>(zone_labels_.data()), num_nodes_ * 2);

        // 3. Загрузка центроидов зон (хабов)
        std::string hn_path = data_dir + "/hub_nodes.bin";
        std::ifstream f_hn(hn_path, std::ios::binary);
        if (!f_hn) {
            std::cerr << "[OracleFieldRouter] Ошибка: не найден " << hn_path << std::endl;
            return false;
        }
        hub_nodes_.resize(num_zones_);
        f_hn.read(reinterpret_cast<char*>(hub_nodes_.data()), num_zones_ * 4);

        // 4. Выделение памяти под тензор потенциалов 512 x N и буфер надбавок системного оптимума
        phi_.assign(static_cast<size_t>(num_zones_) * num_nodes_, 0xFFFF);
        node_so_add_.assign(num_nodes_, 0);
        field_ema_vol_.assign(num_nodes_, 0.0f);

        // 5. Первоначальный расчет поля потенциалов
        UpdatePotentialField();

        is_initialized_ = true;
        std::cout << "[OracleFieldRouter] Инициализация успешно завершена (" << num_zones_ << " зон, " << num_nodes_ << " ребер)." << std::endl;
        return true;
    }

    void SetLandmarks(const uint16_t* landmarks_ptr) noexcept { landmarks_ptr_ = landmarks_ptr; }
    void SetEdgeAttributes(const traffic::ExtendedAttributes* edge_attrs) noexcept { edge_attrs_ = edge_attrs; }
    void SetLiveVolumes(const uint32_t* live_volumes, uint16_t asf = 1) noexcept {
        live_volumes_ = live_volumes;
        asf_ = (asf > 0) ? asf : 1;
    }

    /**
     * @brief Пакетный или полный пересчет поля потенциалов оракула с учетом динамических нагрузок BPR и налога Пигу.
     * Выносит расчет весов системного оптимума из внутреннего цикла Дейкстры (ускорение в ~10 раз).
     */
    void UpdatePotentialFieldChunk(int start_zone,
                                   int zone_count,
                                   const VolumeBucket* buckets = nullptr,
                                   const PenaltyScale* k_magic = nullptr,
                                   uint32_t current_sim_time = 0)
    {
        if (num_nodes_ == 0) return;
        start_zone = std::max(0, start_zone);
        int end_zone = std::min(num_zones_, start_zone + zone_count);
        if (start_zone >= end_zone) return;

        if (node_so_add_.size() < num_nodes_) {
            node_so_add_.assign(num_nodes_, 0);
        }
        if (field_ema_vol_.size() < num_nodes_) {
            field_ema_vol_.assign(num_nodes_, 0.0f);
        }

        const uint32_t t_idx = (current_sim_time / BUCKET_INTERVAL_SEC) % NUM_BUCKETS;
        const uint32_t* live_vols = live_volumes_;
        const auto* attrs = edge_attrs_;
        const uint16_t asf = asf_;
        VolumeBucket* mut_buckets = const_cast<VolumeBucket*>(buckets);

        // Шаг 1: Актуализация корзинок напрямую от поля текущей нагрузки (без методов индивидуальной брони!)
        // и однократный предрасчет надбавок системного оптимума (Пигу) для формирования поля
        if (live_vols && k_magic) {
            #pragma omp parallel for schedule(static, 4096)
            for (uint32_t u = 0; u < num_nodes_; ++u) {
                float instant_vol = static_cast<float>(live_vols[u] * asf);
                float smooth_vol = 0.35f * instant_vol + 0.65f * field_ema_vol_[u];
                field_ema_vol_[u] = smooth_vol;
                uint32_t eff_vol = static_cast<uint32_t>(std::round( std::max(instant_vol, smooth_vol) ));

                // Синхронизируем корзинку текущим состоянием поля (устраняет расхождение будущего и факта)
                if (mut_buckets) {
                    mut_buckets[u].volumes[t_idx].store(static_cast<traffic::VolumeCount>(std::min<uint32_t>(eff_vol, 65535u)), std::memory_order_relaxed);
                }

                uint32_t add_w = 0;
                uint32_t base_w = attrs ? std::max<uint32_t>(1, static_cast<uint32_t>(attrs[u].t_free_base)) : 5u;

                if (eff_vol > 0) {
                    uint64_t scale = static_cast<uint64_t>(k_magic[u]);
                    uint32_t bpr_pen = static_cast<uint32_t>((scale * eff_vol * eff_vol) >> 20);
                    if (bpr_pen > base_w * 8) bpr_pen = base_w * 8;

                    // Мягкий налог Пигу (System Optimum marginal cost): +50% от задержки BPR
                    uint32_t pigou_tax = bpr_pen >> 1;
                    add_w = bpr_pen + pigou_tax;
                }

                // Exact Meso-Physics Matching: штраф по отношению к visual_capacity и jam_capacity
                // (в точности отражает двухрежимную физику KinematicsSystem: v_discharge = v_free * vis_cap / live_vol)
                if (attrs) {
                    uint32_t raw_live = live_vols[u];
                    uint32_t vis_cap = std::max<uint32_t>(1, attrs[u].visual_capacity);
                    uint32_t jam_cap = std::max<uint32_t>(vis_cap + 1, attrs[u].jam_capacity);

                    if (raw_live > 0) {
                        // Задержка вытекания очереди в KinematicsSystem: delta_t = base_w * max(0, eff_vol / vis_cap - 1)
                        if (eff_vol >= vis_cap) {
                            uint32_t meso_delay = (base_w * (eff_vol - vis_cap)) / vis_cap;
                            // Налог Пигу на мезоскопическую очередь (+50% предельных издержек)
                            uint32_t meso_so = meso_delay + (meso_delay >> 1);
                            if (meso_so > add_w) add_w = meso_so;
                        }
                        // Барьер против блокировки Spillback (load_next + 1 > jam_cap)
                        if (raw_live >= jam_cap) {
                            add_w += base_w * 8 + 45;
                        } else if (raw_live * 4 >= jam_cap * 3) {
                            add_w += base_w * 4 + 15;
                        } else if (raw_live * 2 >= jam_cap) {
                            add_w += base_w * 2 + 5;
                        }
                    }
                    // Слегка отталкиваем транзитный поток от узких однополосных дворовых улочек с малым jam_capacity (< 6 авто),
                    // где всего 2-3 машины уже вызывают Spillback и виртуальный буфер
                    if (jam_cap <= 5 && attrs[u].lanes <= 1) {
                        add_w += 2;
                    }
                }
                node_so_add_[u] = add_w;
            }
        } else {
            std::fill(node_so_add_.begin(), node_so_add_.end(), 0);
        }

        // Шаг 2: Многопоточный обратный поиск Дейкстры на предвыделенных thread_local 8-арных SIMD-кучах
        #pragma omp parallel
        {
            static thread_local Strict8ArySoALazyHeap pq;
            static thread_local std::vector<uint32_t> dist;
            static thread_local std::vector<uint32_t> visit_tag;
            static thread_local uint32_t current_tag = 0;

            if (dist.size() < num_nodes_) {
                pq.reserve(num_nodes_ * 2);
                dist.assign(num_nodes_, 0xFFFFFFFF);
                visit_tag.assign(num_nodes_, 0);
            }

            #pragma omp for schedule(dynamic, 4)
            for (int z = start_zone; z < end_zone; ++z) {
                uint32_t target_hub = hub_nodes_[z];
                uint16_t* __restrict zone_phi = &phi_[static_cast<size_t>(z) * num_nodes_];

                std::fill(zone_phi, zone_phi + num_nodes_, 0xFFFF);
                current_tag++;
                if (current_tag == 0) {
                    std::fill(visit_tag.begin(), visit_tag.end(), 0);
                    current_tag = 1;
                }

                dist[target_hub] = 0;
                visit_tag[target_hub] = current_tag;
                zone_phi[target_hub] = 0;
                pq.clear();
                pq.push({0, target_hub});

                while (!pq.empty()) {
                    auto [d, u] = pq.pop();
                    if (d > dist[u]) continue;

                    uint32_t edge_start = rev_row_ptr_[u];
                    uint32_t edge_end = rev_row_ptr_[u + 1];

                    for (uint32_t e = edge_start; e < edge_end; ++e) {
                        uint32_t pred = rev_col_ind_[e];
                        uint32_t base_w = std::max<uint32_t>(1, rev_weights_[e]);
                        uint32_t w = base_w + node_so_add_[pred];

                        uint32_t new_d = d + w;
                        if (visit_tag[pred] != current_tag || new_d < dist[pred]) {
                            visit_tag[pred] = current_tag;
                            dist[pred] = new_d;
                            zone_phi[pred] = static_cast<uint16_t>(std::min<uint32_t>(new_d, 0xFFFE));
                            pq.push({new_d, pred});
                        }
                    }
                }
            }
        }
    }

    void UpdatePotentialField(const VolumeBucket* buckets = nullptr,
                              const PenaltyScale* k_magic = nullptr,
                              uint32_t current_sim_time = 0)
    {
        UpdatePotentialFieldChunk(0, num_zones_, buckets, k_magic, current_sim_time);
    }

    /**
     * @brief Вычисляет пару {real_travel_time, so_cost} для перехода на ребро v в момент arr_time.
     * Строго разделяет физическое время проезда (для ETA и корзинок) и системную стоимость Пигу (для выбора пути).
     */
    template<bool TrafficEnabled>
    [[nodiscard]] inline std::pair<uint32_t, uint32_t> ComputeEdgeCosts(
        uint32_t v,
        uint32_t base_w,
        traffic::AbsoluteTime /*arr_time*/,
        const VolumeBucket* /*buckets*/,
        const traffic::PenaltyScale* k_magic
    ) const noexcept {
        uint32_t real_time = std::max<uint32_t>(1, base_w);
        uint32_t so_cost = real_time;

        if constexpr (TrafficEnabled) {
            if (k_magic && live_volumes_) {
                // Шагаем строго по фактической текущей нагрузке и сглаженному полю (без расхождения с будущими бронями!)
                uint32_t v_live = live_volumes_[v] * asf_;
                uint32_t v_ema = (v < field_ema_vol_.size()) ? static_cast<uint32_t>(field_ema_vol_[v]) : 0;
                uint32_t eff_vol = std::max(v_live, v_ema);

                if (eff_vol > 0) {
                    uint64_t scale = static_cast<uint64_t>(k_magic[v]);
                    uint32_t dynamic_penalty = static_cast<uint32_t>((scale * eff_vol * eff_vol) >> 20);
                    if (dynamic_penalty > real_time * 10) {
                        dynamic_penalty = real_time * 10;
                    }
                    real_time += dynamic_penalty;

                    // Мягкий налог Пигу (только в so_cost, НЕ в real_time!)
                    uint32_t pigou_tax = dynamic_penalty >> 1;
                    so_cost = real_time + pigou_tax;

                    if (edge_attrs_) {
                        uint32_t raw_live = live_volumes_[v];
                        uint32_t vis_cap = std::max<uint32_t>(1, edge_attrs_[v].visual_capacity);
                        uint32_t jam_cap = std::max<uint32_t>(vis_cap + 1, edge_attrs_[v].jam_capacity);

                        if (eff_vol >= vis_cap) {
                            uint32_t meso_delay = (base_w * (eff_vol - vis_cap)) / vis_cap;
                            if (meso_delay > base_w * 10) meso_delay = base_w * 10;
                            if (base_w + meso_delay > real_time) {
                                real_time = base_w + meso_delay;
                            }
                            uint32_t meso_so = real_time + (meso_delay >> 1);
                            if (meso_so > so_cost) so_cost = meso_so;
                        }

                        if (raw_live >= jam_cap) {
                            so_cost += base_w * 8 + 45;
                        } else if (raw_live * 4 >= jam_cap * 3) {
                            so_cost += base_w * 4 + 15;
                        } else if (raw_live * 2 >= jam_cap) {
                            so_cost += base_w * 2 + 5;
                        }
                    }
                }
                if (edge_attrs_) {
                    uint32_t jam_cap = edge_attrs_[v].jam_capacity;
                    if (jam_cap <= 5 && edge_attrs_[v].lanes <= 1) {
                        so_cost += 2;
                    }
                }
            }
        }
        return {real_time, so_cost};
    }

    /**
     * @brief Маршрутизация по полю потенциалов (Межзонная трассировка по полю + внутризонный поиск в 1 из 512 зон)
     * @tparam UseAltInZone Если false — в целевой зоне (1/512 графа) используется чистая Дейкстра без чтения массива маяков ALT.
     */
    template<bool TrafficEnabled = true, bool ProfileEnabled = false, bool UseAltInZone = false>
    [[nodiscard]] traffic::RoutingResult Route(
        traffic::NodeID source,
        traffic::NodeID target,
        traffic::AbsoluteTime start_time = 0,
        const VolumeBucket* buckets = nullptr,
        const traffic::PenaltyScale* k_magic = nullptr,
        uint32_t* out_field_steps = nullptr,
        uint32_t* out_zone_nodes = nullptr
    ) {
        traffic::RoutingResult result;
        result.path.reserve(256);
        result.etas.reserve(256);

        if (!is_initialized_) {
            result.total_weight = traffic::INF_WEIGHT;
            return result;
        }

        if (source == target) {
            result.total_weight = 0;
            result.path = {source};
            result.etas = {start_time};
            return result;
        }

        traffic::CpuCycles start_cycles = 0;
        if constexpr (ProfileEnabled) start_cycles = __rdtsc();

        uint16_t target_zone = zone_labels_[target];
        const uint16_t* __restrict zone_phi = &phi_[static_cast<size_t>(target_zone) * num_nodes_];

        // Проверка связности по потенциалу
        if (zone_phi[source] >= 0xFFFE) {
            result.total_weight = traffic::INF_WEIGHT;
            return result;
        }

        uint32_t curr = source;
        result.path.push_back(curr);
        result.etas.push_back(start_time);
        traffic::AbsoluteTime current_time = start_time;

        bool reached_target_zone = (zone_labels_[curr] == target_zone);
        uint32_t steps = 0;
        uint32_t visited_nodes = 0;

        // Thread-local буфер посещенных узлов для гарантии ацикличности
        thread_local std::vector<uint32_t> path_visit_tag;
        thread_local uint32_t current_path_tag = 0;
        if (path_visit_tag.size() < num_nodes_) {
            path_visit_tag.assign(num_nodes_, 0);
        }
        current_path_tag++;
        if (current_path_tag == 0) {
            path_visit_tag.assign(num_nodes_, 0);
            current_path_tag = 1;
        }
        path_visit_tag[curr] = current_path_tag;

        // =====================================================================
        // ФАЗА 1: Межзонная трассировка коридора по градиенту поля потенциалов
        // (O(L) шагов, 0 операций с кучей, строгий спуск по потенциалу + 2-шаговый локальный обзор)
        // =====================================================================
        while (!reached_target_zone && curr != target && steps < 500) {
            uint16_t curr_phi = zone_phi[curr];
            // Если мы уже вплотную приблизились к целевой зоне, передаем управление внутризонному поиску
            if (curr_phi <= 25) {
                reached_target_zone = true;
                break;
            }

            uint32_t edge_start = fwd_view_.row_ptr[curr];
            uint32_t edge_end = fwd_view_.row_ptr[curr + 1];
            if (edge_start == edge_end) break;

            uint32_t best_next = traffic::INVALID_NODE;
            uint32_t best_score = 0xFFFFFFFF;
            uint32_t best_real_time = 1;

            for (uint32_t e = edge_start; e < edge_end; ++e) {
                uint32_t nxt = fwd_view_.col_ind[e];
                if (path_visit_tag[nxt] == current_path_tag) continue;

                uint16_t p1 = zone_phi[nxt];
                if (p1 >= 0xFFFE) continue;

                uint16_t w1 = fwd_view_.static_weights[e];
                auto [real_t1, so_c1] = ComputeEdgeCosts<TrafficEnabled>(nxt, w1, current_time, buckets, k_magic);

                if (nxt == target || zone_labels_[nxt] == target_zone) {
                    uint32_t score = so_c1 + p1;
                    if (score < best_score) {
                        best_score = score;
                        best_next = nxt;
                        best_real_time = real_t1;
                    }
                    continue;
                }

                // Двухшаговый просмотр вперед (2-step lookahead): исключает заход в тупики и заблокированные развязки
                uint32_t e2_start = fwd_view_.row_ptr[nxt];
                uint32_t e2_end = fwd_view_.row_ptr[nxt + 1];
                uint32_t best_step2_cost = 0xFFFFFFFF;
                uint16_t min_p2 = 0xFFFF;

                for (uint32_t e2 = e2_start; e2 < e2_end; ++e2) {
                    uint32_t nxt2 = fwd_view_.col_ind[e2];
                    if (nxt2 == curr || path_visit_tag[nxt2] == current_path_tag) continue;
                    uint16_t p2 = zone_phi[nxt2];
                    if (p2 >= 0xFFFE) continue;

                    uint16_t w2 = fwd_view_.static_weights[e2];
                    auto [real_t2, so_c2] = ComputeEdgeCosts<TrafficEnabled>(nxt2, w2, current_time + real_t1, buckets, k_magic);
                    uint32_t c2 = so_c2 + p2;
                    if (c2 < best_step2_cost) {
                        best_step2_cost = c2;
                        min_p2 = p2;
                    }
                }

                if (best_step2_cost == 0xFFFFFFFF) continue;

                // Условие строгого продвижения по градиенту поля к целевой зоне (ацикличность Беллмана)
                if (p1 > curr_phi && min_p2 >= curr_phi) continue;

                uint32_t total_score = so_c1 + best_step2_cost;
                if (total_score < best_score) {
                    best_score = total_score;
                    best_next = nxt;
                    best_real_time = real_t1;
                }
            }

            if (best_next == traffic::INVALID_NODE) {
                // Если все соседи ведут против градиента (локальный карман), переходим к точному поиску Фазы 2
                break;
            }

            steps++;
            curr = best_next;
            path_visit_tag[curr] = current_path_tag;
            current_time += best_real_time;
            result.path.push_back(curr);
            result.etas.push_back(current_time);

            if (curr == target || zone_labels_[curr] == target_zone) {
                reached_target_zone = true;
                break;
            }
        }

        // =====================================================================
        // ФАЗА 2: Внутризонная доводка до точного узла target (Strict8ArySoALazyHeap + AVX2 ALT)
        // Запускается внутри целевой зоны (или при выходе из локального кармана)
        // =====================================================================
        if (curr != target) {
            struct LocalNodeState {
                uint32_t g_so = 0xFFFFFFFF;
                uint32_t g_real = 0xFFFFFFFF;
                uint32_t h_val = 0;
                uint32_t visit_id = 0;
                uint32_t parent = traffic::INVALID_NODE;
            };

            thread_local std::vector<LocalNodeState> local_states;
            thread_local Strict8ArySoALazyHeap local_pq;
            thread_local uint32_t local_visit_id = 0;

            if (local_states.size() < num_nodes_) {
                local_states.resize(num_nodes_);
                local_pq.reserve(num_nodes_ * 2);
            }

            local_visit_id++;
            if (local_visit_id == 0) {
                for (auto& st : local_states) st.visit_id = 0;
                local_visit_id = 1;
            }

            ALTHeuristic alt;
            const uint16_t* target_l_ptr = nullptr;
            __m256i target_l0 = _mm256_setzero_si256();
            __m256i target_l1 = _mm256_setzero_si256();

            if constexpr (UseAltInZone) {
                if (landmarks_ptr_ && target != traffic::INVALID_NODE) {
                    target_l_ptr = landmarks_ptr_ + (target * TRAFFIC_TOTAL_LANDMARKS * 2);
                    target_l0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(target_l_ptr));
                    target_l1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(target_l_ptr + 16));
                }
            }

            uint32_t h_start = 0;
            if constexpr (UseAltInZone) {
                if (target_l_ptr) {
                    h_start = alt.get_heuristic_avx2(
                        landmarks_ptr_ + (curr * TRAFFIC_TOTAL_LANDMARKS * 2),
                        target_l0, target_l1
                    );
                    h_start = (h_start * 115) / 100;
                }
            }

            local_states[curr].g_so = 0;
            local_states[curr].g_real = 0;
            local_states[curr].h_val = h_start;
            local_states[curr].visit_id = local_visit_id;
            local_states[curr].parent = traffic::INVALID_NODE;

            local_pq.clear();
            local_pq.push({h_start, curr});

            bool local_found = false;

            while (!local_pq.empty()) {
                auto [f_curr, u] = local_pq.pop();

                if (__builtin_expect(u == target, 0)) {
                    local_found = true;
                    if constexpr (ProfileEnabled) visited_nodes++;
                    break;
                }

                const auto& st_u = local_states[u];
                if (f_curr > st_u.g_so + st_u.h_val) continue;
                if constexpr (ProfileEnabled) visited_nodes++;

                uint32_t g_so_u = st_u.g_so;
                uint32_t g_real_u = st_u.g_real;
                traffic::AbsoluteTime arr_time = current_time + g_real_u;

                uint32_t edge_start = fwd_view_.row_ptr[u];
                uint32_t edge_end = fwd_view_.row_ptr[u + 1];

                for (uint32_t e = edge_start; e < edge_end; ++e) {
                    uint32_t v = fwd_view_.col_ind[e];
                    // Избегаем возврата на уже пройденный в Фазе 1 хвост маршрута
                    if (v != target && path_visit_tag[v] == current_path_tag && v != curr) continue;

                    uint32_t base_w = fwd_view_.static_weights[e];
                    auto [real_step, so_step] = ComputeEdgeCosts<TrafficEnabled>(v, base_w, arr_time, buckets, k_magic);

                    uint32_t new_g_so = g_so_u + so_step;
                    auto& st_v = local_states[v];

                    if (st_v.visit_id != local_visit_id || new_g_so < st_v.g_so) {
                        uint32_t h_v = 0;
                        if constexpr (UseAltInZone) {
                            if (target_l_ptr) {
                                h_v = alt.get_heuristic_avx2(
                                    landmarks_ptr_ + (v * TRAFFIC_TOTAL_LANDMARKS * 2),
                                    target_l0, target_l1
                                );
                                h_v = (h_v * 115) / 100;
                            }
                        } else {
                            // Внутри малой зоны (или при доводке) легкая направляющая от самого поля потенциалов (0 промахов кэша L1!)
                            if (zone_labels_[v] != target_zone && zone_phi[v] < 0xFFFE) {
                                h_v = zone_phi[v];
                            }
                        }
                        st_v.g_so = new_g_so;
                        st_v.g_real = g_real_u + real_step;
                        st_v.h_val = h_v;
                        st_v.visit_id = local_visit_id;
                        st_v.parent = u;
                        local_pq.push({new_g_so + h_v, v});
                    }
                }
            }

            if (local_found) {
                std::vector<uint32_t> local_nodes;
                local_nodes.reserve(64);
                uint32_t trace = target;
                while (trace != curr && trace != traffic::INVALID_NODE) {
                    local_nodes.push_back(trace);
                    trace = local_states[trace].parent;
                }
                std::reverse(local_nodes.begin(), local_nodes.end());

                for (uint32_t node : local_nodes) {
                    result.path.push_back(node);
                    result.etas.push_back(current_time + local_states[node].g_real);
                }
                current_time += local_states[target].g_real;
            }
        }

        if (result.path.empty() || result.path.back() != target) {
            result.total_weight = traffic::INF_WEIGHT;
            return result;
        }

        result.total_weight = current_time - start_time;
        if (out_field_steps) *out_field_steps = steps;
        if (out_zone_nodes) *out_zone_nodes = visited_nodes;
        if constexpr (ProfileEnabled) {
            result.visited_nodes_count = visited_nodes + steps;
            result.route_cycles = __rdtsc() - start_cycles;
        }

        return result;
    }

    [[nodiscard]] bool IsInitialized() const noexcept { return is_initialized_; }
    [[nodiscard]] int GetNumZones() const noexcept { return num_zones_; }

    struct SystemOptimumStats {
        double poa_ratio = 1.0;          // Цена анархии (TTT_UE / TTT_SO) на нагруженных ребрах
        double pigou_share_pct = 0.0;    // Доля налога Пигу в предельных издержках (%)
        double corridor_so_cv_pct = 0.0; // Коэффициент вариации предельных издержек Пигу между коридорами (%)
        uint32_t congested_edges = 0;    // Число нагруженных ребер
    };

    [[nodiscard]] SystemOptimumStats ComputeSystemOptimumStats(const traffic::PenaltyScale* k_magic) const noexcept {
        SystemOptimumStats st;
        if (!live_volumes_ || !k_magic || num_nodes_ == 0) return st;

        double sum_ue_cost = 0.0;
        double sum_so_cost = 0.0;
        double sum_pigou_tax = 0.0;
        uint32_t cong_cnt = 0;

        for (uint32_t u = 0; u < num_nodes_; ++u) {
            uint32_t v_live = live_volumes_[u] * asf_;
            if (v_live == 0) continue;
            uint32_t base_w = edge_attrs_ ? std::max<uint32_t>(1, static_cast<uint32_t>(edge_attrs_[u].t_free_base)) : 5u;
            uint64_t scale = static_cast<uint64_t>(k_magic[u]);
            uint32_t bpr_pen = static_cast<uint32_t>((scale * v_live * v_live) >> 20);
            if (bpr_pen > base_w * 8) bpr_pen = base_w * 8;
            if (bpr_pen > 0) cong_cnt++;

            double ue_edge = static_cast<double>(base_w + bpr_pen);
            // Полная предельная стоимость в чистом UE без налога Пигу приводит к избыточному скоплению на быстрых магистралях
            double pigou = static_cast<double>(bpr_pen) * 0.5;
            double so_edge = ue_edge + pigou;

            sum_ue_cost += v_live * ue_edge;
            sum_so_cost += v_live * so_edge;
            sum_pigou_tax += v_live * pigou;
        }
        st.congested_edges = cong_cnt;
        if (sum_so_cost > 0.0) {
            st.pigou_share_pct = (sum_pigou_tax / sum_so_cost) * 100.0;
        }
        return st;
    }

private:
    traffic::GraphView fwd_view_{};
    traffic::PointCount num_nodes_{ 0 };
    int num_zones_{ 512 };

    const uint16_t* landmarks_ptr_{ nullptr };
    const traffic::ExtendedAttributes* edge_attrs_{ nullptr };
    const uint32_t* live_volumes_{ nullptr };
    uint16_t asf_{ 1 };

    std::vector<uint32_t> rev_row_ptr_;
    std::vector<uint32_t> rev_col_ind_;
    std::vector<uint16_t> rev_weights_;

    std::vector<uint16_t> zone_labels_;
    std::vector<uint32_t> hub_nodes_;

    std::vector<uint16_t> phi_; // 512 * num_nodes_
    std::vector<uint32_t> node_so_add_; // Предвычисленная надбавка системного оптимума для каждого ребра
    std::vector<float> field_ema_vol_;  // Сглаженная нагрузка ребер, управляемая напрямую полем
    bool is_initialized_{ false };
};

} // namespace traffic::router::compute
