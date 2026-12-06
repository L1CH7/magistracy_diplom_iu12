#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include <memory>

#include "common/graph_types.hpp"

namespace traffic::core {

struct DemandTapeEvent {
    double due_time_sec = 0.0;
    uint32_t agent_id = 0;
    uint16_t asf = 1;
    std::vector<traffic::EdgeID> waypoints;
    uint32_t priority_rank = 0;
    uint64_t demand_ordinal = 0;
};

struct DemandTape
{
    std::vector<DemandTapeEvent> events;
    std::string sha256;
};

class DemandTapeWriter {
public:
    explicit DemandTapeWriter(const std::filesystem::path& path, uint8_t version = 1);
    ~DemandTapeWriter();

    DemandTapeWriter(const DemandTapeWriter&) = delete;
    DemandTapeWriter& operator=(const DemandTapeWriter&) = delete;

    void Append(const DemandTapeEvent& event);
    std::string Finalize();

private:
    std::filesystem::path path_;
    class Impl;
    std::unique_ptr<Impl> impl_;
    double last_due_time_sec_ = 0.0;
    bool has_event_ = false;
    bool finalized_ = false;
    uint8_t version_ = 1;
};

DemandTape LoadDemandTape(const std::filesystem::path& path);

} // namespace traffic::core
