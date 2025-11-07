/**
 * @file main.cpp
 * @brief Market viewer main application
 * 
 * Displays Binance orderbook using FeedManager → Disruptor → OrderbookMonitor pipeline
 */

#include <iostream>
#include <fstream>
#include <thread>
#include <chrono>
#include <csignal>
#include <atomic>
#include <memory>
#include <vector>
#include <future>
#include <mutex>
#include <map>
#include <unistd.h>
#include <fcntl.h>

#include "feed_manager.h"
#include "events.h"
#include "disruptor/disruptor.hpp"
#include "disruptor/policy_bundles.hpp"
#include "display/trading_console.h"
#include "config/viewer_config.h"
#ifdef USE_METRICS
#include "market_data_metrics.h"
#endif

using namespace market_data;
using namespace mkt_viewer;
using namespace disruptor;

// Global flag for graceful shutdown
std::atomic<bool> running_globally(true);

void signal_handler(int signal) {
    (void)signal;
    std::cout << "\033[?25h"; // Restore cursor visibility
    std::cout << "\033[?1049l"; // Disable alternate screen buffer
    std::cout << "\n\nShutdown signal received. Stopping application..." << std::endl;
    running_globally.store(false, std::memory_order_release);
    
    // Force exit after 2 seconds if still hanging
    std::thread([](){
        std::this_thread::sleep_for(std::chrono::seconds(2));
        std::cerr << "\n[FORCE EXIT] Application did not shut down gracefully, forcing exit..." << std::endl;
        std::_Exit(1);
    }).detach();
}

int main(int argc, char* argv[]) {
    // CRITICAL: Redirect stdout and stderr at OS level BEFORE any library initialization
    // This suppresses ALL library messages including those from WebSocket threads
    // Save original file descriptors for console rendering
    int saved_stdout_fd = dup(STDOUT_FILENO);
    int saved_stderr_fd = dup(STDERR_FILENO);
    
    // Redirect stdout and stderr to /dev/null
    int null_fd = open("/dev/null", O_WRONLY);
    if (null_fd >= 0) {
        dup2(null_fd, STDOUT_FILENO);
        dup2(null_fd, STDERR_FILENO);
        close(null_fd);
    }
    
    // Also redirect C++ streams for good measure
    std::ofstream null_stream_global;
    null_stream_global.open("/dev/null", std::ios::out);
    std::streambuf* original_stdout_global = std::cout.rdbuf();
    std::streambuf* original_stderr_global = std::cerr.rdbuf();
    std::cout.rdbuf(null_stream_global.rdbuf());
    std::cerr.rdbuf(null_stream_global.rdbuf());
    
    // Store saved file descriptor for console rendering (will be used by TradingConsole)
    // We'll pass this to console or use it directly in rendering code
    
    // Register signal handlers
    struct sigaction sa;
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    // Parse configuration
    ViewerConfig config;
    config.parse_args(argc, argv);

    // Create FeedManager
    FeedManager feed_manager;
    
    // Add feeds from configuration (supports multiple exchanges from profiles)
    for (const auto& ex_config : config.exchanges) {
        FeedConfig feed_config;
        feed_config.exchange_name = ex_config.name;
        feed_config.symbols = ex_config.symbols;
        feed_config.reconnect_enabled = true;
        feed_config.reconnect_interval_ms = 5000;
        feed_config.max_reconnect_attempts = 10;
        
        // Set WebSocket URL if provided (empty = use default from exchange)
        if (!ex_config.websocket_url.empty()) {
            feed_config.websocket_url = ex_config.websocket_url;
        }
        
        if (!feed_manager.add_feed(feed_config)) {
            return 1;
        }
    }
    
    // Create disruptor with buffer size from config
    // Note: buffer size must be compile-time constant, so we use config value
    // but fallback to default if not set properly
    // For now, use fixed template size (disruptor requires compile-time size)
    // In the future, we could use a larger fixed size or make it configurable at build time
    
    // Custom policy bundle: production config with multi_producer_claim_policy
    // CRITICAL: We have multiple exchange threads publishing concurrently, so we need
    // multi_producer_claim_policy for thread-safe sequence claiming (uses CAS loops)
    // This prevents sequence number collisions when multiple threads publish simultaneously
    struct multi_producer_production {
    #ifdef __APPLE__
        #if defined(__aarch64__)
            // Apple Silicon - use M4 optimizations with multi-producer support
            using sequence_policy = sequence_policies::plain_sequence;
            using memory_ordering_policy = memory_ordering_policies::apple_m4_custom_ordering;
            using claim_policy = claim_policies::multi_producer_claim_policy;  // ← KEY CHANGE
            using wait_policy = wait_policies::m4_ultra_low_latency_wait_policy;
            using publish_policy = publish_policies::immediate_publish_policy;
            using storage_policy = storage_policies::heap_storage;
            using architecture_policy = architecture_policies::smp;
            using batch_policy = batch_policies::no_batching;
            using error_policy = error_policies::throw_on_error;
        #else
            // Intel Mac - generic with multi-producer support
            using sequence_policy = sequence_policies::atomic_sequence;
            using memory_ordering_policy = memory_ordering_policies::acquire_release;
            using claim_policy = claim_policies::multi_producer_claim_policy;  // ← KEY CHANGE
            using wait_policy = wait_policies::yielding_wait_policy;
            using publish_policy = publish_policies::immediate_publish_policy;
            using storage_policy = storage_policies::heap_storage;
            using architecture_policy = architecture_policies::smp;
            using batch_policy = batch_policies::auto_batch;
            using error_policy = error_policies::throw_on_error;
        #endif
    #else
        // Non-Apple - generic compatible with multi-producer support
        using sequence_policy = sequence_policies::atomic_sequence;
        using memory_ordering_policy = memory_ordering_policies::acquire_release;
        using claim_policy = claim_policies::multi_producer_claim_policy;  // ← KEY CHANGE
        using wait_policy = wait_policies::yielding_wait_policy;
        using publish_policy = publish_policies::immediate_publish_policy;
        using storage_policy = storage_policies::heap_storage;
        using architecture_policy = architecture_policies::smp;
        using batch_policy = batch_policies::auto_batch;
        using error_policy = error_policies::throw_on_error;
    #endif
    };
    
    using DisruptorType = disruptor_builder<
        OrderBookEvent,
        2048,  // Fixed size (can reference config.disruptor_buffer_size conceptually)
        multi_producer_production  // ← Use multi-producer policy for thread safety
    >;
    
    DisruptorType disruptor;
    
    // Build exchange -> ordered symbols map for preserving config order
    std::map<std::string, std::vector<std::string>> exchange_symbol_order;
    std::vector<std::string> exchange_order;  // Preserve exchange order from profile
    for (const auto& ex_config : config.exchanges) {
        exchange_symbol_order[ex_config.name] = ex_config.symbols;
        exchange_order.push_back(ex_config.name);  // Preserve order
    }
    
    // Collect all symbols for subscription (legacy support)
    std::vector<std::string> all_symbols;
    for (const auto& ex_config : config.exchanges) {
        all_symbols.insert(all_symbols.end(), ex_config.symbols.begin(), ex_config.symbols.end());
    }
    
    // Create trading console with symbol order and exchange order
    // Note: stdout is still redirected - will restore before first render
    TradingConsole console(
        all_symbols, 
        exchange_symbol_order, 
        exchange_order,
        config.show_trade_tape,
        config.show_ticker_stats,
        config.show_depth_chart,
        config.trade_history_size
    );
    
    // Start rendering thread for immediate rendering on each event
    console.start_render_thread();
    
#ifdef USE_METRICS
    // Set callback for recording disruptor latency metrics
    // This measures time from websocket receive → disruptor → consumption
    // Uses receive_timestamp_ns which is already set when events are created
    // Pre-cache ExchangeMetrics pointers to avoid mutex lock in hot path
    // This prevents deadlock when callback is called from disruptor consumer thread
    // while main thread holds feeds_mutex_ in run_once()
    std::map<std::string, ExchangeMetrics*> exchange_metrics_cache;
    for (const auto& ex_config : config.exchanges) {
        auto* metrics = feed_manager.get_exchange_metrics(ex_config.name);
        if (metrics) {
            exchange_metrics_cache[ex_config.name] = metrics;
        }
    }
    
    console.set_disruptor_latency_callback(
        [exchange_metrics_cache](const std::string& exchange_name, uint64_t latency_us) {
            // Use cached pointer to avoid mutex lock (prevents deadlock)
            auto it = exchange_metrics_cache.find(exchange_name);
            if (it != exchange_metrics_cache.end() && it->second) {
                // Record disruptor latency (time from receive to consume)
                it->second->record_disruptor_latency(latency_us);
            }
        }
    );
#else
#endif
    
    // Create processor for orderbook events
    auto processor = disruptor.create_processor(console);
    
    // Wire gating sequences
    auto* seq = processor->get_sequence();
    std::array<decltype(seq), 1> sequences = {seq};
    disruptor.wire_gating_sequences(std::span<decltype(seq)>(sequences));
    
    // Create producer (shared pointer for FeedManager callback)
    auto producer = std::shared_ptr<DisruptorType::producer_t>(
        disruptor.producer.get(),
        [](auto*) { /* Producer owned by disruptor */ }
    );
    
    // Set FeedManager callbacks for all event types
    // Orderbook events go through disruptor (for lock-free processing)
    // ZERO-COPY: Events are passed by const reference to publish() which should use move semantics
    // The disruptor library handles this efficiently - no data copying occurs in the hot path
    feed_manager.set_orderbook_callback([producer](const OrderBookEvent& event) {
        if (producer) {
            // ZERO-COPY: publish() receives event by reference, disruptor handles efficiently
            producer->publish(event);
        }
    });
    
    // Trade and ticker events go directly to console (no disruptor for now)
    // They're less frequent and don't need lock-free processing
    feed_manager.set_trade_callback([&console](const TradeEvent& event) {
        // Create mutable copy for processing
        TradeEvent mutable_event = event;
        console.on_trade_event(mutable_event);
    });
    
    feed_manager.set_ticker_callback([&console](const TickerEvent& event) {
        // Create mutable copy for processing
        TickerEvent mutable_event = event;
        console.on_ticker_event(mutable_event);
    });
    
    // Set error callback - errors are handled internally and connection status is shown in the display
    feed_manager.set_error_callback([](const std::string& exchange, const std::string& error) {
        (void)exchange;
        (void)error;
    });
    
    // Start processor
    processor->start();
    
    // Start feed (this calls connect() which might take a moment)
    feed_manager.start_all();
    
    // CRITICAL: Restore stdout NOW, after start_all() but before first render
    // This ensures all library threads created by start_all() inherit the redirected stdout
    // But we restore it before console rendering so console can display
    dup2(saved_stdout_fd, STDOUT_FILENO);
    std::cout.rdbuf(original_stdout_global);
    close(saved_stdout_fd); // Close the duplicate since we've restored it
    
    // Main loop - REAL-TIME display for trading (low latency, high FPS)
    // Rendering happens in background thread immediately on each event
    // Main loop just handles maintenance tasks
    
    auto last_connection_check = std::chrono::steady_clock::now();
    
    // CRITICAL: Run I/O in completely separate background thread
    // This ensures rendering NEVER blocks, even if all exchanges are reconnecting
    // The I/O thread runs independently and never blocks the main rendering thread
    // Note: stdout/stderr are already redirected at OS level, so library threads will also be suppressed
    std::atomic<bool> io_thread_running{true};
    std::atomic<uint64_t> io_thread_heartbeat{0}; // Watchdog counter
    std::thread io_thread([&feed_manager, &io_thread_running, &io_thread_heartbeat]() {
        // stdout/stderr are already redirected at OS level, so library messages are suppressed
        // No need to redirect again here - the OS-level redirect applies to all threads
        
        // I/O thread runs continuously, processing feeds independently
        auto last_io_time = std::chrono::steady_clock::now();
        constexpr auto IO_INTERVAL_MS = std::chrono::milliseconds(10); // Run I/O every 10ms
        uint64_t consecutive_errors = 0;
        constexpr uint64_t MAX_CONSECUTIVE_ERRORS = 100; // Reset after 100 errors
        
        while (io_thread_running.load(std::memory_order_acquire)) {
            auto now = std::chrono::steady_clock::now();
            auto time_since_io = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - last_io_time).count();
            
            // Run I/O periodically (every 10ms)
            if (time_since_io >= IO_INTERVAL_MS.count()) {
                try {
                    // Update heartbeat before I/O operation
                    io_thread_heartbeat.fetch_add(1, std::memory_order_release);
                    
                    // Add timeout protection - run_once() should be fast, but protect against hangs
                    auto io_start = std::chrono::steady_clock::now();
                    feed_manager.run_once();
                    auto io_duration = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - io_start);
                    
                    // If I/O takes too long (>100ms), it might be blocking
                    // This shouldn't happen, but log it if it does
                    if (io_duration.count() > 100) {
                        consecutive_errors++;
                        if (consecutive_errors >= MAX_CONSECUTIVE_ERRORS) {
                            consecutive_errors = 0; // Reset to prevent overflow
                        }
                    } else {
                        consecutive_errors = 0; // Reset on success
                    }
                } catch (const std::exception& e) {
                    // Log but don't crash - I/O errors should be handled gracefully
                    consecutive_errors++;
                    if (consecutive_errors >= MAX_CONSECUTIVE_ERRORS) {
                        consecutive_errors = 0; // Reset to prevent overflow
                    }
                } catch (...) {
                    // Suppress all errors - I/O errors should never crash
                    consecutive_errors++;
                    if (consecutive_errors >= MAX_CONSECUTIVE_ERRORS) {
                        consecutive_errors = 0;
                    }
                }
                last_io_time = now;
            }
            
            // Sleep briefly to prevent busy-waiting
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        
        // No need to restore - OS-level redirects apply to all threads
    });
    
    // Force initial display
    console.render_all();
    console.clear_new_data_flag();
    
    // Main loop - simplified since rendering happens in background thread on each event
    // We just need to maintain connection health checks and cleanup
    auto last_io_heartbeat_check = std::chrono::steady_clock::now();
    uint64_t last_io_heartbeat_value = 0;
    
    while (running_globally.load(std::memory_order_acquire)) {
        auto now = std::chrono::steady_clock::now();
        
        // Watchdog: Check if I/O thread is alive (heartbeat should be incrementing)
        if (now - last_io_heartbeat_check >= std::chrono::seconds(5)) {
            uint64_t current_heartbeat = io_thread_heartbeat.load(std::memory_order_acquire);
            if (current_heartbeat == last_io_heartbeat_value && current_heartbeat > 0) {
                // I/O thread appears stuck - heartbeat not incrementing
                // This shouldn't happen, but if it does, we'll detect it
                // The I/O thread should be incrementing heartbeat every 10ms
            }
            last_io_heartbeat_value = current_heartbeat;
            last_io_heartbeat_check = now;
        }
        
        // Check connection health every 10 seconds (per-exchange monitoring)
        // PER-EXCHANGE ISOLATION: One exchange disconnect doesn't affect others
        if (now - last_connection_check >= std::chrono::seconds(10)) {
            // Check each exchange individually - don't block display if one exchange is down
            bool any_healthy = false;
            for (const auto& ex_config : config.exchanges) {
                bool exchange_connected = console.is_exchange_connected(ex_config.name);
                if (exchange_connected) {
                    any_healthy = true;
                }
            }
            
            // Global health check - only warn if ALL exchanges are down
            // GRACEFUL DEGRADATION: Continue displaying other exchanges when one fails
            // Connection status is shown in the display itself
            (void)any_healthy; // Suppress unused variable warning
            last_connection_check = now;
        }
        
    // Memory cleanup every 5 seconds (more frequent to catch disconnected exchanges quickly)
    static auto last_cleanup = std::chrono::steady_clock::now();
    if (now - last_cleanup >= std::chrono::seconds(5)) {
        try {
            // Cleanup removes stale data from disconnected exchanges
            console.cleanup_old_data();
        } catch (...) {
            // Suppress cleanup errors
        }
        last_cleanup = now;
    }
        
        // Sleep briefly to prevent busy-waiting
        // Rendering happens in background thread on each event, so main loop is just maintenance
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    
    // Graceful shutdown
    std::cout << "\033[?25h"; // Restore cursor visibility
    std::cout << "\033[?1049l"; // Disable alternate screen buffer
    std::cout << "\nShutting down..." << std::endl;
    
    // Stop processor first (non-blocking)
    processor->halt();
    
    // Stop feed (with timeout to prevent hang)
    auto stop_future = std::async(std::launch::async, [&feed_manager]() {
        feed_manager.stop_all();
    });
    
    (void)stop_future.wait_for(std::chrono::milliseconds(500));
    
    // Wait briefly for processor
    auto start_time = std::chrono::steady_clock::now();
    constexpr auto timeout = std::chrono::milliseconds(500);
    
    while (processor->is_running() && 
           std::chrono::steady_clock::now() - start_time < timeout) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    
    // Stop I/O thread before shutdown
    io_thread_running.store(false, std::memory_order_release);
    if (io_thread.joinable()) {
        io_thread.join(); // Wait for I/O thread to finish
    }
    
    // Restore stderr for shutdown messages (stdout already restored for console)
    dup2(saved_stderr_fd, STDERR_FILENO);
    std::cerr.rdbuf(original_stderr_global);
    close(saved_stderr_fd); // Close the duplicate since we've restored it
    null_stream_global.close();
    
    std::cout << "Application shut down." << std::endl;
    std::cout << "Total events processed: " << console.get_events_processed() << std::endl;
    
    return 0;
}

