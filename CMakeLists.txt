cmake_minimum_required(VERSION 3.20)
project(reddit-cdp VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)
find_package(ixwebsocket CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)

add_library(reddit_cdp_core INTERFACE)
target_include_directories(reddit_cdp_core INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(reddit_cdp_core INTERFACE cxx_std_20)
target_link_libraries(reddit_cdp_core INTERFACE
    Threads::Threads
    ixwebsocket::ixwebsocket
    nlohmann_json::nlohmann_json
    spdlog::spdlog
)

if(MSVC)
    target_compile_options(reddit_cdp_core INTERFACE /W4 /permissive-)
else()
    target_compile_options(reddit_cdp_core INTERFACE -Wall -Wextra -Wpedantic)
endif()

add_library(reddit_cdp_impl STATIC
    src/JsonStorageRepository.cpp
    src/FfmpegMediaMuxer.cpp
    src/CdpScraper.cpp
)
target_link_libraries(reddit_cdp_impl PUBLIC reddit_cdp_core)
