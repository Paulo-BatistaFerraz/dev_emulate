# tests/unit/CMakeLists.txt

find_package(GTest REQUIRED)

# ---- OMS unit tests (Day 1: DEV-001) ----
add_executable(test_state_machine
    oms/test_state_machine.cpp
    ${CMAKE_SOURCE_DIR}/oms/state_machine.cpp
)
target_link_libraries(test_state_machine PRIVATE GTest::gtest GTest::gtest_main)
target_include_directories(test_state_machine PRIVATE ${CMAKE_SOURCE_DIR})
add_test(NAME StateMachineTests COMMAND test_state_machine)

# ---- Strategy unit tests (Day 3: DEV-003) ----
add_executable(test_vwap_algo
    strategy/test_vwap_algo.cpp
    ${CMAKE_SOURCE_DIR}/strategy/execution_algo.cpp
)
target_link_libraries(test_vwap_algo PRIVATE GTest::gtest GTest::gtest_main)
target_include_directories(test_vwap_algo PRIVATE ${CMAKE_SOURCE_DIR})
add_test(NAME VwapAlgoTests COMMAND test_vwap_algo)
