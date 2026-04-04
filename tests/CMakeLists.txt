# tests/CMakeLists.txt
# Test subdirectories are added as test files are written (Day 1–7 tickets).
# Each subdirectory will use GTest via find_package(GTest REQUIRED).

add_subdirectory(unit)
add_subdirectory(integration)
add_subdirectory(replay)
