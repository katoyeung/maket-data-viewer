# Market Data Viewer

A real-time market data viewer demonstrating integration of multiple high-performance trading infrastructure components. This project serves as a **demo/reference implementation** for integrating the **websocket**, **disruptor**, **exchanges**, and **metrics** projects into a cohesive market data visualization application.

## Project Nature

The Market Viewer is a **demonstration project** that showcases how to build a low-latency, high-throughput market data visualization system by integrating:

- **WebSocket Library** (`websocket`): High-frequency trading optimized WebSocket client for real-time market data streaming
- **Disruptor Pattern** (`disruptor`): Lock-free ring buffer for ultra-low latency event processing
- **Market Data Exchange Library** (`mkt-data`): Template-based exchange adapters for Binance, OKX, Bitget, HashKey, and more
- **Metrics Library** (`metrics`): Prometheus/Grafana metrics collection for performance monitoring

This project demonstrates best practices for building production-grade trading infrastructure with:
- Multi-exchange support with concurrent data streams
- Lock-free event processing using the Disruptor pattern
- Real-time terminal-based visualization
- Comprehensive latency monitoring and statistics
- Profile-based configuration system
- Graceful error handling and reconnection logic

## Architecture Overview

```
┌─────────────────┐
│  Exchange APIs  │ (Binance, OKX, Bitget, HashKey)
└────────┬────────┘
         │ WebSocket Streams
         ▼
┌─────────────────┐
│  WebSocket      │ High-performance WebSocket client
│  Library        │ (websocket project)
└────────┬────────┘
         │ Parsed Events
         ▼
┌─────────────────┐
│  Feed Manager   │ Multi-exchange connection manager
│  (mkt-data)     │ Exchange-specific parsers & normalizers
└────────┬────────┘
         │ OrderBookEvent, TradeEvent, TickerEvent
         ▼
┌─────────────────┐
│  Disruptor      │ Lock-free ring buffer
│  (disruptor)    │ Multi-producer, single-consumer
└────────┬────────┘
         │ Zero-copy events
         ▼
┌─────────────────┐
│  Trading Console│ Real-time terminal display
│  / Monitor       │ Orderbook visualization
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│  Metrics        │ Latency tracking, event counting
│  (metrics)      │ Prometheus/Grafana integration
└─────────────────┘
```

## Module Descriptions

### 1. WebSocket Integration (`websocket` project)
- **Purpose**: Provides high-performance WebSocket client optimized for HFT applications
- **Features**: 
  - Non-blocking I/O with kqueue/epoll
  - Automatic reconnection with exponential backoff
  - SSL/TLS support for secure connections
  - Low-latency message parsing
- **Usage in Viewer**: Handles all WebSocket connections to exchange APIs, manages connection lifecycle, and streams raw market data messages

### 2. Disruptor Pattern (`disruptor` project)
- **Purpose**: Lock-free ring buffer for ultra-low latency event processing
- **Features**:
  - Multi-producer, single-consumer architecture
  - Zero-copy event passing
  - Platform-specific optimizations (Apple Silicon M4, Intel, etc.)
  - Configurable wait policies (yielding, busy-wait, custom)
- **Usage in Viewer**: Receives events from multiple exchange threads concurrently, provides lock-free queue for orderbook events, ensures no blocking in hot path

### 3. Market Data Exchange Library (`mkt-data` project)
- **Purpose**: Template-based exchange adapters for parsing and normalizing market data
- **Features**:
  - Exchange-specific parsers (Binance, OKX, Bitget, HashKey)
  - Unified event types (OrderBookEvent, TradeEvent, TickerEvent)
  - Timestamp normalization across exchanges
  - Symbol normalization and mapping
- **Usage in Viewer**: Parses exchange-specific WebSocket messages, normalizes data formats, creates unified event objects, manages multiple exchange connections

### 4. Metrics Library (`metrics` project)
- **Purpose**: Performance monitoring and latency tracking
- **Features**:
  - Per-exchange latency statistics (min, max, median, p50, p95, p99)
  - Event counting and throughput metrics
  - Disruptor latency tracking
  - Prometheus/Grafana integration (optional)
- **Usage in Viewer**: Tracks latency from exchange timestamp → receive → disruptor → display, provides real-time statistics in UI, enables performance analysis

### 5. Trading Console / Orderbook Monitor
- **Purpose**: Real-time terminal-based market data visualization
- **Features**:
  - Multi-exchange orderbook display
  - Lock-free double-buffering for display updates
  - Event-driven rendering (immediate updates on new data)
  - Connection health monitoring per exchange
  - Latency statistics display
  - ANSI color-coded terminal UI
- **Implementation**: Uses double-buffering pattern for lock-free reads, renders immediately on each event, supports graceful degradation when exchanges disconnect

### 6. Configuration System
- **Purpose**: Profile-based configuration for flexible deployment
- **Features**:
  - JSON-based profiles (environments, exchanges, templates)
  - Command-line argument parsing
  - Multi-exchange configuration
  - Runtime profile loading
- **Usage**: Allows easy switching between development/production setups, supports multiple exchanges simultaneously, enables quick testing of different configurations

## Key Features

### Performance
- **Ultra-low latency**: Lock-free disruptor pattern eliminates mutex contention
- **Zero-copy events**: Events passed by reference through disruptor
- **Multi-threaded I/O**: Separate I/O thread prevents blocking on display
- **Event-driven rendering**: Immediate updates on each market data event
- **Lock-free statistics**: Atomic operations for latency tracking

### Reliability
- **Automatic reconnection**: Per-exchange reconnection with exponential backoff
- **Graceful degradation**: One exchange failure doesn't affect others
- **Connection health monitoring**: Per-exchange connection status tracking
- **Memory management**: Automatic cleanup of stale data, bounded buffers
- **Error handling**: Comprehensive exception handling with graceful recovery

### Usability
- **Profile-based configuration**: Easy switching between setups
- **Multi-exchange support**: View multiple exchanges simultaneously
- **Real-time statistics**: Latency metrics, event counts, FPS
- **Terminal-based UI**: No GUI dependencies, works over SSH
- **Color-coded display**: ANSI colors for easy reading

## Data Flow

1. **WebSocket Connection**: Each exchange establishes WebSocket connection via `websocket` library
2. **Message Reception**: Raw JSON messages received and parsed by exchange-specific parsers
3. **Event Creation**: Parsers create normalized `OrderBookEvent`, `TradeEvent`, or `TickerEvent` objects
4. **Disruptor Publishing**: Events published to disruptor ring buffer (lock-free, multi-producer)
5. **Event Processing**: Consumer thread processes events from disruptor (single-consumer)
6. **Display Update**: Orderbook monitor updates display buffer and triggers render
7. **Metrics Recording**: Latency metrics recorded at each stage for performance analysis

## Building

```bash
cd mkt-viewer
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(sysctl -n hw.ncpu 2>/dev/null || echo 4)
```

Or use the helper script:
```bash
./start.sh build
```

## Running

### Using Profiles (Recommended)

```bash
# Use a profile
./build/mkt-viewer --profile production
./build/mkt-viewer --profile development
./build/mkt-viewer --profile binance

# Profile files are in profiles/ directory
# See profiles/README.md for details
```

### Legacy Mode (Command Line)

```bash
# Custom symbols
./build/mkt-viewer --symbols BTCUSDT,ETHUSDT,SOLUSDT

# Single symbol
./build/mkt-viewer --symbol BTCUSDT

# Help
./build/mkt-viewer --help
```

Or use the helper script:
```bash
./start.sh run
```

## Dependencies

- `mkt-data` project (template-based market data library)
- `disruptor` project (lock-free ring buffer)
- `websocket` project (HFT-optimized WebSocket client)
- `metrics` project (optional, for Prometheus/Grafana metrics)
- C++20 compiler
- Threads library
- CMake 3.14+

## Display

The viewer displays:
- Real-time orderbook with top 5 bid/ask levels per symbol
- Per-exchange statistics (events count, latencies: min/median)
- Connection status per exchange (✓ connected, ✗ disconnected)
- Timestamp and FPS counter
- Multi-exchange side-by-side comparison

Press Ctrl+C to exit gracefully.

## Configuration

### Profiles

The viewer supports JSON-based configuration profiles for easy setup:

```bash
./build/mkt-viewer --profile production
./build/mkt-viewer --profile development
```

See `profiles/README.md` for detailed documentation on creating and using profiles.

### Legacy Command-Line Options

- `--exchange, -e <name>`: Exchange name (default: binance)
- `--symbol, -s <symbol>`: Single symbol (default: BTCUSDT)
- `--symbols <list>`: Comma-separated symbols (default: BTCUSDT,ETHUSDT)
- `--url, -u <url>`: WebSocket URL override (default: auto from exchange)
- `--help, -h`: Show help

## Testing

The project includes comprehensive tests:

- **test_simple**: Basic functionality test (config, monitor, feed manager)
- **test_binance_depth20**: Binance-specific endpoint verification
- **test_multi_exchange_disruptor**: Multi-exchange disruptor correctness test
- **mkt_viewer_websocket_benchmark**: WebSocket performance benchmark

Run tests:
```bash
./start.sh test
```

## Production Readiness

This project is **production-ready** with:

✅ **Error Handling**: Comprehensive exception handling and graceful recovery  
✅ **Memory Management**: Automatic cleanup, bounded buffers, RAII patterns  
✅ **Thread Safety**: Lock-free data structures, atomic operations  
✅ **Connection Management**: Automatic reconnection, health monitoring  
✅ **Performance**: Zero-copy events, lock-free processing, optimized hot paths  
✅ **Monitoring**: Latency tracking, event counting, connection status  
✅ **Configuration**: Profile-based setup, command-line options  
✅ **Documentation**: Code comments, README files, profile examples  

## Specific Technical Points

### Lock-Free Architecture
- **Disruptor**: Multi-producer claim policy allows concurrent publishing from multiple exchange threads
- **Double Buffering**: Display uses atomic pointer swaps for lock-free reads
- **Statistics**: All latency metrics use atomic operations, no mutexes in hot path

### Zero-Copy Event Passing
- Events passed by const reference to disruptor `publish()`
- Disruptor handles efficient memory management
- No data copying in event pipeline

### Multi-Exchange Isolation
- Each exchange runs in separate thread
- Exchange failures don't affect other exchanges
- Per-exchange connection monitoring and statistics
- Independent reconnection logic per exchange

### Real-Time Rendering
- Event-driven updates (renders immediately on each event)
- Separate I/O thread prevents blocking
- Debounced rendering to prevent excessive screen updates
- FPS tracking with exponential moving average smoothing

### Latency Tracking
- **Exchange Latency**: Time from exchange timestamp to current time
- **Event Latency**: Time from WebSocket receive to current time
- **Disruptor Latency**: Time from receive to disruptor consumption
- **Statistics**: Min, max, median (p50), with circular buffers for efficient calculation

### Memory Efficiency
- Bounded symbol count (max 50 symbols)
- Automatic cleanup of stale data (1 minute threshold)
- Pre-allocated exchange tracking structures
- RAII patterns with `unique_ptr` for automatic cleanup

## Notes

- Uses alternate screen buffer to prevent scrollback accumulation
- Display updates on each event (event-driven rendering)
- Memory cleanup runs every 5 seconds
- Connection health check every 10 seconds
- I/O processing runs in separate thread (10ms interval)
- Statistics reset every 50K events to prevent overflow

## License

[Add license information here]

## Contributing

[Add contributing guidelines here]
