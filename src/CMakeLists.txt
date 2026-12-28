# Layering, enforced by this target graph (and by tools/check_determinism.py):
#
#   ledger_common  <-  ledger_core     pure deterministic state machine:
#                                      no clock, no randomness, no disk, no network
#   ledger_common  <-  ledger_env      Clock/Random/Disk/Network interfaces, plus the
#                                      production implementations (src/env/system_*)
#   core + env     <-  ledger_storage  WAL, snapshots, recovery; talks to Disk only
#   storage        <-  ledger_server   request handling, group commit; talks to Network
#   ledger_env     <-  ledger_sim_env  simulated Clock/Disk/Network (SimClock, SimDisk, SimNetwork)
#   everything     <-  ledger_simulator  clients, invariant checker, simulation driver
#                                        (production code never depends on it)
#   server, storage <- app/             the production programs: ledger_server, ledger_dump

add_library(ledger_common INTERFACE)
target_include_directories(ledger_common INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

add_library(ledger_core STATIC
  core/types.cc
  core/ledger.cc
  core/invariants.cc)
target_link_libraries(ledger_core PUBLIC ledger_common PRIVATE ledger_warnings)

add_library(ledger_env STATIC
  env/random.cc
  env/system_clock.cc
  env/system_disk.cc
  env/system_network.cc
  env/system_random.cc)
target_link_libraries(ledger_env PUBLIC ledger_common PRIVATE ledger_warnings)
if(WIN32)
  target_link_libraries(ledger_env PRIVATE ws2_32)
endif()

add_library(ledger_storage STATIC
  storage/crc32c.cc
  storage/wal.cc
  storage/snapshot.cc
  storage/durable_ledger.cc)
target_link_libraries(ledger_storage PUBLIC ledger_core ledger_env PRIVATE ledger_warnings)

add_library(ledger_server STATIC
  server/protocol.cc
  server/server.cc)
target_link_libraries(ledger_server PUBLIC ledger_storage PRIVATE ledger_warnings)

add_library(ledger_sim_env STATIC
  sim/sim_disk.cc
  sim/sim_network.cc)
target_link_libraries(ledger_sim_env PUBLIC ledger_env PRIVATE ledger_warnings)

add_library(ledger_simulator STATIC
  simulator/arm_scheduler.cc
  simulator/checker.cc
  simulator/client.cc
  simulator/simulator.cc
  simulator/swarm.cc
  simulator/trace.cc)
target_link_libraries(ledger_simulator PUBLIC ledger_server ledger_sim_env PRIVATE ledger_warnings)

# Production programs: the server on the real disk, network and clock, and a
# tool that prints what a stopped server's directory durably holds.
add_executable(ledger_server_main app/ledger_server.cc)
set_target_properties(ledger_server_main PROPERTIES OUTPUT_NAME ledger_server)
target_link_libraries(ledger_server_main PRIVATE ledger_server ledger_warnings)
add_executable(ledger_dump app/ledger_dump.cc)
target_link_libraries(ledger_dump PRIVATE ledger_storage ledger_warnings)

# ledger_sim --seed=N replays one simulation exactly (DESIGN.md §8).
# Planted bugs can trip LEDGER_ASSERT, whose abort() must not wait on a Windows
# crash dialog in the middle of a benchmark: reuse the test binary's guard.
add_executable(ledger_sim simulator/ledger_sim.cc ${PROJECT_SOURCE_DIR}/tests/support/no_crash_dialogs.cc)
target_link_libraries(ledger_sim PRIVATE ledger_simulator ledger_warnings)
