/**
 * @file trading_console.cpp
 * @brief Professional multi-panel trading console implementation
 */

#include "trading_console.h"
#include <iostream>
#include <iomanip>
#include <sstream>
#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace mkt_viewer {

int TradingConsole::get_terminal_width() {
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

int TradingConsole::get_terminal_height() {
    struct winsize w;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_row > 0) {
        return static_cast<int>(w.ws_row);
    }
    const char* rows = std::getenv("LINES");
    if (rows) {
        int height = std::atoi(rows);
        if (height > 0) {
            return height;
        }
    }
    return 40; // Default fallback
}

TradingConsole::TradingConsole(
    const std::vector<std::string>& subscribed_symbols,
    const std::map<std::string, std::vector<std::string>>& exchange_symbol_order,
    const std::vector<std::string>& exchange_order,
    bool show_trade_tape,
    bool show_ticker_stats,
    bool show_depth_chart,
    size_t trade_history_size)
    : show_trade_tape_(show_trade_tape),
      show_ticker_stats_(show_ticker_stats),
      show_depth_chart_(show_depth_chart),
      trade_history_size_(trade_history_size),
      exchange_symbol_order_(exchange_symbol_order),
      exchange_order_(exchange_order) {
    
    subscribed_symbols_ = std::set<std::string>(subscribed_symbols.begin(), subscribed_symbols.end());
    last_event_time_.store(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    connection_healthy_.store(true);
    current_fps_.store(0.0);
    render_thread_running_.store(false);
    pending_render_.store(false);
    last_render_time_ = std::chrono::steady_clock::now();
    auto now = std::chrono::steady_clock::now();
    auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    last_event_time_point_ns_.store(now_ns, std::memory_order_release);
    
    // Pre-initialize exchange tracking structures (prevents memory leaks from repeated allocations)
    initialize_exchanges(exchange_order);
    
    // Initialize panel regions
    calculate_panel_layout();
}

TradingConsole::~TradingConsole() {
    // Stop rendering thread
    stop_render_thread();
    
    // Restore cursor visibility on exit
    std::cout << "\033[?25h";
    // No manual cleanup needed - unique_ptr handles it automatically
}

void TradingConsole::calculate_panel_layout() {
    // Update terminal size
    auto now = std::chrono::steady_clock::now();
    if (terminal_width_ == 0 || terminal_height_ == 0 || 
        (now - size_check_time_) > std::chrono::seconds(5)) {
        terminal_width_ = get_terminal_width();
        terminal_height_ = get_terminal_height();
        size_check_time_ = now;
    }
    
    // Reserve space for header (2 rows) and borders
    int available_height = terminal_height_ - 2; // Header + 1 for border
    int available_width = terminal_width_;
    
    // Simplified layout: Orderbook only, full width
    // Display all exchanges and all pairs in orderbook panel
    orderbook_panel_.x = 0;
    orderbook_panel_.y = 2; // Below header
    orderbook_panel_.width = available_width;
    orderbook_panel_.height = available_height;
    
    // Disable trade tape and ticker panels
    trade_tape_panel_ = PanelRegion{0, 0, 0, 0};
    ticker_panel_ = PanelRegion{0, 0, 0, 0};
    
    // Ensure minimum sizes
    if (orderbook_panel_.width < 40) orderbook_panel_.width = 40;
    if (trade_tape_panel_.width < 30 && show_trade_tape_) trade_tape_panel_.width = 30;
    if (ticker_panel_.height < 4 && show_ticker_stats_) ticker_panel_.height = 4;
}

void TradingConsole::set_cursor_position(int row, int col) const {
    std::cout << "\033[" << row << ";" << col << "H";
}

void TradingConsole::clear_line() const {
    std::cout << "\033[K";
}

void TradingConsole::clear_screen() const {
    // Clear entire screen and move cursor to top-left
    // Erase entire screen, move to home, and clear scrollback buffer
    std::cout << "\033[2J"      // Erase entire screen
              << "\033[H"       // Move cursor to home position (0,0)
              << "\033[3J"      // Clear scrollback buffer (if supported)
              << std::flush;    // Ensure it's applied immediately
}

void TradingConsole::save_cursor() const {
    std::cout << "\033[s";
}

void TradingConsole::restore_cursor() const {
    std::cout << "\033[u";
}

void TradingConsole::render_panel_borders() {
    // Draw vertical separator between orderbook and trade tape
    if (show_trade_tape_ && orderbook_panel_.is_valid() && trade_tape_panel_.is_valid()) {
        for (int row = orderbook_panel_.y; row < orderbook_panel_.y + orderbook_panel_.height; ++row) {
            set_cursor_position(row + 1, orderbook_panel_.width + 1); // +1 for 1-based
            std::cout << "\033[90m│\033[0m"; // Gray vertical bar
        }
    }
    
    // Draw horizontal separator above ticker panel
    if (show_ticker_stats_ && ticker_panel_.is_valid()) {
        set_cursor_position(ticker_panel_.y, 1);
        std::cout << "\033[90m";
        for (int col = 0; col < terminal_width_; ++col) {
            std::cout << "─";
        }
        std::cout << "\033[0m";
    }
}

void TradingConsole::on_event(market_data::OrderBookEvent& event, int64_t sequence, bool end_of_batch) {
    (void)sequence;
    (void)end_of_batch;
    on_orderbook_event(event);
}

void TradingConsole::on_orderbook_event(market_data::OrderBookEvent& event) {
    // Validate symbol
    if (event.symbol.empty()) {
        return;
    }
    
    // Symbol filtering: only process subscribed symbols
    if (!subscribed_symbols_.empty()) {
        bool symbol_found = false;
        for (const auto& subscribed_symbol : subscribed_symbols_) {
            std::string normalized_subscribed = subscribed_symbol;
            std::replace(normalized_subscribed.begin(), normalized_subscribed.end(), '-', ' ');
            normalized_subscribed.erase(std::remove(normalized_subscribed.begin(), normalized_subscribed.end(), ' '), normalized_subscribed.end());
            std::transform(normalized_subscribed.begin(), normalized_subscribed.end(), normalized_subscribed.begin(), ::toupper);
            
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
    
    // Update per-exchange connection status
    std::string exchange_str = event.exchange.empty() ? "unknown" : event.exchange;
    update_connection_status(exchange_str, current_time_sec);
    
    // Calculate disruptor latency if callback is set
    if (event.receive_timestamp_ns > 0 && disruptor_latency_callback_) {
        auto consume_time = std::chrono::system_clock::now();
        uint64_t consume_time_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            consume_time.time_since_epoch()).count();
        
        if (consume_time_ns > event.receive_timestamp_ns) {
            uint64_t disruptor_latency_ns = consume_time_ns - event.receive_timestamp_ns;
            uint64_t disruptor_latency_us = disruptor_latency_ns / 1000;
            
            if (disruptor_latency_us < 1000000ULL) { // 1 second
                try {
                    disruptor_latency_callback_(exchange_str, disruptor_latency_us);
                } catch (...) {
                    // Ignore callback errors
                }
            }
        }
    }
    
    // Calculate latencies
    auto event_time = std::chrono::system_clock::now();
    uint64_t event_time_uint = std::chrono::duration_cast<std::chrono::nanoseconds>(
        event_time.time_since_epoch()).count();
    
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
    const uint64_t MIN_VALID_LATENCY_NS = 1000ULL; // 1 microsecond minimum
    const uint64_t MAX_REASONABLE_LATENCY_NS = 5000000000ULL; // 5 seconds max (reasonable for exchange latency)
    bool exchange_latency_valid = (exchange_latency_ns >= MIN_VALID_LATENCY_NS && 
                                   exchange_latency_ns < MAX_REASONABLE_LATENCY_NS);
    bool event_latency_valid = (event_latency_ns >= MIN_VALID_LATENCY_NS && 
                               event_latency_ns < MAX_REASONABLE_LATENCY_NS);
    
    // Update orderbook data in back buffer
    // CRITICAL: Use atomic load to get current back_buffer pointer
    // This prevents race conditions where buffer swap happens while we're reading
    DisplayBuffer* back = back_buffer_.load(std::memory_order_acquire);
    
    // CRITICAL: Verify exchange and symbol are valid before processing
    if (exchange_str.empty() || event.symbol.empty()) {
        return; // Skip invalid events
    }
    
    // CRITICAL: Validate symbol matches a subscribed symbol to prevent wrong data
    // Normalize symbol for comparison
    auto normalize_symbol = [](const std::string& s) -> std::string {
        std::string result = s;
        std::transform(result.begin(), result.end(), result.begin(), ::toupper);
        std::replace(result.begin(), result.end(), '-', ' ');
        result.erase(std::remove(result.begin(), result.end(), ' '), result.end());
        return result;
    };
    
    std::string normalized_event_symbol = normalize_symbol(event.symbol);
    bool symbol_is_subscribed = false;
    auto symbol_order_it = exchange_symbol_order_.find(exchange_str);
    if (symbol_order_it != exchange_symbol_order_.end()) {
        for (const auto& config_symbol : symbol_order_it->second) {
            if (normalize_symbol(config_symbol) == normalized_event_symbol) {
                symbol_is_subscribed = true;
                break;
            }
        }
    }
    
    // If symbol is not subscribed, skip this event to prevent wrong data
    if (!symbol_is_subscribed) {
        return; // Skip events for unsubscribed symbols
    }
    
    // CRITICAL: Always normalize symbol before creating key to ensure consistency
    // This prevents duplicate keys (e.g., okx:BTC-USDT vs okx:BTCUSDT)
    // Find the matching config symbol to use as the normalized key
    std::string normalized_symbol_for_key = normalized_event_symbol;
    if (symbol_order_it != exchange_symbol_order_.end()) {
        for (const auto& config_symbol : symbol_order_it->second) {
            if (normalize_symbol(config_symbol) == normalized_event_symbol) {
                normalized_symbol_for_key = config_symbol; // Use config format (BTCUSDT) for key
                break;
            }
        }
    }
    
    // Always use normalized symbol format for the key (BTCUSDT, not BTC-USDT)
    // This ensures all exchanges use consistent key format internally
    std::string unique_key = exchange_str + ":" + normalized_symbol_for_key;
    
    // CRITICAL: Ensure data is correctly tagged with exchange
    // This ensures each exchange's data is kept separate
    auto& state = back->orderbook_data[unique_key];
    
    // Verify exchange name matches event exchange
    if (!state.exchange_name.empty() && state.exchange_name != exchange_str) {
        // Exchange mismatch - this shouldn't happen, but handle gracefully
        // Clear old state and start fresh
        state = OrderbookState{};
    }
    
    // CRITICAL: Validate event data before updating to prevent wrong data corruption
    // Check if event has reasonable price data for the symbol
    bool has_valid_bids = false;
    bool has_valid_asks = false;
    double event_best_bid = 0.0;
    double event_best_ask = 0.0;
    
    for (size_t i = 0; i < static_cast<size_t>(event.num_bids) && i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
        if (event.bids[i].is_valid() && event.bids[i].price > 0.0 && 
            std::isfinite(event.bids[i].price) && event.bids[i].price < 1e10) {
            has_valid_bids = true;
            if (event_best_bid == 0.0 || event.bids[i].price > event_best_bid) {
                event_best_bid = event.bids[i].price;
            }
        }
    }
    for (size_t i = 0; i < static_cast<size_t>(event.num_asks) && i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
        if (event.asks[i].is_valid() && event.asks[i].price > 0.0 && 
            std::isfinite(event.asks[i].price) && event.asks[i].price < 1e10) {
            has_valid_asks = true;
            if (event_best_ask == 0.0 || event.asks[i].price < event_best_ask) {
                event_best_ask = event.asks[i].price;
            }
        }
    }
    
    // If event has no valid data, skip update to prevent corruption
    if (!has_valid_bids && !has_valid_asks) {
        return; // Skip invalid event
    }
    
    // CRITICAL: Validate price matches expected symbol range to prevent wrong data
    // This catches cases where events arrive with wrong symbols (e.g., BTCUSDT event with SOL prices)
    // If price doesn't match symbol, try to correct the symbol based on price
    bool price_matches_symbol = true;
    std::string corrected_symbol = event.symbol;
    if (has_valid_bids || has_valid_asks) {
        double check_price = has_valid_bids ? event_best_bid : event_best_ask;
        std::string norm_sym = normalized_event_symbol;
        
        // Check if price is in expected range for the symbol
        bool symbol_correct = false;
        if (norm_sym.find("BTC") != std::string::npos) {
            // BTC should be 50k-200k
            if (check_price >= 50000.0 && check_price <= 200000.0) {
                symbol_correct = true;
            }
        } else if (norm_sym.find("ETH") != std::string::npos) {
            // ETH should be 1k-10k
            if (check_price >= 1000.0 && check_price <= 10000.0) {
                symbol_correct = true;
            }
        } else if (norm_sym.find("SOL") != std::string::npos) {
            // SOL should be 50-500
            if (check_price >= 50.0 && check_price <= 500.0) {
                symbol_correct = true;
            }
        }
        
        // If price doesn't match symbol, try to correct it based on price
        // BUT: Only correct if the symbol is NOT in the config (to avoid correcting OKBUSDT, BGBUSDT, etc.)
        // If symbol is in config, trust it even if price seems wrong (might be legitimate price movement)
        bool symbol_in_config = false;
        if (symbol_order_it != exchange_symbol_order_.end()) {
            for (const auto& config_symbol : symbol_order_it->second) {
                if (normalize_symbol(config_symbol) == normalized_event_symbol) {
                    symbol_in_config = true;
                    break;
                }
            }
        }
        
        if (!symbol_correct && !symbol_in_config) {
            // Symbol is not in config AND price doesn't match - likely wrong symbol, correct it
            // Determine correct symbol based on price - always use normalized format (BTCUSDT)
            std::string base_symbol;
            if (check_price >= 50000.0 && check_price <= 200000.0) {
                base_symbol = "BTCUSDT";
            } else if (check_price >= 1000.0 && check_price <= 10000.0) {
                base_symbol = "ETHUSDT";
            } else if (check_price >= 50.0 && check_price <= 500.0) {
                base_symbol = "SOLUSDT";
            } else {
                // Price doesn't match any known symbol range - reject
                return; // Reject event with unrecognized price
            }
            
            // Update normalized symbol and key to use corrected symbol (always normalized format)
            normalized_symbol_for_key = base_symbol;
            unique_key = exchange_str + ":" + base_symbol;
            normalized_event_symbol = normalize_symbol(base_symbol);
        }
    }
    
    // CRITICAL: Validate symbol matches stored state to prevent symbol mix-up
    // If symbol doesn't match, clear state completely - this is a new symbol or wrong data
    // Also validate that stored state price matches the symbol (double-check)
    if (!state.symbol.empty()) {
        std::string normalized_state_symbol = normalize_symbol(state.symbol);
        if (normalized_state_symbol != normalized_event_symbol) {
            // Symbol mismatch - completely clear state to prevent wrong data mixing
            state = OrderbookState{};
        } else {
            // Symbol matches, but double-check that stored state price matches the symbol
            // This catches cases where wrong data was previously stored
            if (state.num_bids > 0 && state.bids[0].is_valid()) {
                double stored_price = state.bids[0].price;
                bool stored_price_matches = true;
                if (normalized_state_symbol.find("BTC") != std::string::npos) {
                    if (stored_price < 50000.0 || stored_price > 200000.0) {
                        stored_price_matches = false;
                    }
                } else if (normalized_state_symbol.find("ETH") != std::string::npos) {
                    if (stored_price < 1000.0 || stored_price > 10000.0) {
                        stored_price_matches = false;
                    }
                } else if (normalized_state_symbol.find("SOL") != std::string::npos) {
                    if (stored_price < 50.0 || stored_price > 500.0) {
                        stored_price_matches = false;
                    }
                }
                
                // If stored price doesn't match symbol, clear state - wrong data was stored
                if (!stored_price_matches) {
                    state = OrderbookState{};
                }
            }
        }
    }
    
    
    // CRITICAL: Set symbol and exchange in state FIRST before updating
    // This ensures we track what data belongs to which symbol
    // Always use normalized symbol format (BTCUSDT) for consistency
    state.symbol = normalized_symbol_for_key;
    state.exchange_name = exchange_str;
    
    // Filter: Only update state and render if event has at least 5 bid and 5 ask levels
    // This prevents partial updates from replacing good state (especially for Binance incremental updates)
    int valid_bid_count = 0;
    int valid_ask_count = 0;
    
    // Count valid levels in the incoming event
    for (int i = 0; i < event.num_bids && i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
        if (event.bids[i].is_valid() && event.bids[i].price > 0.0 && 
            std::isfinite(event.bids[i].price) && event.bids[i].quantity > 0.0) {
            valid_bid_count++;
        }
    }
    
    for (int i = 0; i < event.num_asks && i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
        if (event.asks[i].is_valid() && event.asks[i].price > 0.0 && 
            std::isfinite(event.asks[i].price) && event.asks[i].quantity > 0.0) {
            valid_ask_count++;
        }
    }
    
    // Only update state and render if event has at least 5 levels on both sides
    // This prevents partial updates from corrupting the state
    constexpr int MIN_LEVELS = 5;
    if (valid_bid_count >= MIN_LEVELS && valid_ask_count >= MIN_LEVELS) {
        // Event has complete data - update state and trigger render
        update_orderbook_state(state, event);
        trigger_render();
    } else {
        // Partial update - skip to prevent corrupting state with incomplete data
        // This is especially important for Binance incremental updates which may only have 1-3 levels
    }
    
    // Add to display_symbols if not present (maintain config order)
    // Note: unique_key is already normalized (uses normalized_symbol_for_key)
    // This ensures display_symbols only contains unique, normalized keys
    
    if (std::find(back->display_symbols.begin(), back->display_symbols.end(), unique_key) == back->display_symbols.end()) {
        // Insert symbol in the correct position based on config order
        auto exchange_order_it = std::find(exchange_order_.begin(), exchange_order_.end(), exchange_str);
        auto symbol_order_it = exchange_symbol_order_.find(exchange_str);
        
        if (symbol_order_it != exchange_symbol_order_.end()) {
            // Find position of this symbol in config using normalized_symbol_for_key
            size_t symbol_pos = SIZE_MAX;
            for (size_t i = 0; i < symbol_order_it->second.size(); ++i) {
                if (normalize_symbol(symbol_order_it->second[i]) == normalize_symbol(normalized_symbol_for_key)) {
                    symbol_pos = i;
                    break;
                }
            }
            
            // Find insertion point maintaining order
            auto insert_pos = back->display_symbols.end();
            for (auto it = back->display_symbols.begin(); it != back->display_symbols.end(); ++it) {
                size_t colon_pos = it->find(':');
                if (colon_pos != std::string::npos) {
                    std::string it_exchange = it->substr(0, colon_pos);
                    std::string it_symbol = it->substr(colon_pos + 1);
                    
                    auto it_exchange_order = std::find(exchange_order_.begin(), exchange_order_.end(), it_exchange);
                    size_t it_exchange_pos = (it_exchange_order != exchange_order_.end()) ? 
                        std::distance(exchange_order_.begin(), it_exchange_order) : SIZE_MAX;
                    size_t current_exchange_pos = (exchange_order_it != exchange_order_.end()) ? 
                        std::distance(exchange_order_.begin(), exchange_order_it) : SIZE_MAX;
                    
                    if (it_exchange == exchange_str && symbol_pos != SIZE_MAX) {
                        // Same exchange - find symbol position
                        for (size_t i = 0; i < symbol_order_it->second.size(); ++i) {
                            if (normalize_symbol(symbol_order_it->second[i]) == normalize_symbol(it_symbol)) {
                                if (i > symbol_pos) {
                                    insert_pos = it;
                                    break;
                                }
                            }
                        }
                        if (insert_pos != back->display_symbols.end()) break;
                    } else if (current_exchange_pos < it_exchange_pos) {
                        insert_pos = it;
                        break;
                    }
                }
            }
            back->display_symbols.insert(insert_pos, unique_key);
        } else {
            back->display_symbols.push_back(unique_key);
        }
    }
    
    // Update per-exchange statistics with latency tracking (LOCK-FREE using atomics)
    // Get atomics for this exchange (should be pre-initialized)
    auto it_events = exchange_events_count_.find(exchange_str);
    auto it_min_lat = exchange_min_latency_ns_.find(exchange_str);
    auto it_min_event = exchange_min_event_ns_.find(exchange_str);
    auto it_median_lat = exchange_median_latency_.find(exchange_str);
    auto it_median_event = exchange_median_event_latency_.find(exchange_str);
    
    // If not initialized, skip (should be pre-initialized in initialize_exchanges)
    if (it_events == exchange_events_count_.end() || !it_events->second ||
        it_min_lat == exchange_min_latency_ns_.end() || !it_min_lat->second ||
        it_min_event == exchange_min_event_ns_.end() || !it_min_event->second ||
        it_median_lat == exchange_median_latency_.end() || !it_median_lat->second ||
        it_median_event == exchange_median_event_latency_.end() || !it_median_event->second) {
        return;  // Exchange not initialized - skip stats update
    }
    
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

void TradingConsole::on_trade_event(market_data::TradeEvent& event) {
    if (event.symbol.empty()) {
        return;
    }
    
    // Filter subscribed symbols
    if (!subscribed_symbols_.empty()) {
        bool symbol_found = false;
        for (const auto& subscribed_symbol : subscribed_symbols_) {
            std::string normalized_subscribed = subscribed_symbol;
            std::replace(normalized_subscribed.begin(), normalized_subscribed.end(), '-', ' ');
            normalized_subscribed.erase(std::remove(normalized_subscribed.begin(), normalized_subscribed.end(), ' '), normalized_subscribed.end());
            std::transform(normalized_subscribed.begin(), normalized_subscribed.end(), normalized_subscribed.begin(), ::toupper);
            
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
    
    // Update connection status
    uint64_t current_time_sec = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::string exchange_str = event.exchange.empty() ? "unknown" : event.exchange;
    update_connection_status(exchange_str, current_time_sec);
    
    // Add trade to history
    {
        std::lock_guard<std::mutex> lock(trade_history_mutex_);
        
        TradeEntry entry;
        entry.timestamp_ns = event.receive_timestamp_ns > 0 ? event.receive_timestamp_ns : 
                           std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::system_clock::now().time_since_epoch()).count();
        entry.symbol = event.symbol;
        entry.exchange = exchange_str;
        entry.price = event.price;
        entry.quantity = event.quantity;
        entry.is_buy = !event.is_buyer_maker; // Buyer is taker (market buy)
        
        trade_history_.push_back(entry);
        
        // Limit history size
        if (trade_history_.size() > trade_history_size_) {
            trade_history_.pop_front();
        }
    }
    
    new_data_available_.store(true);
    events_since_last_display_.fetch_add(1);
    trade_tape_dirty_ = true;
    
    // Trigger immediate render for this event
    trigger_render();
}

void TradingConsole::on_ticker_event(market_data::TickerEvent& event) {
    if (event.symbol.empty()) {
        return;
    }
    
    // Filter subscribed symbols
    if (!subscribed_symbols_.empty()) {
        bool symbol_found = false;
        for (const auto& subscribed_symbol : subscribed_symbols_) {
            std::string normalized_subscribed = subscribed_symbol;
            std::replace(normalized_subscribed.begin(), normalized_subscribed.end(), '-', ' ');
            normalized_subscribed.erase(std::remove(normalized_subscribed.begin(), normalized_subscribed.end(), ' '), normalized_subscribed.end());
            std::transform(normalized_subscribed.begin(), normalized_subscribed.end(), normalized_subscribed.begin(), ::toupper);
            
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
    
    // Update connection status
    uint64_t current_time_sec = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::string exchange_str = event.exchange.empty() ? "unknown" : event.exchange;
    update_connection_status(exchange_str, current_time_sec);
    
    // Update ticker data
    {
        std::lock_guard<std::mutex> lock(ticker_data_mutex_);
        
        std::string unique_key = exchange_str + ":" + event.symbol;
        auto& state = ticker_data_[unique_key];
        
        state.last_price = event.last_price;
        state.open_price = event.open_price;
        state.high_price = event.high_price;
        state.low_price = event.low_price;
        state.volume = event.volume;
        state.quote_volume = event.quote_volume;
        state.price_change = event.price_change;
        state.price_change_percent = event.price_change_percent;
        state.last_update_time = event.receive_timestamp_ns > 0 ? event.receive_timestamp_ns :
                                 std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::system_clock::now().time_since_epoch()).count();
    }
    
    new_data_available_.store(true);
    events_since_last_display_.fetch_add(1);
    ticker_dirty_ = true;
    
    // Trigger immediate render for this event
    trigger_render();
}

void TradingConsole::update_orderbook_state(OrderbookState& state, const market_data::OrderBookEvent& event) {
    // Store previous prices for change calculation
    state.prev_best_bid = state.best_bid;
    state.prev_best_ask = state.best_ask;
    
    // Calculate current best prices from event to check if update is meaningful
    double new_best_bid = 0.0;
    double new_best_ask = 0.0;
    if (event.num_bids > 0 && event.bids[0].is_valid()) {
        new_best_bid = event.bids[0].price;
    }
    if (event.num_asks > 0 && event.asks[0].is_valid()) {
        new_best_ask = event.asks[0].price;
    }
    
    // Price change threshold: only update if price changed by meaningful amount
    // Humans can't see millisecond-level changes, so filter out tiny movements
    // Use 0.01% threshold (or minimum 0.01 price units for very small prices)
    constexpr double PRICE_CHANGE_THRESHOLD_PCT = 0.0001; // 0.01% change
    constexpr double MIN_PRICE_CHANGE = 0.01; // Minimum absolute change
    
    // CRITICAL: Check bid and ask changes separately to prevent one side from going stale
    // If only one side changes, we still need to update that side
    bool should_update_bid = false;
    bool should_update_ask = false;
    
    // Check bid side
    if (state.best_bid > 0.0 && new_best_bid > 0.0) {
        double bid_change_pct = std::abs(new_best_bid - state.best_bid) / state.best_bid;
        double bid_change_abs = std::abs(new_best_bid - state.best_bid);
        if (bid_change_pct >= PRICE_CHANGE_THRESHOLD_PCT || bid_change_abs >= MIN_PRICE_CHANGE) {
            should_update_bid = true;
        }
    } else if (new_best_bid > 0.0) {
        // First update or price appeared
        should_update_bid = true;
    }
    
    // Check ask side
    if (state.best_ask > 0.0 && new_best_ask > 0.0) {
        double ask_change_pct = std::abs(new_best_ask - state.best_ask) / state.best_ask;
        double ask_change_abs = std::abs(new_best_ask - state.best_ask);
        if (ask_change_pct >= PRICE_CHANGE_THRESHOLD_PCT || ask_change_abs >= MIN_PRICE_CHANGE) {
            should_update_ask = true;
        }
    } else if (new_best_ask > 0.0) {
        // First update or price appeared
        should_update_ask = true;
    }
    
    // Check quantity changes (might indicate real market movement even if price unchanged)
    bool quantity_changed_bid = false;
    bool quantity_changed_ask = false;
    if (event.num_bids > 0 && event.bids[0].is_valid() && state.num_bids > 0) {
        double qty_change = std::abs(event.bids[0].quantity - state.bids[0].quantity);
        if (qty_change > state.bids[0].quantity * 0.1) { // 10% quantity change
            quantity_changed_bid = true;
        }
    }
    if (event.num_asks > 0 && event.asks[0].is_valid() && state.num_asks > 0) {
        double qty_change = std::abs(event.asks[0].quantity - state.asks[0].quantity);
        if (qty_change > state.asks[0].quantity * 0.1) { // 10% quantity change
            quantity_changed_ask = true;
        }
    }
    
    // If no meaningful change on either side, skip update to prevent flicker
    // But always update if we have no previous data
    if (!should_update_bid && !should_update_ask && !quantity_changed_bid && !quantity_changed_ask) {
        if (state.best_bid > 0.0 && state.best_ask > 0.0) {
            // No meaningful change - skip update to prevent flicker
            // Still update timestamp to keep data fresh
            state.last_update_time = event.receive_timestamp_ns > 0 ? event.receive_timestamp_ns :
                                std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::system_clock::now().time_since_epoch()).count();
            return;
        }
    }
    
    // CRITICAL: NO MERGING - Completely replace entire orderbook for ALL exchanges
    // This prevents wrong data from being mixed in and ensures clean state
    // Clear everything first to ensure no stale data remains
    
    state.bids.fill(market_data::PriceLevel(0.0, 0.0));
    state.asks.fill(market_data::PriceLevel(0.0, 0.0));
    state.num_bids = 0;
    state.num_asks = 0;
    state.best_bid = 0.0;
    state.best_ask = 0.0;
    state.mid_price = 0.0;
    state.spread = 0.0;
    
    // Copy bids directly from event (top 10 only, already sorted descending from exchange)
    size_t bid_count = 0;
    for (size_t i = 0; i < static_cast<size_t>(event.num_bids) && 
         i < market_data::OrderBookEvent::MAX_LEVELS && bid_count < 10; ++i) {
        const auto& level = event.bids[i];
        if (level.is_valid() && level.price > 0.0 && 
            std::isfinite(level.price) && level.price < 1e10 &&
            level.quantity > 0.0 && std::isfinite(level.quantity)) {
            state.bids[bid_count++] = level;
        }
    }
    state.num_bids = static_cast<uint8_t>(bid_count);
    
    // Copy asks directly from event (top 10 only, already sorted ascending from exchange)
    size_t ask_count = 0;
    for (size_t i = 0; i < static_cast<size_t>(event.num_asks) && 
         i < market_data::OrderBookEvent::MAX_LEVELS && ask_count < 10; ++i) {
        const auto& level = event.asks[i];
        if (level.is_valid() && level.price > 0.0 && 
            std::isfinite(level.price) && level.price < 1e10 &&
            level.quantity > 0.0 && std::isfinite(level.quantity)) {
            state.asks[ask_count++] = level;
        }
    }
    state.num_asks = static_cast<uint8_t>(ask_count);
    
    // Update best prices
    state.best_bid = (state.num_bids > 0) ? state.bids[0].price : 0.0;
    state.best_ask = (state.num_asks > 0) ? state.asks[0].price : 0.0;
    state.mid_price = (state.best_bid > 0.0 && state.best_ask > 0.0) ? 
                     ((state.best_bid + state.best_ask) / 2.0) : 0.0;
    state.spread = (state.best_bid > 0.0 && state.best_ask > 0.0) ? 
                  (state.best_ask - state.best_bid) : 0.0;
    
    // CRITICAL: Update last_update_time LAST with atomic write semantics
    // This ensures that if snapshot reads this time, all other fields are already set
    // Use memory_order_release to ensure all previous writes are visible before timestamp update
    uint64_t new_update_time = event.receive_timestamp_ns > 0 ? event.receive_timestamp_ns :
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count();
    // Update timestamp last - this acts as a "commit" marker
    // If snapshot sees this timestamp, it means all other fields are committed
    state.last_update_time = new_update_time;
    
    // Note: symbol and exchange_name are already set before calling update_orderbook_state
}

void TradingConsole::initialize_exchanges(const std::vector<std::string>& exchange_names) {
    std::lock_guard<std::mutex> lock(exchange_status_mutex_);
    
    // Pre-allocate exchange status tracking (bounds checking)
    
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

void TradingConsole::update_connection_status(const std::string& exchange, uint64_t timestamp_sec) {
    // Use pre-allocated structures (no lock needed for hot path)
    auto it_time = exchange_last_event_time_.find(exchange);
    auto it_conn = exchange_connected_.find(exchange);
    
    // If not initialized, skip (shouldn't happen if initialize_exchanges called)
    if (it_time != exchange_last_event_time_.end() && it_time->second &&
        it_conn != exchange_connected_.end() && it_conn->second) {
        it_time->second->store(timestamp_sec, std::memory_order_relaxed);
        it_conn->second->store(true, std::memory_order_relaxed);
    }
}

// Placeholder implementations for rendering methods (to be implemented in next phases)
void TradingConsole::render_all() {
    // Hide cursor to prevent screen flushes and flickering
    std::cout << "\033[?25l";
    
    // Update terminal size and layout
    calculate_panel_layout();
    
    // Use alternate screen buffer to prevent scrollback history
    static bool alternate_buffer_active = false;
    if (!alternate_buffer_active) {
        std::cout << "\033[?1049h";  // Enable alternate buffer
        alternate_buffer_active = true;
    }
    
    // Always clear screen before rendering to ensure clean display
    // The throttling/debouncing already limits render frequency to prevent flicker
    // Clear screen completely: erase entire screen, move to home, and clear scrollback
    std::cout << "\033[2J"      // Erase entire screen
              << "\033[H"       // Move cursor to home position (0,0)
              << "\033[3J"      // Clear scrollback buffer (if supported)
              << std::flush;    // Ensure it's applied immediately
    
    // Render header
    auto now = std::chrono::system_clock::now();
    auto time_t = std::chrono::system_clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    struct tm timeinfo;
    localtime_r(&time_t, &timeinfo);
    
    // Calculate FPS
    double fps = 0.0;
    if (first_display_) {
        first_display_ = false;
        fps = 0.0;
        smoothed_fps_ = 0.0;
    } else {
        auto now_display = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now_display - last_display_time_).count();
        
        if (elapsed > 0) {
            double instantaneous_fps = 1000.0 / static_cast<double>(elapsed);
            constexpr double MAX_FPS = 200.0;
            if (instantaneous_fps > MAX_FPS) {
                instantaneous_fps = MAX_FPS;
            }
            
            if (smoothed_fps_ == 0.0) {
                smoothed_fps_ = instantaneous_fps;
            } else {
                smoothed_fps_ = FPS_ALPHA * instantaneous_fps + (1.0 - FPS_ALPHA) * smoothed_fps_;
            }
            
            fps = smoothed_fps_;
            current_fps_.store(fps);
        }
        last_display_time_ = now_display;
    }
    
    // Header - always render (screen is cleared each time, so header is always fresh)
    std::string connection_status = connection_healthy_.load() ? "CONNECTED" : "DISCONNECTED";
    std::cout << "\033[1;32m=== PROFESSIONAL TRADING CONSOLE ===\033[0m " << connection_status << std::endl;
    std::cout << "\033[1;36mTime: " << std::put_time(&timeinfo, "%Y-%m-%d %H:%M:%S") 
              << "." << std::setfill('0') << std::setw(3) << ms.count() << std::setfill(' ') 
              << " | FPS: " << std::fixed << std::setprecision(1) << fps << "\033[0m" << std::endl;
    
    // Render orderbook panel only (all exchanges, all pairs)
    // Always use full render - incremental rendering had cursor positioning issues
    // The throttling/debouncing already limits render frequency to human-friendly rates
    render_orderbook_panel();
    
    // Ensure cursor stays hidden (in case any rendering code moved it)
    std::cout << "\033[?25l";
    
    // CRITICAL: Don't flush here - let the OS buffer manage it
    // Flushing can block and cause screen freezes
    // std::cout.flush(); // Removed to prevent blocking
    
    // Clear dirty flags
    orderbook_dirty_ = false;
    trade_tape_dirty_ = false;
    ticker_dirty_ = false;
}

void TradingConsole::render_orderbook_panel() {
    if (!orderbook_panel_.is_valid()) {
        return;
    }
    
    // Add timeout protection - start timing to detect slow rendering
    auto render_start = std::chrono::steady_clock::now();
    constexpr auto MAX_RENDER_TIME_MS = std::chrono::milliseconds(30); // Max 30ms for rendering
    
    // CRITICAL: Take snapshot from BACK buffer with retry to ensure consistency
    // Retry if we detect changes during snapshot (events updating concurrently)
    DisplayBuffer* back = back_buffer_.load(std::memory_order_acquire);
    
    std::map<std::string, OrderbookState> orderbook_snapshot;
    std::vector<std::string> symbols_copy;
    
    // Retry snapshot up to 3 times to ensure consistency
    constexpr int MAX_SNAPSHOT_RETRIES = 3;
    bool snapshot_consistent = false;
    
    for (int retry = 0; retry < MAX_SNAPSHOT_RETRIES && !snapshot_consistent; ++retry) {
        orderbook_snapshot.clear();
        symbols_copy.clear();
        
        // Take snapshot - copy all data atomically
        // Store update times to detect if data changed during snapshot
        std::map<std::string, uint64_t> snapshot_times;
        
        // First pass: copy all data
        for (const auto& [key, state] : back->orderbook_data) {
            // Deep copy the entire OrderbookState
            OrderbookState snapshot_state;
            snapshot_state.bids = state.bids;
            snapshot_state.asks = state.asks;
            snapshot_state.num_bids = state.num_bids;
            snapshot_state.num_asks = state.num_asks;
            snapshot_state.best_bid = state.best_bid;
            snapshot_state.best_ask = state.best_ask;
            snapshot_state.mid_price = state.mid_price;
            snapshot_state.spread = state.spread;
            snapshot_state.last_update_time = state.last_update_time;
            snapshot_state.symbol = state.symbol;
            snapshot_state.exchange_name = state.exchange_name;
            orderbook_snapshot[key] = snapshot_state;
            snapshot_times[key] = state.last_update_time;
        }
        
        // Second pass: verify consistency - check if any data changed
        snapshot_consistent = true;
        for (const auto& [key, snapshot_time] : snapshot_times) {
            auto it = back->orderbook_data.find(key);
            if (it == back->orderbook_data.end()) {
                // Symbol was removed - retry
                snapshot_consistent = false;
                break;
            }
            // If update time changed, data was modified during snapshot - retry
            if (it->second.last_update_time != snapshot_time) {
                snapshot_consistent = false;
                break;
            }
        }
        
        // Snapshot symbols list
        if (snapshot_consistent) {
            symbols_copy = back->display_symbols;
        }
    }
    
    // If still inconsistent after retries, use what we have (better than nothing)
    if (!snapshot_consistent) {
        // Final attempt - just copy everything without verification
        orderbook_snapshot.clear();
        for (const auto& [key, state] : back->orderbook_data) {
            OrderbookState snapshot_state;
            snapshot_state.bids = state.bids;
            snapshot_state.asks = state.asks;
            snapshot_state.num_bids = state.num_bids;
            snapshot_state.num_asks = state.num_asks;
            snapshot_state.best_bid = state.best_bid;
            snapshot_state.best_ask = state.best_ask;
            snapshot_state.mid_price = state.mid_price;
            snapshot_state.spread = state.spread;
            snapshot_state.last_update_time = state.last_update_time;
            snapshot_state.symbol = state.symbol;
            snapshot_state.exchange_name = state.exchange_name;
            orderbook_snapshot[key] = snapshot_state;
        }
        symbols_copy = back->display_symbols;
    }
    // Limit to reasonable number of symbols to prevent rendering slowdown
    constexpr size_t MAX_SYMBOLS = 100;
    if (symbols_copy.size() > MAX_SYMBOLS) {
        symbols_copy.resize(MAX_SYMBOLS);
    }
    
    if (symbols_copy.empty()) {
        set_cursor_position(orderbook_panel_.y + 1, orderbook_panel_.x + 1);
        std::cout << "\033[1;31mWaiting for market data...\033[0m";
        return;
    }
    
    // Check if we're taking too long - abort early if needed
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - render_start);
    if (elapsed >= MAX_RENDER_TIME_MS) {
        // Rendering is taking too long - skip detailed rendering
        set_cursor_position(orderbook_panel_.y + 1, orderbook_panel_.x + 1);
        std::cout << "\033[1;33mRendering...\033[0m";
        return;
    }
    
    // Group symbols by exchange
    std::vector<std::pair<std::string, std::vector<std::string>>> exchange_to_symbols;
    std::map<std::string, size_t> exchange_to_index;
    
    auto normalize_symbol = [](const std::string& s) -> std::string {
        std::string result = s;
        std::transform(result.begin(), result.end(), result.begin(), ::toupper);
        std::replace(result.begin(), result.end(), '-', ' ');
        result.erase(std::remove(result.begin(), result.end(), ' '), result.end());
        return result;
    };
    
    for (const auto& symbol : symbols_copy) {
        size_t colon_pos = symbol.find(':');
        if (colon_pos == std::string::npos) continue;
        
        std::string exchange = symbol.substr(0, colon_pos);
        std::string symbol_part = symbol.substr(colon_pos + 1);
        
        auto config_it = exchange_symbol_order_.find(exchange);
        if (config_it == exchange_symbol_order_.end()) continue;
        
        bool symbol_configured = false;
        std::string normalized_symbol = normalize_symbol(symbol_part);
        for (const auto& config_symbol : config_it->second) {
            if (normalize_symbol(config_symbol) == normalized_symbol) {
                symbol_configured = true;
                break;
            }
        }
        
        if (!symbol_configured) continue;
        
        if (exchange_to_index.find(exchange) == exchange_to_index.end()) {
            exchange_to_index[exchange] = exchange_to_symbols.size();
            exchange_to_symbols.push_back({exchange, {}});
        }
        exchange_to_symbols[exchange_to_index[exchange]].second.push_back(symbol);
    }
    
    // Sort exchanges by configured order (maintain config order)
    if (!exchange_order_.empty()) {
        std::sort(exchange_to_symbols.begin(), exchange_to_symbols.end(),
            [this](const auto& a, const auto& b) {
                auto it_a = std::find(exchange_order_.begin(), exchange_order_.end(), a.first);
                auto it_b = std::find(exchange_order_.begin(), exchange_order_.end(), b.first);
                size_t pos_a = (it_a != exchange_order_.end()) ? 
                    std::distance(exchange_order_.begin(), it_a) : SIZE_MAX;
                size_t pos_b = (it_b != exchange_order_.end()) ? 
                    std::distance(exchange_order_.begin(), it_b) : SIZE_MAX;
                if (pos_a == SIZE_MAX && pos_b == SIZE_MAX) {
                    return a.first < b.first;
                } else if (pos_a == SIZE_MAX) {
                    return false;
                } else if (pos_b == SIZE_MAX) {
                    return true;
                } else {
                    return pos_a < pos_b;
                }
            });
    }
    
    // Sort symbols within each exchange by configured order (maintain config order)
    for (auto& exchange_pair : exchange_to_symbols) {
        const std::string& exchange_name = exchange_pair.first;
        std::vector<std::string>& exchange_symbols = exchange_pair.second;
        
        auto order_it = exchange_symbol_order_.find(exchange_name);
        if (order_it != exchange_symbol_order_.end()) {
            const std::vector<std::string>& config_order = order_it->second;
            
            // Create map of symbol -> position in config for fast lookup
            std::map<std::string, size_t> symbol_to_position;
            for (size_t i = 0; i < config_order.size(); ++i) {
                symbol_to_position[normalize_symbol(config_order[i])] = i;
            }
            
            // Sort exchange_symbols by config order
            std::sort(exchange_symbols.begin(), exchange_symbols.end(),
                [&symbol_to_position, &normalize_symbol](const std::string& a, const std::string& b) {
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
    
    // Original layout: Each exchange per row, symbols as columns
    // Calculate symbol column width
    const int SYMBOL_COLUMN_WIDTH = 28; // Width per symbol column (price + qty)
    const int MAX_SYMBOLS_PER_ROW = std::max(1, (orderbook_panel_.width - 15) / SYMBOL_COLUMN_WIDTH); // Reserve space for exchange name
    
    // CRITICAL: Always render ALL configured exchanges, even if they have no data
    // This ensures disconnected exchanges are still visible and don't block rendering
    // Add missing exchanges from config (with empty symbol lists)
    std::map<std::string, std::vector<std::string>> exchange_symbols_map;
    for (const auto& pair : exchange_to_symbols) {
        exchange_symbols_map[pair.first] = pair.second;
    }
    
    // Ensure all configured exchanges are represented (even if empty)
    for (const auto& exchange : exchange_order_) {
        if (exchange_symbols_map.find(exchange) == exchange_symbols_map.end()) {
            exchange_symbols_map[exchange] = {}; // Empty symbol list for disconnected exchanges
        }
    }
    
    // Rebuild exchange_to_symbols vector with all exchanges (maintaining config order)
    exchange_to_symbols.clear();
    for (const auto& exchange : exchange_order_) {
        if (exchange_symbols_map.find(exchange) != exchange_symbols_map.end()) {
            exchange_to_symbols.push_back({exchange, exchange_symbols_map[exchange]});
        }
    }
    
    // Render each exchange (CRITICAL: always continue even if exchange has no data)
    int current_row = orderbook_panel_.y + 1;
    
    for (size_t ex_idx = 0; ex_idx < exchange_to_symbols.size() && 
         current_row < orderbook_panel_.y + orderbook_panel_.height - 12; ++ex_idx) {
        
        const auto& exchange_pair = exchange_to_symbols[ex_idx];
        const std::string& exchange_name = exchange_pair.first;
        const std::vector<std::string>& exchange_symbols = exchange_pair.second;
        
        // Exchange header row with statistics
        bool exchange_connected = is_exchange_connected(exchange_name);
        std::string conn_status = exchange_connected ? "\033[1;32m✓\033[0m" : "\033[1;31m✗\033[0m";
        std::string exchange_display = exchange_name;
        if (!exchange_display.empty()) {
            exchange_display[0] = std::toupper(exchange_display[0]);
        }
        
        // Get statistics (LOCK-FREE reads using atomics)
        uint64_t events_count = 0;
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
            events_count = it_events->second->load(std::memory_order_acquire);
            
            if (it_min_lat != exchange_min_latency_ns_.end() && it_min_lat->second) {
                min_exchange_lat = it_min_lat->second->load(std::memory_order_acquire);
            }
            
            if (it_median_lat != exchange_median_latency_.end() && it_median_lat->second) {
                median_exchange_lat = it_median_lat->second->get_median();
                // If median is 0 and we have events, it might not be initialized yet
                // Use min as fallback for display
                if (median_exchange_lat == 0 && min_exchange_lat != UINT64_MAX) {
                    median_exchange_lat = min_exchange_lat;
                }
            }
            
            if (it_min_event != exchange_min_event_ns_.end() && it_min_event->second) {
                min_event_lat = it_min_event->second->load(std::memory_order_acquire);
            }
            
            if (it_median_event != exchange_median_event_latency_.end() && it_median_event->second) {
                median_event_lat = it_median_event->second->get_median();
                // If median is 0 and we have events, it might not be initialized yet
                // Use min as fallback for display
                if (median_event_lat == 0 && min_event_lat != UINT64_MAX) {
                    median_event_lat = min_event_lat;
                }
            }
        }
        
        // Exchange header on its own line, starting at column 0
        int header_row = current_row++;
        set_cursor_position(header_row, 0);
        std::ostringstream header_oss;
        header_oss << exchange_display << " " << conn_status
                   << " | Events: " << events_count
                   << " | Ex Lat: " << format_latency(min_exchange_lat) << "/" << format_latency(median_exchange_lat)
                   << " | Ev Lat: " << format_latency(min_event_lat) << "/" << format_latency(median_event_lat);
        std::string header_str = header_oss.str();
        
        std::cout << "\033[1;33m" << header_str << "\033[0m";
        clear_line();
        
        // Store header position and state for incremental updates
        last_rendered_state_.exchange_headers[exchange_name + "_header"] = header_str;
        last_rendered_state_.exchange_header_rows[exchange_name] = header_row;
        
        // CRITICAL: Continue rendering even if exchange has no symbols/data
        // This prevents disconnected exchanges from blocking display
        if (exchange_symbols.empty()) {
            // Exchange disconnected - show message but continue to next exchange
            set_cursor_position(current_row++, 0);
            std::cout << "\033[1;31m[No data - exchange may be disconnected]\033[0m" << std::endl;
            current_row++; // Spacing
            continue; // Continue to next exchange - don't block!
        }
        
        // Render symbols in columns (limit to fit screen width)
        int symbols_to_show = std::min(static_cast<int>(exchange_symbols.size()), MAX_SYMBOLS_PER_ROW);
        
        // Calculate column width: price (12) + qty (12) + spacing (2) = 26 (reduced spacing)
        const int PRICE_WIDTH = 12;
        const int QTY_WIDTH = 12;
        const int SPACING_WIDTH = 2; // Reduced from 4 to make more compact
        const int COLUMN_TOTAL_WIDTH = PRICE_WIDTH + QTY_WIDTH + SPACING_WIDTH; // 26 total
        
        // Symbol header row - centered in columns, starting at column 0 (no left padding)
        int symbol_header_row = current_row++;
        // Position symbols at column 0 - remove all left padding
        int symbol_start_x = 0;
        set_cursor_position(symbol_header_row, symbol_start_x);
        for (int sym_idx = 0; sym_idx < symbols_to_show; ++sym_idx) {
            const std::string& symbol_key = exchange_symbols[sym_idx];
            size_t colon_pos = symbol_key.find(':');
            std::string symbol_part = (colon_pos != std::string::npos) ? 
                symbol_key.substr(colon_pos + 1) : symbol_key;
            
            // Keys are already normalized (BTCUSDT format), so symbol_part is already in correct format
            // No need to normalize for display since keys are stored in normalized format
            
            // Truncate if too long
            if (symbol_part.length() > COLUMN_TOTAL_WIDTH) {
                symbol_part = symbol_part.substr(0, COLUMN_TOTAL_WIDTH);
            }
            
            // Center symbol header in column width
            int symbol_len = static_cast<int>(symbol_part.length());
            int left_pad = (COLUMN_TOTAL_WIDTH - symbol_len) / 2;
            int right_pad = COLUMN_TOTAL_WIDTH - symbol_len - left_pad;
            std::cout << "\033[1;37;44m" << std::string(left_pad, ' ') << symbol_part 
                      << std::string(right_pad, ' ') << "\033[0m";
        }
        std::cout << std::endl;
        
        // Render top 5 ASKS (reversed: best ask at top)
        // CRITICAL: Always render all 5 rows to maintain consistent layout
        // This prevents positions from swapping when data is missing
        // Store positions for incremental updates
        for (int level = 4; level >= 0; --level) {
            int ask_row = current_row++;
            set_cursor_position(ask_row, symbol_start_x); // Align with symbol headers
            
            for (int sym_idx = 0; sym_idx < symbols_to_show; ++sym_idx) {
                const std::string& symbol_key = exchange_symbols[sym_idx];
                int col = symbol_start_x + (sym_idx * COLUMN_TOTAL_WIDTH);
                
                // Store position for incremental updates
                auto& ask_pos = last_rendered_state_.ask_positions[symbol_key];
                ask_pos[level] = {ask_row, col};
                
                // Use snapshot instead of direct access to prevent inconsistent reads
                // Keys are now always normalized, so direct lookup should work
                auto it = orderbook_snapshot.find(symbol_key);
                
                if (it != orderbook_snapshot.end()) {
                    const OrderbookState& state = it->second;
                    
                    // Filter: Only render symbols with at least 5 bid and 5 ask levels
                    // Count valid levels in state
                    int valid_bid_count = 0;
                    int valid_ask_count = 0;
                    for (int i = 0; i < state.num_bids && i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
                        if (state.bids[i].is_valid() && state.bids[i].price > 0.0 && 
                            std::isfinite(state.bids[i].price) && state.bids[i].quantity > 0.0) {
                            valid_bid_count++;
                        }
                    }
                    for (int i = 0; i < state.num_asks && i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
                        if (state.asks[i].is_valid() && state.asks[i].price > 0.0 && 
                            std::isfinite(state.asks[i].price) && state.asks[i].quantity > 0.0) {
                            valid_ask_count++;
                        }
                    }
                    
                    // Skip rendering if we don't have at least 5 levels on both sides
                    constexpr int MIN_LEVELS = 5;
                    if (valid_bid_count < MIN_LEVELS || valid_ask_count < MIN_LEVELS) {
                        // Show empty space for incomplete symbols
                        std::cout << std::setw(COLUMN_TOTAL_WIDTH) << "";
                        auto& last_asks = last_rendered_state_.asks[symbol_key];
                        last_asks[level] = {0.0, 0.0, false};
                        continue;
                    }
                    
                    // CRITICAL: Validate symbol matches before rendering to prevent wrong data
                    size_t colon_pos = symbol_key.find(':');
                    std::string expected_symbol = (colon_pos != std::string::npos) ? 
                        symbol_key.substr(colon_pos + 1) : symbol_key;
                    std::string expected_exchange = (colon_pos != std::string::npos) ? 
                        symbol_key.substr(0, colon_pos) : "";
                    
                    auto normalize_symbol = [](const std::string& s) -> std::string {
                        std::string result = s;
                        std::transform(result.begin(), result.end(), result.begin(), ::toupper);
                        std::replace(result.begin(), result.end(), '-', ' ');
                        result.erase(std::remove(result.begin(), result.end(), ' '), result.end());
                        return result;
                    };
                    
                    std::string normalized_expected = normalize_symbol(expected_symbol);
                    std::string normalized_state = normalize_symbol(state.symbol);
                    bool symbol_mismatch = (normalized_expected != normalized_state) || 
                                          (state.exchange_name != expected_exchange);
                    
                    // CRITICAL: Price-based validation to catch wrong data even if symbol matches
                    // BTC should be ~100k, ETH ~3k, SOL ~150. If prices don't match symbol, it's wrong data
                    bool price_mismatch = false;
                    if (level == 0 && state.num_asks > 0 && state.asks[0].is_valid()) {
                        double price = state.asks[0].price;
                        std::string norm_sym = normalized_expected;
                        
                        // Check if price matches expected symbol range
                        if (norm_sym.find("BTC") != std::string::npos) {
                            // BTC should be 50k-200k
                            if (price < 50000.0 || price > 200000.0) {
                                price_mismatch = true;
                            }
                        } else if (norm_sym.find("ETH") != std::string::npos) {
                            // ETH should be 1k-10k
                            if (price < 1000.0 || price > 10000.0) {
                                price_mismatch = true;
                            }
                        } else if (norm_sym.find("SOL") != std::string::npos) {
                            // SOL should be 50-500
                            if (price < 50.0 || price > 500.0) {
                                price_mismatch = true;
                            }
                        }
                    }
                    
                    if ((symbol_mismatch || price_mismatch) && level == 0) {
                        // Skip rendering wrong data
                        std::cout << std::setw(COLUMN_TOTAL_WIDTH) << "";
                        auto& last_asks = last_rendered_state_.asks[symbol_key];
                        last_asks[level] = {0.0, 0.0, false};
                        continue;
                    }
                    
                    if (static_cast<int>(state.num_asks) > level && state.asks[level].is_valid()) {
                        std::cout << "\033[1;31m" << std::setw(PRICE_WIDTH) << format_number(state.asks[level].price, 10, 2)
                                  << std::setw(QTY_WIDTH) << format_number(state.asks[level].quantity, 8, 4) << "\033[0m"
                                  << std::setw(SPACING_WIDTH) << "";
                        
                        // Store rendered state
                        auto& last_asks = last_rendered_state_.asks[symbol_key];
                        last_asks[level] = {state.asks[level].price, state.asks[level].quantity, true};
                    } else {
                        // Always render empty space to maintain column alignment
                        std::cout << std::setw(COLUMN_TOTAL_WIDTH) << "";
                        auto& last_asks = last_rendered_state_.asks[symbol_key];
                        last_asks[level] = {0.0, 0.0, false};
                    }
                } else {
                    // Always render empty space to maintain column alignment
                    std::cout << std::setw(COLUMN_TOTAL_WIDTH) << "";
                    auto& last_asks = last_rendered_state_.asks[symbol_key];
                    last_asks[level] = {0.0, 0.0, false};
                }
            }
            std::cout << std::endl; // Always output newline to maintain row structure
        }
        
        // Render top 5 BIDS (best bid first)
        // CRITICAL: Always render all 5 rows to maintain consistent layout
        // This prevents positions from swapping when data is missing
        // Store positions for incremental updates
        for (int level = 0; level < 5; ++level) {
            int bid_row = current_row++;
            set_cursor_position(bid_row, symbol_start_x); // Align with symbol headers
            
            for (int sym_idx = 0; sym_idx < symbols_to_show; ++sym_idx) {
                const std::string& symbol_key = exchange_symbols[sym_idx];
                int col = symbol_start_x + (sym_idx * COLUMN_TOTAL_WIDTH);
                
                // Store position for incremental updates
                auto& bid_pos = last_rendered_state_.bid_positions[symbol_key];
                bid_pos[level] = {bid_row, col};
                
                // Use snapshot instead of direct access to prevent inconsistent reads
                // Keys are now always normalized, so direct lookup should work
                auto it = orderbook_snapshot.find(symbol_key);
                
                if (it != orderbook_snapshot.end()) {
                    const OrderbookState& state = it->second;
                    
                    // Filter: Only render symbols with at least 5 bid and 5 ask levels
                    // Count valid levels in state
                    int valid_bid_count = 0;
                    int valid_ask_count = 0;
                    for (int i = 0; i < state.num_bids && i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
                        if (state.bids[i].is_valid() && state.bids[i].price > 0.0 && 
                            std::isfinite(state.bids[i].price) && state.bids[i].quantity > 0.0) {
                            valid_bid_count++;
                        }
                    }
                    for (int i = 0; i < state.num_asks && i < market_data::OrderBookEvent::MAX_LEVELS; ++i) {
                        if (state.asks[i].is_valid() && state.asks[i].price > 0.0 && 
                            std::isfinite(state.asks[i].price) && state.asks[i].quantity > 0.0) {
                            valid_ask_count++;
                        }
                    }
                    
                    // Skip rendering if we don't have at least 5 levels on both sides
                    constexpr int MIN_LEVELS = 5;
                    if (valid_bid_count < MIN_LEVELS || valid_ask_count < MIN_LEVELS) {
                        // Show empty space for incomplete symbols
                        std::cout << std::setw(COLUMN_TOTAL_WIDTH) << "";
                        auto& last_bids = last_rendered_state_.bids[symbol_key];
                        last_bids[level] = {0.0, 0.0, false};
                        continue;
                    }
                    
                    // CRITICAL: Validate symbol matches before rendering to prevent wrong data
                    size_t colon_pos = symbol_key.find(':');
                    std::string expected_symbol = (colon_pos != std::string::npos) ? 
                        symbol_key.substr(colon_pos + 1) : symbol_key;
                    std::string expected_exchange = (colon_pos != std::string::npos) ? 
                        symbol_key.substr(0, colon_pos) : "";
                    
                    auto normalize_symbol = [](const std::string& s) -> std::string {
                        std::string result = s;
                        std::transform(result.begin(), result.end(), result.begin(), ::toupper);
                        std::replace(result.begin(), result.end(), '-', ' ');
                        result.erase(std::remove(result.begin(), result.end(), ' '), result.end());
                        return result;
                    };
                    
                    std::string normalized_expected = normalize_symbol(expected_symbol);
                    std::string normalized_state = normalize_symbol(state.symbol);
                    bool symbol_mismatch = (normalized_expected != normalized_state) || 
                                          (state.exchange_name != expected_exchange);
                    
                    // CRITICAL: Price-based validation to catch wrong data even if symbol matches
                    // BTC should be ~100k, ETH ~3k, SOL ~150. If prices don't match symbol, it's wrong data
                    bool price_mismatch = false;
                    if (level == 0 && state.num_bids > 0 && state.bids[0].is_valid()) {
                        double price = state.bids[0].price;
                        std::string norm_sym = normalized_expected;
                        
                        // Check if price matches expected symbol range
                        if (norm_sym.find("BTC") != std::string::npos) {
                            // BTC should be 50k-200k
                            if (price < 50000.0 || price > 200000.0) {
                                price_mismatch = true;
                            }
                        } else if (norm_sym.find("ETH") != std::string::npos) {
                            // ETH should be 1k-10k
                            if (price < 1000.0 || price > 10000.0) {
                                price_mismatch = true;
                            }
                        } else if (norm_sym.find("SOL") != std::string::npos) {
                            // SOL should be 50-500
                            if (price < 50.0 || price > 500.0) {
                                price_mismatch = true;
                            }
                        }
                    }
                    
                    if ((symbol_mismatch || price_mismatch) && level == 0) {
                        // Skip rendering wrong data
                        std::cout << std::setw(COLUMN_TOTAL_WIDTH) << "";
                        auto& last_bids = last_rendered_state_.bids[symbol_key];
                        last_bids[level] = {0.0, 0.0, false};
                        continue;
                    }
                    
                    if (static_cast<int>(state.num_bids) > level && state.bids[level].is_valid()) {
                        std::cout << "\033[1;32m" << std::setw(PRICE_WIDTH) << format_number(state.bids[level].price, 10, 2)
                                  << std::setw(QTY_WIDTH) << format_number(state.bids[level].quantity, 8, 4) << "\033[0m"
                                  << std::setw(SPACING_WIDTH) << "";
                        
                        // Store rendered state
                        auto& last_bids = last_rendered_state_.bids[symbol_key];
                        last_bids[level] = {state.bids[level].price, state.bids[level].quantity, true};
                    } else {
                        // Always render empty space to maintain column alignment
                        std::cout << std::setw(COLUMN_TOTAL_WIDTH) << "";
                        auto& last_bids = last_rendered_state_.bids[symbol_key];
                        last_bids[level] = {0.0, 0.0, false};
                    }
                } else {
                    // Always render empty space to maintain column alignment
                    std::cout << std::setw(COLUMN_TOTAL_WIDTH) << "";
                    auto& last_bids = last_rendered_state_.bids[symbol_key];
                    last_bids[level] = {0.0, 0.0, false};
                }
            }
            std::cout << std::endl; // Always output newline to maintain row structure
        }
        
        // CRITICAL: Always continue to next exchange even if current exchange has no data
        // This prevents one disconnected exchange from blocking display of others
        // Add empty line space under each exchange row for better readability
        current_row++; // Empty line after each exchange
        std::cout << std::endl; // Output newline for the empty line
    }
    
        // CRITICAL: If no data for any exchange, show message but don't freeze
    if (exchange_to_symbols.empty() || symbols_copy.empty()) {
        set_cursor_position(orderbook_panel_.y + 5, 0);
        std::cout << "\033[1;31mWaiting for market data from exchanges...\033[0m";
        // Don't flush - let OS buffer manage it to prevent blocking
        // std::cout.flush();
    }
}

void TradingConsole::render_trade_tape_panel() {
    if (!trade_tape_panel_.is_valid()) {
        return;
    }
    
    // Header
    set_cursor_position(trade_tape_panel_.y + 1, trade_tape_panel_.x + 1);
    std::cout << "\033[1;33mTRADE TAPE\033[0m";
    clear_line();
    
    // Get trade history snapshot
    std::vector<TradeEntry> trades_snapshot;
    {
        std::lock_guard<std::mutex> lock(trade_history_mutex_);
        trades_snapshot.assign(trade_history_.begin(), trade_history_.end());
    }
    
    if (trades_snapshot.empty()) {
        set_cursor_position(trade_tape_panel_.y + 2, trade_tape_panel_.x + 1);
        std::cout << "\033[90mNo trades yet...\033[0m";
        return;
    }
    
    // Render recent trades (most recent last, scroll up)
    int max_trades = trade_tape_panel_.height - 2; // Reserve 1 for header
    int start_idx = trades_snapshot.size() > static_cast<size_t>(max_trades) ? 
                    trades_snapshot.size() - max_trades : 0;
    
    int current_row = trade_tape_panel_.y + 2;
    for (size_t i = start_idx; i < trades_snapshot.size() && 
         current_row < trade_tape_panel_.y + trade_tape_panel_.height; ++i) {
        
        const TradeEntry& trade = trades_snapshot[i];
        
        // Format timestamp
        uint64_t timestamp_sec = trade.timestamp_ns / 1000000000ULL;
        auto time_t_val = static_cast<time_t>(timestamp_sec);
        struct tm timeinfo;
        localtime_r(&time_t_val, &timeinfo);
        
        // Format time HH:MM:SS
        char time_str[16];
        std::strftime(time_str, sizeof(time_str), "%H:%M:%S", &timeinfo);
        
        set_cursor_position(current_row++, trade_tape_panel_.x + 1);
        
        // Color: green for buys, red for sells
        std::string color = trade.is_buy ? "\033[32m" : "\033[31m";
        std::string side = trade.is_buy ? "BUY" : "SELL";
        
        // Format: [Time] Symbol Price@Qty Side Exchange
        std::cout << "\033[90m[" << time_str << "]\033[0m " 
                  << trade.symbol << " "
                  << color << format_number(trade.price, 12, 2) << "\033[0m"
                  << "@" << format_number(trade.quantity, 8, 5)
                  << " " << color << side << "\033[0m"
                  << " " << trade.exchange;
        clear_line();
    }
}

void TradingConsole::render_ticker_panel() {
    if (!ticker_panel_.is_valid()) {
        return;
    }
    
    // Header
    set_cursor_position(ticker_panel_.y + 1, ticker_panel_.x + 1);
    std::cout << "\033[1;33mTICKER STATS (24h)\033[0m";
    clear_line();
    
    // Get ticker data snapshot
    std::map<std::string, TickerState> ticker_snapshot;
    {
        std::lock_guard<std::mutex> lock(ticker_data_mutex_);
        ticker_snapshot = ticker_data_;
    }
    
    if (ticker_snapshot.empty()) {
        set_cursor_position(ticker_panel_.y + 2, ticker_panel_.x + 1);
        std::cout << "\033[90mNo ticker data yet...\033[0m";
        return;
    }
    
    // Group by symbol (for comparison across exchanges)
    std::map<std::string, std::vector<std::pair<std::string, TickerState*>>> symbol_to_tickers;
    for (auto& [key, state] : ticker_snapshot) {
        size_t colon_pos = key.find(':');
        if (colon_pos == std::string::npos) continue;
        
        std::string symbol = key.substr(colon_pos + 1);
        std::string exchange = key.substr(0, colon_pos);
        
        symbol_to_tickers[symbol].push_back({exchange, &state});
    }
    
    // Render ticker stats
    int current_row = ticker_panel_.y + 2;
    int max_symbols = (ticker_panel_.height - 1) / 2; // Each symbol takes 2 rows
    int symbols_rendered = 0;
    
    for (const auto& [symbol, tickers] : symbol_to_tickers) {
        if (symbols_rendered >= max_symbols || current_row >= ticker_panel_.y + ticker_panel_.height - 1) {
            break;
        }
        
        // Render all exchanges for this symbol (side by side)
        set_cursor_position(current_row++, ticker_panel_.x + 1);
        
        std::cout << "\033[1;37m" << symbol << ":\033[0m ";
        
        for (size_t i = 0; i < tickers.size() && i < 3; ++i) { // Max 3 exchanges per symbol
            const auto& [exchange, state] = tickers[i];
            
            // Calculate price change percentage
            double change_pct = state->price_change_percent;
            std::string change_color = (change_pct > 0.0) ? "\033[32m" : 
                                      (change_pct < 0.0) ? "\033[31m" : "\033[33m";
            std::string change_indicator = get_change_indicator(change_pct);
            
            // Format: Exchange Last(Change%) [O H L]
            std::cout << exchange << " " 
                      << change_color << format_number(state->last_price, 10, 2) << color_reset()
                      << "(" << change_color << change_indicator 
                      << std::abs(change_pct) << "%\033[0m) "
                      << "[O:" << format_number(state->open_price, 8, 2)
                      << " H:" << format_number(state->high_price, 8, 2)
                      << " L:" << format_number(state->low_price, 8, 2) << "] ";
        }
        clear_line();
        
        // Volume row
        set_cursor_position(current_row++, ticker_panel_.x + 1);
        std::cout << "  Vol: ";
        for (size_t i = 0; i < tickers.size() && i < 3; ++i) {
            const auto& [exchange, state] = tickers[i];
            std::cout << exchange << ":" << format_number(state->volume, 12, 2) << " ";
        }
        clear_line();
        
        symbols_rendered++;
    }
}

void TradingConsole::render_market_depth(const OrderbookState& state, int start_row, int max_rows) {
    if (!show_depth_chart_ || max_rows < 1) {
        return;
    }
    
    // Calculate cumulative volume for bids and asks
    double max_bid_volume = 0.0;
    double max_ask_volume = 0.0;
    double cumulative_bid_volume = 0.0;
    double cumulative_ask_volume = 0.0;
    
    for (int i = 0; i < state.num_bids; ++i) {
        cumulative_bid_volume += state.bids[i].quantity;
        max_bid_volume = std::max(max_bid_volume, cumulative_bid_volume);
    }
    
    for (int i = 0; i < state.num_asks; ++i) {
        cumulative_ask_volume += state.asks[i].quantity;
        max_ask_volume = std::max(max_ask_volume, cumulative_ask_volume);
    }
    
    double max_volume = std::max(max_bid_volume, max_ask_volume);
    if (max_volume <= 0.0) {
        return;
    }
    
    // Bar width (leave some margin)
    int bar_width = orderbook_panel_.width - 30; // Reserve space for labels
    if (bar_width < 10) bar_width = 10;
    
    // Render depth bars
    int row = start_row;
    
    // Ask depth (top row)
    if (row < start_row + max_rows && state.num_asks > 0) {
        cumulative_ask_volume = 0.0;
        for (int i = 0; i < std::min(state.num_asks, static_cast<uint8_t>(5)); ++i) {
            cumulative_ask_volume += state.asks[i].quantity;
        }
        
        set_cursor_position(row++, orderbook_panel_.x + 1);
        int filled = static_cast<int>((cumulative_ask_volume / max_volume) * bar_width);
        filled = std::min(filled, bar_width);
        std::cout << "Ask: \033[1;31m";
        for (int i = 0; i < filled; ++i) std::cout << "█";
        for (int i = filled; i < bar_width; ++i) std::cout << "░";
        std::cout << color_reset();
        clear_line();
    }
    
    // Bid depth (bottom row)
    if (row < start_row + max_rows && state.num_bids > 0) {
        cumulative_bid_volume = 0.0;
        for (int i = 0; i < std::min(state.num_bids, static_cast<uint8_t>(5)); ++i) {
            cumulative_bid_volume += state.bids[i].quantity;
        }
        
        set_cursor_position(row++, orderbook_panel_.x + 1);
        int filled = static_cast<int>((cumulative_bid_volume / max_volume) * bar_width);
        filled = std::min(filled, bar_width);
        std::cout << "Bid: \033[1;32m";
        for (int i = 0; i < filled; ++i) std::cout << "█";
        for (int i = filled; i < bar_width; ++i) std::cout << "░";
        std::cout << color_reset();
        clear_line();
    }
}

std::string TradingConsole::format_price(double price, int precision) const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(precision) << price;
    return oss.str();
}

std::string TradingConsole::format_number(double value, int width, int precision) const {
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
}

std::string TradingConsole::format_latency(uint64_t ns) const {
    if (ns == UINT64_MAX) return "N/A";
    if (ns == 0) return "0ns";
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
}

std::string TradingConsole::get_price_color(double current, double previous) const {
    if (previous <= 0.0) {
        return "\033[0m"; // Default color
    }
    if (current > previous) {
        return "\033[32m"; // Green for increase
    } else if (current < previous) {
        return "\033[31m"; // Red for decrease
    } else {
        return "\033[33m"; // Yellow for unchanged
    }
}

std::string TradingConsole::get_change_indicator(double change) const {
    if (change > 0.0) {
        return "▲";
    } else if (change < 0.0) {
        return "▼";
    } else {
        return "→";
    }
}

void TradingConsole::swap_buffers() {
    // CRITICAL: Only one swap can happen at a time (protected by swap_pending_)
    // This prevents race conditions where multiple threads try to swap simultaneously
    bool expected = false;
    if (swap_pending_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        // Get current back buffer (where events are writing) - use atomic load
        DisplayBuffer* current_back = back_buffer_.load(std::memory_order_acquire);
        
        // Atomically swap: front becomes back, back becomes old front
        DisplayBuffer* old_front = front_buffer_.exchange(current_back, std::memory_order_acq_rel);
        
        // Update back_buffer_ pointer to point to old front - use atomic store
        // This must happen after the exchange to maintain consistency
        // Use release semantics to ensure all writes to current_back are visible before swap
        back_buffer_.store(old_front, std::memory_order_release);
        
        // Preserve any symbols that were in the old front but not in new back
        // This prevents losing symbols that were just added
        for (const auto& [symbol_key, orderbook_state] : current_back->orderbook_data) {
            if (old_front->orderbook_data.find(symbol_key) == old_front->orderbook_data.end()) {
                old_front->orderbook_data[symbol_key] = orderbook_state;
                if (std::find(old_front->display_symbols.begin(), 
                             old_front->display_symbols.end(), 
                             symbol_key) == old_front->display_symbols.end()) {
                    old_front->display_symbols.push_back(symbol_key);
                }
            }
        }
        
        // Clear swap pending flag
        swap_pending_.store(false, std::memory_order_release);
    }
}

bool TradingConsole::is_connection_healthy() const {
    uint64_t current_time = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    
    if (connection_healthy_.load()) {
        return true;
    }
    
    std::lock_guard<std::mutex> lock(exchange_status_mutex_);
    for (const auto& [exchange, last_time_ptr] : exchange_last_event_time_) {
        if (last_time_ptr) {
            uint64_t last_event = last_time_ptr->load(std::memory_order_acquire);
            if (last_event > 0 && (current_time - last_event) < 30) {
                return true;
            }
        }
    }
    
    uint64_t last_event = last_event_time_.load();
    if (last_event == 0) {
        return false;
    }
    return (current_time - last_event) < 30;
}

bool TradingConsole::is_exchange_connected(const std::string& exchange_name) const {
    std::lock_guard<std::mutex> lock(exchange_status_mutex_);
    auto it_time = exchange_last_event_time_.find(exchange_name);
    auto it_conn = exchange_connected_.find(exchange_name);
    
    if (it_time != exchange_last_event_time_.end() && it_time->second &&
        it_conn != exchange_connected_.end() && it_conn->second) {
        uint64_t current_time = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        uint64_t last_event = it_time->second->load(std::memory_order_acquire);
        bool connected = it_conn->second->load(std::memory_order_acquire);
        
        // Consider connected if:
        // 1. Flag is true AND event received within 30 seconds (Binance/Hashkey require frequent updates)
        // 2. OR if last_event is 0 (just started, no events yet but connection flag is true)
        // CRITICAL: Reduced timeout from 60s to 30s to detect disconnects faster
        // Binance and Hashkey send updates frequently, so 30s is reasonable
        bool recent_event = (last_event == 0) || (current_time - last_event) < 30;
        
        // If not connected, mark as disconnected immediately
        if (!connected || !recent_event) {
            return false;
        }
        
        return true;
    }
    
    return false;  // Exchange not found or never connected
}

void TradingConsole::mark_connection_unhealthy() {
    connection_healthy_.store(false);
}

void TradingConsole::cleanup_old_data() {
    DisplayBuffer* back = back_buffer_.load(std::memory_order_acquire);
    
    auto now = std::chrono::high_resolution_clock::now();
    uint64_t current_time_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count();
    
    // CRITICAL: Clean up data from disconnected exchanges immediately
    // Check each exchange's connection status
    std::set<std::string> disconnected_exchanges;
    {
        std::lock_guard<std::mutex> lock(exchange_status_mutex_);
        for (const auto& [exchange, last_time_ptr] : exchange_last_event_time_) {
            if (last_time_ptr) {
                uint64_t current_time_sec = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                uint64_t last_event = last_time_ptr->load(std::memory_order_acquire);
                
                // If no event in last 30 seconds, exchange is disconnected
                if (last_event > 0 && (current_time_sec - last_event) >= 30) {
                    auto it_conn = exchange_connected_.find(exchange);
                    if (it_conn != exchange_connected_.end() && it_conn->second) {
                        bool connected = it_conn->second->load(std::memory_order_acquire);
                        if (!connected || (current_time_sec - last_event) >= 30) {
                            disconnected_exchanges.insert(exchange);
                        }
                    }
                }
            }
        }
    }
    
    // Remove data from disconnected exchanges immediately
    if (!disconnected_exchanges.empty()) {
        auto it = back->orderbook_data.begin();
        while (it != back->orderbook_data.end()) {
            size_t colon_pos = it->first.find(':');
            if (colon_pos != std::string::npos) {
                std::string exchange = it->first.substr(0, colon_pos);
                if (disconnected_exchanges.find(exchange) != disconnected_exchanges.end()) {
                    // Remove from display_symbols
                    back->display_symbols.erase(
                        std::remove(back->display_symbols.begin(), 
                                   back->display_symbols.end(), 
                                   it->first),
                        back->display_symbols.end()
                    );
                    // Remove from orderbook_data
                    it = back->orderbook_data.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }
    
    constexpr uint64_t CLEANUP_THRESHOLD_NS = 30000000000ULL; // 30 seconds (more aggressive cleanup)
    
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
    
    auto it = back->orderbook_data.begin();
    while (it != back->orderbook_data.end()) {
        bool is_subscribed = is_subscribed_symbol(it->first);
        
        if (!is_subscribed && current_time_ns > it->second.last_update_time && 
            (current_time_ns - it->second.last_update_time) > CLEANUP_THRESHOLD_NS) {
            back->display_symbols.erase(
                std::remove(back->display_symbols.begin(), back->display_symbols.end(), it->first),
                back->display_symbols.end()
            );
            it = back->orderbook_data.erase(it);
        } else {
            ++it;
        }
    }
    
    back->display_symbols.shrink_to_fit();
    
    // CRITICAL: Clean up ticker_data_ map to prevent unbounded growth
    // This map can grow indefinitely if new symbols are discovered
    {
        std::lock_guard<std::mutex> lock(ticker_data_mutex_);
        
        // Remove ticker data for disconnected exchanges
        if (!disconnected_exchanges.empty()) {
            auto tick_it = ticker_data_.begin();
            while (tick_it != ticker_data_.end()) {
                size_t colon_pos = tick_it->first.find(':');
                if (colon_pos != std::string::npos) {
                    std::string exchange = tick_it->first.substr(0, colon_pos);
                    if (disconnected_exchanges.find(exchange) != disconnected_exchanges.end()) {
                        tick_it = ticker_data_.erase(tick_it);
                        continue;
                    }
                }
                ++tick_it;
            }
        }
        
        // Remove stale ticker data (older than cleanup threshold)
        auto tick_it = ticker_data_.begin();
        while (tick_it != ticker_data_.end()) {
            bool is_subscribed = is_subscribed_symbol(tick_it->first);
            
            if (!is_subscribed && current_time_ns > tick_it->second.last_update_time && 
                (current_time_ns - tick_it->second.last_update_time) > CLEANUP_THRESHOLD_NS) {
                tick_it = ticker_data_.erase(tick_it);
            } else {
                ++tick_it;
            }
        }
        
        // Hard limit on ticker_data_ size to prevent unbounded growth
        constexpr size_t MAX_TICKER_ENTRIES = 100;
        if (ticker_data_.size() > MAX_TICKER_ENTRIES) {
            // Find oldest non-subscribed entries and remove them
            std::vector<std::pair<std::string, uint64_t>> ticker_times;
            for (const auto& [key, state] : ticker_data_) {
                if (!is_subscribed_symbol(key)) {
                    ticker_times.push_back({key, state.last_update_time});
                }
            }
            
            if (!ticker_times.empty()) {
                std::sort(ticker_times.begin(), ticker_times.end(),
                    [](const auto& a, const auto& b) { return a.second < b.second; });
                
                size_t to_remove = ticker_data_.size() - MAX_TICKER_ENTRIES;
                for (size_t i = 0; i < to_remove && i < ticker_times.size(); ++i) {
                    ticker_data_.erase(ticker_times[i].first);
                }
            }
        }
    }
    
    // CRITICAL: Add hard limit on orderbook_data to prevent unbounded growth
    // Even with cleanup, if many symbols come in quickly, the map can grow
    constexpr size_t MAX_ORDERBOOK_ENTRIES = 100;
    if (back->orderbook_data.size() > MAX_ORDERBOOK_ENTRIES) {
        // Find oldest non-subscribed entries and remove them
        std::vector<std::pair<std::string, uint64_t>> orderbook_times;
        for (const auto& [key, state] : back->orderbook_data) {
            if (!is_subscribed_symbol(key)) {
                orderbook_times.push_back({key, state.last_update_time});
            }
        }
        
        if (!orderbook_times.empty()) {
            std::sort(orderbook_times.begin(), orderbook_times.end(),
                [](const auto& a, const auto& b) { return a.second < b.second; });
            
            size_t to_remove = back->orderbook_data.size() - MAX_ORDERBOOK_ENTRIES;
            for (size_t i = 0; i < to_remove && i < orderbook_times.size(); ++i) {
                const std::string& key = orderbook_times[i].first;
                back->display_symbols.erase(
                    std::remove(back->display_symbols.begin(), back->display_symbols.end(), key),
                    back->display_symbols.end()
                );
                back->orderbook_data.erase(key);
            }
            back->display_symbols.shrink_to_fit();
        }
    }
}

void TradingConsole::start_render_thread() {
    if (render_thread_running_.load(std::memory_order_acquire)) {
        return; // Already running
    }
    
    render_thread_running_.store(true, std::memory_order_release);
    render_thread_ = std::thread(&TradingConsole::render_thread_loop, this);
}

void TradingConsole::stop_render_thread() {
    if (!render_thread_running_.load(std::memory_order_acquire)) {
        return; // Not running
    }
    
    render_thread_running_.store(false, std::memory_order_release);
    // No need to notify - render thread polls render_thread_running_ flag
    
    if (render_thread_.joinable()) {
        render_thread_.join();
    }
}

void TradingConsole::trigger_render() {
    // LOCK-FREE: Update last event time atomically for debouncing
    auto now = std::chrono::steady_clock::now();
    auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    last_event_time_point_ns_.store(now_ns, std::memory_order_release);
    
    // LOCK-FREE: Set pending render flag (atomic)
    // Render thread polls this flag - no mutex/condition variable needed
    // Just mark that we have new data - don't swap buffers here
    // The rendering thread will swap buffers right before rendering
    // This prevents race conditions where buffers get swapped multiple times
    pending_render_.store(true, std::memory_order_release);
}

void TradingConsole::render_thread_loop() {
    uint64_t consecutive_slow_renders = 0;
    constexpr uint64_t MAX_SLOW_RENDERS = 10; // After 10 slow renders, skip some cycles
    auto last_forced_render = std::chrono::steady_clock::now();
    
    // LOCK-FREE render loop - no mutexes, only atomics
    while (render_thread_running_.load(std::memory_order_acquire)) {
        // Wait for the full render interval (1 second) before checking again
        // This ensures we only render once per second regardless of event frequency
        auto now = std::chrono::steady_clock::now();
        auto time_since_last_render = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_render_time_).count();
        
        // Calculate how long to wait to reach 1 second interval
        int64_t wait_time_ms = MIN_RENDER_INTERVAL.count() - time_since_last_render;
        if (wait_time_ms > 0) {
            // Sleep in chunks to allow checking render_thread_running_
            int64_t remaining = wait_time_ms;
            while (remaining > 0 && render_thread_running_.load(std::memory_order_acquire)) {
                int64_t chunk = std::min(remaining, static_cast<int64_t>(100)); // Sleep in 100ms chunks
                std::this_thread::sleep_for(std::chrono::milliseconds(chunk));
                remaining -= chunk;
            }
        }
        
        if (!render_thread_running_.load(std::memory_order_acquire)) {
            break;
        }
        
        // Now check if we should render (after waiting the full interval)
        now = std::chrono::steady_clock::now();
        time_since_last_render = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_render_time_).count();
        auto time_since_forced = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_forced_render).count();
        
        // Render if:
        // 1. We have pending render AND minimum interval has passed (1 second)
        // OR
        // 2. Force render if too much time has passed (1 second)
        bool should_render = pending_render_.load(std::memory_order_acquire) && 
                            time_since_last_render >= MIN_RENDER_INTERVAL.count();
        
        // Force render periodically to prevent stale display (even if no new events)
        bool force_render = time_since_forced >= MAX_RENDER_INTERVAL.count();
        
        if (should_render || force_render) {
            
            // Skip rendering if we've had too many slow renders recently
            if (consecutive_slow_renders >= MAX_SLOW_RENDERS) {
                // Skip this render cycle to prevent freeze
                pending_render_.store(false, std::memory_order_release);
                consecutive_slow_renders = 0; // Reset counter
                continue;
            }
            
            // CRITICAL: Render from back buffer snapshot FIRST, then swap
            // This ensures we render a consistent snapshot that was taken before swap
            // The snapshot is taken inside render_orderbook_panel() from back buffer
            
            // Clear flag before rendering to allow new events to queue
            pending_render_.store(false, std::memory_order_release);
            last_render_time_ = now;
            if (force_render) {
                last_forced_render = now;
            }
            
            // Render complete display (replaces all data)
            // This will take snapshot from back buffer and render it
            // Add timeout protection - rendering should complete quickly
            auto render_start = std::chrono::steady_clock::now();
            try {
                render_all();
                
                // CRITICAL: Swap buffers AFTER rendering from snapshot
                // This ensures the next render gets fresh data, and we don't swap during render
                swap_buffers();
                
                // Check if rendering took too long (>50ms is suspicious for terminal rendering)
                auto render_duration = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - render_start);
                
                if (render_duration.count() > 50) {
                    // Rendering took too long - might indicate blocking I/O
                    consecutive_slow_renders++;
                    // Skip next few render cycles to prevent freeze loop
                    if (consecutive_slow_renders < MAX_SLOW_RENDERS) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                } else {
                    // Reset counter on successful fast render
                    consecutive_slow_renders = 0;
                }
            } catch (const std::exception& e) {
                // Suppress render errors but don't crash
                consecutive_slow_renders++;
            } catch (...) {
                // Suppress all render errors
                consecutive_slow_renders++;
            }
        }
        // If throttled, just continue loop - will check again on next iteration
    }
}

bool TradingConsole::cell_content_changed(const RenderedCell& old_cell, double new_price, double new_qty, bool new_valid) {
    // Check if cell content actually changed
    if (old_cell.is_valid != new_valid) {
        return true;
    }
    if (!new_valid) {
        return false; // Both invalid, no change
    }
    
    // Use epsilon comparison for floating point
    constexpr double EPSILON = 0.0001;
    if (std::abs(old_cell.price - new_price) > EPSILON) {
        return true;
    }
    if (std::abs(old_cell.quantity - new_qty) > EPSILON) {
        return true;
    }
    return false;
}

} // namespace mkt_viewer

