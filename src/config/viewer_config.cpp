/**
 * @file viewer_config.cpp
 * @brief Configuration implementation
 */

#include "viewer_config.h"
#include <iostream>
#include <algorithm>
#include <cstring>

namespace mkt_viewer {

bool ViewerConfig::load_profile(const std::string& profile_name) {
    this->profile_name = profile_name;
    
    std::string profile_path = ProfileConfig::find_profile_file(profile_name);
    if (profile_path.empty()) {
        return false;
    }
    
    auto profile = ProfileConfig::load_from_file(profile_path);
    if (!profile) {
        return false;
    }
    
    apply_profile(*profile);
    return true;
}

void ViewerConfig::apply_profile(const ProfileConfig& profile) {
    display_update_interval_ms = profile.update_interval_ms;
    disruptor_buffer_size = profile.disruptor_buffer_size;
    enable_latency_metrics = profile.enable_latency_metrics;
    
    // Convert profile exchanges to viewer config exchanges
    exchanges.clear();
    for (const auto& ex : profile.exchanges) {
        ExchangeViewerConfig ex_config;
        ex_config.name = ex.name;
        ex_config.websocket_url = ex.websocket_url;
        ex_config.symbols = ex.symbols;
        exchanges.push_back(ex_config);
    }
    
    // For backward compatibility, set first exchange as default
    if (!exchanges.empty()) {
        exchange_name = exchanges[0].name;
        symbols = exchanges[0].symbols;
        // Exchange-agnostic URL handling (no hardcoded exchange checks)
        if (!exchanges[0].websocket_url.empty()) {
            binance_websocket_url = exchanges[0].websocket_url;  // Legacy field, kept for compatibility
        }
    }
}

void ViewerConfig::parse_args(int argc, char* argv[]) {
    bool profile_loaded = false;
    
    // First pass: look for profile argument (support common typos)
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--profile" || arg == "-p" || arg == "--profil") {
            if (i + 1 < argc) {
                std::string profile = argv[++i];
                load_profile(profile);
                profile_loaded = true;
            }
            break; // Profile loaded, break to process other args
        }
    }
    
    // If no profile specified, try loading default profile
    if (!profile_loaded) {
        std::string profile_path = ProfileConfig::find_profile_file("default");
        if (!profile_path.empty()) {
            load_profile("default");
            profile_loaded = true;
        }
    }
    
    // Second pass: process other arguments (may override profile settings)
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        
        if (arg == "--profile" || arg == "-p" || arg == "--profil") {
            // Already processed
            if (i + 1 < argc) i++; // Skip profile name
        } else if (arg == "--exchange" || arg == "-e") {
            if (i + 1 < argc) {
                exchange_name = argv[++i];
                // Update first exchange or create new one
                if (exchanges.empty()) {
                    ExchangeViewerConfig ex;
                    ex.name = exchange_name;
                    exchanges.push_back(ex);
                } else {
                    exchanges[0].name = exchange_name;
                }
            }
        } else if (arg == "--symbol" || arg == "-s") {
            if (i + 1 < argc) {
                symbols.clear();
                symbols.push_back(argv[++i]);
                if (!exchanges.empty()) {
                    exchanges[0].symbols = symbols;
                }
            }
        } else if (arg == "--symbols") {
            if (i + 1 < argc) {
                symbols.clear();
                std::string symbols_str = argv[++i];
                // Simple comma-separated parsing
                size_t pos = 0;
                while ((pos = symbols_str.find(',')) != std::string::npos) {
                    symbols.push_back(symbols_str.substr(0, pos));
                    symbols_str.erase(0, pos + 1);
                }
                if (!symbols_str.empty()) {
                    symbols.push_back(symbols_str);
                }
                if (!exchanges.empty()) {
                    exchanges[0].symbols = symbols;
                }
            }
        } else if (arg == "--url" || arg == "-u") {
            if (i + 1 < argc) {
                binance_websocket_url = argv[++i];
                // Exchange-agnostic URL handling (apply to first exchange regardless of name)
                if (!exchanges.empty()) {
                    exchanges[0].websocket_url = binance_websocket_url;
                }
            }
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: " << argv[0] << " [options]\n"
                      << "Options:\n"
                      << "  --profile, -p <name>     Load configuration profile (default: default)\n"
                      << "  --exchange, -e <name>    Exchange name (default: binance)\n"
                      << "  --symbol, -s <symbol>     Single symbol (default: BTCUSDT)\n"
                      << "  --symbols <list>         Comma-separated symbols (default: BTCUSDT,ETHUSDT)\n"
                      << "  --url, -u <url>           WebSocket URL (default: auto from exchange)\n"
                      << "  --help, -h                Show this help\n"
                      << "\n"
                      << "Profiles:\n"
                      << "  Profiles are JSON files in the 'profiles/' directory.\n"
                      << "  Available profiles: default, production, binance\n";
        }
    }
    
    // If no profile loaded and no exchanges set, use defaults
    if (exchanges.empty()) {
        ExchangeViewerConfig default_ex;
        default_ex.name = exchange_name;
        default_ex.symbols = symbols;
        default_ex.websocket_url = binance_websocket_url;
        exchanges.push_back(default_ex);
    }
}

void ViewerConfig::print() const {
    std::cout << "=== Market Viewer Configuration ===" << std::endl;
    if (!profile_name.empty() && profile_name != "default") {
        std::cout << "Profile: " << profile_name << std::endl;
    }
    
    if (exchanges.size() == 1) {
        std::cout << "Exchange: " << exchanges[0].name << std::endl;
        std::cout << "Symbols: ";
        for (size_t i = 0; i < exchanges[0].symbols.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << exchanges[0].symbols[i];
        }
        std::cout << std::endl;
    } else {
        std::cout << "Exchanges: " << exchanges.size() << std::endl;
        for (size_t i = 0; i < exchanges.size(); ++i) {
            std::cout << "  [" << (i+1) << "] " << exchanges[i].name << ": ";
            for (size_t j = 0; j < exchanges[i].symbols.size(); ++j) {
                if (j > 0) std::cout << ", ";
                std::cout << exchanges[i].symbols[j];
            }
            std::cout << std::endl;
        }
    }
    
    std::cout << "Display update interval: " << display_update_interval_ms << "ms" << std::endl;
    std::cout << "Disruptor buffer size: " << disruptor_buffer_size << std::endl;
    std::cout << "Latency metrics: " << (enable_latency_metrics ? "enabled" : "disabled") << std::endl;
    std::cout << std::endl;
}

} // namespace mkt_viewer

