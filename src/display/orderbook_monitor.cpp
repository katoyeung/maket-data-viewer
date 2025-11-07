/**
 * @file orderbook_monitor.cpp
 * @brief Real-time orderbook display monitor implementation
 */

#include "orderbook_monitor.h"
#include <iostream>
#include <iomanip>
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <sstream>
#include <limits>
#include <atomic>
#include <unordered_map>

namespace mkt_viewer {

int OrderbookMonitor::get_terminal_width() {
    struct winsize w;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0) {
        return static_cast<int>(w.ws_col);
    }
    const char* cols = std::getenv("COLUMNS");
    if (cols) {
        int width = std::atoi(cols);
        if (width > 0) {
            return width;
        }
    }
    return 120; // Default fallback
}

OrderbookMonitor::OrderbookMonitor(
    const std::vector<std::string>& subscribed_symbols,
    const std::map<std::string, std::vector<std::string>>& exchange_symbol_order,
    const std::vector<std::string>& exchange_order)
    : exchange_symbol_order_(exchange_symbol_order),
      exchange_order_(exchange_order),
      terminal_width_(0),
      width_check_time_(std::chrono::steady_clock::now()),
      last_display_time_(std::chrono::steady_clock::now()) {
    subscribed_symbols_ = std::set<std::string>(subscribed_symbols.begin(), subscribed_symbols.end());
    last_event_time_.store(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    connection_healthy_.store(true);
    current_fps_.store(0.0);
    
    // Pre-initialize exchange tracking structures (prevents memory leaks from repeated allocations)
    initialize_exchanges(exchange_order);
}

void OrderbookMonitor::initialize_exchanges(const std::vector<std::string>& exchange_names) {
    std::lock_guard<std::mutex> lock(exchange_status_mutex_);
    
    // Pre-allocate exchange status tracking (bounds checking)
    if (exchange_names.size() > MAX_EXCHANGES) {
        std::cerr << "[WARNING] Too many exchanges (" << exchange_names.size() 
                  << "), limiting to " << MAX_EXCHANGES << std::endl;
    }
    
    for (size_t i = 0; i < exchange_names.size() && i < MAX_EXCHANGES; ++i) {
        const std::string& exchange = exchange_names[i];
        
        // Initialize connection status tracking
        if (exchange_last_event_time_.find(exchange) == exchange_last_event_time_.end()) {
            exchange_last_event_time_[exchange] = std::make_unique<std::atomic<uint64_t>>(0);
            exchange_connected_[exchange] = std::make_unique<std::atomic<bool>>(false);
        }
        
        // Initialize statistics tracking (lock-free atomics)
        std::lock_guard<std::mutex> stats_lock(stats_init_mutex_);
        if (exchange_events_count_.find(exchange) == exchange_events_count_.end()) {
            exchange_events_count_[exchange] = std::make_unique<std::atomic<uint64_t>>(0);
            exchange_min_latency_ns_[exchange] = std::make_unique<std::atomic<uint64_t>>(UINT64_MAX);
            exchange_min_event_ns_[exchange] = std::make_unique<std::atomic<uint64_t>>(UINT64_MAX);
            exchange_median_latency_[exchange] = std::make_unique<MedianBuffer>();
            exchange_median_event_latency_[exchange] = std::make_unique<MedianBuffer>();
        }
    }
}

void OrderbookMonitor::on_event(market_data::OrderBookEvent& event, int64_t sequence, bool end_of_batch) {
    (void)sequence;
    (void)end_of_batch;
    
    // Validate symbol
    if (event.symbol.empty()) {
        return;
    }
    
    // Symbol filtering: only process subscribed symbols
    if (!subscribed_symbols_.empty()) {
        bool symbol_found = false;
        for (const auto& subscribed_symbol : subscribed_symbols_) {
            // Normalize subscribed symbol for comparison
            std::string normalized_subscribed = subscribed_symbol;
            std::replace(normalized_subscribed.begin(), normalized_subscribed.end(), '-', ' ');
            normalized_subscribed.erase(std::remove(normalized_subscribed.begin(), normalized_subscribed.end(), ' '), normalized_subscribed.end());
            std::transform(normalized_subscribed.begin(), normalized_subscribed.end(), normalized_subscribed.begin(), ::toupper);
            
            // Normalize event symbol
            std::string normalized_event = event.symbol;
            std::replace(normalized_event.begin(), normalized_event.end(), '-', ' ');
            normalized_event.erase(std::remove(normalized_event.begin(), normalized_event.end(), ' '), normalized_event.end());
            std::transform(normalized_event.begin(), normalized_event.end(), normalized_event.begin(), ::toupper);
            
            if (normalized_event == normalized_subscribed) {
                symbol_found = true;
                break;
            }
        }
        
        if (!symbol_found) {
            return;
        }
    }
    
    // Update connection health
    events_processed_++;
    uint64_t current_time_sec = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    last_event_time_.store(current_time_sec);
    connection_healthy_.store(true);
    
    // Update per-exchange connection status (lock-free)
    std::string exchange_str = event.exchange.empty() ? "unknown" : event.exchange;
    // Use pre-allocated structures (no lock needed for hot path)
    auto it_time = exchange_last_event_time_.find(exchange_str);
    auto it_conn = exchange_connected_.find(exchange_str);
    
    // If not initialized, skip (should be pre-initialized in initialize_exchanges)
    if (it_time != exchange_last_event_time_.end() && it_time->second &&
        it_conn != exchange_connected_.end() && it_conn->second) {
        it_time->second->store(current_time_sec, std::memory_order_relaxed);
        it_conn->second->store(true, std::memory_order_relaxed);
    }
    
    // Mark new data available for event-driven display
    new_data_available_.store(true);
    events_since_last_display_.fetch_add(1);
    
    // Calculate latencies
    auto event_time = std::chrono::system_clock::now();
    uint64_t event_time_uint = std::chrono::duration_cast<std::chrono::nanoseconds>(
        event_time.time_since_epoch()).count();
    
    // Calculate disruptor latency (time from receive to consumption)
    // This measures time from websocket receive → disruptor → consumption
    // Uses receive_timestamp_ns (set when message received) vs current time
    // ZERO-COPY: Events are passed by reference to disruptor, no copying occurs
    if (event.receive_timestamp_ns > 0 && disruptor_latency_callback_) {
        // Get current time in nanoseconds (system_clock to match receive_timestamp_ns)
        auto consume_time = std::chrono::system_clock::now();
        uint64_t consume_time_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            consume_time.time_since_epoch()).count();
        
        // Calculate latency: time from websocket receive to disruptor consumption
        if (consume_time_ns > event.receive_timestamp_ns) {
            uint64_t disruptor_latency_ns = consume_time_ns - event.receive_timestamp_ns;
            uint64_t disruptor_latency_us = disruptor_latency_ns / 1000;
            
            // Cap at reasonable maximum (1 second) to prevent outliers
            if (disruptor_latency_us < 1000000ULL) {  // 1 second in microseconds
                try {
                    disruptor_latency_callback_(event.exchange.empty() ? "unknown" : event.exchange, 
                                                 disruptor_latency_us);
                } catch (...) {
                    // Ignore callback errors
                }
            }
        }
    }
    
    // Calculate exchange latency (exchange timestamp to current time)
    // NOTE: The normalizer should convert exchange timestamps (ms) to nanoseconds
    // If timestamp < 1e16, it's likely still in milliseconds (not converted by normalizer)
    uint64_t exchange_latency_ns = 0;
    if (event.timestamp_ns > 0 && event_time_uint > event.timestamp_ns) {
        const uint64_t NANOSECOND_TIMESTAMP_THRESHOLD = 10000000000000000ULL; // 1e16 (10 quadrillion)
        uint64_t timestamp_ns = event.timestamp_ns;
        
        // Check if timestamp looks like milliseconds (not converted by normalizer)
        // Normalized timestamps should be >= 1e16 (converted from ms * 1e6)
        if (timestamp_ns < NANOSECOND_TIMESTAMP_THRESHOLD) {
            // Likely still in milliseconds - convert to nanoseconds
            timestamp_ns = timestamp_ns * 1000000ULL;
        }
        
        // Calculate latency
        if (event_time_uint > timestamp_ns) {
            exchange_latency_ns = event_time_uint - timestamp_ns;
        }
    }
    
    // Calculate event latency (receive timestamp to current time)
    // receive_timestamp_ns should always be in nanoseconds (set by FeedManager)
    uint64_t event_latency_ns = 0;
    if (event.receive_timestamp_ns > 0 && event_time_uint > event.receive_timestamp_ns) {
        event_latency_ns = event_time_uint - event.receive_timestamp_ns;
    }
    
    // Filter out invalid latencies (clock sync issues)
    // Minimum realistic latency: network (microseconds) + processing (nanoseconds)
    const uint64_t MIN_VALID_LATENCY_NS = 1000ULL;  // 1 microsecond minimum
    const uint64_t MAX_REASONABLE_LATENCY_NS = 5000000000ULL; // 5 seconds max (reasonable for exchange latency)
    bool exchange_latency_valid = (exchange_latency_ns >= MIN_VALID_LATENCY_NS && 
                                   exchange_latency_ns < MAX_REASONABLE_LATENCY_NS);
    bool event_latency_valid = (event_latency_ns >= MIN_VALID_LATENCY_NS && 
                               event_latency_ns < MAX_REASONABLE_LATENCY_NS);
    
    // Reset statistics periodically to prevent overflow and memory growth
    // Reset every 50K events (more frequent to prevent counter overflow)
    static uint64_t stats_reset_counter = 0;
    if (++stats_reset_counter % 50000 == 0) {
        min_exchange_latency_ns_.store(UINT64_MAX, std::memory_order_relaxed);
        max_exchange_latency_ns_.store(0, std::memory_order_relaxed);
        total_exchange_latency_ns_.store(0, std::memory_order_relaxed);
        min_event_latency_ns_.store(UINT64_MAX, std::memory_order_relaxed);
        max_event_latency_ns_.store(0, std::memory_order_relaxed);
        total_event_latency_ns_.store(0, std::memory_order_relaxed);
        window_events_.store(0, std::memory_order_relaxed);
        window_exchange_latency_ns_.store(0, std::memory_order_relaxed);
        window_event_latency_ns_.store(0, std::memory_order_relaxed);
        window_min_exchange_ns_.store(UINT64_MAX, std::memory_order_relaxed);
        window_min_event_ns_.store(UINT64_MAX, std::memory_order_relaxed);
    }
    
    // Update latency statistics (only valid latencies)
    if (exchange_latency_valid) {
        min_exchange_latency_ns_.store(
            std::min(min_exchange_latency_ns_.load(), exchange_latency_ns), 
            std::memory_order_relaxed);
        max_exchange_latency_ns_.store(
            std::max(max_exchange_latency_ns_.load(), exchange_latency_ns), 
            std::memory_order_relaxed);
        total_exchange_latency_ns_.fetch_add(exchange_latency_ns, std::memory_order_relaxed);
    }
    
    if (event_latency_valid) {
        min_event_latency_ns_.store(
            std::min(min_event_latency_ns_.load(), event_latency_ns), 
            std::memory_order_relaxed);
        max_event_latency_ns_.store(
            std::max(max_event_latency_ns_.load(), event_latency_ns), 
            std::memory_order_relaxed);
        total_event_latency_ns_.fetch_add(event_latency_ns, std::memory_order_relaxed);
    }
    
    // Update moving window statistics (only valid latencies)
    uint64_t current_window = window_events_.fetch_add(1, std::memory_order_relaxed);
    if (current_window >= LATENCY_WINDOW_SIZE) {
        window_events_.store(1, std::memory_order_relaxed);
        if (exchange_latency_valid) {
            window_exchange_latency_ns_.store(exchange_latency_ns, std::memory_order_relaxed);
            window_min_exchange_ns_.store(exchange_latency_ns, std::memory_order_relaxed);
        } else {
            window_exchange_latency_ns_.store(0, std::memory_order_relaxed);
            window_min_exchange_ns_.store(UINT64_MAX, std::memory_order_relaxed);
        }
        if (event_latency_valid) {
            window_event_latency_ns_.store(event_latency_ns, std::memory_order_relaxed);
            window_min_event_ns_.store(event_latency_ns, std::memory_order_relaxed);
        } else {
            window_event_latency_ns_.store(0, std::memory_order_relaxed);
            window_min_event_ns_.store(UINT64_MAX, std::memory_order_relaxed);
        }
    } else {
        if (exchange_latency_valid) {
            window_exchange_latency_ns_.fetch_add(exchange_latency_ns, std::memory_order_relaxed);
            window_min_exchange_ns_.store(
                std::min(window_min_exchange_ns_.load(), exchange_latency_ns), 
                std::memory_order_relaxed);
        }
        if (event_latency_valid) {
            window_event_latency_ns_.fetch_add(event_latency_ns, std::memory_order_relaxed);
            window_min_event_ns_.store(
                std::min(window_min_event_ns_.load(), event_latency_ns), 
                std::memory_order_relaxed);
        }
    }
    
    // Update per-exchange statistics and display data (LOCK-FREE - write to back buffer)
    // exchange_str already defined above at line 127
    // Write to back buffer (no lock needed - single writer)
    DisplayBuffer* back = back_buffer_;

        // Update per-exchange statistics (LOCK-FREE using atomics)
        // Get atomics for this exchange (should be pre-initialized)
        auto it_events = exchange_events_count_.find(exchange_str);
        auto it_min_lat = exchange_min_latency_ns_.find(exchange_str);
        auto it_min_event = exchange_min_event_ns_.find(exchange_str);
        auto it_median_lat = exchange_median_latency_.find(exchange_str);
        auto it_median_event = exchange_median_event_latency_.find(exchange_str);

        // If not initialized, skip (should be pre-initialized in initialize_exchanges)
        if (it_events != exchange_events_count_.end() && it_events->second &&
            it_min_lat != exchange_min_latency_ns_.end() && it_min_lat->second &&
            it_min_event != exchange_min_event_ns_.end() && it_min_event->second &&
            it_median_lat != exchange_median_latency_.end() && it_median_lat->second &&
            it_median_event != exchange_median_event_latency_.end() && it_median_event->second) {
            // Lock-free updates using atomic operations
            it_events->second->fetch_add(1, std::memory_order_relaxed);
            
            // Update min and median if latency is valid
            if (exchange_latency_valid) {
                // Update min using compare-and-swap loop
                uint64_t current_min = it_min_lat->second->load(std::memory_order_relaxed);
                uint64_t new_min = exchange_latency_ns;
                while (new_min < current_min) {
                    if (it_min_lat->second->compare_exchange_weak(current_min, new_min, std::memory_order_relaxed)) {
                        break;
                    }
                }
                
                // Add to median buffer (lock-free: single writer)
                it_median_lat->second->add_sample(exchange_latency_ns);
            }
            
            if (event_latency_valid) {
                // Update min using compare-and-swap loop
                uint64_t current_min = it_min_event->second->load(std::memory_order_relaxed);
                uint64_t new_min = event_latency_ns;
                while (new_min < current_min) {
                    if (it_min_event->second->compare_exchange_weak(current_min, new_min, std::memory_order_relaxed)) {
                        break;
                    }
                }
                
                // Add to median buffer (lock-free: single writer)
                it_median_event->second->add_sample(event_latency_ns);
            }
        }
        
        // Create unique key: "exchange:symbol"
        std::string unique_key = exchange_str + ":" + event.symbol;
        
        // Get or create display data in back buffer
        auto& display = back->symbol_data[unique_key];
        display.exchange_name = exchange_str;
        display.symbol = event.symbol;
        display.last_update_time = event.timestamp_ns;
        
        // Add to display_symbols_ if not present (in back buffer)
        if (std::find(back->display_symbols.begin(), back->display_symbols.end(), unique_key) == back->display_symbols.end()) {
            back->display_symbols.push_back(unique_key);
            
            // Safety limit: prevent unbounded growth (reduced to 50 for tighter memory control)
            const size_t MAX_SYMBOLS_HARD = 50;
            if (back->display_symbols.size() > MAX_SYMBOLS_HARD) {
                // Find oldest non-subscribed symbols and remove them immediately
                std::vector<std::pair<std::string, uint64_t>> symbol_times;
                for (const auto& pair : back->symbol_data) {
                    size_t colon_pos = pair.first.find(':');
                    bool is_subscribed = false;
                    if (colon_pos != std::string::npos) {
                        std::string symbol_part = pair.first.substr(colon_pos + 1);
                        std::string normalized = symbol_part;
                        std::replace(normalized.begin(), normalized.end(), '-', ' ');
                        normalized.erase(std::remove(normalized.begin(), normalized.end(), ' '), normalized.end());
                        std::transform(normalized.begin(), normalized.end(), normalized.begin(), ::toupper);
                        
                        for (const auto& sub : subscribed_symbols_) {
                            std::string norm_sub = sub;
                            std::replace(norm_sub.begin(), norm_sub.end(), '-', ' ');
                            norm_sub.erase(std::remove(norm_sub.begin(), norm_sub.end(), ' '), norm_sub.end());
                            std::transform(norm_sub.begin(), norm_sub.end(), norm_sub.begin(), ::toupper);
                            if (normalized == norm_sub) {
                                is_subscribed = true;
                                break;
                            }
                        }
                    }
                    if (!is_subscribed) {
                        symbol_times.push_back({pair.first, pair.second.last_update_time});
                    }
                }
                
                // Sort by last_update_time (oldest first) and remove
                if (!symbol_times.empty()) {
                    std::sort(symbol_times.begin(), symbol_times.end(),
                        [](const auto& a, const auto& b) { return a.second < b.second; });
                    
                    size_t to_remove = back->display_symbols.size() - MAX_SYMBOLS_HARD;
                    for (size_t i = 0; i < to_remove && i < symbol_times.size(); ++i) {
                        const std::string& key = symbol_times[i].first;
                        back->display_symbols.erase(
                            std::remove(back->display_symbols.begin(), back->display_symbols.end(), key),
                            back->display_symbols.end()
                        );
                        back->symbol_data.erase(key);
                    }
                    back->display_symbols.shrink_to_fit();
                }
            }
        }
        
        // Display raw event data directly - NO MERGING
        // IMPORTANT: Each Binance event only updates ONE symbol with partial data
        // We preserve existing data and only update what's in the current event
        // After updating, compact arrays to remove zeros and keep only top 5 valid levels
        
        // Update bids from event (overwrite slots 0 to num_bids-1)
        for (size_t i = 0; i < static_cast<size_t>(event.num_bids) && 
             i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
            display.bids[i] = event.bids[i];
        }
        
        // Compact bids: remove zeros and invalid entries, keep array sorted (descending price)
        // Use fixed-size array instead of vector to avoid repeated allocations
        {
            market_data::PriceLevel valid_bids[market_data::OrderBookEvent::MAX_LEVELS];
            size_t valid_count = 0;
            
            // Collect all valid bids (from both new event and preserved old data)
            for (size_t i = 0; i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
                if (display.bids[i].is_valid()) {
                    valid_bids[valid_count++] = display.bids[i];
                }
            }
            
            // Sort by price descending (highest first) - only sort what we need
            if (valid_count > 1) {
                std::sort(valid_bids, valid_bids + valid_count, 
                    [](const auto& a, const auto& b) { return a.price > b.price; });
            }
            
            // Keep only top 5
            size_t keep_count = std::min(valid_count, size_t(5));
            // Clear all
            display.bids.fill(market_data::PriceLevel(0.0, 0.0));
            // Copy back top 5
            for (size_t i = 0; i < keep_count; ++i) {
                display.bids[i] = valid_bids[i];
            }
            display.num_bids = static_cast<uint8_t>(keep_count);
        }
        
        // Update asks from event (overwrite slots 0 to num_asks-1)
        for (size_t i = 0; i < static_cast<size_t>(event.num_asks) && 
             i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
            display.asks[i] = event.asks[i];
        }
        
        // Compact asks: remove zeros and invalid entries, keep array sorted (ascending price)
        // Use fixed-size array instead of vector to avoid repeated allocations
        {
            market_data::PriceLevel valid_asks[market_data::OrderBookEvent::MAX_LEVELS];
            size_t valid_count = 0;
            
            // Collect all valid asks (from both new event and preserved old data)
            for (size_t i = 0; i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
                if (display.asks[i].is_valid()) {
                    valid_asks[valid_count++] = display.asks[i];
                }
            }
            
            // Sort by price ascending (lowest first) - only sort what we need
            if (valid_count > 1) {
                std::sort(valid_asks, valid_asks + valid_count, 
                    [](const auto& a, const auto& b) { return a.price < b.price; });
            }
            
            // Keep only top 5
            size_t keep_count = std::min(valid_count, size_t(5));
            // Clear all
            display.asks.fill(market_data::PriceLevel(0.0, 0.0));
            // Copy back top 5
            for (size_t i = 0; i < keep_count; ++i) {
                display.asks[i] = valid_asks[i];
            }
            display.num_asks = static_cast<uint8_t>(keep_count);
        }
}

void OrderbookMonitor::print_orderbook() const {
    try {
        // Hide cursor to prevent screen flushes and flickering
        std::cout << "\033[?25l";
        
        // Update terminal width periodically
        auto now_steady = std::chrono::steady_clock::now();
        if (terminal_width_ == 0 || (now_steady - width_check_time_) > std::chrono::seconds(5)) {
            terminal_width_ = get_terminal_width();
            width_check_time_ = now_steady;
        }
        
        // Get current time
        auto now = std::chrono::system_clock::now();
        auto time_t = std::chrono::system_clock::to_time_t(now);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
        
        struct tm timeinfo;
        localtime_r(&time_t, &timeinfo);
        
        // Use alternate screen buffer
        static bool alternate_buffer_active = false;
        if (!alternate_buffer_active) {
            std::cout << "\033[?1049h";
            alternate_buffer_active = true;
        }
        std::cout << "\033[2J\033[H";
        
        // Calculate FPS based on time since last display with EMA smoothing
        auto now_display = std::chrono::steady_clock::now();
        double fps = 0.0;
        
        if (first_display_) {
            // First display - no FPS calculation yet
            first_display_ = false;
            fps = 0.0;
            smoothed_fps_ = 0.0;
        } else {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                now_display - last_display_time_).count();
            
            if (elapsed > 0) {
                // Calculate instantaneous FPS
                double instantaneous_fps = 1000.0 / static_cast<double>(elapsed);
                
                // Cap FPS at reasonable maximum (e.g., 200 FPS) to avoid spikes
                constexpr double MAX_FPS = 200.0;
                if (instantaneous_fps > MAX_FPS) {
                    instantaneous_fps = MAX_FPS;
                }
                
                // Apply exponential moving average for smoothing
                if (smoothed_fps_ == 0.0) {
                    // Initialize with first value
                    smoothed_fps_ = instantaneous_fps;
                } else {
                    // EMA: smoothed = alpha * new + (1 - alpha) * old
                    smoothed_fps_ = FPS_ALPHA * instantaneous_fps + (1.0 - FPS_ALPHA) * smoothed_fps_;
                }
                
                fps = smoothed_fps_;
                current_fps_.store(fps);
            } else {
                // Use last known smoothed FPS if elapsed is 0 (shouldn't happen, but safe)
                fps = smoothed_fps_;
            }
        }
        last_display_time_ = now_display;
        
        // Header
        std::string connection_status = connection_healthy_.load() ? "CONNECTED" : "DISCONNECTED";
        std::cout << "\033[1;32m=== MARKET DATA VIEWER ===\033[0m " << connection_status << std::endl;
        std::cout << "\033[1;36mTime: " << std::put_time(&timeinfo, "%Y-%m-%d %H:%M:%S") 
                  << "." << std::setfill('0') << std::setw(3) << ms.count() << std::setfill(' ') 
                  << " | FPS: " << std::fixed << std::setprecision(1) << fps << "\033[0m" << std::endl;
        
        // Format latency display
        auto format_latency = [](uint64_t ns) -> std::string {
            if (ns == UINT64_MAX) return "N/A";  // Changed from "0" to "N/A" to indicate uninitialized
            if (ns == 0) return "0ns";  // Explicit check for actual 0 nanoseconds
            if (ns < 1000) {
                return std::to_string(ns) + "ns";
            } else if (ns < 1000000) {
                uint64_t us = ns / 1000;
                return std::to_string(us) + "μs";
            } else {
                uint64_t ms = ns / 1000000;
                uint64_t remainder_us = (ns % 1000000) / 1000;
                if (remainder_us == 0) {
                    return std::to_string(ms) + "ms";
                } else {
                    return std::to_string(ms) + "." + std::to_string(remainder_us / 100) + "ms";
                }
            }
        };
        
        // LOCK-FREE: Read from front buffer (atomic pointer access, no lock needed)
        DisplayBuffer* front = front_buffer_.load(std::memory_order_acquire);
        
        // Create snapshot of front buffer data (safe to read without lock)
        std::vector<std::string> symbols_copy = front->display_symbols;
        
        // Create snapshot of symbol keys that exist in symbol_data
        std::vector<std::string> symbol_keys;
        symbol_keys.reserve(symbols_copy.size());
        for (const auto& symbol : symbols_copy) {
            if (front->symbol_data.find(symbol) != front->symbol_data.end()) {
                symbol_keys.push_back(symbol);
            }
        }
        
        if (symbols_copy.empty()) {
            std::cout << "\033[1;31mWaiting for WebSocket data...\033[0m" << std::endl;
            std::cout.flush();
            return;
        }
        
        // Group symbols by exchange and sort by configured order
        // Use static thread_local storage to reuse allocations across calls
        static thread_local std::vector<std::pair<std::string, std::vector<std::string>>> exchange_to_symbols;
        static thread_local std::map<std::string, size_t> exchange_to_index;
        exchange_to_symbols.clear();
        exchange_to_index.clear();
        
        // Helper to normalize symbol for comparison
        auto normalize_symbol = [](const std::string& s) -> std::string {
            std::string result = s;
            std::transform(result.begin(), result.end(), result.begin(), ::toupper);
            std::replace(result.begin(), result.end(), '-', ' ');
            result.erase(std::remove(result.begin(), result.end(), ' '), result.end());
            return result;
        };
        
        // First pass: collect all symbols grouped by exchange
        // FILTER: Only show symbols that are configured for each exchange
        // Debug messages removed to prevent screen flushing/disruption
        
        for (const auto& symbol : symbols_copy) {
            size_t colon_pos = symbol.find(':');
            if (colon_pos == std::string::npos) continue;
            
            std::string exchange = symbol.substr(0, colon_pos);
            std::string symbol_part = symbol.substr(colon_pos + 1);
            
            // Check if this symbol is configured for this exchange
            auto config_it = exchange_symbol_order_.find(exchange);
            if (config_it == exchange_symbol_order_.end()) {
                // Exchange not in config, skip it
                continue;
            }
            
            // Check if symbol is in the exchange's configured symbols
            bool symbol_configured = false;
            std::string normalized_symbol = normalize_symbol(symbol_part);
            for (const auto& config_symbol : config_it->second) {
                if (normalize_symbol(config_symbol) == normalized_symbol) {
                    symbol_configured = true;
                    break;
                }
            }
            
            // Only include if symbol is configured for this exchange
            if (!symbol_configured) {
                continue;
            }
            
            if (exchange_to_index.find(exchange) == exchange_to_index.end()) {
                exchange_to_index[exchange] = exchange_to_symbols.size();
                exchange_to_symbols.push_back({exchange, {}});
                // Pre-allocate vector for symbols to reduce reallocations
                exchange_to_symbols.back().second.reserve(symbols_copy.size());
            }
            exchange_to_symbols[exchange_to_index[exchange]].second.push_back(symbol);
        }
        
        // Second pass: sort symbols within each exchange by configured order
        for (auto& exchange_pair : exchange_to_symbols) {
            const std::string& exchange_name = exchange_pair.first;
            std::vector<std::string>& exchange_symbols = exchange_pair.second;
            
            // Get configured order for this exchange (if available)
            auto order_it = exchange_symbol_order_.find(exchange_name);
            if (order_it != exchange_symbol_order_.end()) {
                const std::vector<std::string>& config_order = order_it->second;
                
                // Create a map of symbol -> position in config for fast lookup
                // Use static storage to reduce allocations
                static thread_local std::map<std::string, size_t> symbol_to_position;
                symbol_to_position.clear();
                for (size_t i = 0; i < config_order.size(); ++i) {
                    std::string normalized = normalize_symbol(config_order[i]);
                    symbol_to_position[normalized] = i;
                }
                
                // Sort exchange_symbols by config order
                std::sort(exchange_symbols.begin(), exchange_symbols.end(),
                    [&](const std::string& a, const std::string& b) {
                        size_t colon_pos_a = a.find(':');
                        size_t colon_pos_b = b.find(':');
                        std::string symbol_a = (colon_pos_a != std::string::npos) ? 
                            a.substr(colon_pos_a + 1) : a;
                        std::string symbol_b = (colon_pos_b != std::string::npos) ? 
                            b.substr(colon_pos_b + 1) : b;
                        
                        std::string norm_a = normalize_symbol(symbol_a);
                        std::string norm_b = normalize_symbol(symbol_b);
                        
                        size_t pos_a = symbol_to_position.count(norm_a) ? 
                            symbol_to_position[norm_a] : SIZE_MAX;
                        size_t pos_b = symbol_to_position.count(norm_b) ? 
                            symbol_to_position[norm_b] : SIZE_MAX;
                        
                        // Symbols in config come first, in config order
                        // Symbols not in config come last, in alphabetical order
                        if (pos_a == SIZE_MAX && pos_b == SIZE_MAX) {
                            return norm_a < norm_b;
                        } else if (pos_a == SIZE_MAX) {
                            return false;
                        } else if (pos_b == SIZE_MAX) {
                            return true;
                        } else {
                            return pos_a < pos_b;
                        }
                    });
            }
        }
        
        // Third pass: sort exchanges by profile order
        if (!exchange_order_.empty()) {
            std::sort(exchange_to_symbols.begin(), exchange_to_symbols.end(),
                [this](const auto& a, const auto& b) {
                    const std::string& exchange_a = a.first;
                    const std::string& exchange_b = b.first;
                    
                    // Find positions in profile order
                    auto it_a = std::find(exchange_order_.begin(), exchange_order_.end(), exchange_a);
                    auto it_b = std::find(exchange_order_.begin(), exchange_order_.end(), exchange_b);
                    
                    size_t pos_a = (it_a != exchange_order_.end()) ? 
                        std::distance(exchange_order_.begin(), it_a) : SIZE_MAX;
                    size_t pos_b = (it_b != exchange_order_.end()) ? 
                        std::distance(exchange_order_.begin(), it_b) : SIZE_MAX;
                    
                    // Exchanges in profile order come first, in profile order
                    // Exchanges not in profile order come last, in alphabetical order
                    if (pos_a == SIZE_MAX && pos_b == SIZE_MAX) {
                        return exchange_a < exchange_b;
                    } else if (pos_a == SIZE_MAX) {
                        return false;
                    } else if (pos_b == SIZE_MAX) {
                        return true;
                    } else {
                        return pos_a < pos_b;
                    }
                });
        }
        
        // Display each exchange
        
        auto format_number = [](double value, int width, int precision) -> std::string {
            if (value < 0.000001 && value > -0.000001) {
                return std::string(width, ' ');
            }
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(precision) << value;
            std::string result = oss.str();
            if (result.length() < static_cast<size_t>(width)) {
                result = std::string(width - result.length(), ' ') + result;
            } else if (result.length() > static_cast<size_t>(width)) {
                result = result.substr(0, width);
            }
            return result;
        };
        
        for (const auto& exchange_pair : exchange_to_symbols) {
            const std::string& exchange_name = exchange_pair.first;
            const std::vector<std::string>& exchange_symbols = exchange_pair.second;
            
            // Print per-exchange statistics and connection status (LOCK-FREE reads)
            std::string exchange_display = exchange_name;
            if (!exchange_display.empty()) {
                exchange_display[0] = std::toupper(exchange_display[0]);
            }
            
            // Check connection status (lock-free per-exchange check)
            bool exchange_connected = is_exchange_connected(exchange_name);
            std::string conn_status = exchange_connected ? "\033[1;32m✓\033[0m" : "\033[1;31m✗\033[0m";
            
                // Lock-free reads using atomics
                uint64_t exchange_events = 0;
                uint64_t min_exchange_lat = UINT64_MAX;
                uint64_t median_exchange_lat = 0;
                uint64_t min_event_lat = UINT64_MAX;
                uint64_t median_event_lat = 0;

                auto it_events = exchange_events_count_.find(exchange_name);
                auto it_min_lat = exchange_min_latency_ns_.find(exchange_name);
                auto it_min_event = exchange_min_event_ns_.find(exchange_name);
                auto it_median_lat = exchange_median_latency_.find(exchange_name);
                auto it_median_event = exchange_median_event_latency_.find(exchange_name);

                if (it_events != exchange_events_count_.end() && it_events->second) {
                    exchange_events = it_events->second->load(std::memory_order_acquire);

                    if (it_min_lat != exchange_min_latency_ns_.end() && it_min_lat->second) {
                        min_exchange_lat = it_min_lat->second->load(std::memory_order_acquire);
                    }

                    if (it_median_lat != exchange_median_latency_.end() && it_median_lat->second) {
                        median_exchange_lat = it_median_lat->second->get_median();
                    }

                    if (it_min_event != exchange_min_event_ns_.end() && it_min_event->second) {
                        min_event_lat = it_min_event->second->load(std::memory_order_acquire);
                    }

                    if (it_median_event != exchange_median_event_latency_.end() && it_median_event->second) {
                        median_event_lat = it_median_event->second->get_median();
                    }
                }
            
            // Calculate exchange header width for positioning symbols
            std::ostringstream header_oss;
            header_oss << exchange_display << " " << conn_status
                       << " | Events: " << exchange_events
                       << " | Exchange Latency: " << format_latency(min_exchange_lat) << "/" << format_latency(median_exchange_lat)
                       << " | Event Latency: " << format_latency(min_event_lat) << "/" << format_latency(median_event_lat)
                       << " | Symbols: " << exchange_symbols.size();
            std::string header_str = header_oss.str();
            int exchange_header_width = static_cast<int>(header_str.length());
            
            std::cout << "\033[1;33m" << header_str << "\033[0m" << std::endl;
            // Removed separator line to reduce clutter
            
            // Print symbol headers - centered in columns, positioned after exchange name
            // Calculate column width: price (12) + qty (12) = 24 total per symbol
            const int PRICE_WIDTH = 12;
            const int QTY_WIDTH = 12;
            const int COLUMN_TOTAL_WIDTH = PRICE_WIDTH + QTY_WIDTH; // 24 total (no extra spacing for compactness)
            // Position symbols at column 0 (no left padding) - remove left space
            // No indentation - symbols start immediately
            for (const auto& symbol : exchange_symbols) {
                size_t colon_pos = symbol.find(':');
                std::string symbol_part = (colon_pos != std::string::npos) ? symbol.substr(colon_pos + 1) : symbol;
                
                // Display symbol centered in column width
                std::string display_symbol = symbol_part;
                if (display_symbol.length() > COLUMN_TOTAL_WIDTH) {
                    display_symbol = display_symbol.substr(0, COLUMN_TOTAL_WIDTH);
                }
                int symbol_len = static_cast<int>(display_symbol.length());
                int left_pad = (COLUMN_TOTAL_WIDTH - symbol_len) / 2;
                int right_pad = COLUMN_TOTAL_WIDTH - symbol_len - left_pad;
                std::cout << "\033[1;37;44m" << std::string(left_pad, ' ') << display_symbol 
                          << std::string(right_pad, ' ') << "\033[0m";
            }
            std::cout << std::endl;
            
            // Display top 5 bid/ask levels only
            const int DISPLAY_LEVELS = 5;
            
            // Copy symbol data once with single lock to minimize contention
            // Store pointers in a vector for efficient access during display (LOCK-FREE - reading from front buffer)
            std::vector<std::pair<std::string, const SymbolData*>> symbol_data_ptrs;
            symbol_data_ptrs.reserve(exchange_symbols.size());
            for (const auto& symbol : exchange_symbols) {
                auto it = front->symbol_data.find(symbol);
                if (it != front->symbol_data.end()) {
                    symbol_data_ptrs.push_back({symbol, &it->second});
                } else {
                    symbol_data_ptrs.push_back({symbol, nullptr});
                }
            }
            
            // Print ASK levels (reversed: 4,3,2,1,0 - showing best ask first)
            for (int level = DISPLAY_LEVELS - 1; level >= 0; level--) {
                bool any_data = false;
                // No left padding - start at column 0
                for (const auto& [symbol, data] : symbol_data_ptrs) {
                    // Data already retrieved, no lock needed
                    
                    // Show level if it's within num_asks (compacted array has no gaps)
                    if (data && static_cast<int>(data->num_asks) > level && 
                        data->asks[level].is_valid()) {
                        std::cout << "\033[1;31m" << std::setw(PRICE_WIDTH) << format_number(data->asks[level].price, 10, 2)
                                  << std::setw(QTY_WIDTH) << format_number(data->asks[level].quantity, 8, 5) << "\033[0m";
                        any_data = true;
                    } else {
                        std::cout << std::setw(COLUMN_TOTAL_WIDTH) << "";
                    }
                }
                if (any_data) {
                    std::cout << std::endl;
                }
            }
            
            // Print BID levels (0,1,2,3,4 - showing best bid first)
            for (int level = 0; level < DISPLAY_LEVELS; level++) {
                bool any_data = false;
                // No left padding - start at column 0
                for (const auto& [symbol, data] : symbol_data_ptrs) {
                    // Data already retrieved, no lock needed
                    
                    // Show level if it's within num_bids (compacted array has no gaps)
                    if (data && static_cast<int>(data->num_bids) > level && 
                        data->bids[level].is_valid()) {
                        std::cout << "\033[1;32m" << std::setw(PRICE_WIDTH) << format_number(data->bids[level].price, 10, 2)
                                  << std::setw(QTY_WIDTH) << format_number(data->bids[level].quantity, 8, 5) << "\033[0m";
                        any_data = true;
                    } else {
                        std::cout << std::setw(COLUMN_TOTAL_WIDTH) << "";
                    }
                }
                if (any_data) {
                    std::cout << std::endl;
                }
            }
            
            // Reduced spacing between exchanges
            // std::cout << std::endl; // Removed extra blank line
        }
        
        // Ensure cursor stays hidden (in case any rendering code moved it)
        std::cout << "\033[?25l";
        
        std::cout.flush();
        
    } catch (const std::exception& e) {
        std::cerr << "Display error: " << e.what() << std::endl;
    } catch (...) {
        std::cerr << "Unknown display error" << std::endl;
    }
}

bool OrderbookMonitor::is_connection_healthy() const {
    // Check per-exchange health - if ANY exchange is healthy, we're healthy
    // This prevents one exchange failure from blocking all displays
    uint64_t current_time = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    
    // Check global health first (fast path)
    if (connection_healthy_.load()) {
        return true;
    }
    
    // Check per-exchange health
    std::lock_guard<std::mutex> lock(exchange_status_mutex_);  // Only for map iteration
    for (const auto& [exchange, last_time_ptr] : exchange_last_event_time_) {
        if (last_time_ptr) {
            uint64_t last_event = last_time_ptr->load(std::memory_order_acquire);
            if (last_event > 0 && (current_time - last_event) < 30) {
                return true;  // At least one exchange is healthy
            }
        }
    }
    
    // Fallback: global time-based check
    uint64_t last_event = last_event_time_.load();
    if (last_event == 0) {
        return false;
    }
    return (current_time - last_event) < 30;
}

bool OrderbookMonitor::is_exchange_connected(const std::string& exchange_name) const {
    // Check if specific exchange is connected
    std::lock_guard<std::mutex> lock(exchange_status_mutex_);
    auto it_time = exchange_last_event_time_.find(exchange_name);
    auto it_conn = exchange_connected_.find(exchange_name);
    
    if (it_time != exchange_last_event_time_.end() && it_time->second &&
        it_conn != exchange_connected_.end() && it_conn->second) {
        uint64_t current_time = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        uint64_t last_event = it_time->second->load(std::memory_order_acquire);
        bool connected = it_conn->second->load(std::memory_order_acquire);
        
        // Consider connected if flag is true AND event received within 30 seconds
        return connected && (last_event == 0 || (current_time - last_event) < 30);
    }
    
    return false;  // Exchange not found or never connected
}

void OrderbookMonitor::mark_connection_unhealthy() {
    connection_healthy_.store(false);
}

void OrderbookMonitor::swap_buffers() {
    // Atomic swap: only swap if not already pending (avoid double-swap)
    bool expected = false;
    if (swap_pending_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        // Fast atomic swap - consumer writes to back, display reads from front
        // No data copying needed - consumer continuously updates back buffer
        DisplayBuffer* old_front = front_buffer_.exchange(back_buffer_, std::memory_order_acq_rel);
        back_buffer_ = old_front;
        swap_pending_.store(false, std::memory_order_release);
    }
}

void OrderbookMonitor::cleanup_old_data() {
    // Cleanup old data in back buffer (writer thread - no lock needed)
    DisplayBuffer* back = back_buffer_;
    
    auto now = std::chrono::high_resolution_clock::now();
    uint64_t current_time_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count();
    
    constexpr uint64_t CLEANUP_THRESHOLD_NS = 60000000000ULL; // 1 minute (more aggressive cleanup)
    
    auto is_subscribed_symbol = [this](const std::string& unique_key) -> bool {
        if (subscribed_symbols_.empty()) {
            return true;
        }
        size_t colon_pos = unique_key.find(':');
        if (colon_pos == std::string::npos) {
            return false;
        }
        std::string symbol_part = unique_key.substr(colon_pos + 1);
        std::string normalized = symbol_part;
        std::replace(normalized.begin(), normalized.end(), '-', ' ');
        normalized.erase(std::remove(normalized.begin(), normalized.end(), ' '), normalized.end());
        std::transform(normalized.begin(), normalized.end(), normalized.begin(), ::toupper);
        
        for (const auto& subscribed : subscribed_symbols_) {
            std::string normalized_subscribed = subscribed;
            std::replace(normalized_subscribed.begin(), normalized_subscribed.end(), '-', ' ');
            normalized_subscribed.erase(std::remove(normalized_subscribed.begin(), normalized_subscribed.end(), ' '), normalized_subscribed.end());
            std::transform(normalized_subscribed.begin(), normalized_subscribed.end(), normalized_subscribed.begin(), ::toupper);
            
            if (normalized == normalized_subscribed) {
                return true;
            }
        }
        return false;
    };
    
    // Clean up stale symbol data in back buffer
    auto it = back->symbol_data.begin();
    while (it != back->symbol_data.end()) {
        bool is_subscribed = is_subscribed_symbol(it->first);
        
        if (!is_subscribed && current_time_ns > it->second.last_update_time && 
            (current_time_ns - it->second.last_update_time) > CLEANUP_THRESHOLD_NS) {
            back->display_symbols.erase(
                std::remove(back->display_symbols.begin(), back->display_symbols.end(), it->first),
                back->display_symbols.end()
            );
            it = back->symbol_data.erase(it);
        } else {
            ++it;
        }
    }
    
    // Limit total symbol count to prevent unbounded growth (reduced to 50)
    const size_t MAX_SYMBOLS = 50;
    if (back->symbol_data.size() > MAX_SYMBOLS) {
        // Remove oldest non-subscribed symbols
        std::vector<std::pair<std::string, uint64_t>> symbol_times;
        for (const auto& pair : back->symbol_data) {
            bool is_sub = is_subscribed_symbol(pair.first);
            if (!is_sub) {
                symbol_times.push_back({pair.first, pair.second.last_update_time});
            }
        }
        
        // Sort by last_update_time (oldest first)
        std::sort(symbol_times.begin(), symbol_times.end(),
            [](const auto& a, const auto& b) { return a.second < b.second; });
        
        // Remove oldest ones
        size_t to_remove = back->symbol_data.size() - MAX_SYMBOLS;
        for (size_t i = 0; i < to_remove && i < symbol_times.size(); ++i) {
            const std::string& key = symbol_times[i].first;
            back->display_symbols.erase(
                std::remove(back->display_symbols.begin(), back->display_symbols.end(), key),
                back->display_symbols.end()
            );
            back->symbol_data.erase(key);
        }
    }
    
    // Note: We keep all exchange statistics (even if no symbols) - they're pre-allocated
    // and bounded by MAX_EXCHANGES, so no memory leak risk. Statistics are small (atomic values).
    
    back->display_symbols.shrink_to_fit();
}

} // namespace mkt_viewer

