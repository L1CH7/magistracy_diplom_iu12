#pragma once
#include "graph_types.hpp"
#include "mmap_region.hpp"
#include <memory>
#include <span>
#include <string>
#include <cstdint>
#include <cstring>
#include <limits>

namespace traffic::common {

struct Point2D { float x, y; };

struct EdgeGeometry {
    std::span<const Point2D> points;
    std::span<const float> accum_lens;
};

/**
 * @brief GeometryStore Provides mmap-based access to edge geometry (polyline points).
 */
class GeometryStore {
public:
    bool load(const std::string& filepath) {
        try {
            region_ = std::make_unique<MmapRegion>(filepath);
            if (region_->empty()) return false;
            
            const uint8_t* data = static_cast<const uint8_t*>(region_->data());
            const size_t file_size = region_->size();
            constexpr size_t header_size = 2 * sizeof(uint32_t);
            if (file_size < header_size) return false;
            num_edges_ = 0;
            uint32_t total_points = 0;
            std::memcpy(&num_edges_, data, sizeof(num_edges_));
            std::memcpy(&total_points, data + sizeof(num_edges_), sizeof(total_points));
            if (num_edges_ == 0) return false;
            const size_t offset_count = static_cast<size_t>(num_edges_) + 1;
            if (offset_count > (std::numeric_limits<size_t>::max() - header_size) / sizeof(uint32_t)) return false;
            const size_t offsets_bytes = offset_count * sizeof(uint32_t);
            size_t points_offset = header_size + offsets_bytes;
            points_offset += (8 - (points_offset % 8)) % 8;
            const size_t max_size = std::numeric_limits<size_t>::max();
            if (static_cast<size_t>(total_points) > (max_size - points_offset) / sizeof(Point2D)) return false;
            size_t lengths_offset = points_offset + static_cast<size_t>(total_points) * sizeof(Point2D);
            lengths_offset += (8 - (lengths_offset % 8)) % 8;
            if (static_cast<size_t>(total_points) > (max_size - lengths_offset) / sizeof(float) ||
                lengths_offset + static_cast<size_t>(total_points) * sizeof(float) != file_size) return false;

            offsets_ = reinterpret_cast<const uint32_t*>(data + header_size);
            if (offsets_[0] != 0 || offsets_[num_edges_] != total_points) return false;
            for (size_t i = 1; i <= num_edges_; ++i)
                if (offsets_[i] < offsets_[i - 1]) return false;
            points_ = reinterpret_cast<const Point2D*>(data + points_offset);
            lens_ = reinterpret_cast<const float*>(data + lengths_offset);

            return true;
        } catch (...) { return false; }
    }

    [[nodiscard]] EdgeGeometry get_geometry(traffic::EdgeID edge_id) const noexcept {
        if (!points_ || !lens_ || edge_id >= num_edges_) return {};
        uint32_t start = offsets_[edge_id];
        uint32_t end = offsets_[edge_id + 1];
        uint32_t count = end - start;
        return { {points_ + start, count}, {lens_ + start, count} };
    }

    [[nodiscard]] traffic::EdgeID num_edges() const noexcept { return num_edges_; }

private:
    std::unique_ptr<MmapRegion> region_;
    traffic::EdgeID num_edges_ = 0;
    const uint32_t* offsets_ = nullptr;
    const Point2D* points_ = nullptr;
    const float* lens_ = nullptr;
};

} // namespace traffic::common
