#include "core/demand_tape.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using traffic::core::DemandTapeEvent;
using traffic::core::DemandTapeWriter;
using traffic::core::LoadDemandTape;

void Require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

std::filesystem::path TempPath(const char* suffix)
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path() /
        (std::string("traffic-demand-tape-") + std::to_string(stamp) + suffix);
}

void Write(const std::filesystem::path& path, const std::string& bytes)
{
    std::ofstream output(path, std::ios::binary);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!output) throw std::runtime_error("Не удалось создать тестовый файл");
}

bool Rejects(const std::filesystem::path& path)
{
    try { (void)LoadDemandTape(path); }
    catch (const std::exception&) { return true; }
    return false;
}
}

int main() try
{
    const auto tape_path = TempPath(".tape");
    const auto empty_tape_path = TempPath("-empty.tape");
    const auto malformed_path = TempPath("-bad.tape");
    const auto collision_path = TempPath("-collision.tape");
    const auto cleanup = [&] {
        std::error_code ignored;
        std::filesystem::remove(tape_path, ignored);
        std::filesystem::remove(empty_tape_path, ignored);
        std::filesystem::remove(malformed_path, ignored);
        std::filesystem::remove(collision_path, ignored);
    };

    {
        DemandTapeWriter writer(tape_path);
        writer.Append({0.0, 0, 3, {11, 37, 92}});
        writer.Append({112.5, 4, 2, {8, 19}});
        const auto hash = writer.Finalize();
        Require(hash.size() == 64, "SHA-256 имеет неверную длину");
        const auto loaded = LoadDemandTape(tape_path);
        Require(loaded.sha256 == hash, "SHA-256 loader и writer расходятся");
        Require(loaded.events.size() == 2, "Потеряны записи demand tape");
        Require(loaded.events[0].due_time_sec == 0.0 && loaded.events[0].agent_id == 0 &&
                    loaded.events[0].asf == 3 && loaded.events[0].waypoints == std::vector<uint32_t>{11, 37, 92},
                "Первая запись не прошла round-trip");
        Require(loaded.events[1].due_time_sec == 112.5 && loaded.events[1].agent_id == 4,
                "Вторая запись не прошла round-trip");
    }

    {
        constexpr auto expected = "68a8b2232a69b83dee7420db07a7559e5b108ee2d10522fb33038eaebb20698f";
        DemandTapeWriter writer(empty_tape_path);
        Require(writer.Finalize() == expected, "Неверный SHA-256 пустой ленты с LF");
        const auto empty = LoadDemandTape(empty_tape_path);
        Require(empty.events.empty() && empty.sha256 == expected,
                "Пустая лента с LF не прошла круговое преобразование");
    }

    bool collision_rejected = false;
    try { DemandTapeWriter collision(tape_path); }
    catch (const std::exception&) { collision_rejected = true; }
    Require(collision_rejected, "Writer разрешил перезапись существующей tape");

    Write(malformed_path, "traffic-demand-tape\t1");
    Require(Rejects(malformed_path), "Loader принял заголовок без завершающего LF");
    Write(malformed_path, "traffic-demand-tape\t1\n0\t1\t2\t2\t5\t6");
    Require(Rejects(malformed_path), "Loader принял запись без завершающего LF");
    Write(malformed_path, "traffic-demand-tape\t1\n2\t1\t2\t2\t5\t6\n1\t1\t2\t2\t6\t7\n");
    Require(Rejects(malformed_path), "Loader принял невозрастающее время событий");
    Write(malformed_path, "traffic-demand-tape\t2\n");
    Require(Rejects(malformed_path), "Loader принял неизвестную версию");
    Write(malformed_path, "traffic-demand-tape\t1\n0\t1\t2\t3\t5\t6\n");
    Require(Rejects(malformed_path), "Loader принял неверное число waypoint");

    Write(collision_path, "preserve-this\n");
    bool existing_rejected = false;
    try { DemandTapeWriter collision(collision_path); }
    catch (const std::exception&) { existing_rejected = true; }
    Require(existing_rejected, "Writer принял существующий путь");
    std::ifstream preserved(collision_path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(preserved)), {});
    Require(content == "preserve-this\n", "Writer изменил чужой существующий файл");

    cleanup();
    std::cout << "SUCCESS demand_tape_roundtrip=2 strict_schema=1 collision=1 sha256=1" << std::endl;
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAILURE: " << error.what() << std::endl;
    return 1;
}
