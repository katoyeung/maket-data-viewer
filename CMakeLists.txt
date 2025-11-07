cmake_minimum_required(VERSION 3.14)
project(mkt_viewer VERSION 1.0.0 LANGUAGES CXX)

# Set C++ standard
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Build type
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Options
option(USE_METRICS "Enable Prometheus/Grafana metrics collection" ON)

# Compiler flags
add_compile_options(-Wall -Wextra -Wpedantic)

# Find required packages
find_package(Threads REQUIRED)

# Find dependencies using add_subdirectory (assumes projects are siblings)
set(CMAKE_MODULE_PATH 
    ${CMAKE_MODULE_PATH}
    ${CMAKE_CURRENT_SOURCE_DIR}/../mkt-data
    ${CMAKE_CURRENT_SOURCE_DIR}/../disruptor
)

# Add subdirectories for dependencies
add_subdirectory(../mkt-data mkt-data-build)
add_subdirectory(../disruptor disruptor-build)

# Source files
set(SOURCES
    src/main.cpp
    src/display/trading_console.cpp
    src/config/viewer_config.cpp
    src/config/profile_loader.cpp
)

# Main executable
add_executable(mkt-viewer ${SOURCES})

# Include directories
target_include_directories(mkt-viewer
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/../mkt-data/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../disruptor/include
)

# Enable metrics if option is ON
if(USE_METRICS)
    # Add metrics include directory if it exists
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../metrics/include")
        target_include_directories(mkt-viewer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../metrics/include)
    endif()
    target_compile_definitions(mkt-viewer PRIVATE USE_METRICS)
    message(STATUS "Metrics enabled for mkt-viewer")
endif()

# Link libraries
target_link_libraries(mkt-viewer
    PRIVATE
        market_data_exchange
        disruptor
        Threads::Threads
)

# Link metrics library if enabled
if(USE_METRICS)
    # The metrics library should be available from the metrics subdirectory
    # Check if it was built (it should be if mkt-data was built with metrics)
    if(TARGET metrics)
        target_link_libraries(mkt-viewer PRIVATE metrics)
    endif()
endif()

# Link filesystem library (required for C++17)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    target_link_libraries(mkt-viewer PRIVATE stdc++fs)
endif()

# Optional: Link simdjson if used (transitive from market_data_exchange, but link explicitly if needed)
# Note: websockets dependency should be handled by market_data_exchange

# Test executable
add_executable(test_simple test/test_simple.cpp
    src/config/viewer_config.cpp
    src/config/profile_loader.cpp
    src/display/orderbook_monitor.cpp
    src/display/trading_console.cpp
)

# Binance depth20 endpoint test
add_executable(test_binance_depth20 test/test_binance_depth20.cpp
    src/config/viewer_config.cpp
    src/config/profile_loader.cpp
    src/display/orderbook_monitor.cpp
)

target_include_directories(test_simple
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/../mkt-data/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../disruptor/include
)

target_link_libraries(test_simple
    PRIVATE
        market_data_exchange
        disruptor
        Threads::Threads
)

target_include_directories(test_binance_depth20
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/../mkt-data/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../disruptor/include
)

target_link_libraries(test_binance_depth20
    PRIVATE
        market_data_exchange
        disruptor
        Threads::Threads
)

# Note: test_simple inherits dependencies from market_data_exchange (websockets, etc.)

# Multi-exchange disruptor test executable
add_executable(test_multi_exchange_disruptor test/test_multi_exchange_disruptor.cpp)

target_include_directories(test_multi_exchange_disruptor
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/../mkt-data/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../disruptor/include
)

target_link_libraries(test_multi_exchange_disruptor
    PRIVATE
        market_data_exchange
        disruptor
        Threads::Threads
)

# WebSocket benchmark test executable (renamed to avoid conflict with websocket project)
# Note: This test uses libwebsockets for comparison, but the main application uses websocket_hft
add_executable(mkt_viewer_websocket_benchmark test/test_websocket_benchmark.cpp)

target_include_directories(mkt_viewer_websocket_benchmark
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# Find libwebsockets (for benchmark comparison only)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBWEBSOCKETS libwebsockets)

if(LIBWEBSOCKETS_FOUND)
    target_include_directories(mkt_viewer_websocket_benchmark PRIVATE ${LIBWEBSOCKETS_INCLUDE_DIRS})
    target_link_directories(mkt_viewer_websocket_benchmark PRIVATE ${LIBWEBSOCKETS_LIBRARY_DIRS})
    target_link_libraries(mkt_viewer_websocket_benchmark PRIVATE ${LIBWEBSOCKETS_LIBRARIES})
    target_compile_options(mkt_viewer_websocket_benchmark PRIVATE ${LIBWEBSOCKETS_CFLAGS_OTHER})
    message(STATUS "libwebsockets found: ${LIBWEBSOCKETS_VERSION}")
    message(STATUS "libwebsockets libs: ${LIBWEBSOCKETS_LIBRARIES}")
    message(STATUS "libwebsockets lib dirs: ${LIBWEBSOCKETS_LIBRARY_DIRS}")
else()
    # Try alternative method using find_library
    find_library(WEBSOCKETS_LIB
        NAMES websockets libwebsockets
        PATHS
            /usr/lib
            /usr/local/lib
            /opt/homebrew/lib
    )
    
    find_path(WEBSOCKETS_INCLUDE_DIR
        NAMES libwebsockets.h
        PATHS
            /usr/include
            /usr/local/include
            /opt/homebrew/include
    )
    
    if(WEBSOCKETS_LIB AND WEBSOCKETS_INCLUDE_DIR)
        target_include_directories(mkt_viewer_websocket_benchmark PRIVATE ${WEBSOCKETS_INCLUDE_DIR})
        target_link_libraries(mkt_viewer_websocket_benchmark PRIVATE ${WEBSOCKETS_LIB})
        message(STATUS "libwebsockets found (alternative method)")
    else()
        message(WARNING "libwebsockets not found. Benchmark test may not build.")
        message(STATUS "Install with: brew install libwebsockets (macOS) or apt-get install libwebsockets-dev (Linux)")
    endif()
endif()

# Link threads and SSL libraries (required for libwebsockets)
target_link_libraries(mkt_viewer_websocket_benchmark
    PRIVATE
        Threads::Threads
)

# Find OpenSSL for SSL support
find_package(OpenSSL)
if(OpenSSL_FOUND)
    target_link_libraries(mkt_viewer_websocket_benchmark PRIVATE OpenSSL::SSL OpenSSL::Crypto)
else()
    # Try to find OpenSSL manually
    find_library(SSL_LIB ssl)
    find_library(CRYPTO_LIB crypto)
    if(SSL_LIB AND CRYPTO_LIB)
        target_link_libraries(mkt_viewer_websocket_benchmark PRIVATE ${SSL_LIB} ${CRYPTO_LIB})
    endif()
endif()

# Copy profiles directory to build directory for runtime access
file(GLOB_RECURSE PROFILE_FILES 
    "${CMAKE_CURRENT_SOURCE_DIR}/profiles/*.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/profiles/*.md"
)

# Create profiles directory structure in build directory
add_custom_command(TARGET mkt-viewer POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory 
        "${CMAKE_CURRENT_BINARY_DIR}/profiles/environments"
        "${CMAKE_CURRENT_BINARY_DIR}/profiles/exchanges"
        "${CMAKE_CURRENT_BINARY_DIR}/profiles/templates"
    COMMENT "Creating profiles directory structure"
)

# Copy profile files to build directory
foreach(PROFILE_FILE ${PROFILE_FILES})
    # Get relative path from profiles directory
    file(RELATIVE_PATH REL_PROFILE_FILE 
        "${CMAKE_CURRENT_SOURCE_DIR}/profiles" 
        "${PROFILE_FILE}"
    )
    
    # Copy file to build/profiles maintaining directory structure
    add_custom_command(TARGET mkt-viewer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROFILE_FILE}"
            "${CMAKE_CURRENT_BINARY_DIR}/profiles/${REL_PROFILE_FILE}"
        COMMENT "Copying profile: ${REL_PROFILE_FILE}"
    )
endforeach()

# Also copy README.md if it exists
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/profiles/README.md")
    add_custom_command(TARGET mkt-viewer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/profiles/README.md"
            "${CMAKE_CURRENT_BINARY_DIR}/profiles/README.md"
        COMMENT "Copying profiles README.md"
    )
endif()

# Install target (optional)
install(TARGETS mkt-viewer
    RUNTIME DESTINATION bin
)

# Install profiles directory
install(DIRECTORY profiles/
    DESTINATION share/mkt-viewer/profiles
    FILES_MATCHING
        PATTERN "*.json"
        PATTERN "*.md"
)

