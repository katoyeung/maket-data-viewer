/**
 * @file profile_loader.cpp
 * @brief Profile loader implementation
 */

#include "profile_loader.h"
#include <fstream>
#include <sstream>
#include <iostream>
#include <algorithm>
#include <optional>

#if __cplusplus >= 201703L
    #include <filesystem>
    namespace fs = std::filesystem;
#else
    #include <experimental/filesystem>
    namespace fs = std::experimental::filesystem;
#endif

namespace mkt_viewer {

// Simple JSON parser for profile files
// This is a minimal parser that handles the specific JSON structure we need

static void trim_whitespace(std::string& str) {
    str.erase(0, str.find_first_not_of(" \t\n\r"));
    str.erase(str.find_last_not_of(" \t\n\r") + 1);
}

static std::string extract_string_value(const std::string& line, const std::string& key) {
    size_t key_pos = line.find("\"" + key + "\"");
    if (key_pos == std::string::npos) return "";
    
    size_t colon_pos = line.find(':', key_pos);
    if (colon_pos == std::string::npos) return "";
    
    size_t start_quote = line.find('"', colon_pos);
    if (start_quote == std::string::npos) return "";
    
    size_t end_quote = line.find('"', start_quote + 1);
    if (end_quote == std::string::npos) return "";
    
    return line.substr(start_quote + 1, end_quote - start_quote - 1);
}

static int extract_int_value(const std::string& line, const std::string& key) {
    size_t key_pos = line.find("\"" + key + "\"");
    if (key_pos == std::string::npos) return 0;
    
    size_t colon_pos = line.find(':', key_pos);
    if (colon_pos == std::string::npos) return 0;
    
    std::string value_str = line.substr(colon_pos + 1);
    trim_whitespace(value_str);
    value_str.erase(std::remove(value_str.begin(), value_str.end(), ','), value_str.end());
    
    try {
        return std::stoi(value_str);
    } catch (...) {
        return 0;
    }
}

static bool extract_bool_value(const std::string& content, const std::string& key) {
    size_t key_pos = content.find("\"" + key + "\"");
    if (key_pos == std::string::npos) return false;
    
    size_t colon_pos = content.find(':', key_pos);
    if (colon_pos == std::string::npos) return false;
    
    // Find the value after colon - could be on same line or next line
    size_t value_start = colon_pos + 1;
    while (value_start < content.length() && 
           (content[value_start] == ' ' || content[value_start] == '\t' || 
            content[value_start] == '\n' || content[value_start] == '\r')) {
        value_start++;
    }
    
    // Find where the value ends (comma, newline, or closing brace)
    size_t value_end = value_start;
    while (value_end < content.length() && 
           content[value_end] != ',' && 
           content[value_end] != '\n' && 
           content[value_end] != '\r' &&
           content[value_end] != '}') {
        value_end++;
    }
    
    std::string value_str = content.substr(value_start, value_end - value_start);
    trim_whitespace(value_str);
    
    return value_str == "true";
}

static std::vector<std::string> extract_string_array(const std::string& json_block, const std::string& key) {
    std::vector<std::string> result;
    
    size_t key_pos = json_block.find("\"" + key + "\"");
    if (key_pos == std::string::npos) return result;
    
    size_t bracket_start = json_block.find('[', key_pos);
    if (bracket_start == std::string::npos) return result;
    
    size_t bracket_end = json_block.find(']', bracket_start);
    if (bracket_end == std::string::npos) return result;
    
    std::string array_content = json_block.substr(bracket_start + 1, bracket_end - bracket_start - 1);
    
    // Parse quoted strings
    size_t pos = 0;
    while ((pos = array_content.find('"', pos)) != std::string::npos) {
        size_t start_quote = pos;
        size_t end_quote = array_content.find('"', start_quote + 1);
        if (end_quote == std::string::npos) break;
        
        std::string value = array_content.substr(start_quote + 1, end_quote - start_quote - 1);
        result.push_back(value);
        pos = end_quote + 1;
    }
    
    return result;
}

static std::string find_exchange_block(const std::string& content, size_t start_pos) {
    size_t brace_start = content.find('{', start_pos);
    if (brace_start == std::string::npos) return "";
    
    int brace_count = 1;
    size_t pos = brace_start + 1;
    while (pos < content.length() && brace_count > 0) {
        if (content[pos] == '{') brace_count++;
        else if (content[pos] == '}') brace_count--;
        pos++;
    }
    
    if (brace_count == 0) {
        return content.substr(brace_start, pos - brace_start);
    }
    
    return "";
}

std::optional<ProfileConfig> ProfileConfig::load_from_file(const std::string& profile_path) {
    ProfileConfig config;
    
    std::ifstream file(profile_path);
    if (!file.is_open()) {
        return std::nullopt;
    }
    
    std::ostringstream buffer;
    buffer << file.rdbuf();
    std::string content = buffer.str();
    
    // Extract profile_name
    config.profile_name = extract_string_value(content, "profile_name");
    
    // Extract update_interval_ms
    config.update_interval_ms = extract_int_value(content, "update_interval_ms");
    if (config.update_interval_ms == 0) config.update_interval_ms = 500;
    
    // Extract disruptor_buffer_size
    config.disruptor_buffer_size = extract_int_value(content, "disruptor_buffer_size");
    if (config.disruptor_buffer_size == 0) config.disruptor_buffer_size = 1024;
    
    // Extract enable_latency_metrics
    config.enable_latency_metrics = extract_bool_value(content, "enable_latency_metrics");
    
    // Extract exchanges array
    size_t exchanges_start = content.find("\"exchanges\"");
    if (exchanges_start != std::string::npos) {
        size_t array_start = content.find('[', exchanges_start);
        if (array_start != std::string::npos) {
            size_t pos = array_start + 1;
            
            while (pos < content.length()) {
                // Skip whitespace
                while (pos < content.length() && (content[pos] == ' ' || content[pos] == '\n' || content[pos] == '\r' || content[pos] == '\t')) {
                    pos++;
                }
                
                if (pos >= content.length() || content[pos] == ']') break;
                
                if (content[pos] == '{') {
                    std::string exchange_block = find_exchange_block(content, pos);
                    if (!exchange_block.empty()) {
                        ExchangeConfig exchange;
                        exchange.name = extract_string_value(exchange_block, "name");
                        exchange.websocket_url = extract_string_value(exchange_block, "websocket_url");
                        exchange.symbols = extract_string_array(exchange_block, "symbols");
                        
                        if (!exchange.name.empty()) {
                            config.exchanges.push_back(exchange);
                        }
                        
                        pos += exchange_block.length();
                    } else {
                        break;
                    }
                } else {
                    pos++;
                }
            }
        }
    }
    
    if (config.exchanges.empty()) {
        return std::nullopt;
    }
    
    return config;
}

std::string ProfileConfig::find_profile_file(const std::string& profile_name) {
    // Build list of search paths in priority order
    std::vector<std::string> search_paths;
    
    // If profile_name contains a path separator, treat as relative/absolute path
    if (profile_name.find('/') != std::string::npos || profile_name.find('\\') != std::string::npos) {
        // Direct path specified - try as-is
        if (fs::exists(profile_name)) {
            return fs::absolute(profile_name).string();
        }
        // Try with .json extension if not present
        std::string with_ext = profile_name;
        if (with_ext.length() < 5 || with_ext.substr(with_ext.length() - 5) != ".json") {
            with_ext += ".json";
            if (fs::exists(with_ext)) {
                return fs::absolute(with_ext).string();
            }
        }
    }
    
    // Get current working directory
    std::string current_dir = fs::current_path().string();
    
    // Build search paths in priority order:
    // 1. Direct in profiles/ directory (for backward compatibility)
    // 2. profiles/environments/ (environment profiles)
    // 3. profiles/exchanges/ (exchange base configs)
    // 4. profiles/templates/ (template profiles)
    // 5. Relative paths from current directory
    
    std::string base_profile = profile_name;
    // Remove .json extension if present for directory searches
    if (base_profile.length() > 5 && base_profile.substr(base_profile.length() - 5) == ".json") {
        base_profile = base_profile.substr(0, base_profile.length() - 5);
    }
    
    search_paths = {
        // Direct in profiles/ (backward compatibility)
        current_dir + "/profiles/" + base_profile + ".json",
        "./profiles/" + base_profile + ".json",
        "profiles/" + base_profile + ".json",
        
        // Environment profiles
        current_dir + "/profiles/environments/" + base_profile + ".json",
        "./profiles/environments/" + base_profile + ".json",
        "profiles/environments/" + base_profile + ".json",
        
        // Exchange base configs
        current_dir + "/profiles/exchanges/" + base_profile + ".json",
        "./profiles/exchanges/" + base_profile + ".json",
        "profiles/exchanges/" + base_profile + ".json",
        
        // Templates
        current_dir + "/profiles/templates/" + base_profile + ".json",
        "./profiles/templates/" + base_profile + ".json",
        "profiles/templates/" + base_profile + ".json",
        
        // Parent directory (if running from build/)
        "../profiles/" + base_profile + ".json",
        "../profiles/environments/" + base_profile + ".json",
        "../profiles/exchanges/" + base_profile + ".json",
        
        // Absolute path fallback (for development)
        "/Volumes/Dev/trading/hft/mkt-viewer/profiles/" + base_profile + ".json",
        "/Volumes/Dev/trading/hft/mkt-viewer/profiles/environments/" + base_profile + ".json",
        "/Volumes/Dev/trading/hft/mkt-viewer/profiles/exchanges/" + base_profile + ".json"
    };
    
    for (const auto& path : search_paths) {
        if (fs::exists(path)) {
            return fs::absolute(path).string();
        }
    }
    
    return "";
}

} // namespace mkt_viewer

