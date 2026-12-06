#pragma once
#include <chrono>
#include <immintrin.h>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <algorithm>
#include <cassert>
#include <cstring>
#include <type_traits>
#include <vector>
#include "common/graph_types.hpp"
#include "router/compute/priority_queue.hpp"

namespace traffic::router::compute {

template <typename Queue>
[[nodiscard]] inline bool ReserveQueue(Queue& queue, size_t capacity) noexcept {
    if constexpr (std::is_same_v<decltype(queue.reserve(capacity)), bool>) {
        return queue.reserve(capacity);
    } else {
        queue.reserve(capacity);
        return true;
    }
}

template <typename Queue>
[[nodiscard]] inline bool PushQueue(Queue& queue, traffic::PQElement element) noexcept {
    if constexpr (std::is_same_v<decltype(queue.push(element)), bool>) {
        return queue.push(element);
    } else {
        queue.push(element);
        return true;
    }
}
template <typename Queue>
[[nodiscard]] inline bool QueueOverflowed(const Queue& queue) noexcept {
    if constexpr (requires { queue.overflowed(); }) {
        return queue.overflowed();
    } else {
        return false;
    }
}

/**
 * @brief STRICT 8-ARY SoA LAZY HEAP (AVX2-Masked SoA Heap with O(1) clear)
 */
class alignas(64) Strict8ArySoALazyHeap {
    static constexpr uint32_t WEIGHT_OFFSET = 15;
    static constexpr uint32_t ELEMENT_OFFSET = 7;
public:
    Strict8ArySoALazyHeap() : size_(0), cap_(0), weights_(nullptr), elements_(nullptr), raw_w_(nullptr), raw_e_(nullptr), overflowed_(false) {}
    ~Strict8ArySoALazyHeap() { if (raw_w_) std::free(raw_w_); if (raw_e_) std::free(raw_e_); }
    Strict8ArySoALazyHeap(const Strict8ArySoALazyHeap&) = delete;
    Strict8ArySoALazyHeap& operator=(const Strict8ArySoALazyHeap&) = delete;

    bool reserve(size_t cap) {
        if (cap <= cap_) return true;
        constexpr size_t kMaxCapacity = std::numeric_limits<uint32_t>::max() - 31ull;
        if (cap > kMaxCapacity) return false;
        const size_t new_cap = (cap + 31) & ~size_t{31};
        constexpr size_t kMaxBytes = std::numeric_limits<size_t>::max();
        if (new_cap > kMaxBytes - WEIGHT_OFFSET - 64 ||
            new_cap > kMaxBytes - ELEMENT_OFFSET - 64) return false;
        const size_t weight_entries = new_cap + WEIGHT_OFFSET + 64;
        const size_t element_entries = new_cap + ELEMENT_OFFSET + 64;
        if (weight_entries > (kMaxBytes - 63) / sizeof(traffic::PathWeight) ||
            element_entries > (kMaxBytes - 63) / sizeof(traffic::PQElement)) return false;
        const size_t weight_bytes = (weight_entries * sizeof(traffic::PathWeight) + 63) & ~size_t{63};
        const size_t element_bytes = (element_entries * sizeof(traffic::PQElement) + 63) & ~size_t{63};
        auto* new_raw_w = static_cast<traffic::PathWeight*>(std::aligned_alloc(64, weight_bytes));
        auto* new_raw_e = static_cast<traffic::PQElement*>(std::aligned_alloc(64, element_bytes));
        if (!new_raw_w || !new_raw_e) {
            std::free(new_raw_w);
            std::free(new_raw_e);
            return false;
        }
        std::fill(new_raw_w, new_raw_w + weight_bytes / sizeof(traffic::PathWeight), 0xFFFFFFFF);
        std::free(raw_w_);
        std::free(raw_e_);
        cap_ = new_cap;
        raw_w_ = new_raw_w;
        raw_e_ = new_raw_e;
        weights_ = raw_w_ + WEIGHT_OFFSET;
        elements_ = raw_e_ + ELEMENT_OFFSET;
        size_ = 0;
        overflowed_ = false;
        return true;
    }
    inline void clear() noexcept {
        size_ = 0;
        overflowed_ = false;
    }
    inline bool push(traffic::PQElement el) noexcept {
        if (size_ >= cap_) {
            overflowed_ = true;
            return false;
        }
        uint32_t idx = size_++;
        traffic::PathWeight ew = el.weight << 3;
        while (idx > 0) {
            uint32_t p = (idx - 1) >> 3;
            if ((weights_[p] >> 3) <= el.weight) break;
            weights_[idx] = (weights_[p] & ~7) | ((idx - 1) & 7);
            elements_[idx] = elements_[p];
            idx = p;
        }
        weights_[idx] = ew | (idx ? ((idx - 1) & 7) : 0);
        elements_[idx] = el;
        return true;
    }
    inline traffic::PQElement pop() noexcept {
        traffic::PQElement top = elements_[0];
        if (__builtin_expect(--size_ == 0, 0)) { return top; }
        traffic::PathWeight lw = weights_[size_] >> 3; 
        traffic::PQElement le = elements_[size_];
        uint32_t idx = 0;
        
        while (true) {
            uint32_t first = (idx << 3) + 1;
            if (__builtin_expect(first >= size_, 0)) break;
            
            __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&weights_[first]));
            
            if (first + 8 > size_) {
                const __m256i v_offsets = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
                const __m256i inf = _mm256_set1_epi32(0xFFFFFFFF);
                const __m256i v_size = _mm256_set1_epi32(size_);
                __m256i v_first = _mm256_set1_epi32(first);
                __m256i v_indices = _mm256_add_epi32(v_first, v_offsets);
                __m256i mask = _mm256_cmpgt_epi32(v_size, v_indices);
                v = _mm256_blendv_epi8(inf, v, mask);
            }
            
            __m256i p1 = _mm256_permute2x128_si256(v, v, 1);
            __m256i m1 = _mm256_min_epu32(v, p1);
            __m256i m2 = _mm256_min_epu32(m1, _mm256_shuffle_epi32(m1, _MM_SHUFFLE(1, 0, 3, 2)));
            __m256i m3 = _mm256_min_epu32(m2, _mm256_shuffle_epi32(m2, _MM_SHUFFLE(2, 3, 0, 1)));
            uint32_t min_combined = _mm256_extract_epi32(m3, 0);
            
            uint32_t min_w = min_combined >> 3;
            if (lw <= min_w) break;
            
            uint32_t local_idx = min_combined & 7;
            uint32_t min_idx = first + local_idx;
            _mm_prefetch(reinterpret_cast<const char*>(&weights_[(min_idx << 3) + 1]), _MM_HINT_T0);
            weights_[idx] = (weights_[min_idx] & ~7) | (idx ? ((idx - 1) & 7) : 0);
            elements_[idx] = elements_[min_idx];
            idx = min_idx;
        }
        weights_[idx] = (lw << 3) | (idx ? ((idx - 1) & 7) : 0);
        elements_[idx] = le;
        return top;
    }
    [[nodiscard]] inline bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] inline size_t size() const noexcept { return size_; }
    [[nodiscard]] inline bool overflowed() const noexcept { return overflowed_; }
private:
    uint32_t size_, cap_; traffic::PathWeight *weights_, *raw_w_; traffic::PQElement *elements_, *raw_e_;
    bool overflowed_;
};

using Strict8ArySoAHeap = Strict8ArySoALazyHeap;

} // namespace traffic::router::compute
