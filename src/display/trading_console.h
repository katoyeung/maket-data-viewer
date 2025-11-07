/**
 * @file trading_console.h
 * @brief Professional multi-panel trading console display
 * 
 * Professional trading console with orderbook, trade tape, ticker stats,
 * and market depth visualization.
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
#include <deque>
#include <unordered_map>
#include <memory>
#include <thread>
#include <condition_variable>
#include <sys/ioctl.h>
#include <unistd.h>

namespace mkt_viewer {

/**
 * @brief Panel region structure for layout management
 */
struct PanelRegion {
    int x{0};
    int y{0};
    int width{0};
    int height{0};
    
    bool is_valid() const {
        return width > 0 && height > 0;
    }
};

/**
 * @brief Trade entry for trade tape
 */
struct TradeEntry {
    uint64_t timestamp_ns{0};
    std::string symbol;
    std::string exchange;
    double price{0.0};
    double quantity{0.0};
    bool is_buy{false};  // True if buyer initiated (market buy)
};

/**
 * @brief Ticker state for statistics panel
 */
struct TickerState {
    double last_price{0.0};
    double open_price{0.0};
    double high_price{0.0};
    double low_price{0.0};
    double volume{0.0};
    double quote_volume{0.0};
    double price_change{0.0};
    double price_change_percent{0.0};
    uint64_t last_update_time{0};
};

/**
 * @brief Orderbook state with price change tracking
 */
struct OrderbookState {
    std::array<market_data::PriceLevel, market_data::OrderBookEvent::MAX_LEVELS> bids;
    std::array<market_data::PriceLevel, market_data::OrderBookEvent::MAX_LEVELS> asks;
    uint8_t num_bids{0};
    uint8_t num_asks{0};
    
    // Price change tracking
    double prev_best_bid{0.0};
    double prev_best_ask{0.0};
    double best_bid{0.0};
    double best_ask{0.0};
    double mid_price{0.0};
    double spread{0.0};
    
    uint64_t last_update_time{0};
    std::string symbol;
    std::string exchange_name;
};

/**
 * @brief Professional trading console
 * 
 * Multi-panel terminal-based trading console with:
 * - Orderbook panel with depth visualization
 * - Trade tape panel with recent trades
 * - Ticker stats panel with 24h statistics
 * - Price change indicators
 */
class TradingConsole {
public:
    // Callback for recording disruptor latency metrics
    using DisruptorLatencyCallback = std::function<void(const std::string&, uint64_t)>;
    
    /**
     * @brief Constructor
     * @param subscribed_symbols List of symbols to display
     * @param exchange_symbol_order Map of exchange name -> ordered list of symbols
     * @param exchange_order Ordered list of exchange names
     * @param show_trade_tape Enable trade tape panel
     * @param show_ticker_stats Enable ticker stats panel
     * @param show_depth_chart Enable market depth visualization
     * @param trade_history_size Maximum number of trades to keep in history
     */
    explicit TradingConsole(
        const std::vector<std::string>& subscribed_symbols = {},
        const std::map<std::string, std::vector<std::string>>& exchange_symbol_order = {},
        const std::vector<std::string>& exchange_order = {},
        bool show_trade_tape = true,
        bool show_ticker_stats = true,
        bool show_depth_chart = true,
        size_t trade_history_size = 100
    );
    
    /**
     * @brief Initialize exchange tracking structures (pre-allocate to prevent leaks)
     * @param exchange_names List of exchange names to initialize
     */
    void initialize_exchanges(const std::vector<std::string>& exchange_names);
    
    /**
     * @brief Destructor
     */
    ~TradingConsole();
    
    /**
     * @brief Start rendering thread (for immediate rendering on events)
     */
    void start_render_thread();
    
    /**
     * @brief Stop rendering thread
     */
    void stop_render_thread();
    
    /**
     * @brief Trigger immediate render (called from event handlers)
     */
    void trigger_render();
    
    // Disruptor event processor interface
    using event_type = market_data::OrderBookEvent;
    
    /**
     * @brief Process orderbook event (disruptor processor interface)
     */
    void on_event(market_data::OrderBookEvent& event, int64_t sequence, bool end_of_batch);
    
    /**
     * @brief Process orderbook event (internal)
     */
    void on_orderbook_event(market_data::OrderBookEvent& event);
    
    /**
     * @brief Process trade event
     */
    void on_trade_event(market_data::TradeEvent& event);
    
    /**
     * @brief Process ticker event
     */
    void on_ticker_event(market_data::TickerEvent& event);
    
    /**
     * @brief Set callback for recording disruptor latency metrics
     */
    void set_disruptor_latency_callback(DisruptorLatencyCallback callback) {
        disruptor_latency_callback_ = std::move(callback);
    }
    
    /**
     * @brief Render all panels
     */
    void render_all();
    
    /**
     * @brief Check if new data is available
     */
    bool has_new_data() const {
        return new_data_available_.load();
    }
    
    /**
     * @brief Clear new data flag
     */
    void clear_new_data_flag() {
        new_data_available_.store(false);
        events_since_last_display_.store(0);
    }
    
    /**
     * @brief Get events count since last display
     */
    uint64_t get_events_since_last_display() const {
        return events_since_last_display_.load();
    }
    
    /**
     * @brief Get number of events processed
     */
    uint64_t get_events_processed() const {
        return events_processed_.load();
    }
    
    /**
     * @brief Check if connection is healthy
     */
    bool is_connection_healthy() const;
    
    /**
     * @brief Check if specific exchange is connected
     */
    bool is_exchange_connected(const std::string& exchange_name) const;
    
    /**
     * @brief Mark connection as unhealthy
     */
    void mark_connection_unhealthy();
    
    /**
     * @brief Swap buffers (for orderbook data)
     */
    void swap_buffers();
    
    /**
     * @brief Clean up old data
     */
    void cleanup_old_data();
    
    /**
     * @brief Get terminal width
     */
    static int get_terminal_width();
    
    /**
     * @brief Get terminal height
     */
    static int get_terminal_height();

private:
    // Panel configuration
    bool show_trade_tape_{true};
    bool show_ticker_stats_{true};
    bool show_depth_chart_{true};
    size_t trade_history_size_{100};
    
    // Panel regions
    PanelRegion orderbook_panel_;
    PanelRegion trade_tape_panel_;
    PanelRegion ticker_panel_;
    
    // Terminal dimensions
    mutable int terminal_width_{0};
    mutable int terminal_height_{0};
    mutable std::chrono::steady_clock::time_point size_check_time_;
    
    // Orderbook data (double-buffered)
    struct DisplayBuffer {
        std::map<std::string, OrderbookState> orderbook_data;
        std::vector<std::string> display_symbols;
    };
    
    DisplayBuffer buffer_a_;
    DisplayBuffer buffer_b_;
    std::atomic<DisplayBuffer*> front_buffer_{&buffer_a_};
    std::atomic<DisplayBuffer*> back_buffer_{&buffer_b_};  // CRITICAL: Make atomic to prevent race conditions
    std::atomic<bool> swap_pending_{false};
    
    // Last rendered state for incremental updates (professional trading app approach)
    // Store what was last displayed so we can do delta updates
    struct RenderedCell {
        double price{0.0};
        double quantity{0.0};
        bool is_valid{false};
    };
    
    struct CellPosition {
        int row{-1};
        int col{-1};
    };
    
    struct RenderedState {
        std::map<std::string, std::array<RenderedCell, 5>> asks; // 5 levels per symbol
        std::map<std::string, std::array<RenderedCell, 5>> bids; // 5 levels per symbol
        std::map<std::string, std::array<CellPosition, 5>> ask_positions; // Row/col for each ask level
        std::map<std::string, std::array<CellPosition, 5>> bid_positions; // Row/col for each bid level
        std::map<std::string, std::string> exchange_headers; // Cached header strings
        std::map<std::string, int> exchange_header_rows; // Row position for each exchange header
        bool layout_initialized{false};
    };
    RenderedState last_rendered_state_;
    std::mutex render_state_mutex_; // Protect last_rendered_state_ during updates
    
    // Trade tape data
    std::deque<TradeEntry> trade_history_;
    std::mutex trade_history_mutex_;
    
    // Ticker data
    std::map<std::string, TickerState> ticker_data_;
    std::mutex ticker_data_mutex_;
    
    // Configuration
    std::set<std::string> subscribed_symbols_;
    std::map<std::string, std::vector<std::string>> exchange_symbol_order_;
    std::vector<std::string> exchange_order_;
    
    // Metrics callback
    DisruptorLatencyCallback disruptor_latency_callback_;
    
    // Connection health monitoring
    std::atomic<uint64_t> last_event_time_{0};
    std::atomic<bool> connection_healthy_{true};
    // Use unique_ptr for RAII - no manual delete needed
    mutable std::unordered_map<std::string, std::unique_ptr<std::atomic<uint64_t>>> exchange_last_event_time_;
    mutable std::unordered_map<std::string, std::unique_ptr<std::atomic<bool>>> exchange_connected_;
    mutable std::mutex exchange_status_mutex_;
    static constexpr size_t MAX_EXCHANGES = 32;  // Bounds checking
    
    // Event tracking
    std::atomic<bool> new_data_available_{false};
    std::atomic<uint64_t> events_since_last_display_{0};
    std::atomic<uint64_t> events_processed_{0};
    
    // Immediate rendering on each event
    std::atomic<bool> render_thread_running_{false};
    std::thread render_thread_;
    std::mutex render_mutex_;
    std::condition_variable render_cv_;
    std::atomic<bool> pending_render_{false};
    std::chrono::steady_clock::time_point last_render_time_;
    std::atomic<uint64_t> last_event_time_point_ns_{0}; // Track last event timestamp in nanoseconds (atomic for lock-free access)
    static constexpr std::chrono::milliseconds MIN_RENDER_INTERVAL{1000}; // 1 second updates (reduces flicker)
    static constexpr std::chrono::milliseconds DEBOUNCE_INTERVAL{100}; // Wait 100ms after last event before rendering
    static constexpr std::chrono::milliseconds MAX_RENDER_INTERVAL{1000}; // Force render every 1 second even if no events
    
    // FPS tracking
    mutable std::chrono::steady_clock::time_point last_display_time_;
    mutable std::atomic<double> current_fps_{0.0};
    mutable double smoothed_fps_{0.0};
    mutable bool first_display_{true};
    static constexpr double FPS_ALPHA = 0.3;
    
    // Dirty flags for incremental rendering
    bool orderbook_dirty_{true};
    bool trade_tape_dirty_{true};
    bool ticker_dirty_{true};
    
    // Rendering thread function
    void render_thread_loop();
    
    // Statistics (per-exchange latency tracking) - Lock-free using atomics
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
            uint64_t median = cached_median.load(std::memory_order_acquire);
            // If median is 0 but we have samples, it might not be initialized yet
            // Return 0 in that case (will be updated when enough samples accumulate)
            return median;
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
    
    // Helper methods
    void calculate_panel_layout();
    void render_panel_borders();
    void render_orderbook_panel();
    void render_trade_tape_panel();
    void render_ticker_panel();
    void render_market_depth(const OrderbookState& state, int start_row, int max_rows);
    
    // Incremental update helpers
    bool cell_content_changed(const RenderedCell& old_cell, double new_price, double new_qty, bool new_valid);
    
    // Price formatting helpers
    std::string format_price(double price, int precision = 2) const;
    std::string format_number(double value, int width, int precision) const;
    std::string format_latency(uint64_t ns) const;
    
    // Color helpers
    std::string get_price_color(double current, double previous) const;
    std::string get_change_indicator(double change) const;
    std::string color_reset() const { return "\033[0m"; }
    
    // ANSI cursor control
    void set_cursor_position(int row, int col) const;
    void clear_line() const;
    void clear_screen() const;
    void save_cursor() const;
    void restore_cursor() const;
    
    // Update helpers
    void update_orderbook_state(OrderbookState& state, const market_data::OrderBookEvent& event);
    void update_connection_status(const std::string& exchange, uint64_t timestamp_sec);
};

} // namespace mkt_viewer

