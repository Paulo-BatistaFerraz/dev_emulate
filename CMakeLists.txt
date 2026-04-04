cmake_minimum_required(VERSION 3.16)
project(dev_emulate LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Warnings — everything on, treat as errors
if (MSVC)
    add_compile_options(/W4 /WX)
else()
    add_compile_options(-Wall -Wextra -Wpedantic -Werror)
endif()

# Optimization for release
if (CMAKE_BUILD_TYPE STREQUAL "Release")
    add_compile_options(-O3 -march=native)
endif()

include_directories(${CMAKE_SOURCE_DIR})

# --- Core library ---
add_library(trading_core INTERFACE)
target_include_directories(trading_core INTERFACE ${CMAKE_SOURCE_DIR})

# --- Main executable (wiring only) ---
add_executable(trading_main main.cpp)
target_link_libraries(trading_main PRIVATE trading_core)

# --- Tests ---
enable_testing()

include(FetchContent)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0
)
# Prevent GTest from overriding our compiler/linker settings
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

add_subdirectory(tests)
