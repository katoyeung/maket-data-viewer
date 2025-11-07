/**
 * @file orderbook_monitor.h
 * @brief Real-time orderbook display monitor
 * 
 * Displays orderbook data from disruptor events with terminal-based UI.
 * Adapted from market-data-gateway RealTimePriceMonitor.
 */

#pragma once

#include "../../../mkt-data/include/events.h"
#include <map>
#include <vector>
#include <set>
#include <string>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <array>
#include <algorithm>
#include <functional>
#include <sys/ioctl.h>
#include <unistd.h>
#include <unordered_map>
#include <memory>

namespace mkt_viewer {

/**
 * @brief Orderbook monitor for displaying market data
 * 
 * Thread-safe orderbook display that consumes OrderBookEvent from disruptor
 * and renders them in a terminal-based UI.
 */
class OrderbookMonitor {
public:
    // Callback for recording disruptor latency metrics: (exchange_name, latency_us)
    using DisruptorLatencyCallback = std::function<void(const std::string&, uint64_t)>;
    
private:
    // Store data for multiple symbols (LOCK-FREE with double-buffering)
    struct SymbolData {
        // Maintain full orderbook state (up to MAX_LEVELS) by merging incremental updates
        std::array<market_data::PriceLevel, market_data::OrderBookEvent::MAX_LEVELS> bids;
        std::array<market_data::PriceLevel, market_data::OrderBookEvent::MAX_LEVELS> asks;
        uint8_t num_bids{0};  // Number of valid bid levels
        uint8_t num_asks{0};  // Number of valid ask levels
        uint64_t last_update_time = 0;
        std::string symbol;
        std::string exchange_name;
    };
    
    // Double-buffer for lock-free single-writer/single-reader pattern
    struct DisplayBuffer {
        std::map<std::string, SymbolData> symbol_data;
        std::vector<std::string> display_symbols;
    };
    
    DisplayBuffer buffer_a_;
    DisplayBuffer buffer_b_;
    std::atomic<DisplayBuffer*> front_buffer_{&buffer_a_};  // Reader (display thread) uses this
    DisplayBuffer* back_buffer_ = &buffer_b_;              // Writer (consumer thread) uses this
    std::atomic<bool> swap_pending_{false};                // Flag to request buffer swap
    
    std::set<std::string> subscribed_symbols_;  // Symbols from configuration
    std::map<std::string, std::vector<std::string>> exchange_symbol_order_;  // Exchange -> ordered symbols from config
    std::vector<std::string> exchange_order_;  // Exchange order from profile (for display order)
    
    // Metrics callback for recording disruptor latency
    DisruptorLatencyCallback disruptor_latency_callback_;
    
    // Terminal width cache (refreshed periodically)
    mutable int terminal_width_ = 0;
    mutable std::chrono::steady_clock::time_point width_check_time_;
    
    // Connection health monitoring
    std::atomic<uint64_t> last_event_time_{0};
    std::atomic<bool> connection_healthy_{true};
    
    // Per-exchange connection monitoring (lock-free atomic values)
    // Use unique_ptr for RAII - no manual delete needed
    mutable std::unordered_map<std::string, std::unique_ptr<std::atomic<uint64_t>>> exchange_last_event_time_;
    mutable std::unordered_map<std::string, std::unique_ptr<std::atomic<bool>>> exchange_connected_;
    mutable std::mutex exchange_status_mutex_;  // Only for map initialization, not hot path
    static constexpr size_t MAX_EXCHANGES = 32;  // Bounds checking
    
    // Event-driven display update
    std::atomic<bool> new_data_available_{false};
    std::atomic<uint64_t> events_since_last_display_{0};
    
    // FPS tracking with exponential moving average (EMA) for smoothing
    mutable std::chrono::steady_clock::time_point last_display_time_;
    mutable std::atomic<double> current_fps_{0.0};
    mutable double smoothed_fps_{0.0};  // EMA-smoothed FPS value
    mutable bool first_display_{true};
    static constexpr double FPS_ALPHA = 0.3;  // EMA smoothing factor (0-1, lower = more smoothing)
    
    // Latency statistics
    std::atomic<uint64_t> events_processed_{0};
    std::atomic<uint64_t> min_exchange_latency_ns_{UINT64_MAX};
    std::atomic<uint64_t> max_exchange_latency_ns_{0};
    std::atomic<uint64_t> total_exchange_latency_ns_{0};
    std::atomic<uint64_t> min_event_latency_ns_{UINT64_MAX};
    std::atomic<uint64_t> max_event_latency_ns_{0};
    std::atomic<uint64_t> total_event_latency_ns_{0};
    
    // Per-exchange statistics (lock-free using atomics)
    // Use unique_ptr for RAII - no manual management needed
    mutable std::unordered_map<std::string, std::unique_ptr<std::atomic<uint64_t>>> exchange_events_count_;
    mutable std::unordered_map<std::string, std::unique_ptr<std::atomic<uint64_t>>> exchange_min_latency_ns_;
    mutable std::unordered_map<std::string, std::unique_ptr<std::atomic<uint64_t>>> exchange_min_event_ns_;
    mutable std::mutex stats_init_mutex_;  // Only for map initialization, not hot path
    
    // Median (p50) tracking using circular buffers with cached median (lock-free: single writer, snapshot for reader)
    static constexpr size_t MEDIAN_BUFFER_SIZE = 101; // Odd number for easier median calculation
    struct MedianBuffer {
        std::array<std::atomic<uint64_t>, MEDIAN_BUFFER_SIZE> samples{};
        std::atomic<size_t> write_index{0};
        std::atomic<size_t> count{0};
        std::atomic<uint64_t> cached_median{0};
        std::atomic<size_t> samples_since_update{0};
        static constexpr size_t UPDATE_INTERVAL = 50; // Recalculate median every 50 samples (reduced frequency)
        
        void add_sample(uint64_t latency_ns) {
            size_t idx = write_index.fetch_add(1, std::memory_order_relaxed) % MEDIAN_BUFFER_SIZE;
            samples[idx].store(latency_ns, std::memory_order_relaxed);
            size_t cnt = count.load(std::memory_order_relaxed);
            if (cnt < MEDIAN_BUFFER_SIZE) {
                count.store(cnt + 1, std::memory_order_relaxed);
            }
            
            // Update cached median periodically (not every sample)
            size_t since_update = samples_since_update.fetch_add(1, std::memory_order_relaxed) + 1;
            if (since_update >= UPDATE_INTERVAL) {
                samples_since_update.store(0, std::memory_order_relaxed);
                cached_median.store(calculate_median(), std::memory_order_relaxed);
            }
        }
        
        uint64_t get_median() const {
            // Return cached median (fast path - no sorting)
            return cached_median.load(std::memory_order_acquire);
        }
        
    private:
        uint64_t calculate_median() const {
            size_t cnt = count.load(std::memory_order_acquire);
            if (cnt == 0) return 0;
            
            // Snapshot samples for median calculation (read from circular buffer)
            // Use fixed-size array on stack for better performance
            std::array<uint64_t, MEDIAN_BUFFER_SIZE> sorted_samples;
            size_t valid_count = 0;
            size_t actual_cnt = std::min(cnt, MEDIAN_BUFFER_SIZE);
            
            for (size_t i = 0; i < actual_cnt && valid_count < MEDIAN_BUFFER_SIZE; ++i) {
                uint64_t val = samples[i].load(std::memory_order_acquire);
                if (val > 0) { // Only include valid latencies
                    sorted_samples[valid_count++] = val;
                }
            }
            
            if (valid_count == 0) return 0;
            
            // Use partial sort for better performance - only need median element
            if (valid_count == 1) {
                return sorted_samples[0];
            }
            
            size_t median_idx = valid_count / 2;
            std::nth_element(sorted_samples.begin(), sorted_samples.begin() + median_idx, 
                           sorted_samples.begin() + valid_count);
            return sorted_samples[median_idx];
        }
    };
    mutable std::unordered_map<std::string, std::unique_ptr<MedianBuffer>> exchange_median_latency_;
    mutable std::unordered_map<std::string, std::unique_ptr<MedianBuffer>> exchange_median_event_latency_;
    
    static constexpr uint64_t LATENCY_WINDOW_SIZE = 1000;
    std::atomic<uint64_t> window_events_{0};
    std::atomic<uint64_t> window_exchange_latency_ns_{0};
    std::atomic<uint64_t> window_event_latency_ns_{0};
    std::atomic<uint64_t> window_min_exchange_ns_{UINT64_MAX};
    std::atomic<uint64_t> window_min_event_ns_{UINT64_MAX};
    
    // Helper to get terminal width
    static int get_terminal_width();

public:
    /**
     * @brief Constructor
     * @param subscribed_symbols List of symbols to display
     * @param exchange_symbol_order Map of exchange name -> ordered list of symbols (for preserving config order)
     * @param exchange_order Ordered list of exchange names (for preserving exchange display order)
     */
    explicit OrderbookMonitor(
        const std::vector<std::string>& subscribed_symbols = {},
        const std::map<std::string, std::vector<std::string>>& exchange_symbol_order = {},
        const std::vector<std::string>& exchange_order = {}
    );
    
    /**
     * @brief Destructor
     */
    ~OrderbookMonitor() {
        // No manual cleanup needed - unique_ptr handles it automatically
    }
    
    /**
     * @brief Initialize exchange tracking structures (pre-allocate to prevent leaks)
     * @param exchange_names List of exchange names to initialize
     */
    void initialize_exchanges(const std::vector<std::string>& exchange_names);
    
    // Disruptor event processor interface
    using event_type = market_data::OrderBookEvent;
    
    /**
     * @brief Process an orderbook event from disruptor
     * @param event Orderbook event
     * @param sequence Sequence number
     * @param end_of_batch Whether this is end of batch
     */
    void on_event(market_data::OrderBookEvent& event, int64_t sequence, bool end_of_batch);
    
    /**
     * @brief Set callback for recording disruptor latency metrics
     * @param callback Function that takes (exchange_name, latency_us)
     */
    void set_disruptor_latency_callback(DisruptorLatencyCallback callback) {
        disruptor_latency_callback_ = std::move(callback);
    }
    
    /**
     * @brief Print orderbook display to terminal
     */
    void print_orderbook() const;
    
    /**
     * @brief Get number of events processed
     */
    uint64_t get_events_processed() const {
        return events_processed_.load();
    }
    
    /**
     * @brief Check if connection is healthy (any exchange)
     */
    bool is_connection_healthy() const;
    
    /**
     * @brief Check if specific exchange is connected
     * @param exchange_name Exchange name
     * @return true if exchange is connected
     */
    bool is_exchange_connected(const std::string& exchange_name) const;
    
    /**
     * @brief Mark connection as unhealthy
     */
    void mark_connection_unhealthy();
    
    /**
     * @brief Clean up old data to prevent memory leaks
     */
    void cleanup_old_data();
    
    // LOCK-FREE: Swap front/back buffers atomically (call periodically from main thread)
    void swap_buffers();
    
    /**
     * @brief Check if new data is available (for event-driven display)
     */
    bool has_new_data() const {
        return new_data_available_.load();
    }
    
    /**
     * @brief Clear new data flag after display
     */
    void clear_new_data_flag() {
        new_data_available_.store(false);
        events_since_last_display_.store(0);
    }
    
    /**
     * @brief Get events count since last display (for adaptive FPS)
     */
    uint64_t get_events_since_last_display() const {
        return events_since_last_display_.load();
    }
    
    /**
     * @brief Get current FPS
     */
    double get_fps() const {
        return current_fps_.load();
    }
};

} // namespace mkt_viewer

