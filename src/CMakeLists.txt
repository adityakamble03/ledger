# Layering, enforced by this target graph (and by tools/check_determinism.py):
#
#   ledger_common  <-  ledger_core     pure deterministic state machine:
#                                      no clock, no randomness, no disk, no network
#   ledger_common  <-  ledger_env      Clock/Random/Disk/Network interfaces, plus the
#                                      production implementations (src/env/system_*)
#   core + env     <-  ledger_storage  WAL, snapshots, recovery; talks to Disk only
#   ledger_env     <-  ledger_sim      deterministic simulated implementations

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
  env/system_random.cc)
target_link_libraries(ledger_env PUBLIC ledger_common PRIVATE ledger_warnings)

add_library(ledger_storage STATIC
  storage/crc32c.cc
  storage/wal.cc
  storage/snapshot.cc
  storage/durable_ledger.cc)
target_link_libraries(ledger_storage PUBLIC ledger_core ledger_env PRIVATE ledger_warnings)

add_library(ledger_sim STATIC
  sim/sim_disk.cc)
target_link_libraries(ledger_sim PUBLIC ledger_env PRIVATE ledger_warnings)
