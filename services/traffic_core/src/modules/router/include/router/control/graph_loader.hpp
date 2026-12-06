#pragma once

#include "common/graph_types.hpp"
#include "common/mmap_region.hpp"
#include "common/geometry_store.hpp"
#include <memory>
#include <filesystem>
#include <string>
#include <cstring>
#include <limits>
#include <vector>

namespace traffic::router::control {

struct MappedGraph {
    std::unique_ptr<traffic::common::MmapRegion> csr_region;
    std::unique_ptr<traffic::common::MmapRegion> landmarks_region;
    std::unique_ptr<traffic::common::MmapRegion> spatial_grid_region;
    std::unique_ptr<traffic::common::MmapRegion> kmagic_region;
    std::unique_ptr<traffic::common::MmapRegion> osm_ids_region;
    std::unique_ptr<traffic::common::MmapRegion> attributes_region;
    std::unique_ptr<traffic::common::GeometryStore> geometry_store;
    traffic::GraphView view;

    bool load(const std::string& data_dir) {
        try {
            namespace fs = std::filesystem;
            auto base = fs::path(data_dir.c_str());
            
            // В нашем дампе (binary_dumper.cpp) CSR может быть в одном файле или разделен.
            // По ТЗ: csr.bin содержит [row_ptr, col_ind, weights] последовательно? 
            // Или раздельно? Исходя из binary_dumper.cpp (Шаг 7 в main-builder):
            // Мы дампили row_ptr, col_ind, base_time в csr.bin одним куском или нет?
            // Давайте проверим binary_dumper.cpp еще раз.
            
            // Для гибкости предположим, что LoadGraphs в RouterManager загружал их.
            // Но пользователь просит MappedGraph который сам вычисляет смещения.
            
            auto csr_path = base / "csr.bin";
            csr_region = std::make_unique<common::MmapRegion>(csr_path.string());
            if (csr_region->empty()) return false;

            const uint8_t* ptr = static_cast<const uint8_t*>(csr_region->data());
            const size_t file_size = csr_region->size();
            constexpr size_t header_size = 2 * sizeof(uint32_t);
            if (file_size < header_size) return false;
            traffic::NodeID num_nodes;
            traffic::EdgeID num_edges;
            std::memcpy(&num_nodes, ptr, sizeof(num_nodes));
            std::memcpy(&num_edges, ptr + sizeof(num_nodes), sizeof(num_edges));
            if (num_nodes == 0) return false;
            if (static_cast<size_t>(num_edges) >
                (std::numeric_limits<size_t>::max() - header_size) /
                    (sizeof(traffic::NodeID) + sizeof(traffic::EdgeWeight))) return false;
            const size_t rows_count = static_cast<size_t>(num_nodes) + 1;
            if (rows_count > (std::numeric_limits<size_t>::max() - header_size) / sizeof(traffic::EdgeID)) return false;
            const size_t rows_bytes = rows_count * sizeof(traffic::EdgeID);
            if (rows_bytes > file_size - header_size) return false;
            if (static_cast<size_t>(num_edges) >
                (std::numeric_limits<size_t>::max() - header_size - rows_bytes) /
                    (sizeof(traffic::NodeID) + sizeof(traffic::EdgeWeight)) ||
                static_cast<size_t>(num_edges) > (file_size - header_size - rows_bytes) /
                    (sizeof(traffic::NodeID) + sizeof(traffic::EdgeWeight))) return false;
            const size_t neighbors_bytes = static_cast<size_t>(num_edges) * sizeof(traffic::NodeID);
            const size_t weights_bytes = static_cast<size_t>(num_edges) * sizeof(traffic::EdgeWeight);
            if (static_cast<size_t>(num_edges) >
                (std::numeric_limits<size_t>::max() - header_size - rows_bytes) /
                    (sizeof(traffic::NodeID) + sizeof(traffic::EdgeWeight))) return false;
            const size_t required = header_size + rows_bytes + neighbors_bytes + weights_bytes;
            if (required != file_size) return false;
            auto* rows = reinterpret_cast<const traffic::EdgeID*>(ptr + header_size);
            if (rows[0] != 0 || rows[num_nodes] != num_edges) return false;
            for (size_t i = 1; i <= num_nodes; ++i)
                if (rows[i] < rows[i - 1]) return false;
            auto* neighbors = reinterpret_cast<const traffic::NodeID*>(ptr + header_size + rows_bytes);
            for (size_t i = 0; i < num_edges; ++i)
                if (neighbors[i] >= num_nodes) return false;
            view.row_ptr = rows;
            view.col_ind = neighbors;
            view.static_weights = reinterpret_cast<const traffic::EdgeWeight*>(
                ptr + header_size + rows_bytes + neighbors_bytes);
            view.row_count = num_nodes;
            view.edge_count = num_edges;

            // Optional: Load landmarks if they exist
            auto lm_path = base / "landmarks.bin";
            if (fs::exists(lm_path)) {
                landmarks_region = std::make_unique<common::MmapRegion>(lm_path.string());
            }

            // Load Spatial Grid if it exists
            auto grid_path = base / "spatial_grid.bin";
            if (fs::exists(grid_path)) {
                spatial_grid_region = std::make_unique<traffic::common::MmapRegion>(grid_path.string());
            }

            // Load k_magic (PenaltyScale) if it exists
            auto kmagic_path = base / "k_magic.bin";
            if (fs::exists(kmagic_path)) {
                kmagic_region = std::make_unique<traffic::common::MmapRegion>(kmagic_path.string());
            }

            // Load osm_ids if it exists
            auto osm_ids_path = base / "osm_ids.bin";
            if (fs::exists(osm_ids_path)) {
                osm_ids_region = std::make_unique<traffic::common::MmapRegion>(osm_ids_path.string());
            }

            // Load attributes (lanes, length, speed, etc.) if they exist
            auto attr_path = base / "attributes.bin";
            if (fs::exists(attr_path)) {
                attributes_region = std::make_unique<common::MmapRegion>(attr_path.string());
                const size_t attr_header_size = 2 * sizeof(uint32_t);
                constexpr size_t attr_record_size = sizeof(traffic::ExtendedAttributes);
                if (attributes_region->empty() || attributes_region->size() < attr_header_size ||
                    static_cast<size_t>(num_nodes) >
                        (std::numeric_limits<size_t>::max() - attr_header_size) / attr_record_size) {
                    attributes_region.reset();
                    return false;
                }
                uint32_t attr_nodes = 0;
                uint32_t attr_edges = 0;
                const auto* attr_data = static_cast<const uint8_t*>(attributes_region->data());
                std::memcpy(&attr_nodes, attr_data, sizeof(attr_nodes));
                std::memcpy(&attr_edges, attr_data + sizeof(attr_nodes), sizeof(attr_edges));
                if (attr_edges != num_edges) {
                    attributes_region.reset();
                    return false;
                }
                const size_t attr_bytes = static_cast<size_t>(num_nodes) * attr_record_size;
                if (attr_nodes != num_nodes ||
                    attributes_region->size() < attr_header_size + attr_bytes) {
                    attributes_region.reset();
                    return false;
                }
            } else {
                // Физический слой индексирует атрибуты по плотному ID сегмента;
                // без полного массива attrs безопасного fallback к CSR-дугам нет.
                return false;
            }

            // Физические сегменты соответствуют вершинам CSR, а не дугам.
            auto geom_path = base / "geometry_flat.bin";
            if (fs::exists(geom_path)) {
                geometry_store = std::make_unique<traffic::common::GeometryStore>();
                if (!geometry_store->load(geom_path.string()) ||
                    geometry_store->num_edges() != num_nodes) {
                    geometry_store.reset();
                    return false;
                }
            } else {
                return false;
            }
            
            return true;
        } catch (...) {
            return false;
        }
    }
};

} // namespace traffic::router::control
