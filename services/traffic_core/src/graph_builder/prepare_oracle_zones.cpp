// Подготовка служебных зон Oracle из готового направленного графа, без БД.
#include "router/control/graph_loader.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <numbers>
#include <queue>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;
namespace {
constexpr uint32_t kZoneCount = 512;
constexpr uint16_t kInvalidZone = 65535;
using Arc = std::tuple<uint32_t, uint32_t, uint16_t>;

struct Csr {
    std::unique_ptr<traffic::common::MmapRegion> region;
    uint32_t nodes{}, edges{};
    const uint32_t* rows{};
    const uint32_t* columns{};
    const uint16_t* weights{};
};

Csr LoadCsr(const fs::path& path) {
    Csr graph;
    graph.region = std::make_unique<traffic::common::MmapRegion>(path.string());
    if (graph.region->size() < 8) throw std::runtime_error("Короткий заголовок CSR: " + path.string());
    const auto* bytes = static_cast<const uint8_t*>(graph.region->data());
    std::memcpy(&graph.nodes, bytes, 4);
    std::memcpy(&graph.edges, bytes + 4, 4);
    const uint64_t expected = 8 + (static_cast<uint64_t>(graph.nodes) + 1) * 4 + uint64_t(graph.edges) * 6;
    if (!graph.nodes || graph.region->size() != expected)
        throw std::runtime_error("Неверный размер CSR: " + path.string());
    graph.rows = reinterpret_cast<const uint32_t*>(bytes + 8);
    graph.columns = graph.rows + uint64_t(graph.nodes) + 1;
    graph.weights = reinterpret_cast<const uint16_t*>(graph.columns + graph.edges);
    if (graph.rows[0] != 0 || graph.rows[graph.nodes] != graph.edges)
        throw std::runtime_error("Неверные границы row_ptr: " + path.string());
    for (uint32_t node = 0; node < graph.nodes; ++node)
        if (graph.rows[node] > graph.rows[node + 1] || graph.rows[node + 1] > graph.edges)
            throw std::runtime_error("Немонотонный row_ptr: " + path.string());
    for (uint32_t edge = 0; edge < graph.edges; ++edge)
        if (graph.columns[edge] >= graph.nodes || graph.weights[edge] == 0)
            throw std::runtime_error("Недопустимая дуга CSR: " + path.string());
    return graph;
}

void CheckReverse(const Csr& forward, const Csr& reverse) {
    if (forward.nodes != reverse.nodes || forward.edges != reverse.edges)
        throw std::runtime_error("Размерности прямого и обратного графов различаются");
    std::vector<Arc> arcs, reversed;
    arcs.reserve(forward.edges);
    reversed.reserve(reverse.edges);
    for (uint32_t node = 0; node < forward.nodes; ++node) {
        for (uint32_t edge = forward.rows[node]; edge < forward.rows[node + 1]; ++edge)
            arcs.emplace_back(node, forward.columns[edge], forward.weights[edge]);
        for (uint32_t edge = reverse.rows[node]; edge < reverse.rows[node + 1]; ++edge)
            reversed.emplace_back(reverse.columns[edge], node, reverse.weights[edge]);
    }
    std::sort(arcs.begin(), arcs.end());
    std::sort(reversed.begin(), reversed.end());
    if (arcs != reversed) throw std::runtime_error("csr_rev.bin не является точной транспозицией csr.bin");
}

void CheckGeometry(const fs::path& path, uint32_t nodes) {
    traffic::common::MmapRegion region(path.string());
    if (region.size() < 8) throw std::runtime_error("Короткий заголовок геометрии");
    const auto* bytes = static_cast<const uint8_t*>(region.data());
    uint32_t count{}, points{};
    std::memcpy(&count, bytes, 4);
    std::memcpy(&points, bytes + 4, 4);
    const uint64_t coordinates = (8 + (uint64_t(count) + 1) * 4 + 7) / 8 * 8;
    const uint64_t lengths = (coordinates + uint64_t(points) * 8 + 7) / 8 * 8;
    if (count != nodes || !points || region.size() != lengths + uint64_t(points) * 4)
        throw std::runtime_error("Геометрия не согласована с CSR или имеет неверный размер");
    const auto* offsets = reinterpret_cast<const uint32_t*>(bytes + 8);
    if (offsets[0] != 0 || offsets[nodes] != points) throw std::runtime_error("Границы геометрии неверны");
    for (uint32_t node = 0; node < nodes; ++node)
        if (offsets[node] > offsets[node + 1] || offsets[node + 1] > points)
            throw std::runtime_error("Недопустимое смещение геометрии");
    const auto* xy = reinterpret_cast<const traffic::common::Point2D*>(bytes + coordinates);
    for (uint32_t point = 0; point < points; ++point)
        if (!std::isfinite(xy[point].x) || !std::isfinite(xy[point].y) ||
            std::abs(xy[point].x) > 180 || std::abs(xy[point].y) > 90)
            throw std::runtime_error("Недопустимая координата геометрии");
}

std::vector<uint32_t> LargestScc(const Csr& graph, const Csr& reverse) {
    std::vector<uint8_t> seen(graph.nodes, 0);
    std::vector<uint32_t> order;
    order.reserve(graph.nodes);
    std::vector<std::pair<uint32_t, uint32_t>> stack;
    for (uint32_t root = 0; root < graph.nodes; ++root) {
        if (seen[root]) continue;
        seen[root] = 1;
        stack.emplace_back(root, graph.rows[root]);
        while (!stack.empty()) {
            auto& [node, edge] = stack.back();
            if (edge == graph.rows[node + 1]) {
                order.push_back(node);
                stack.pop_back();
            } else {
                const uint32_t next = graph.columns[edge++];
                if (!seen[next]) {
                    seen[next] = 1;
                    stack.emplace_back(next, graph.rows[next]);
                }
            }
        }
    }
    std::fill(seen.begin(), seen.end(), 0);
    std::vector<uint32_t> largest, component, pending;
    for (auto iterator = order.rbegin(); iterator != order.rend(); ++iterator) {
        if (seen[*iterator]) continue;
        component.clear();
        pending.push_back(*iterator);
        seen[*iterator] = 1;
        while (!pending.empty()) {
            const uint32_t node = pending.back();
            pending.pop_back();
            component.push_back(node);
            for (uint32_t edge = reverse.rows[node]; edge < reverse.rows[node + 1]; ++edge) {
                const uint32_t next = reverse.columns[edge];
                if (!seen[next]) { seen[next] = 1; pending.push_back(next); }
            }
        }
        if (component.size() > largest.size() ||
            (component.size() == largest.size() && *std::min_element(component.begin(), component.end()) <
                                                     *std::min_element(largest.begin(), largest.end())))
            largest = component;
    }
    std::sort(largest.begin(), largest.end());
    return largest;
}

std::vector<uint32_t> SelectHubs(const std::vector<uint32_t>& component,
                               const traffic::common::GeometryStore& geometry, bool synthetic) {
    std::vector<uint32_t> candidates;
    double latitude_sum = 0;
    for (uint32_t node : component) {
        const auto points = geometry.get_geometry(node).points;
        if (!points.empty()) { candidates.push_back(node); latitude_sum += points.front().y; }
    }
    if (candidates.empty() || (!synthetic && candidates.size() < kZoneCount))
        throw std::runtime_error("В крупнейшей SCC недостаточно узлов с геометрией для 512 различных хабов");
    const size_t distinct = std::min<size_t>(kZoneCount, candidates.size());
    const double longitude_scale = std::cos(latitude_sum / candidates.size() * std::numbers::pi / 180.0);
    std::vector<double> nearest(candidates.size(), std::numeric_limits<double>::infinity());
    std::vector<uint8_t> selected(candidates.size(), 0);
    std::vector<uint32_t> hubs;
    size_t next = 0;
    for (size_t round = 0; round < distinct; ++round) {
        const auto point = geometry.get_geometry(candidates[next]).points.front();
        selected[next] = 1;
        hubs.push_back(candidates[next]);
        double best = -1;
        size_t best_index = 0;
        for (size_t index = 0; index < candidates.size(); ++index) {
            if (selected[index]) continue;
            const auto other = geometry.get_geometry(candidates[index]).points.front();
            const double x = (static_cast<double>(other.x) - point.x) * longitude_scale;
            const double y = static_cast<double>(other.y) - point.y;
            nearest[index] = std::min(nearest[index], x * x + y * y);
            // Кандидаты отсортированы: при равенстве остаётся меньший ID.
            if (nearest[index] > best) { best = nearest[index]; best_index = index; }
        }
        next = best_index;
        if ((round + 1) % 32 == 0 || round + 1 == distinct)
            std::cout << "  Хабы: " << round + 1 << "/" << distinct << std::endl;
    }
    for (size_t index = distinct; index < kZoneCount; ++index) hubs.push_back(hubs[index % distinct]);
    return hubs;
}

std::vector<uint16_t> AssignZones(const Csr& reverse, const std::vector<uint32_t>& hubs) {
    using State = std::tuple<uint64_t, uint16_t, uint32_t>;
    constexpr uint64_t infinity = std::numeric_limits<uint64_t>::max();
    std::priority_queue<State, std::vector<State>, std::greater<State>> queue;
    std::vector<uint64_t> distance(reverse.nodes, infinity);
    std::vector<uint16_t> labels(reverse.nodes, kInvalidZone);
    for (uint16_t zone = 0; zone < hubs.size(); ++zone) {
        const uint32_t hub = hubs[zone];
        if (distance[hub] == 0) continue;
        distance[hub] = 0;
        labels[hub] = zone;
        queue.emplace(0, zone, hub);
    }
    size_t processed = 0;
    auto last_progress = std::chrono::steady_clock::now();
    while (!queue.empty()) {
        const auto [cost, zone, node] = queue.top();
        queue.pop();
        if (cost != distance[node] || zone != labels[node]) continue;
        for (uint32_t edge = reverse.rows[node]; edge < reverse.rows[node + 1]; ++edge) {
            const uint32_t next = reverse.columns[edge];
            const uint64_t next_cost = cost + reverse.weights[edge];
            if (next_cost < distance[next] || (next_cost == distance[next] && zone < labels[next])) {
                distance[next] = next_cost;
                labels[next] = zone;
                queue.emplace(next_cost, zone, next);
            }
        }
        if (++processed % 1024 == 0 && std::chrono::steady_clock::now() - last_progress >= std::chrono::seconds(5)) {
            std::cout << "  Обратная Дейкстра: обработано " << processed << " состояний" << std::endl;
            last_progress = std::chrono::steady_clock::now();
        }
    }
    return labels;
}

std::string JsonString(const std::string& value) {
    std::string result = "\"";
    for (unsigned char character : value) {
        if (character == '\\' || character == '"') { result += '\\'; result += character; }
        else if (character < 32) {
            constexpr char hex[] = "0123456789abcdef";
            result += "\\u00";
            result += hex[character >> 4];
            result += hex[character & 15];
        } else result += character;
    }
    return result + "\"";
}

template<class T> void WriteBinary(const fs::path& path, const std::vector<T>& values) {
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(values.data()), values.size() * sizeof(T));
    output.close();
    if (!output) throw std::runtime_error("Не удалось записать " + path.string());
}
} // namespace

int main(int argc, char** argv) try {
    fs::path data, output;
    bool synthetic = false;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--synthetic") { synthetic = true; continue; }
        if (argument == "--help") {
            std::cout << "prepare_oracle_zones --data DIR --output NEW_DIR [--synthetic]\n"
                         "  --synthetic разрешает меньше 512 различных хабов только для N<512\n";
            return 0;
        }
        if (index + 1 >= argc) throw std::runtime_error("Нет значения для " + argument);
        const fs::path value = argv[++index];
        if (argument == "--data" && data.empty()) data = value;
        else if (argument == "--output" && output.empty()) output = value;
        else throw std::runtime_error("Неизвестный или повторный аргумент: " + argument);
    }
    if (data.empty() || output.empty()) throw std::runtime_error("Нужны --data DIR и --output NEW_DIR");
    if constexpr (std::endian::native != std::endian::little)
        throw std::runtime_error("Бинарный формат проекта требует little-endian");
    data = fs::absolute(data).lexically_normal();
    output = fs::absolute(output).lexically_normal();
    if (fs::exists(output)) throw std::runtime_error("Каталог результата уже существует; перезапись запрещена");
    std::cout << "[1/6] Проверка CSR, обратного графа и геометрии: " << data << std::endl;
    const Csr forward = LoadCsr(data / "csr.bin");
    const Csr reverse = LoadCsr(data / "csr_rev.bin");
    CheckReverse(forward, reverse);
    CheckGeometry(data / "geometry_flat.bin", forward.nodes);
    if ((forward.nodes < kZoneCount) != synthetic)
        throw std::runtime_error("Для N<512 требуется --synthetic; для реального графа этот флаг запрещён");
    traffic::router::control::MappedGraph mapped;
    if (!mapped.load(data.string()) || !mapped.geometry_store)
        throw std::runtime_error("GraphLoader не загрузил согласованный граф и геометрию");
    std::cout << "[2/6] Компоненты сильной связности: N=" << forward.nodes << " M=" << forward.edges << std::endl;
    const auto component = LargestScc(forward, reverse);
    std::cout << "[3/6] Геометрический farthest-point: крупнейшая SCC=" << component.size() << std::endl;
    const auto hubs = SelectHubs(component, *mapped.geometry_store, synthetic);
    std::cout << "[4/6] Ближайший достижимый хаб: multi-source Dijkstra на обратном графе" << std::endl;
    const auto labels = AssignZones(reverse, hubs);
    const size_t covered = std::count_if(labels.begin(), labels.end(), [](uint16_t zone) { return zone != kInvalidZone; });
    std::vector<uint32_t> zone_sizes(kZoneCount, 0);
    for (uint16_t zone : labels) if (zone != kInvalidZone) ++zone_sizes[zone];
    std::cout << "[5/6] Покрыто " << covered << "/" << forward.nodes << ", недостижимых " << forward.nodes - covered << std::endl;
    fs::create_directories(output.parent_path());
    if (!fs::create_directory(output)) throw std::runtime_error("Не удалось создать новый каталог результата");
    WriteBinary(output / "zone_labels.bin", labels);
    WriteBinary(output / "hub_nodes.bin", hubs);
    auto distinct_hubs = hubs;
    std::sort(distinct_hubs.begin(), distinct_hubs.end());
    distinct_hubs.erase(std::unique(distinct_hubs.begin(), distinct_hubs.end()), distinct_hubs.end());
    std::ofstream manifest(output / "oracle_zones_manifest.json");
    manifest << "{\n  \"schema_version\": 1,\n  \"algorithm\": \"largest_scc_geometric_farthest_point_reverse_multisource_dijkstra\",\n"
             << "  \"tie_break\": \"min_node_id_then_min_zone_index\",\n"
             << "  \"data_dir\": " << JsonString(data.string()) << ",\n  \"output_dir\": " << JsonString(output.string()) << ",\n"
             << "  \"nodes\": " << forward.nodes << ",\n  \"arcs\": " << forward.edges << ",\n"
             << "  \"largest_scc_nodes\": " << component.size() << ",\n  \"hub_count\": 512,\n"
             << "  \"distinct_hubs\": " << distinct_hubs.size() << ",\n"
             << "  \"synthetic\": " << (synthetic ? "true" : "false") << ",\n  \"invalid_zone\": 65535,\n"
             << "  \"covered_nodes\": " << covered << ",\n  \"unreachable_nodes\": " << forward.nodes - covered << ",\n"
             << "  \"coverage_fraction\": " << double(covered) / forward.nodes << ",\n  \"sources\": [\n";
    const std::vector<std::string> inputs{"csr.bin", "csr_rev.bin", "geometry_flat.bin"};
    for (size_t index = 0; index < inputs.size(); ++index)
        manifest << "    {\"path\":" << JsonString((data / inputs[index]).string())
                 << ",\"bytes\":" << fs::file_size(data / inputs[index]) << "}" << (index + 1 < inputs.size() ? "," : "") << "\n";
    manifest << "  ],\n  \"zone_sizes\": [";
    for (uint32_t zone = 0; zone < kZoneCount; ++zone) manifest << (zone ? "," : "") << zone_sizes[zone];
    manifest << "]\n}\n";
    manifest.close();
    if (!manifest) throw std::runtime_error("Ошибка записи манифеста");
    std::cout << "[6/6] Готово: " << output << std::endl;
    return 0;
} catch (const std::exception& error) {
    std::cerr << "Ошибка подготовки Oracle: " << error.what() << std::endl;
    return 2;
}
