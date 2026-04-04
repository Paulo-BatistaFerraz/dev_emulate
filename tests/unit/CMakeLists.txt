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
