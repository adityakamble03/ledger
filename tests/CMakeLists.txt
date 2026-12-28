include(FetchContent)

# Pinned by version and hash so every build tests against the same GoogleTest.
FetchContent_Declare(googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
  URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
  SYSTEM)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)  # MSVC: match the CRT of our targets
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

add_executable(ledger_tests
  common/planted_bugs_test.cc
  core/ledger_test.cc
  core/invariants_test.cc
  core/ledger_property_test.cc
  env/random_test.cc
  env/system_disk_test.cc
  env/system_network_test.cc
  server/protocol_test.cc
  server/server_test.cc
  sim/sim_clock_test.cc
  sim/sim_disk_test.cc
  sim/sim_network_test.cc
  simulator/arm_scheduler_test.cc
  simulator/checker_test.cc
  simulator/simulator_test.cc
  simulator/swarm_test.cc
  storage/crc32c_test.cc
  storage/wal_test.cc
  storage/snapshot_test.cc
  storage/durable_ledger_test.cc
  storage/crash_test.cc
  support/no_crash_dialogs.cc
  support/planted_bug_from_env.cc)
target_link_libraries(ledger_tests PRIVATE
  ledger_core ledger_env ledger_storage ledger_server ledger_sim_env ledger_simulator
  ledger_warnings GTest::gtest_main)

include(GoogleTest)
# A hung test fails after two minutes instead of stalling the suite.
gtest_discover_tests(ledger_tests DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 120)

# The simulator's command line: a handful of seeds, end to end, through the
# same entry point a developer uses to replay a failure.
add_test(NAME ledger_sim_cli COMMAND ledger_sim --seeds=1..20)
set_tests_properties(ledger_sim_cli PROPERTIES TIMEOUT 120)

# Determinism lint (DESIGN.md §7.1, rules R1-R3): real-world access only in src/env/system_*.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME determinism_lint
           COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tools/check_determinism.py
                   ${PROJECT_SOURCE_DIR}/src)
  set_tests_properties(determinism_lint PROPERTIES TIMEOUT 60)

  # The Python gateway (DESIGN.md §9): its unit tests, and end-to-end tests
  # against this build's ledger_server and ledger_dump.
  add_test(NAME gateway_tests
           COMMAND Python3::Interpreter -m unittest discover -s tests -t .
           WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/gateway)
  set_tests_properties(gateway_tests PROPERTIES TIMEOUT 120
    ENVIRONMENT "LEDGER_SERVER=$<TARGET_FILE:ledger_server_main>;LEDGER_DUMP=$<TARGET_FILE:ledger_dump>")
else()
  message(WARNING "Python 3 not found: the determinism_lint and gateway_tests tests are disabled")
endif()
