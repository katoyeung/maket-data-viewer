#!/bin/bash

# Market Viewer Quick Start Script
# This script provides easy access to build and run the market viewer

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$SCRIPT_DIR"
BUILD_DIR="$SCRIPT_DIR/build"
MKT_DATA_DIR="$SCRIPT_DIR/../mkt-data"
DISRUPTOR_DIR="$SCRIPT_DIR/../disruptor"

# Colors for output
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m' # No Color

# Function to print colored output
print_status() {
    echo -e "${BLUE}[INFO]${NC} $1"
}

print_success() {
    echo -e "${GREEN}[SUCCESS]${NC} $1"
}

print_warning() {
    echo -e "${YELLOW}[WARNING]${NC} $1"
}

print_error() {
    echo -e "${RED}[ERROR]${NC} $1"
}

# Function to show help
show_help() {
    echo "Market Viewer Quick Start"
    echo ""
    echo "Usage: $0 [COMMAND] [OPTIONS]"
    echo ""
    echo "Commands:"
    echo "  build       - Build mkt-data and mkt-viewer (with libwebsockets)"
    echo "  run         - Run the viewer (builds if needed)"
    echo "  build-run   - Build then run the viewer"
    echo "  test        - Build and run tests"
    echo "  clean       - Clean build directories"
    echo "  status      - Show build status"
    echo "  help        - Show this help"
    echo ""
    echo "Examples:"
    echo "  $0 build                              # Build everything"
    echo "  $0 run --profile default              # Run with default profile"
    echo "  $0 run --profile binance              # Run with binance profile"
    echo "  $0 run --profile production           # Run with production profile (all exchanges)"
    echo "  $0 run --symbols BTCUSDT              # Run with BTCUSDT (no profile)"
    echo "  $0 build-run --profile binance        # Build and run with binance profile"
    echo "  $0 clean                              # Clean builds"
    echo ""
    echo "Run Options (passed to mkt-viewer):"
    echo "  --profile, -p <name>      Load configuration profile (default, binance, production)"
    echo "  --exchange, -e <name>     Exchange name (default: binance)"
    echo "  --symbols <symbol>...     Symbols to subscribe (e.g., BTCUSDT ETHUSDT)"
    echo "  --symbol, -s <symbol>     Single symbol (overrides profile)"
    echo "  --url, -u <url>           Custom WebSocket URL"
    echo ""
    echo "Profiles:"
    echo "  Profiles are JSON files in the 'profiles/' directory."
    echo "  Available profiles: default, binance, production"
    echo "  Use --profile to load a specific configuration profile."
}

# Function to check dependencies
check_dependencies() {
    local missing=0
    
    if [ ! -d "$MKT_DATA_DIR" ]; then
        print_error "mkt-data directory not found: $MKT_DATA_DIR"
        missing=1
    fi
    
    if [ ! -d "$DISRUPTOR_DIR" ]; then
        print_error "disruptor directory not found: $DISRUPTOR_DIR"
        missing=1
    fi
    
    # Check for libwebsockets
    if ! pkg-config --exists libwebsockets 2>/dev/null; then
        print_warning "libwebsockets not found (required for Binance)"
        print_warning "Install with: brew install libwebsockets"
    fi
    
    return $missing
}

# Function to setup compiler for macOS
setup_compiler() {
    if [[ "$(uname)" == "Darwin" ]]; then
        if command -v clang >/dev/null 2>&1 && command -v clang++ >/dev/null 2>&1; then
            export CC=$(command -v clang)
            export CXX=$(command -v clang++)
            print_status "Using compiler: CC=$CC, CXX=$CXX"
        fi
    fi
}

# Function to build mkt-data
build_mkt_data() {
    print_status "Building mkt-data library..."
    
    local build_dir="$MKT_DATA_DIR/build"
    
    if [ -d "$build_dir" ]; then
        print_warning "Reusing mkt-data build directory"
    else
        mkdir -p "$build_dir"
    fi
    
    cd "$build_dir"
    setup_compiler
    
    print_status "Configuring CMake for mkt-data..."
    cmake "$MKT_DATA_DIR" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_STANDARD=20 \
        -DUSE_LIBWEBSOCKETS=ON \
        -DBUILD_TESTS=OFF \
        -DBUILD_EXAMPLES=OFF
    
    print_status "Building mkt-data..."
    cmake --build . --parallel $(sysctl -n hw.ncpu 2>/dev/null || echo 4)
    
    print_success "mkt-data build complete!"
}

# Function to build mkt-viewer
build_mkt_viewer() {
    print_status "Building mkt-viewer..."
    
    if [ -d "$BUILD_DIR" ]; then
        print_warning "Reusing build directory"
    else
        mkdir -p "$BUILD_DIR"
    fi
    
    cd "$BUILD_DIR"
    setup_compiler
    
    print_status "Configuring CMake for mkt-viewer..."
    cmake "$PROJECT_ROOT" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_STANDARD=20 \
        -DUSE_LIBWEBSOCKETS=ON
    
    print_status "Building mkt-viewer..."
    cmake --build . --parallel $(sysctl -n hw.ncpu 2>/dev/null || echo 4)
    
    if [ -f "$BUILD_DIR/mkt-viewer" ]; then
        print_success "mkt-viewer build complete!"
        print_status "Binary: $BUILD_DIR/mkt-viewer"
    else
        print_error "Build failed - mkt-viewer executable not found"
        return 1
    fi
}

# Function to build everything
build() {
    if ! check_dependencies; then
        print_error "Missing dependencies. Please check the errors above."
        exit 1
    fi
    
    print_status "Building all components..."
    
    # Build mkt-data first
    build_mkt_data
    
    # Then build mkt-viewer
    build_mkt_viewer
    
    print_success "All builds complete!"
}

# Function to run the viewer
run() {
    local executable="$BUILD_DIR/mkt-viewer"
    local run_args=("$@")
    
    if [ ! -f "$executable" ]; then
        print_warning "Executable not found. Building first..."
        if ! build; then
            print_error "Build failed. Cannot run."
            exit 1
        fi
    fi
    
    print_status "Running mkt-viewer with arguments: ${run_args[*]}"
    print_status "Press Ctrl+C to stop"
    echo ""
    
    # Default arguments if none provided
    if [ ${#run_args[@]} -eq 0 ]; then
        # Check if default profile exists
        local default_profile="$PROJECT_ROOT/profiles/default.json"
        if [ -f "$default_profile" ]; then
            print_status "No arguments provided, loading default profile"
            run_args=("--profile" "default")
        else
            print_status "No arguments provided, using defaults (binance BTCUSDT)"
            run_args=("--exchange" "binance" "--symbols" "BTCUSDT")
        fi
    fi
    
    # Run the executable
    "$executable" "${run_args[@]}" || {
        local exit_code=$?
        if [ $exit_code -eq 130 ]; then
            # SIGINT (Ctrl+C)
            print_status "Stopped by user"
        else
            print_error "Execution failed with exit code: $exit_code"
            exit $exit_code
        fi
    }
}

# Function to build and run
build_run() {
    local run_args=("$@")
    
    if build; then
        run "${run_args[@]}"
    else
        print_error "Build failed. Cannot run."
        exit 1
    fi
}

# Function to build and run tests
run_tests() {
    print_status "Building and running tests..."
    
    if ! check_dependencies; then
        print_error "Missing dependencies. Please check the errors above."
        exit 1
    fi
    
    # Build mkt-data first
    build_mkt_data
    
    # Build mkt-viewer with tests
    if [ -d "$BUILD_DIR" ]; then
        print_warning "Reusing build directory"
    else
        mkdir -p "$BUILD_DIR"
    fi
    
    cd "$BUILD_DIR"
    setup_compiler
    
    print_status "Configuring CMake for mkt-viewer..."
    cmake "$PROJECT_ROOT" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_STANDARD=20 \
        -DUSE_LIBWEBSOCKETS=ON
    
    print_status "Building mkt-viewer and tests..."
    cmake --build . --parallel $(sysctl -n hw.ncpu 2>/dev/null || echo 4)
    
    # Run tests
    if [ -f "$BUILD_DIR/test_simple" ]; then
        print_status "Running tests..."
        "$BUILD_DIR/test_simple"
        local test_result=$?
        if [ $test_result -eq 0 ]; then
            print_success "All tests passed!"
        else
            print_error "Tests failed with exit code: $test_result"
            exit $test_result
        fi
    else
        print_error "Test executable not found: $BUILD_DIR/test_simple"
        exit 1
    fi
}

# Function to clean
clean() {
    print_status "Cleaning build directories..."
    
    if [ -d "$BUILD_DIR" ]; then
        rm -rf "$BUILD_DIR"
        print_success "Cleaned mkt-viewer build"
    fi
    
    if [ -d "$MKT_DATA_DIR/build" ]; then
        rm -rf "$MKT_DATA_DIR/build"
        print_success "Cleaned mkt-data build"
    fi
    
    print_success "Clean complete!"
}

# Function to show status
show_status() {
    print_status "Market Viewer Status"
    echo ""
    
    # Check mkt-data build
    if [ -d "$MKT_DATA_DIR/build" ]; then
        print_success "mkt-data build directory exists"
        
        if [ -f "$MKT_DATA_DIR/build/libmarket_data_exchange.a" ] || \
           [ -f "$MKT_DATA_DIR/build/libmarket_data_exchange.so" ] || \
           [ -d "$MKT_DATA_DIR/build/libmarket_data_exchange.dir" ]; then
            print_success "  Library built"
        else
            print_warning "  Library not found"
        fi
    else
        print_warning "mkt-data build directory does not exist"
    fi
    
    # Check mkt-viewer build
    if [ -d "$BUILD_DIR" ]; then
        print_success "mkt-viewer build directory exists"
        
        if [ -f "$BUILD_DIR/mkt-viewer" ]; then
            print_success "  Executable built"
            if [ -x "$BUILD_DIR/mkt-viewer" ]; then
                print_status "    Size: $(du -h "$BUILD_DIR/mkt-viewer" | cut -f1)"
            fi
        else
            print_warning "  Executable not built"
        fi
    else
        print_warning "mkt-viewer build directory does not exist"
    fi
    
    echo ""
    echo "Dependencies:"
    echo "  mkt-data: $([ -d "$MKT_DATA_DIR" ] && echo "✓ Found" || echo "✗ Missing")"
    echo "  disruptor: $([ -d "$DISRUPTOR_DIR" ] && echo "✓ Found" || echo "✗ Missing")"
    
    if pkg-config --exists libwebsockets 2>/dev/null; then
        local version=$(pkg-config --modversion libwebsockets 2>/dev/null || echo "unknown")
        print_success "  libwebsockets: ✓ Found (v$version)"
    else
        print_warning "  libwebsockets: ✗ Not found (required for Binance)"
        print_warning "    Install with: brew install libwebsockets"
    fi
    
    echo ""
    echo "Profiles:"
    local profiles_dir="$PROJECT_ROOT/profiles"
    if [ -d "$profiles_dir" ]; then
        local profile_count=$(find "$profiles_dir" -name "*.json" 2>/dev/null | wc -l | tr -d ' ')
        if [ "$profile_count" -gt 0 ]; then
            print_success "  $profile_count profile(s) found:"
            for profile in "$profiles_dir"/*.json; do
                if [ -f "$profile" ]; then
                    local profile_name=$(basename "$profile" .json)
                    echo "    - $profile_name"
                fi
            done
        else
            print_warning "  No profiles found in $profiles_dir"
        fi
    else
        print_warning "  Profiles directory not found: $profiles_dir"
    fi
    
    echo ""
    echo "System Info:"
    echo "  OS: $(uname -s)"
    echo "  Architecture: $(uname -m)"
    if [[ "$(uname)" == "Darwin" ]]; then
        echo "  CPU Cores: $(sysctl -n hw.ncpu 2>/dev/null || echo "unknown")"
    fi
}

# Main command handling
COMMAND="${1:-help}"
shift 2>/dev/null || true

case "$COMMAND" in
    build)
        build
        ;;
    run)
        run "$@"
        ;;
    build-run)
        build_run "$@"
        ;;
    test)
        run_tests
        ;;
    clean)
        clean
        ;;
    status)
        show_status
        ;;
    help|--help|-h)
        show_help
        ;;
    *)
        print_error "Unknown command: $COMMAND"
        echo ""
        show_help
        exit 1
        ;;
esac
