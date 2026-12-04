#include "core/demand_tape.hpp"
#include <unordered_set>

#include <array>
#include <openssl/evp.h>

#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <memory>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>

namespace traffic::core {
namespace {

constexpr std::string_view kHeader = "traffic-demand-tape\t1\n";

std::string Sha256(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Не удалось открыть demand tape для SHA-256");

    using Context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    Context context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("Не удалось инициализировать SHA-256");

    std::array<char, 64 * 1024> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0 && EVP_DigestUpdate(context.get(), buffer.data(), static_cast<size_t>(count)) != 1)
            throw std::runtime_error("Не удалось обновить SHA-256");
    }
    if (input.bad() || !input.eof()) throw std::runtime_error("Ошибка чтения demand tape для SHA-256");

    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int size = 0;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &size) != 1 || size != 32)
        throw std::runtime_error("Не удалось завершить SHA-256");

    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < size; ++i) output << std::setw(2) << static_cast<unsigned>(digest[i]);
    return output.str();
}

bool ValidEvent(const DemandTapeEvent& event)
{
    return std::isfinite(event.due_time_sec) && event.due_time_sec >= 0.0 && event.asf > 0 &&
        event.waypoints.size() >= 2 && event.waypoints.size() <= 16;
}

template<typename T>
T ParseInteger(std::string_view field, const char* name)
{
    T value{};
    const auto result = std::from_chars(field.data(), field.data() + field.size(), value);
    if (field.empty() || result.ec != std::errc{} || result.ptr != field.data() + field.size())
        throw std::runtime_error(std::string("Неверное поле demand tape: ") + name);
    return value;
}

double ParseDouble(std::string_view field)
{
    double value = 0.0;
    const auto result = std::from_chars(field.data(), field.data() + field.size(), value, std::chars_format::general);
    if (field.empty() || result.ec != std::errc{} || result.ptr != field.data() + field.size() || !std::isfinite(value))
        throw std::runtime_error("Неверное время события demand tape");
    return value;
}

std::vector<std::string_view> SplitTabs(std::string_view line)
{
    std::vector<std::string_view> fields;
    size_t start = 0;
    while (true) {
        const size_t end = line.find('\t', start);
        fields.push_back(line.substr(start, end == std::string_view::npos ? end : end - start));
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return fields;
}

void ValidateEvent(const DemandTapeEvent& event, bool has_previous, double previous_time)
{
    if (!ValidEvent(event)) throw std::invalid_argument("Недопустимое событие demand tape");
    if (has_previous && event.due_time_sec < previous_time)
        throw std::invalid_argument("Время событий demand tape должно быть неубывающим");
}

} // namespace

class DemandTapeWriter::Impl {
public:
    explicit Impl(const std::filesystem::path& path, uint8_t version)
    {
        if (version != 1 && version != 2)
            throw std::invalid_argument("Неподдерживаемая версия demand tape: " + std::to_string(version));
        if (path.empty()) throw std::invalid_argument("Путь demand tape пуст");
        std::error_code error;
        if (std::filesystem::exists(path, error))
            throw std::runtime_error("Файл demand tape уже существует: " + path.string());
        if (error) throw std::runtime_error("Не удалось проверить путь demand tape: " + error.message());

        fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) throw std::runtime_error("Не удалось эксклюзивно создать demand tape: " + path.string());
        const std::string hdr = (version == 2) ? "traffic-demand-tape\t2\n" : std::string(kHeader);
        Write(hdr.data(), hdr.size());
    }

    ~Impl()
    {
        if (fd >= 0) ::close(fd);
    }

    void Write(const char* data, size_t size)
    {
        while (size > 0) {
            const auto written = ::write(fd, data, size);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) throw std::runtime_error("Ошибка записи demand tape");
            data += written;
            size -= static_cast<size_t>(written);
        }
    }

    int fd = -1;
};

DemandTapeWriter::DemandTapeWriter(const std::filesystem::path& path, uint8_t version)
    : path_(path), impl_(std::make_unique<Impl>(path, version)), version_(version)
{
    if (version_ != 1 && version_ != 2)
        throw std::invalid_argument("Неподдерживаемая версия demand tape: " + std::to_string(version_));
}

DemandTapeWriter::~DemandTapeWriter() = default;

void DemandTapeWriter::Append(const DemandTapeEvent& event)
{
    if (finalized_ || !impl_) throw std::logic_error("Demand tape writer уже закрыт");
    ValidateEvent(event, has_event_, last_due_time_sec_);

    std::ostringstream line;
    line << std::setprecision(std::numeric_limits<double>::max_digits10)
         << event.due_time_sec << '\t' << event.agent_id << '\t' << event.asf << '\t'
         << event.waypoints.size();
    if (version_ == 1 && (event.priority_rank != 0 || event.demand_ordinal != 0))
        throw std::invalid_argument("Demand tape v1 не поддерживает ненулевые priority_rank/demand_ordinal");
    for (const auto waypoint : event.waypoints) line << '\t' << waypoint;
    if (version_ == 2) {
        line << '\t' << event.priority_rank << '\t' << event.demand_ordinal;
    }
    line << '\n';
    const std::string text = line.str();
    impl_->Write(text.data(), text.size());
    last_due_time_sec_ = event.due_time_sec;
    has_event_ = true;
}

std::string DemandTapeWriter::Finalize()
{
    if (finalized_ || !impl_) throw std::logic_error("Demand tape writer уже закрыт");
    if (impl_->fd < 0) throw std::runtime_error("Demand tape дескриптор уже закрыт");
    if (::fsync(impl_->fd) != 0) throw std::runtime_error("Не удалось сбросить demand tape на диск");
    if (::close(impl_->fd) != 0) throw std::runtime_error("Не удалось закрыть demand tape");
    impl_->fd = -1;
    finalized_ = true;
    return Sha256(path_);
}

DemandTape LoadDemandTape(const std::filesystem::path& path)
{
    const auto digest = Sha256(path);
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Не удалось открыть demand tape: " + path.string());

    std::string header;
    const bool header_read = static_cast<bool>(std::getline(input, header));
    if (input.bad()) throw std::runtime_error("Ошибка чтения demand tape");
    if (!header_read || (header != "traffic-demand-tape\t1" && header != "traffic-demand-tape\t2"))
        throw std::runtime_error("Неизвестный заголовок или версия demand tape");
    const uint8_t format_version = (header == "traffic-demand-tape\t2") ? 2 : 1;
    if (input.eof())
        throw std::runtime_error("Заголовок demand tape не завершён LF");

    DemandTape tape;
    tape.sha256 = digest;
    std::string line;
    double previous_time = 0.0;
    bool has_previous = false;
    size_t line_number = 1;
    std::unordered_set<uint64_t> seen_ordinals;
    while (std::getline(input, line)) {
        if (input.eof()) throw std::runtime_error("Demand tape завершился без завершающего LF");
        ++line_number;
        if (line.empty() || line.back() == '\r')
            throw std::runtime_error("Пустая строка или CRLF в demand tape, строка " + std::to_string(line_number));
        const auto fields = SplitTabs(line);
        if (fields.size() < 6) throw std::runtime_error("Недостаточно полей demand tape, строка " + std::to_string(line_number));

        DemandTapeEvent event;
        event.due_time_sec = ParseDouble(fields[0]);
        event.agent_id = ParseInteger<uint32_t>(fields[1], "agent_id");
        event.asf = ParseInteger<uint16_t>(fields[2], "asf");
        const auto waypoint_count = ParseInteger<uint8_t>(fields[3], "waypoint_count");
        const size_t base_fields = static_cast<size_t>(waypoint_count) + 4;
        const size_t expected_fields = (format_version == 2) ? (base_fields + 2) : base_fields;
        if (waypoint_count < 2 || waypoint_count > 16 || fields.size() != expected_fields)
            throw std::runtime_error("Неверное количество полей в demand tape, строка " + std::to_string(line_number));
        event.waypoints.reserve(waypoint_count);
        for (size_t i = 0; i < waypoint_count; ++i)
            event.waypoints.push_back(ParseInteger<traffic::EdgeID>(fields[i + 4], "waypoint"));
        if (format_version == 2) {
            event.priority_rank = ParseInteger<uint32_t>(fields[base_fields], "priority_rank");
            event.demand_ordinal = ParseInteger<uint64_t>(fields[base_fields + 1], "demand_ordinal");
            if (!seen_ordinals.insert(event.demand_ordinal).second)
                throw std::runtime_error("Дублирующийся demand_ordinal в demand tape, строка " + std::to_string(line_number));
        } else {
            event.priority_rank = 0;
            event.demand_ordinal = static_cast<uint64_t>(tape.events.size());
        }
        ValidateEvent(event, has_previous, previous_time);
        previous_time = event.due_time_sec;
        has_previous = true;
        tape.events.push_back(std::move(event));
    }
    if (input.bad() || !input.eof()) throw std::runtime_error("Ошибка чтения demand tape");
    return tape;
}

} // namespace traffic::core
