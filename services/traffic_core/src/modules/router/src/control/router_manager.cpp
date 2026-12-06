#include "router/control/router_manager.hpp"
#include "common/logger.hpp"
#include <format>
#include <filesystem>
#include <cstring>
#include <cmath>
#include <numbers>

namespace traffic::router::control {

RouterManager::RouterManager() = default;
RouterManager::~RouterManager() = default;
 
traffic::PointCount RouterManager::num_nodes() const noexcept {
    if (!mapped_graph_.csr_region) return 0;
    const uint8_t* csr_ptr = static_cast<const uint8_t*>(mapped_graph_.csr_region->data());
    traffic::PointCount num_nodes;
    std::memcpy(&num_nodes, csr_ptr, sizeof(num_nodes));
    return num_nodes;
}

std::expected<void, std::string> RouterManager::LoadGraphs(const std::string& data_dir) {
    std::cout << " [1/3] Loading CSR..." << std::flush;
    if (!mapped_graph_.load(data_dir)) {
        return std::unexpected<std::string>(std::string("Failed to mmap CSR graph from ") + data_dir);
    }
    std::cout << " Done." << std::endl;

    if (!mapped_graph_.csr_region || !mapped_graph_.csr_region->data()) {
        return std::unexpected<std::string>(std::string("CSR region or data is NULL after loading"));
    }

    const uint8_t* csr_ptr = static_cast<const uint8_t*>(mapped_graph_.csr_region->data());
    traffic::PointCount num_nodes;
    traffic::EdgeID num_edges;
    std::memcpy(&num_nodes, csr_ptr, sizeof(num_nodes));
    std::memcpy(&num_edges, csr_ptr + sizeof(num_nodes), sizeof(num_edges));
    std::cout << " [2/3] num_nodes=" << num_nodes << " num_edges=" << num_edges << std::endl;

    if (mapped_graph_.spatial_grid_region) {
        std::cout << " [3/3] Loading Spatial Grid..." << std::flush;
        spatial_grid_ = std::make_unique<traffic::common::SpatialGrid>();
        namespace fs = std::filesystem;
        auto grid_path = (fs::path(data_dir.c_str()) / "spatial_grid.bin").string();
        if (!spatial_grid_->load(grid_path, mapped_graph_.geometry_store.get())) {
            return std::unexpected<std::string>(std::string("Failed to load spatial_grid.bin at ") + grid_path);
        }
        std::cout << " Done." << std::endl;
    }

    std::cout << " Creating VolumeManager..." << std::flush;
    volume_manager_ = std::make_unique<traffic::router::control::VolumeManager>(num_nodes);
    std::cout << " Done." << std::endl;

    // Инициализация оракула потенциальных полей (DSO), если файлы топологических зон присутствуют
    namespace fs = std::filesystem;
    auto zl_path = fs::path(data_dir) / "zone_labels.bin";
    auto rev_path = fs::path(data_dir) / "csr_rev.bin";
    auto hn_path = fs::path(data_dir) / "hub_nodes.bin";
    if (use_oracle_ && fs::exists(zl_path) && fs::exists(rev_path) && fs::exists(hn_path)) {
        std::cout << " [Oracle] Инициализация оракула системного оптимума..." << std::flush;
        oracle_router_ = std::make_unique<compute::OracleFieldRouter>();
        oracle_router_->SetCostMode(pending_oracle_cost_mode_);
        if (oracle_router_->Init(data_dir, mapped_graph_.view, num_nodes, get_landmarks_ptr(), get_edge_attributes_ptr())) {
            std::cout << " Успешно активирован." << std::endl;
        } else {
            std::cout << " Сбой инициализации, фоллбэк на классический ALT." << std::endl;
            oracle_router_.reset();
        }
    }
    if (!IsUsingOracle()) {
        std::cout << " [Router] Активен TD-ALT: служебные файлы зон Oracle отсутствуют или некорректны. "
                     "Географические хабы спроса загружаются независимо." << std::endl;
    }

    return {};
}


float RouterManager::CalculateEdgeLength(traffic::EdgeID edge_id) const {
    if (!mapped_graph_.geometry_store) return 0.0f;
    auto geom = mapped_graph_.geometry_store->get_geometry(edge_id);
    if (geom.accum_lens.size() < 2) return 0.0f;
    return geom.accum_lens.back();
}

float RouterManager::CalculateEdgeTime(traffic::EdgeID edge_id) const {
    float len = CalculateEdgeLength(edge_id);
    if (len == 0.0f) return 10.0f; // Фоллбек
    return len / 13.8f; // ~50 км/ч
}


} // namespace traffic::router::control
