/**
 * @file profile_loader.h
 * @brief Profile loader for JSON configuration files
 */

#pragma once

#include <string>
#include <vector>
#include <map>

namespace mkt_viewer {

/**
 * @brief Exchange configuration from profile
 */
struct ExchangeConfig {
    std::string name;
    std::string websocket_url;
    std::vector<std::string> symbols;
};

/**
 * @brief Profile configuration structure
 */
struct ProfileConfig {
    std::string profile_name;
    std::vector<ExchangeConfig> exchanges;
    uint32_t update_interval_ms{500};
    size_t disruptor_buffer_size{1024};
    bool enable_latency_metrics{true};
    
    // Load profile from JSON file
    static std::optional<ProfileConfig> load_from_file(const std::string& profile_path);
    
    // Find profile file in standard locations
    static std::string find_profile_file(const std::string& profile_name);
};

} // namespace mkt_viewer

