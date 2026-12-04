#include <iostream>
#include <vector>
#include <string>
#include <chrono>
#include <thread>
#include <atomic>
#include <future>
#include <filesystem>
#include <fstream>
#include <random>
#include <csignal>
#include <sstream>
#include <algorithm>
#include <iomanip>
#include <limits>
#include <type_traits>
#include <unordered_set>
#include <numeric>
#include <cmath>
#include <stdexcept>
#include <cctype>
#include <condition_variable>
#include <mutex>
#include <syncstream>

#ifdef __linux__
#include <sys/resource.h>
#include <pthread.h>
#include <sched.h>
#endif

#include "core/traffic_engine.hpp"
namespace traffic::core {
extern std::atomic<uint64_t> g_scc_detected;
extern std::atomic<uint64_t> g_yield_success;
extern std::atomic<uint64_t> g_enroute_detour;
extern std::atomic<uint64_t> g_siphon_blocks;
}
#include "data_provider/scenario_generator.hpp"
#include <toml++/toml.h>

using namespace traffic::common::net;
using namespace traffic::data_provider;
using namespace traffic::decision_engine;
using namespace traffic::router::control;

static std::atomic< bool > g_signal_received{ false };

void SignalHandler( int )
{
    g_signal_received.store( true );
}

static uint64_t PeakRssKb()
{
#ifdef __linux__
    struct rusage usage{};
    if( getrusage( RUSAGE_SELF, &usage ) == 0 ) return static_cast< uint64_t >( usage.ru_maxrss );
#endif
    return 0;
}

enum class BenchmarkPolicy
{
    TdAlt,
    OracleUE,
    OracleSO
};

static BenchmarkPolicy ParsePolicy( std::string value )
{
    std::transform( value.begin(), value.end(), value.begin(), []( unsigned char c ) {
        return static_cast< char >( std::tolower( c ) );
    } );
    if( value == "td_alt" || value == "alt" ) return BenchmarkPolicy::TdAlt;
    if( value == "oracle_ue" || value == "ue" ) return BenchmarkPolicy::OracleUE;
    if( value == "oracle_so" || value == "so" ) return BenchmarkPolicy::OracleSO;
    throw std::invalid_argument( "policy: ожидается td_alt, oracle_ue, oracle_so (алиасы: ue, so)" );
}

static const char * PolicyName( BenchmarkPolicy policy )
{
    switch( policy )
    {
        case BenchmarkPolicy::TdAlt: return "td_alt";
        case BenchmarkPolicy::OracleUE: return "oracle_ue";
        case BenchmarkPolicy::OracleSO: return "oracle_so";
    }
    return "unknown";
}

static bool IsOraclePolicy( BenchmarkPolicy policy )
{
    return policy != BenchmarkPolicy::TdAlt;
}

static traffic::router::compute::OracleCostMode CostMode( BenchmarkPolicy policy )
{
    return policy == BenchmarkPolicy::OracleSO
        ? traffic::router::compute::OracleCostMode::SystemOptimal
        : traffic::router::compute::OracleCostMode::UserEquilibrium;
}

static const char * OracleCostModeName( traffic::router::compute::OracleCostMode mode )
{
    return mode == traffic::router::compute::OracleCostMode::SystemOptimal ? "oracle_so" : "oracle_ue";
}

static constexpr uint32_t kForecastSlots = traffic::router::compute::NUM_BUCKETS;
static constexpr double kBucketWidthSec =
    static_cast< double >( traffic::router::compute::BUCKET_WIDTH_NUMERATOR ) /
    traffic::router::compute::BUCKET_WIDTH_DENOMINATOR;
static constexpr double kForecastHorizonSec = kForecastSlots * kBucketWidthSec;

static void WriteForecastMetadata( std::ostream & output )
{
    output << "{\"horizon_slots\":" << kForecastSlots
           << ",\"slot_width_sec\":" << kBucketWidthSec
           << ",\"horizon_sec\":" << kForecastHorizonSec
           << ",\"semantics\":\"vehicle_seconds_per_slot\""
           << ",\"live_occupancy_separate\":true,\"has_time_axis\":false}";
}

// Отдельный поток читает только атомарные снимки, не обращаясь к изменяемому
// состоянию движка. Heartbeat означает отклик процесса, а не доказательство прогресса.
class BenchmarkHeartbeat
{
public:
    explicit BenchmarkHeartbeat( uint32_t duration ) : duration_( duration ), worker_( [this] {
        const auto started = std::chrono::steady_clock::now();
        std::unique_lock lock( mutex_ );
        while( !condition_.wait_for( lock, std::chrono::seconds( 5 ), [this] { return done_; } ) )
        {
            std::osyncstream( std::cout ) << "[heartbeat] phase=" << phase_.load()
                << " elapsed_wall_sec=" << std::chrono::duration< double >(
                    std::chrono::steady_clock::now() - started ).count()
                << " sim=" << sim_time_.load() << "/" << duration_
                << " routes=" << routes_.load() << std::endl;
        }
    } ) {}

    ~BenchmarkHeartbeat()
    {
        {
            std::lock_guard lock( mutex_ );
            done_ = true;
        }
        condition_.notify_one();
        worker_.join();
    }

    void SetPhase( const char * phase ) { phase_.store( phase ); }
    void Observe( float sim_time, uint64_t routes )
    {
        sim_time_.store( sim_time );
        routes_.store( routes );
    }

private:
    uint32_t duration_;
    std::atomic< const char * > phase_{ "init" };
    std::atomic< float > sim_time_{ 0.0f };
    std::atomic< uint64_t > routes_{ 0 };
    std::mutex mutex_;
    std::condition_variable condition_;
    bool done_{ false };
    std::thread worker_;
};

static std::string JsonEscape( const std::string & value )
{
    std::string escaped;
    escaped.reserve( value.size() + 8 );
    for( char c : value )
    {
        switch( c )
        {
            case '\\': escaped += "\\\\"; break;
            case '"': escaped += "\\\""; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default:
                if( static_cast< unsigned char >( c ) < 0x20 )
                {
                    constexpr char hex[] = "0123456789abcdef";
                    escaped += "\\u00";
                    escaped += hex[( static_cast< unsigned char >( c ) >> 4 ) & 0xF];
                    escaped += hex[static_cast< unsigned char >( c ) & 0xF];
                }
                else escaped += c;
                break;
        }
    }
    return escaped;
}

template< typename T >
static void ReadConfigValue( const toml::table & config, std::string_view key, T & value )
{
    if( !config.contains( key ) ) return;
    const auto & node = *config.get( key );
    if constexpr( std::is_integral_v< T > && !std::is_same_v< T, bool > )
    {
        const auto number = node.value< int64_t >();
        if( !number || !node.is_integer() || *number < 0 ||
            static_cast< uint64_t >( *number ) > std::numeric_limits< T >::max() )
            throw std::invalid_argument( "Недопустимое целое поле: " + std::string( key ) );
        value = static_cast< T >( *number );
    }
    else
    {
        const auto parsed = node.value< T >();
        if( !parsed ) throw std::invalid_argument( "Неверный тип поля: " + std::string( key ) );
        value = *parsed;
    }
}

int main( int argc, char ** argv ) try
{
    // Параметры одного прогона: TOML, затем явные переопределения CLI.
    uint32_t num_agents = 100000;
    uint16_t asf = 1;
    float accel = 1000.0f;
    uint32_t duration_sim_sec = 600;
    std::string data_path = "/app/data";
    std::string scenario_path;
    uint32_t affinity_sim = 1;
    bool use_affinity = true;
    uint32_t chaos_percent = 0;
    std::vector< double > wp_dist = { 1.0 };
    std::string policy_value = "oracle_so";
    std::string forecast_mode = "rolling_edge_occupancy";
    std::string demand_mode = "closed_loop";
    std::string demand_tape_path;
    BenchmarkPolicy policy = BenchmarkPolicy::OracleSO;
    uint32_t seed = 0xC0FFEEu;
    float dt = 5.0f;
    std::string json_path;
    std::string config_path;
    bool validate_config = false;

    // Strict SO mode (этап 5): дефолт — выключен, поведение прежнее.
    traffic::router::compute::StrictSoConfig strict_so_cfg;

    for( int i = 1; i < argc; ++i )
    {
        if( std::string_view( argv[ i ] ) == "--config" )
        {
            if( i + 1 >= argc || !config_path.empty() )
                throw std::invalid_argument( "Ожидается один --config PATH" );
            config_path = argv[ ++i ];
        }
    }

    if( !config_path.empty() )
    {
        const auto config = toml::parse_file( config_path );
        const std::unordered_set< std::string_view > allowed = {
            "agents", "asf", "accel", "duration", "data", "scenario", "affinity_sim", "use_affinity",
            "chaos", "wp_dist", "policy", "seed", "dt", "json", "forecast_mode", "demand_mode", "demand_tape",
            "strict_so", "strict_so_buffer", "strict_so_update_every_frames",
            "strict_so_flow_threshold", "strict_so_split_denominator", "strict_so_stall_patience",
            "single_fifo_ignore_lanes"
        };
        for( const auto & [key, value] : config )
        {
            if( !allowed.contains( key.str() ) )
                throw std::invalid_argument( "Неизвестное поле TOML одного прогона: " + std::string( key.str() ) );
        }
        ReadConfigValue( config, "agents", num_agents );
        ReadConfigValue( config, "asf", asf );
        ReadConfigValue( config, "accel", accel );
        ReadConfigValue( config, "duration", duration_sim_sec );
        ReadConfigValue( config, "data", data_path );
        ReadConfigValue( config, "scenario", scenario_path );
        ReadConfigValue( config, "affinity_sim", affinity_sim );
        ReadConfigValue( config, "use_affinity", use_affinity );
        ReadConfigValue( config, "chaos", chaos_percent );
        ReadConfigValue( config, "policy", policy_value );
        ReadConfigValue( config, "forecast_mode", forecast_mode );
        ReadConfigValue( config, "demand_mode", demand_mode );
        ReadConfigValue( config, "demand_tape", demand_tape_path );

        // Strict SO mode (этап 5, изолированный флаг; дефолт выключен).
        // Используем объект из внешней области: после разбора он передаётся в engine.
        ReadConfigValue( config, "strict_so", strict_so_cfg.enabled );
        std::string strict_so_buffer;
        ReadConfigValue( config, "strict_so_buffer", strict_so_buffer );
        if( !strict_so_buffer.empty() ) {
            if( strict_so_buffer == "free" ) strict_so_cfg.buffer_mode = traffic::router::compute::StrictSoConfig::BufferMode::kFree;
            else if( strict_so_buffer == "penalty" ) strict_so_cfg.buffer_mode = traffic::router::compute::StrictSoConfig::BufferMode::kPenalty;
            else if( strict_so_buffer == "cap" ) strict_so_cfg.buffer_mode = traffic::router::compute::StrictSoConfig::BufferMode::kCap;
            else throw std::invalid_argument( "strict_so_buffer: ожидается free|penalty|cap" );
        }
        ReadConfigValue( config, "strict_so_update_every_frames", strict_so_cfg.msa_update_every_frames );
        ReadConfigValue( config, "strict_so_flow_threshold", strict_so_cfg.msa_flow_change_threshold );
        ReadConfigValue( config, "strict_so_split_denominator", strict_so_cfg.msa_split_denominator );
        ReadConfigValue( config, "strict_so_stall_patience", strict_so_cfg.msa_stall_patience );
        ReadConfigValue( config, "single_fifo_ignore_lanes", strict_so_cfg.single_fifo_ignore_lanes );
        strict_so_cfg.strict_priority_round_v2 = true;
        if( strict_so_cfg.single_fifo_ignore_lanes &&
            ( !strict_so_cfg.enabled ||
              strict_so_cfg.buffer_mode != traffic::router::compute::StrictSoConfig::BufferMode::kCap ) )
        {
            throw std::invalid_argument( "single_fifo_ignore_lanes требует strict_so=true и strict_so_buffer=cap" );
        }

        if( config.contains( "forecast_mode" ) && forecast_mode != "rolling_edge_occupancy" )
            throw std::invalid_argument( "Этот исполняемый файл поддерживает только forecast_mode=rolling_edge_occupancy" );
        if( config.contains( "demand_mode" ) && demand_mode != "closed_loop" && demand_mode != "record" && demand_mode != "fixed_replay" )
            throw std::invalid_argument( "demand_mode: ожидается closed_loop, record или fixed_replay" );
        ReadConfigValue( config, "seed", seed );
        ReadConfigValue( config, "dt", dt );
        ReadConfigValue( config, "json", json_path );
        if( config.contains( "wp_dist" ) )
        {
            const auto * values = config[ "wp_dist" ].as_array();
            if( !values ) throw std::invalid_argument( "wp_dist должен быть массивом чисел" );
            wp_dist.clear();
            for( const auto & value : *values )
            {
                const auto number = value.value< double >();
                if( !number ) throw std::invalid_argument( "wp_dist содержит не число" );
                wp_dist.push_back( *number );
            }
        }
        const auto parent = std::filesystem::absolute( config_path ).parent_path();
        if( config.contains( "data" ) && std::filesystem::path( data_path ).is_relative() )
            data_path = (parent / data_path).lexically_normal().string();
        if( config.contains( "scenario" ) && !scenario_path.empty() && std::filesystem::path( scenario_path ).is_relative() )
            scenario_path = (parent / scenario_path).lexically_normal().string();
        if( !json_path.empty() && std::filesystem::path( json_path ).is_relative() )
            json_path = (parent / json_path).lexically_normal().string();
    }

    const auto parse_uint = []( const std::string & text, uint64_t maximum ) {
        size_t used = 0;
        if( text.empty() || text.front() == '-' ) throw std::invalid_argument( "Ожидается неотрицательное целое" );
        const auto value = std::stoull( text, &used );
        if( used != text.size() || value > maximum ) throw std::invalid_argument( "Целый аргумент вне диапазона: " + text );
        return value;
    };
    const auto parse_float = []( const std::string & text ) {
        size_t used = 0;
        const float value = std::stof( text, &used );
        if( used != text.size() || !std::isfinite( value ) )
            throw std::invalid_argument( "Ожидается конечное число: " + text );
        return value;
    };
    for( int i = 1; i < argc; ++i )
    {
        const std::string arg = argv[ i ];
        if( arg == "--validate-config" ) { validate_config = true; continue; }
        if( arg == "--help" )
        {
            std::cout << "simulation_benchmark --config run.toml [--policy td_alt|oracle_ue|oracle_so] [--forecast_mode rolling_edge_occupancy] [--demand_mode closed_loop|record|fixed_replay] [--demand_tape PATH] [--scenario PATH] [--json result.json]\n"
                         "  Алиасы policy: ue, so\n"
                         "  --validate-config  Проверка параметров без загрузки графа\n";
            return 0;
        }
        if( i + 1 >= argc ) throw std::invalid_argument( "Нет значения для " + arg );
        const std::string value = argv[ ++i ];
        if( arg == "--config" ) continue;
        if( arg == "--agents" ) num_agents = parse_uint( value, UINT32_MAX );
        else if( arg == "--asf" ) asf = parse_uint( value, UINT16_MAX );
        else if( arg == "--accel" ) accel = parse_float( value );
        else if( arg == "--duration" ) duration_sim_sec = parse_uint( value, UINT32_MAX );
        else if( arg == "--affinity_sim" ) affinity_sim = parse_uint( value, UINT32_MAX );
        else if( arg == "--use_affinity" ) use_affinity = parse_uint( value, 1 ) != 0;
        else if( arg == "--chaos" ) chaos_percent = parse_uint( value, 100 );
        else if( arg == "--data" ) data_path = value;
        else if( arg == "--scenario" ) scenario_path = value;
        else if( arg == "--policy" ) policy_value = value;
        else if( arg == "--demand_mode" ) demand_mode = value;
        else if( arg == "--demand_tape" ) demand_tape_path = value;
         else if( arg == "--seed" ) seed = parse_uint( value, UINT32_MAX );
        else if( arg == "--dt" ) dt = parse_float( value );
        else if( arg == "--json" ) json_path = value;
        else if( arg == "--wp_dist" )
        {
            wp_dist.clear();
            std::stringstream values( value );
            std::string item;
            while( std::getline( values, item, ',' ) ) wp_dist.push_back( parse_float( item ) );
        }
        else throw std::invalid_argument( "Неизвестный аргумент: " + arg );
    }
    policy = ParsePolicy( policy_value );
    policy_value = PolicyName( policy );
    if( forecast_mode != "rolling_edge_occupancy" ||
        (demand_mode != "closed_loop" && demand_mode != "record" && demand_mode != "fixed_replay") )
        throw std::invalid_argument( "Поддерживаются forecast_mode=rolling_edge_occupancy и demand_mode=closed_loop|record|fixed_replay" );
    if( (demand_mode == "record" || demand_mode == "fixed_replay") && demand_tape_path.empty() )
        throw std::invalid_argument( "record/fixed_replay требуют --demand_tape PATH" );

    if( num_agents == 0 || asf == 0 || duration_sim_sec == 0 || !std::isfinite( dt ) ||
        dt <= 0 || !std::isfinite( accel ) || accel <= 0 || chaos_percent > 100 )
        throw std::invalid_argument( "agents, asf, duration, dt, accel должны быть положительными и конечными" );
    if( !scenario_path.empty() && !std::filesystem::is_regular_file( scenario_path ) )
        throw std::invalid_argument( "scenario: файл не найден или не является обычным файлом: " + scenario_path );
    if( wp_dist.empty() || wp_dist.size() > 15 ||
        !std::all_of( wp_dist.begin(), wp_dist.end(), []( double w ) { return std::isfinite( w ) && w >= 0; } ) ||
        !std::isfinite( std::accumulate( wp_dist.begin(), wp_dist.end(), 0.0 ) ) ||
        std::accumulate( wp_dist.begin(), wp_dist.end(), 0.0 ) <= 0 )
        throw std::invalid_argument( "wp_dist: от 1 до 15 конечных неотрицательных весов с положительной суммой" );
    if( validate_config )
    {
        std::cout << "{\"policy\":\"" << PolicyName( policy ) << "\",\"agents\":" << num_agents
                  << ",\"seed\":" << seed << ",\"dt\":" << dt
                  << ",\"duration\":" << duration_sim_sec << ",\"asf\":" << asf
                  << ",\"demand_mode\":\"" << demand_mode << "\",\"demand_tape\":\"" << JsonEscape( demand_tape_path ) << "\",\"scenario\":\"" << JsonEscape( scenario_path ) << "\",\"forecast_mode\":\"" << forecast_mode << "\""
                  << ",\"demand_tape_hash\":null,\"forecast\":";
        WriteForecastMetadata( std::cout );
        std::cout << ",\"data\":\"" << JsonEscape( data_path ) << "\",\"json\":\"" << JsonEscape( json_path ) << "\"}\n";
        return 0;
    }

    // Привязка главного потока выполняется только по явной настройке.
#ifdef __linux__
    if( use_affinity )
    {
        if( affinity_sim >= CPU_SETSIZE ) throw std::invalid_argument( "affinity_sim вне диапазона CPU_SETSIZE" );
        cpu_set_t cpuset;
        CPU_ZERO( &cpuset );
        CPU_SET( affinity_sim, &cpuset );
        const int rc = pthread_setaffinity_np( pthread_self(), sizeof( cpuset ), &cpuset );
        if( rc != 0 ) throw std::runtime_error( "Не удалось закрепить главный поток за CPU " + std::to_string( affinity_sim ) );
    }
#endif

    if( !json_path.empty() && std::filesystem::exists( json_path ) )
        throw std::runtime_error( "Файл результата уже существует: " + json_path );

    // --- Signal Handling Registration ---
    std::signal( SIGINT, SignalHandler );
    std::signal( SIGTERM, SignalHandler );

    std::cout << "=== Traffic Core Simulation Engine Benchmark ===" << std::endl;
    std::cout << " Agents:   " << num_agents << std::endl;
    std::cout << " ASF:      " << asf << std::endl;
    std::cout << " Accel:    " << accel << "x" << std::endl;
    std::cout << " Duration: " << duration_sim_sec << "s (Simulation time)" << std::endl;
    std::cout << " Chaos:    " << chaos_percent << "%" << std::endl;
    std::cout << " WP Dist:  ";
    for( size_t i = 0; i < wp_dist.size(); ++i ) std::cout << wp_dist[ i ] << ( i == wp_dist.size() - 1 ? "" : "," );
    std::cout << std::endl;
    std::cout << " Data:     " << data_path << std::endl;
    std::cout << " Scenario: " << (scenario_path.empty() ? "default" : scenario_path) << std::endl;
    std::cout << " Policy:   " << PolicyName( policy ) << std::endl;
    std::cout << " Seed:     " << seed << std::endl;
    std::cout << " Demand:   " << demand_mode << std::endl;
    std::cout << " Diurnal profile: " << ((demand_mode == "fixed_replay") ? "disabled" : "enabled") << std::endl;
    std::cout << "================================================" << std::endl;

    // --- Traffic Engine Initialization ---
    std::string cores_str = TRAFFIC_ROUTER_CORES;
    std::vector< int > router_cores;
    std::stringstream ss_cores( cores_str );
    std::string item;
    while( std::getline( ss_cores, item, ',' ) )
    {
        if( !item.empty() ) router_cores.push_back( std::stoi( item ) );
    }

    traffic::core::TrafficEngine engine( router_cores );
    const auto requested_cost_mode = CostMode( policy );
    // Политика выбора маршрута задаётся до загрузки графа; после Init повторяем
    // установку режима, поскольку старые RouterManager не имели отложенной настройки.
    engine.GetRouterManager().SetUseOracle( IsOraclePolicy( policy ) );
    engine.SetOracleCostMode( requested_cost_mode );
    engine.ConfigureStrictSo( strict_so_cfg );

    BenchmarkHeartbeat heartbeat( duration_sim_sec );
    auto init_start_wall = std::chrono::steady_clock::now();
    std::cout << " [1/3] Loading Graphs from: " << data_path << "..." << std::flush;
    auto init_status = engine.Init( data_path, scenario_path );
    if( !init_status )
    {
        std::cerr << "\nFailed to initialize engine: " << init_status.error() << std::endl;
        return 1;
    }
    std::cout << " Done." << std::endl;

    if( IsOraclePolicy( policy ) && !engine.GetRouterManager().IsUsingOracle() )
        throw std::runtime_error( "Для Oracle-политики нужны корректные csr_rev.bin, zone_labels.bin и hub_nodes.bin" );
    if( engine.GetRouterManager().num_edges() < 2 ||
        engine.GetRouterManager().num_edges() != engine.GetRouterManager().num_nodes() ||
        !engine.GetRouterManager().get_edge_attributes_ptr() ||
        ( IsOraclePolicy( policy ) && !engine.GetRouterManager().get_kmagic_ptr() ) )
        throw std::runtime_error( "Неполный набор данных: нужны согласованные геометрия, CSR и attributes.bin; Oracle также требует k_magic.bin" );
    std::cout << " [2/3] num_edges=" << engine.GetRouterManager().num_edges() << std::endl;

    engine.SetOracleCostMode( requested_cost_mode );
    engine.ConfigureStrictSo( strict_so_cfg );
    if( demand_mode == "record" )
        engine.EnableDemandTapeRecording( demand_tape_path );
    else if( demand_mode == "fixed_replay" )
        engine.LoadDemandTapeForReplay( demand_tape_path );
    engine.SetDiurnalProfileEnabled( demand_mode != "fixed_replay" );
    engine.SetAcceleration( accel );
    const auto route_observation_start = std::chrono::steady_clock::now();
    engine.SpawnAgents( num_agents, asf, wp_dist, seed );

    auto init_end_wall = std::chrono::steady_clock::now();
    float init_sec = std::chrono::duration< float >( init_end_wall - init_start_wall ).count();
    std::cout << " Init Phase Done in " << init_sec << "s." << std::endl;

    // --- Initial Warmup ---
    std::cout << " Warmup: Computing initial " << num_agents << " routes..." << std::flush;
    auto warmup_start_wall = std::chrono::steady_clock::now();
    heartbeat.SetPhase( "warmup" );
    engine.Warmup();
    auto warmup_end_wall = std::chrono::steady_clock::now();
    float warmup_sec = std::chrono::duration< float >( warmup_end_wall - warmup_start_wall ).count();
    std::cout << " Done in " << warmup_sec << "s." << std::endl;

    // --- Main Simulation Loop ---

    size_t total_ticks = 0;
    size_t total_edge_transitions = 0;
    size_t reroutes_triggered = 0;
    size_t last_computed_routes = engine.GetRoutesComputed();
    uint32_t peak_virtual_buffer_agents = 0;
    uint32_t peak_queue_agents = 0;
    uint32_t peak_waiting_admission_agents = engine.GetWaitingAdmissionAgents();
    double sampled_admission_agent_sec = 0.0;
    double sampled_buffer_agent_sec = 0.0;
    double sampled_queue_agent_sec = 0.0;
    uint64_t max_occupancy_error = 0;
    uint64_t max_edge_occupancy_error_l1 = 0;
    uint64_t max_invalid_physical_edge_agents = 0;
    uint64_t max_edge_queue_error_l1 = 0;
    uint32_t max_over_jam_edges = 0;
    std::vector< uint64_t > observed_edge_queue( engine.GetMaxLiveVolumes().size(), 0 );
    std::vector< uint64_t > observed_edge_occupancy( engine.GetMaxLiveVolumes().size(), 0 );
    std::ostringstream time_series;
    time_series << std::setprecision( 10 );
    size_t sample_count = 0;
    // Независимый пересчёт по статусам и рёбрам: глобальная сумма может скрыть компенсацию ошибок.
    const auto sample_occupancy = [&]() {
        std::fill( observed_edge_occupancy.begin(), observed_edge_occupancy.end(), 0 );
        std::fill( observed_edge_queue.begin(), observed_edge_queue.end(), 0 );
        uint64_t physical_agents = 0;
        uint64_t invalid_edge_agents = 0;
        uint64_t physical_free_flow = 0;
        uint64_t physical_queue = 0;
        uint64_t physical_in_queue = 0;
        double speed_sum = 0.0;
        double speed_square_sum = 0.0;
        const auto & pool = engine.GetAgentPool();
        for( size_t i = 0; i < pool.status.size(); ++i )
        {
            if( !pool.IsPhysicalDriving(i) && pool.status[i] != AgentStatus::CAP_HOLD ) continue;
            ++physical_agents;
            if( pool.status[i] == AgentStatus::ACTIVE_FREE_FLOW ) ++physical_free_flow;
            else ++physical_queue;
            if( pool.in_queue[i] ) ++physical_in_queue;
            const double speed = pool.velocity_mps[i];
            speed_sum += speed;
            speed_square_sum += speed * speed;
            if( pool.current_edge[i] < observed_edge_occupancy.size() )
            {
                ++observed_edge_occupancy[pool.current_edge[i]];
                if( pool.in_queue[i] ) ++observed_edge_queue[pool.current_edge[i]];
            }
            else ++invalid_edge_agents;
        }
        uint64_t occupancy = 0;
        uint64_t edge_error_l1 = 0;
        uint64_t queue_error_l1 = 0;
        uint32_t over_jam_edges = 0;
        uint64_t used_edges = 0;
        double instant_max_load = 0.0;
        for( size_t e = 0; e < observed_edge_occupancy.size(); ++e )
        {
            const uint64_t live = engine.GetLiveVolumes()[e];
            occupancy += live;
            const uint64_t observed = observed_edge_occupancy[e];
            edge_error_l1 += live > observed ? live - observed : observed - live;
            const uint64_t queued = engine.GetQueueVolumes()[e].load( std::memory_order_relaxed );
            const uint64_t expected_queue = observed_edge_queue[e];
            queue_error_l1 += queued > expected_queue ? queued - expected_queue : expected_queue - queued;
            const auto* attributes = engine.GetRouterManager().get_edge_attributes( e );
            if( live > 0 ) ++used_edges;
            if( attributes && attributes->visual_capacity > 0 ) instant_max_load = std::max(
                instant_max_load, static_cast<double>(live) / attributes->visual_capacity );
            const uint32_t gate_cap = ( attributes && strict_so_cfg.single_fifo_ignore_lanes )
                ? traffic::data_provider::ComputeSingleFifoGateCapacity( attributes->length_m )
                : ( attributes ? std::max<uint32_t>( 1, attributes->jam_capacity ) : 1u );
            if( attributes && live > gate_cap ) ++over_jam_edges;
        }
        const uint64_t error = occupancy > physical_agents ? occupancy - physical_agents : physical_agents - occupancy;
        max_occupancy_error = std::max( max_occupancy_error, error );
        max_edge_occupancy_error_l1 = std::max( max_edge_occupancy_error_l1, edge_error_l1 );
        max_invalid_physical_edge_agents = std::max( max_invalid_physical_edge_agents, invalid_edge_agents );
        max_edge_queue_error_l1 = std::max( max_edge_queue_error_l1, queue_error_l1 );
        max_over_jam_edges = std::max( max_over_jam_edges, over_jam_edges );
        const auto counts = engine.GetAgentCounts();
        if( sample_count++ ) time_series << ",\n";
        time_series << "{\"sim_time_sec\":" << engine.GetCurrentSimTime()
            << ",\"demand_time_sec\":" << engine.GetDemandTimeSec()
            << ",\"total_travel_time_sec\":" << engine.GetTotalTravelTimeSec()
            << ",\"completed_travel_time_sec\":" << engine.GetCompletedTravelTimeSec()
            << ",\"completed_travel_time_sq_sec2\":" << engine.GetCompletedTravelTimeSqSec2()
            << ",\"completed_trip_count\":" << engine.GetCompletedTripCount()
            << ",\"active_travel_time_sec\":" << engine.GetActiveTravelTimeSec()
            << ",\"external_wait_time_sec\":" << engine.GetExternalWaitTimeSec()
            << ",\"tti_sample_count\":" << engine.GetLifetimeTTISampleCount()
            << ",\"tti_sum\":" << engine.GetLifetimeTTISum()
            << ",\"tti_sq_sum\":" << engine.GetLifetimeTTISqSum() << ",\"tti\":";
        if( engine.GetTTISampleCount() ) time_series << engine.GetLifetimeTTI();
        else time_series << "null";
        time_series << ",\"planned_vs_actual_ratio\":";
        if( engine.GetTTISampleCount() ) time_series << engine.GetLifetimePlannedVsActualRatio();
        else time_series << "null";
        time_series << ",\"requested_trips\":" << engine.GetRequestedTrips();
        time_series << ",\"physical_free_flow_agents\":" << physical_free_flow
            << ",\"physical_queue_agents\":" << physical_queue
            << ",\"physical_in_queue_agents\":" << physical_in_queue
            << ",\"virtual_buffer_agents\":" << counts.virtual_buffer
            << ",\"waiting_admission_agents\":" << counts.waiting_admission
            << ",\"pending_route_agents\":" << engine.GetPendingRouteAgents()
            << ",\"completed_trips\":" << engine.GetTotalCompletedRoutes()
            << ",\"unfinished_trips\":" << engine.GetUnfinishedTrips()
            << ",\"unresolved_demand\":" << engine.GetUnresolvedDemandTrips()
            << ",\"teleported_jam_count\":" << engine.GetTeleportedJamCount()
            << ",\"occupancy_error\":" << error
            << ",\"edge_occupancy_error_l1\":" << edge_error_l1
            << ",\"edge_queue_error_l1\":" << queue_error_l1
            << ",\"over_jam_edges\":" << over_jam_edges
            << ",\"mean_physical_speed_mps\":";
        if( physical_agents ) time_series << speed_sum / physical_agents;
        else time_series << "null";
        time_series << ",\"physical_speed_stddev_mps\":";
        if( physical_agents ) time_series << std::sqrt( std::max( 0.0,
            speed_square_sum / physical_agents - std::pow( speed_sum / physical_agents, 2 ) ) );
        else time_series << "null";
        time_series << ",\"used_edges\":" << used_edges << ",\"max_edge_load\":" << instant_max_load << "}";
    };
    sample_occupancy();
    uint32_t initial_over_jam_edges = 0;
    for( size_t e = 0; e < engine.GetMaxLiveVolumes().size(); ++e )
    {
        const auto * attrs = engine.GetRouterManager().get_edge_attributes( e );
        const uint32_t gate_cap = ( attrs && strict_so_cfg.single_fifo_ignore_lanes )
            ? traffic::data_provider::ComputeSingleFifoGateCapacity( attrs->length_m )
            : ( attrs ? std::max<uint32_t>( 1, attrs->jam_capacity ) : 1u );
        if( attrs && engine.GetLiveVolumes()[e] > gate_cap ) ++initial_over_jam_edges;
    }

    std::mt19937 chaos_gen( seed ^ 0x9E3779B9u );
    std::uniform_int_distribution< uint32_t > agent_dist( 0, num_agents - 1 );

    auto start_wall = std::chrono::steady_clock::now();
    auto last_progress = start_wall;
    heartbeat.SetPhase( "simulation" );
    engine.DisableMprForTest();
    std::cout << " Симуляция началась..." << std::endl;

    while( engine.GetCurrentSimTime() < duration_sim_sec && !g_signal_received.load() )
    {
        auto tick_start = std::chrono::steady_clock::now();

        // Chaos Injection (Task 5)
        if( chaos_percent > 0 && total_ticks % 10 == 0 )
        {
            uint32_t agents_to_stop = ( num_agents * chaos_percent ) / 100;
            for( uint32_t i = 0; i < agents_to_stop; ++i )
            {
                uint32_t random_id = agent_dist( chaos_gen );
                auto & agent_pool = engine.GetAgentPool();
                if( agent_pool.IsDriving( random_id ) )
                {
                    agent_pool.velocity_mps[ random_id ] = 0.0f;
                }
            }
        }

        const float step_dt = std::min( dt, duration_sim_sec - engine.GetCurrentSimTime() );
        const auto before_counts = engine.GetAgentCounts();
        sampled_buffer_agent_sec += before_counts.virtual_buffer * step_dt;
        sampled_queue_agent_sec += before_counts.waiting_in_queue * step_dt;
        sampled_admission_agent_sec += before_counts.waiting_admission * step_dt;
        engine.Step( step_dt );
        const auto after_counts = engine.GetAgentCounts();
        peak_virtual_buffer_agents = std::max( peak_virtual_buffer_agents, after_counts.virtual_buffer );
        peak_queue_agents = std::max( peak_queue_agents, after_counts.waiting_in_queue );
        peak_waiting_admission_agents = std::max( peak_waiting_admission_agents, after_counts.waiting_admission );
        sample_occupancy();
        heartbeat.Observe( engine.GetCurrentSimTime(), engine.GetRoutesComputed() );
        const auto now = std::chrono::steady_clock::now();
        if( now - last_progress >= std::chrono::seconds( 5 ) )
        {
            std::cout << "[progress] sim=" << engine.GetCurrentSimTime() << "/" << duration_sim_sec
                      << " completed=" << engine.GetTotalCompletedRoutes()
                      << " buffer=" << engine.GetVirtualBufferAgents()
                      << " teleports=" << engine.GetTeleportedJamCount() << std::endl;
            last_progress = now;
        }
        size_t current_computed = engine.GetRoutesComputed();
        if( current_computed > last_computed_routes )
        {
            reroutes_triggered += ( current_computed - last_computed_routes );
            last_computed_routes = current_computed;
        }

        total_edge_transitions += engine.GetAgentPool().transition_queue.size();
        total_ticks++;

        // Speed regulation (Accel)
        auto tick_end = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast< std::chrono::microseconds >( tick_end - tick_start );
        auto target_micros = static_cast< long long >( ( step_dt / accel ) * 1000000.0f );

        if( elapsed.count() < target_micros )
        {
            std::this_thread::sleep_for( std::chrono::microseconds( target_micros - elapsed.count() ) );
        }
    }

    auto end_wall = std::chrono::steady_clock::now();
    auto total_wall_sec = std::chrono::duration< float >( end_wall - start_wall ).count();

    // Final check for remaining responses
    std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
    engine.Stop();
    const double route_observation_wall_sec = std::chrono::duration< double >(
        std::chrono::steady_clock::now() - route_observation_start ).count();

    // --- Results ---
    size_t final_routes = engine.GetRoutesComputed();

    // Calculate historical maximum physical edge load statistics
    size_t cap_zero = 0, cap_1_25 = 0, cap_25_50 = 0, cap_50_75 = 0, cap_75_85 = 0;
    size_t cap_85_90 = 0, cap_90_95 = 0, cap_95_99 = 0, cap_99_100 = 0, cap_over = 0;
    std::vector< float > all_loads;
    float max_load = 0.0f;
    float p99_load = 0.0f;
    float p95_load = 0.0f;
    float p90_load = 0.0f;

    const auto & max_vols = engine.GetMaxLiveVolumes();
    all_loads.reserve( max_vols.size() );

    for( size_t i = 0; i < max_vols.size(); ++i )
    {
        const auto * attrs = engine.GetRouterManager().get_edge_attributes( static_cast< traffic::EdgeID >( i ) );
        if( !attrs || attrs->visual_capacity == 0 )
        {
            cap_zero++;
            continue;
        }
        // Отношение физической занятости к запечённой visual_capacity, не к оценке из BPR.
        const float capacity = static_cast< float >( attrs->visual_capacity );
        const uint32_t max_vol = max_vols[ i ];
        const float load = static_cast< float >( max_vol ) / capacity;
        if( max_vol > 0 ) all_loads.push_back( load );

        if( max_vol == 0 )       cap_zero++;
        else if( load < 0.25f )  cap_1_25++;
        else if( load < 0.50f )  cap_25_50++;
        else if( load < 0.75f )  cap_50_75++;
        else if( load < 0.85f )  cap_75_85++;
        else if( load < 0.90f )  cap_85_90++;
        else if( load < 0.95f )  cap_90_95++;
        else if( load < 0.99f )  cap_95_99++;
        else if( load <= 1.00f ) cap_99_100++;
        else                     cap_over++;
    }

    std::cout << "================================================" << std::endl;
    std::cout << " Benchmark Finished." << std::endl;
    std::cout << " Init time:        " << init_sec << "s" << std::endl;
    std::cout << " Warmup time:      " << warmup_sec << "s" << std::endl;
    std::cout << " Sim loop time:    " << total_wall_sec << "s" << std::endl;
    std::cout << " Avg TPS (Ticks):  " << static_cast< float >( total_ticks ) / total_wall_sec << std::endl;
    std::cout << " Simulation Speed: " << ( engine.GetCurrentSimTime() / total_wall_sec ) << "x real-time" << std::endl;
    std::cout << " Reroutes total:   " << final_routes << " (Triggered during sim: " << reroutes_triggered << ")" << std::endl;
    std::cout << " Routes Succeeded: " << engine.GetTotalSuccessfulRoutes() << std::endl;
    std::cout << " Routes Failed:    " << engine.GetTotalFailedRoutes() << std::endl;
    std::cout << " Routes Completed: " << engine.GetTotalCompletedRoutes() << " (Agents reached destination)" << std::endl;
    std::cout << " Transition candidates (last substep only, not crossed edges): " << total_edge_transitions << std::endl;
    std::cout << "------------------------------------------------" << std::endl;
    std::cout << " Maximum Physical Edge Load Histogram (All-Time):" << std::endl;
    std::cout << "   0%       load:  " << cap_zero << " edges" << std::endl;
    std::cout << "   1-25%    load:  " << cap_1_25 << " edges" << std::endl;
    std::cout << "  25-50%    load:  " << cap_25_50 << " edges" << std::endl;
    std::cout << "  50-75%    load:  " << cap_50_75 << " edges" << std::endl;
    std::cout << "  75-85%    load:  " << cap_75_85 << " edges" << std::endl;
    std::cout << "  85-90%    load:  " << cap_85_90 << " edges" << std::endl;
    std::cout << "  90-95%    load:  " << cap_90_95 << " edges" << std::endl;
    std::cout << "  95-99%    load:  " << cap_95_99 << " edges" << std::endl;
    std::cout << "  99-100%   load:  " << cap_99_100 << " edges" << std::endl;
    std::cout << "   >100%    load:  " << cap_over << " edges (Over capacity bottleneck)" << std::endl;

    if( !all_loads.empty() )
    {
        std::sort( all_loads.begin(), all_loads.end() );
        max_load = all_loads.back();
        p99_load = all_loads[ static_cast< size_t >( 0.99f * ( all_loads.size() - 1 ) ) ];
        p95_load = all_loads[ static_cast< size_t >( 0.95f * ( all_loads.size() - 1 ) ) ];
        p90_load = all_loads[ static_cast< size_t >( 0.90f * ( all_loads.size() - 1 ) ) ];
        std::cout << "------------------------------------------------" << std::endl;
        std::cout << " Maximum Load Statistics (Non-zero edges):" << std::endl;
        std::cout << "  Max Load: " << all_loads.back() << std::endl;
        std::cout << "  P99 Load: " << all_loads[ static_cast< size_t >( 0.99f * ( all_loads.size() - 1 ) ) ] << std::endl;
        std::cout << "  P95 Load: " << all_loads[ static_cast< size_t >( 0.95f * ( all_loads.size() - 1 ) ) ] << std::endl;
        std::cout << "  P90 Load: " << all_loads[ static_cast< size_t >( 0.90f * ( all_loads.size() - 1 ) ) ] << std::endl;
    }

    double process_cpu_sec = 0.0;
#ifdef __linux__
    struct rusage final_usage{};
    if( getrusage( RUSAGE_SELF, &final_usage ) == 0 )
        process_cpu_sec = final_usage.ru_utime.tv_sec + final_usage.ru_stime.tv_sec +
            (final_usage.ru_utime.tv_usec + final_usage.ru_stime.tv_usec) / 1.0e6;
#endif
    if( !json_path.empty() )
    {
        const auto counts = engine.GetAgentCounts();
        const auto cost_mode = engine.GetOracleCostMode();
        const double safe_wall_sec = std::max( 1.0e-9, static_cast< double >( total_wall_sec ) );
        // Интервал от предъявления первого спроса до остановки включает прогрев и завершение обработки.
        const double route_qps = static_cast< double >( final_routes ) / std::max( 1.0e-9, route_observation_wall_sec );
        const double avg_route_us = engine.GetRouteTimeCount() > 0
            ? static_cast< double >( engine.GetRouteTimeSumUs() ) / engine.GetRouteTimeCount()
            : 0.0;

        std::ofstream json( json_path );
        json << std::setprecision( std::numeric_limits<double>::max_digits10 );
        if( !json )
        {
            std::cerr << "Failed to open JSON output: " << json_path << std::endl;
            return 1;
        }
        json << "{\n"
             << "  \"finished_count\": " << engine.GetTotalCompletedRoutes() << ",\n"
             << "  \"scc_detected\": " << traffic::core::g_scc_detected.load() << ",\n"
             << "  \"siphon_blocks\": " << traffic::core::g_siphon_blocks.load() << ",\n"
             << "  \"yield_success\": " << traffic::core::g_yield_success.load() << ",\n"
             << "  \"enroute_detour\": " << traffic::core::g_enroute_detour.load() << ",\n"
             << "  \"sum_demand_time_sec\": " << engine.GetDemandTimeSec() << ",\n"
             << "  \"sum_external_wait_sec\": " << engine.GetExternalWaitTimeSec() << ",\n"
             << "  \"sum_travel_time\": " << engine.GetTotalTravelTimeSec() << ",\n"
             << "  \"schema_version\": 1,\n"
             << "  \"policy\": \"" << PolicyName( policy ) << "\",\n"
             << "  \"forecast_mode\": \"" << forecast_mode << "\",\n"
             << "  \"demand_mode\": \"" << demand_mode << "\",\n"
             << "  \"demand_tape_hash\": " << (engine.GetDemandTapeHash().empty() ? "null" : "\"" + engine.GetDemandTapeHash() + "\"") << ",\n"
             << "  \"demand_tape\": {\"schema_version\": 1, \"path\": \"" << JsonEscape( demand_tape_path ) << "\", \"loaded_events\": " << engine.GetDemandTapeLoadedEvents()
             << ", \"recorded_events\": " << engine.GetDemandTapeRecordedEvents()
             << ", \"due_events\": " << engine.GetDemandTapeDueEvents()
             << ", \"dispatched_events\": " << engine.GetDemandTapeDispatchedEvents()
             << ", \"pending_events\": " << engine.GetDemandTapePendingEvents()
             << ", \"pending_backlog_events\": " << engine.GetDemandTapePendingEvents()
             << ", \"rejected_events\": 0},\n"
             << "  \"single_fifo_ignore_lanes\": " << (strict_so_cfg.single_fifo_ignore_lanes ? "true" : "false") << ",\n"
             << "  \"physical_capacity_profile\": \"" << (strict_so_cfg.single_fifo_ignore_lanes ? "single_fifo_1d_gate" : "default_jam_capacity") << "\",\n"
             << "  \"forecast_runtime\": {\"build\": " << engine.GetForecastBuildCount()
             << ", \"requested_mode\": \"" << JsonEscape( forecast_mode ) << "\""
             << ", \"effective_mode\": \"" << (strict_so_cfg.single_fifo_ignore_lanes ? "disabled" : JsonEscape( forecast_mode )) << "\""
             << ", \"valid\": " << engine.GetForecastValidCount()
             << ", \"limited\": " << engine.GetForecastLimitedCount()
             << ", \"publish\": " << engine.GetForecastPublishCount()
             << ", \"last_invalid_reason\": \"" << JsonEscape( engine.GetForecastLastInvalidReason() ) << "\"},\n"
             << "  \"data_path\": \"" << JsonEscape( data_path ) << "\",\n"
             << "  \"seed\": " << seed << ",\n"
             << "  \"agents_configured\": " << num_agents << ",\n"
             << "  \"asf\": " << asf << ",\n"
             << "  \"duration_sec\": " << duration_sim_sec << ",\n"
             << "  \"actual_sim_time_sec\": " << engine.GetCurrentSimTime() << ",\n"
             << "  \"interrupted\": " << (g_signal_received.load() ? "true" : "false") << ",\n"
             << "  \"initial_demand_hash\": \"" << engine.GetInitialDemandHash() << "\",\n"
             << "  \"dt_sec\": " << dt << ",\n"
             << "  \"acceleration\": " << accel << ",\n"
             << "  \"demand_sequence_hash\": \"" << engine.GetDemandSequenceHash() << "\",\n"
             << "  \"diurnal_profile_enabled\": " << (engine.GetDiurnalProfileEnabled() ? "true" : "false") << ",\n"
             << "  \"chaos_percent\": " << chaos_percent << ",\n"
             << "  \"wp_dist\": [";
        for( size_t i = 0; i < wp_dist.size(); ++i ) json << (i ? "," : "") << wp_dist[i];
        json << "],\n"
             << "  \"build\": {\"router_threads\":" << router_cores.size()
             << ",\"router_cores\":\"" << JsonEscape( cores_str ) << "\",\"openmp_max_threads\":" << omp_get_max_threads()
             << ",\"profiling\":" << (engine.IsProfilingEnabled() ? "true" : "false") << "},\n"
             << "  \"forecast\": {\n"
             << "    \"horizon_slots\": " << kForecastSlots << ",\n"
             << "    \"horizon_sec\": " << kForecastHorizonSec << ",\n"
             << "    \"slot_width_sec\": " << kBucketWidthSec << ",\n"
             << "    \"semantics\": \"vehicle_seconds_per_slot\",\n"
             << "    \"live_occupancy_separate\": true,\n"
             << "    \"has_time_axis\": false\n"
             << "  },\n"
             << "  \"oracle\": {\n"
             << "    \"enabled\": " << ( IsOraclePolicy( policy ) ? "true" : "false" ) << ",\n"
             << "    \"cost_mode\": ";
        if( IsOraclePolicy( policy ) ) json << "\"" << OracleCostModeName( cost_mode ) << "\"";
        else json << "null";
        json << ",\n"
             << "    \"field_update_interval_sec\": " << engine.GetOracleFieldUpdateIntervalSec() << ",\n"
             << "    \"prediction_horizon_sec\": null,\n"
             << "    \"has_time_axis\": false,\n"
             << "    \"oracle_route_calls\": " << engine.GetRouterManager().GetOracleRouteCalls() << ",\n"
             << "    \"alt_route_calls\": " << engine.GetRouterManager().GetAltRouteCalls() << ",\n"
             << "    \"field_update_count\": " << engine.GetOracleFieldUpdateCount() << ",\n"
             << "    \"field_update_time_us\": " << engine.GetOracleFieldUpdateTimeUs() << ",\n"
             << "    \"field_last_update_time_us\": " << engine.GetOracleFieldLastUpdateTimeUs() << "\n"
             << "  },\n"
             << "  \"temporal_policy\": {\"format\": "
             << (!IsOraclePolicy(policy) ? "null" : policy == BenchmarkPolicy::OracleSO ? "\"F2\"" : "\"R14\"")
             << ", \"zones_built\": " << engine.GetRouterManager().GetTemporalPolicyBuildCount()
             << ", \"generations_published\": " << engine.GetRouterManager().GetTemporalPublishedGenerations()
             << ", \"active_generation\": " << engine.GetRouterManager().GetTemporalPolicyGenerationId()
             << ", \"active_revision\": " << engine.GetRouterManager().GetAcceptedTemporalRevision()
             << ", \"route_calls\": " << engine.GetRouterManager().GetTemporalRouteCalls()
             << ", \"route_hits\": " << engine.GetRouterManager().GetTemporalRouteHits()
             << ", \"route_fallbacks\": " << engine.GetRouterManager().GetTemporalRouteFallbacks()
             << ", \"f2_zones_built\": " << engine.GetRouterManager().GetTemporalF2ZonesBuilt()
             << ", \"f2_route_hits\": " << engine.GetRouterManager().GetTemporalF2RouteHits()
             << ", \"f2_steps_in_hits\": " << engine.GetRouterManager().GetTemporalF2Steps()
             << ", \"active_f2_shared_bytes\": " << engine.GetRouterManager().GetTemporalF2SharedBytes() << "},\n"
             << "  \"deadlock\": {\n"
             << "    \"enabled\": " << ( engine.GetDeadlockMitigationEnabled() ? "true" : "false" ) << ",\n"
             << "    \"mode\": " << static_cast< uint32_t >( engine.GetDeadlockMitigationMode() ) << ",\n"
             << "    \"time_to_teleport_sec\": " << engine.GetTimeToTeleportSec() << ",\n"
             << "    \"min_virtual_speed_mps\": " << engine.GetMinVirtualSpeedMps() << ",\n"
             << "    \"meso_jam_threshold_pct\": " << engine.GetMesoJamThresholdPct() << "\n"
             << "  },\n"
             << "  \"metrics\": {\n"
             << "    \"demand_requested\": " << engine.GetRequestedTrips() << ",\n"
             << "    \"demand_unresolved\": " << engine.GetUnresolvedDemandTrips() << ",\n"
             << "    \"demand_time_sec\": " << engine.GetDemandTimeSec() << ",\n"
             << "    \"external_wait_time_sec\": " << engine.GetExternalWaitTimeSec() << ",\n"
             << "    \"time_accounting_error_sec\": " << engine.GetDemandTimeSec() - engine.GetTotalTravelTimeSec() - engine.GetExternalWaitTimeSec() << ",\n"
             << "    \"routes_computed\": " << final_routes << ",\n"
             << "    \"routes_succeeded\": " << engine.GetTotalSuccessfulRoutes() << ",\n"
             << "    \"routes_failed\": " << engine.GetTotalFailedRoutes() << ",\n"
             << "    \"routes_completed\": " << engine.GetTotalCompletedRoutes() << ",\n"
             << "    \"routes_started\": " << engine.GetStartedTrips() << ",\n"
             << "    \"routes_unfinished\": " << engine.GetUnfinishedTrips() << ",\n"
             << "    \"pending_route_agents\": " << engine.GetPendingRouteAgents() << ",\n"
             << "    \"driving_agents\": " << counts.driving << ",\n"
             << "    \"rerouting_agents\": " << counts.rerouting << ",\n"
             << "    \"waiting_spawn_agents\": " << counts.waiting_spawn << ",\n"
             << "    \"waiting_admission_agents\": " << counts.waiting_admission << ",\n"
             << "    \"peak_waiting_admission_agents_sampled\": " << peak_waiting_admission_agents << ",\n"
             << "    \"waiting_admission_agent_sec_sampled\": " << sampled_admission_agent_sec << ",\n"
             << "    \"virtual_buffer_agents\": " << counts.virtual_buffer << ",\n"
             << "    \"queue_agents\": " << counts.waiting_in_queue << ",\n"
             << "    \"completed_travel_time_sec\": " << engine.GetCompletedTravelTimeSec() << ",\n"
             << "    \"completed_travel_time_sq_sec2\": " << engine.GetCompletedTravelTimeSqSec2() << ",\n"
             << "    \"completed_trip_count\": " << engine.GetCompletedTripCount() << ",\n"
             << "    \"active_travel_time_sec\": " << engine.GetActiveTravelTimeSec() << ",\n"
             << "    \"total_travel_time_sec\": " << engine.GetTotalTravelTimeSec() << ",\n"
             << "    \"tti\": " << engine.GetLifetimeTTI() << ",\n"
             << "    \"tti_sum\": " << engine.GetLifetimeTTISum() << ",\n"
             << "    \"tti_sq_sum\": " << engine.GetLifetimeTTISqSum() << ",\n"
             << "    \"planned_vs_actual_ratio\": " << engine.GetLifetimePlannedVsActualRatio() << ",\n"
             << "    \"teleported_jam_count\": " << engine.GetTeleportedJamCount() << ",\n"
             << "    \"routes_discarded\": " << engine.GetTotalDiscardedRoutes() << ",\n"
             << "    \"routes_stale\": " << engine.GetTotalStaleRoutes() << ",\n"
              << "    \"routes_stale_initial\": " << engine.GetTotalStaleInitialRoutes() << ",\n"
              << "    \"routes_stale_reroute\": " << engine.GetTotalStaleRerouteRoutes() << ",\n"
              
             << "    \"profiled_routes\": " << engine.GetProfiledRoutesCount() << ",\n"
             << "    \"visited_nodes\": " << engine.GetTotalVisitedNodes() << ",\n"
             << "    \"route_cycles\": " << engine.GetTotalRouteCycles() << ",\n"
             << "    \"tti_sample_count\": " << engine.GetLifetimeTTISampleCount() << ",\n"
             << "    \"peak_virtual_buffer_agents_sampled\": " << peak_virtual_buffer_agents << ",\n"
             << "    \"virtual_buffer_agent_sec_sampled\": " << sampled_buffer_agent_sec << ",\n"
             << "    \"peak_queue_agents_sampled\": " << peak_queue_agents << ",\n"
             << "    \"queue_agent_sec_sampled\": " << sampled_queue_agent_sec << ",\n"
             << "    \"max_occupancy_conservation_error\": " << max_occupancy_error << ",\n"
             << "    \"max_edge_occupancy_conservation_error_l1\": " << max_edge_occupancy_error_l1 << ",\n"
             << "    \"max_invalid_physical_edge_agents\": " << max_invalid_physical_edge_agents << ",\n"
             << "    \"max_edge_queue_conservation_error_l1\": " << max_edge_queue_error_l1 << ",\n"
             << "    \"max_over_jam_edges_sampled\": " << max_over_jam_edges << ",\n"
             << "    \"initial_over_jam_edges\": " << initial_over_jam_edges << ",\n"
             << "    \"edges_crossed\": null,\n"
             << "    \"transition_candidates_last_substep_sum\": " << total_edge_transitions << "\n"
             << "  },\n"
             << "  \"time_series_sample_interval_sec\": " << dt << ",\n"
             << "  \"time_series\": [\n" << time_series.str() << "\n  ],\n"
             << "  \"certification\": {\"global_dso_proven\":false,\"physical_invariants_passed\":null,\"ue_equilibrium_proven\":false,\"physical_invariants_observed_check_passed\":"
             << (max_occupancy_error == 0 && max_edge_occupancy_error_l1 == 0 &&
                 max_invalid_physical_edge_agents == 0 && max_edge_queue_error_l1 == 0 &&
                 max_over_jam_edges == 0 && initial_over_jam_edges == 0 ? "true" : "false")
             << ",\"physical_invariants_basis\":\"partial_sampled_occupancy_queue_and_admission_checks_only\""
             << ",\"time_censored\":" << (engine.GetUnresolvedDemandTrips() ? "true" : "false") << "},\n"
             << "  \"edge_load\": {\n"
             << "    \"basis\": \"historical_peak_occupancy_over_visual_capacity_on_used_edges\",\n"
             << "    \"max\": " << max_load << ",\n"
             << "    \"p99\": " << p99_load << ",\n"
             << "    \"p95\": " << p95_load << ",\n"
             << "    \"p90\": " << p90_load << "\n"
             << "  },\n"
             << "  \"runtime\": {\n"
             << "    \"init_sec\": " << init_sec << ",\n"
             << "    \"warmup_sec\": " << warmup_sec << ",\n"
             << "    \"simulation_wall_sec\": " << total_wall_sec << ",\n"
             << "    \"simulation_speed\": " << ( static_cast< double >( engine.GetCurrentSimTime() ) / safe_wall_sec ) << ",\n"
             << "    \"tick_tps\": " << ( static_cast< double >( total_ticks ) / safe_wall_sec ) << ",\n"
             << "    \"route_qps\": " << route_qps << ",\n"
             << "    \"route_observation_wall_sec\": " << route_observation_wall_sec << ",\n"
             << "    \"route_time_avg_us\": " << avg_route_us << ",\n"
             << "    \"route_time_max_us\": " << engine.GetRouteTimeMaxUs() << ",\n"
             << "    \"strict_so\": {\n"
             << "      \"enabled\": " << ( engine.GetStrictSoConfig().enabled ? "true" : "false" ) << ",\n"
             << "      \"buffer_mode\": " << static_cast< uint32_t >( engine.GetStrictSoConfig().buffer_mode ) << ",\n"
             << "      \"cap_cycle_ticks\": " << engine.GetStrictSoCapCycleTicks() << ",\n"
             << "      \"cap_teleport_ticks\": " << engine.GetStrictSoCapTeleportTicks() << ",\n"
             << "      \"msa_frames_seen\": " << engine.GetStrictSoMsaMonitoring().frames_seen << ",\n"
             << "      \"msa_recompute_count\": " << engine.GetStrictSoMsaMonitoring().recompute_count << ",\n"
             << "      \"msa_skipped_threshold\": " << engine.GetStrictSoMsaMonitoring().skipped_threshold << ",\n"
             << "      \"msa_skipped_period\": " << engine.GetStrictSoMsaMonitoring().skipped_period << ",\n"
             << "      \"msa_total_recompute_seconds\": " << engine.GetStrictSoMsaMonitoring().total_recompute_seconds << "\n"
             << "    },\n"
             << "    \"process_cpu_sec\": " << process_cpu_sec << ",\n"
             << "    \"peak_rss_kb\": " << PeakRssKb() << "\n"
             << "  }\n"
             << "}\n";
        std::cout << " JSON result:     " << json_path << std::endl;
    }

    std::cout << "================================================" << std::endl;

    return g_signal_received.load() ? 130 : 0;
}
catch( const std::exception & error )
{
    std::cerr << "Ошибка бенчмарка: " << error.what() << std::endl;
    return 2;
}
