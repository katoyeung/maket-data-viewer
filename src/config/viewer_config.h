/**
 * @file viewer_config.h
 * @brief Configuration for market viewer
 */

#pragma once

#include <string>
#include <vector>
#include <optional>
#include "profile_loader.h"

namespace mkt_viewer {

/**
 * @brief Exchange configuration for viewer
 */
struct ExchangeViewerConfig {
    std::string name;
    std::string websocket_url;
    std::vector<std::string> symbols;
};

/**
 * @brief Viewer configuration
 */
struct ViewerConfig {
    std::string profile_name{"default"};
    std::vector<ExchangeViewerConfig> exchanges;
    uint32_t display_update_interval_ms{50};  // Changed from 500ms to 50ms for real-time trading
    size_t disruptor_buffer_size{1024};
    bool enable_latency_metrics{true};
    
    // Trading console options
    bool show_trade_tape{false};  // Disabled - orderbook only
    bool show_ticker_stats{false};  // Disabled - orderbook only
    bool show_depth_chart{false};  // Disabled for cleaner display
    size_t trade_history_size{100};
    std::string layout_mode{"orderbook_only"};  // Orderbook only mode
    
    // Legacy single-exchange support (for backward compatibility)
    std::string exchange_name{"binance"};
    std::vector<std::string> symbols{"BTCUSDT", "ETHUSDT"};
    std::string binance_websocket_url{""}; // Empty = use default from parser
    
    // Load from profile
    bool load_profile(const std::string& profile_name);
    
    // Parse command line arguments
    void parse_args(int argc, char* argv[]);
    
    // Print configuration
    void print() const;
    
private:
    void apply_profile(const ProfileConfig& profile);
};

} // namespace mkt_viewer

