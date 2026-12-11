# Engine core runtime and OMS module (docs/specs/core-oms.md).
#
# atlas_core_runtime  single-owner core: CoreRuntime ordering/admission, CoreTransaction
#                     staging with one noexcept root swap, OMS reducers, grants/jobs,
#                     proposal gate, dispatch fences/permits, projections, the proposed
#                     atlas-core-journal/1 codec and send-disabled replay. It consumes
#                     FinancialPort and GatewayPort interfaces only: it creates no
#                     ledger/risk authority and opens no socket. Depends on the shared
#                     wire/contracts/config libraries and the existing finance-owned
#                     atlas::execution library (correction/recovery contracts).
#
# Tests use test-only finance/gateway doubles (tests/execution/harness.hpp: FakeFinance,
# RecordingGateway); passing them proves core behavior against the interfaces, not
# integrated ledger/gateway behavior. Every such suite carries the CTest label
# "isolated" (select with `ctest -L isolated`) so it is never reported as integration.
add_library(atlas_core_runtime
  src/timers.cpp
  src/ports.cpp
  src/core_state.cpp
  src/transaction.cpp
  src/grants.cpp
  src/oms.cpp
  src/planning_coordinator.cpp
  src/projection.cpp
  src/core_journal.cpp
  src/core_runtime.cpp
  src/replay.cpp)
add_library(atlas::core_runtime ALIAS atlas_core_runtime)
target_include_directories(atlas_core_runtime PUBLIC include)
target_link_libraries(atlas_core_runtime PUBLIC atlas::execution atlas::config)
atlas_target(atlas_core_runtime)

# Header self-containment: every public header compiles alone as the first include of
# its own translation unit, so no header silently depends on include order.
file(GLOB atlas_core_headers CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/include/atlas/execution/*.hpp")
set(atlas_core_header_units)
foreach(header ${atlas_core_headers})
  get_filename_component(stem ${header} NAME_WE)
  set(unit "${CMAKE_CURRENT_BINARY_DIR}/header_checks/${stem}.cpp")
  file(GENERATE OUTPUT ${unit} CONTENT "#include <atlas/execution/${stem}.hpp>\n")
  list(APPEND atlas_core_header_units ${unit})
endforeach()
add_library(atlas_core_runtime_header_checks OBJECT ${atlas_core_header_units})
target_link_libraries(atlas_core_runtime_header_checks PRIVATE atlas::core_runtime)
atlas_target(atlas_core_runtime_header_checks)

# Receiver bridge: pure translation of a committed market_data::OwnerRuntime output into
# the core MarketUpdate input (public cuts + availability withdrawals). Kept out of
# atlas_core_runtime so the core links no receiver code unless a host composes both.
add_library(atlas_core_receiver_bridge bridge/src/receiver_bridge.cpp)
add_library(atlas::core_receiver_bridge ALIAS atlas_core_receiver_bridge)
target_include_directories(atlas_core_receiver_bridge PUBLIC bridge/include)
target_link_libraries(atlas_core_receiver_bridge PUBLIC atlas::core_runtime atlas::market_data)
atlas_target(atlas_core_receiver_bridge)

if(BUILD_TESTING)
  # One Boost.Test executable per spec suite; every suite links the same harness doubles.
  function(atlas_core_suite name source)
    add_executable(${name}-tests ${PROJECT_SOURCE_DIR}/tests/execution/${source})
    target_link_libraries(${name}-tests PRIVATE atlas::core_runtime atlas::queues)
    target_include_directories(${name}-tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/execution)
    target_compile_definitions(${name}-tests PRIVATE ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    atlas_target(${name}-tests)
    add_test(NAME ${name} COMMAND ${name}-tests)
    set_tests_properties(${name} PROPERTIES LABELS "core;isolated")
  endfunction()
  atlas_core_suite(core-oms-transitions oms_transitions.cpp)
  atlas_core_suite(core-grants-jobs grants_jobs.cpp)
  atlas_core_suite(core-financial-atomicity financial_atomicity.cpp)
  atlas_core_suite(core-dispatch-fences dispatch_fences.cpp)
  atlas_core_suite(core-recovery-replay recovery_replay.cpp)
  atlas_core_suite(core-cow-sources-bounds cow_sources_bounds.cpp)
  atlas_core_suite(core-receiver-bridge receiver_bridge.cpp)
  target_link_libraries(core-receiver-bridge-tests PRIVATE atlas::core_receiver_bridge)
  # The OMS finance-quarantine branch against the production ledger adapter (FakeFinance
  # never quarantines). Real financial authority, so not labelled "isolated".
  if(TARGET atlas::ledger_financial_port)
    atlas_core_suite(core-ledger-quarantine core_ledger_quarantine.cpp)
    target_link_libraries(core-ledger-quarantine-tests PRIVATE atlas::ledger_financial_port)
    set_tests_properties(core-ledger-quarantine PROPERTIES LABELS "core")
  endif()
endif()
