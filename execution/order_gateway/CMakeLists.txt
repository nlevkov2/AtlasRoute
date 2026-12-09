# Engine-side order gateway client (docs/specs/order-gateway-client.md).
#
# Purpose and ownership (engine execution/session owner)
#   atlas_order_gateway     pure, socket-free pieces: admission/config, the companion
#                           binding loader (JSON private), bounded framing,
#                           write-progress classification, credits, the dispatch start
#                           gate and the core-side session reducer. Links the shared
#                           contract/wire libraries only.
#   atlas_order_gateway_io  the reactor service (sockets, attempts, lanes, pools), the
#                           core-facing Client facade, the core gateway-port adapter and
#                           the journal recorder. Adds atlas::queues, the shared
#                           atlas::engine_io host and Threads.
#   integration/            header-only binding to the core-owned GatewayPort; not built
#                           here (the core runtime lives in the core worktree).
#
# Independence
#   Neither library links marketlab or any receiver target. Real-socket tests use an
#   independent scripted LAB peer that is test-only and never linked into a library;
#   simulator integration uses a separate atlas-marketlab process.
add_library(atlas_order_gateway
  src/config.cpp
  src/framing.cpp
  src/credits.cpp
  src/dispatch_gate.cpp
  src/session.cpp
  src/binding_loader.cpp)
add_library(atlas::order_gateway ALIAS atlas_order_gateway)
target_include_directories(atlas_order_gateway PUBLIC include)
target_link_libraries(atlas_order_gateway PUBLIC atlas::wire)
# JSON stays private to the cold binding loader.
target_include_directories(atlas_order_gateway SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
atlas_target(atlas_order_gateway)

add_library(atlas_order_gateway_io src/io.cpp src/client.cpp src/core_port.cpp src/journal.cpp)
target_include_directories(atlas_order_gateway_io SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
add_library(atlas::order_gateway_io ALIAS atlas_order_gateway_io)
target_link_libraries(atlas_order_gateway_io PUBLIC atlas::order_gateway atlas::queues atlas::engine_io)
find_package(Threads REQUIRED)
target_link_libraries(atlas_order_gateway_io PUBLIC Threads::Threads)
atlas_target(atlas_order_gateway_io)

if(BUILD_TESTING)
  # Each public header compiles on its own.
  file(GLOB order_gateway_headers CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/atlas/order_gateway/*.hpp")
  foreach(header IN LISTS order_gateway_headers)
    get_filename_component(name "${header}" NAME_WE)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/header_order_gateway_${name}.cpp"
      "#include <atlas/order_gateway/${name}.hpp>\n")
    add_library(header-order-gateway-${name} OBJECT
      "${CMAKE_CURRENT_BINARY_DIR}/header_order_gateway_${name}.cpp")
    target_link_libraries(header-order-gateway-${name} PRIVATE atlas::order_gateway_io)
    atlas_target(header-order-gateway-${name})
  endforeach()

  set(order_gateway_tests "${PROJECT_SOURCE_DIR}/tests/order_gateway")
  # Pure suites: framing/progress/credits, dispatch gate, session reducer, admission.
  foreach(suite framing dispatch session config)
    add_executable(order-gateway-${suite}-tests "${order_gateway_tests}/${suite}.cpp")
    target_link_libraries(order-gateway-${suite}-tests PRIVATE atlas::order_gateway atlas::queues
      Threads::Threads)
    target_compile_definitions(order-gateway-${suite}-tests PRIVATE
      ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    atlas_target(order-gateway-${suite}-tests)
    add_test(NAME order-gateway-${suite} COMMAND order-gateway-${suite}-tests)
    set_tests_properties(order-gateway-${suite} PROPERTIES TIMEOUT 120 LABELS order_gateway)
  endforeach()

  # Real loopback sockets against the independent scripted peer: framing, partial
  # writes, stalls, lifetime, fences, reconnect and shutdown. Ports are ephemeral, so
  # these do not use the shared manifest ports; they still run serially because they
  # bind sockets, measure deadlines and constrain kernel buffers.
  add_executable(order-gateway-transport-tests
    "${order_gateway_tests}/transport.cpp"
    "${order_gateway_tests}/scripted_peer.cpp")
  target_link_libraries(order-gateway-transport-tests PRIVATE atlas::order_gateway_io)
  target_compile_definitions(order-gateway-transport-tests PRIVATE
    ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  atlas_target(order-gateway-transport-tests)
  add_test(NAME order-gateway-transport COMMAND order-gateway-transport-tests)
  set_tests_properties(order-gateway-transport PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE
    LABELS order_gateway)

  # Safety paths on real loopback sockets: pool ownership under injected contention,
  # ingress backpressure/stall, kernel write stalls, fence deadline, fairness, shutdown
  # with outstanding operations and safety-lane exhaustion; and the core-port adapter
  # with a test-only double of the core permit table. Serial: they constrain kernel
  # buffers and measure deadlines.
  foreach(suite safety core_port journal)
    add_executable(order-gateway-${suite}-tests
      "${order_gateway_tests}/${suite}.cpp"
      "${order_gateway_tests}/scripted_peer.cpp")
    target_link_libraries(order-gateway-${suite}-tests PRIVATE atlas::order_gateway_io)
    target_compile_definitions(order-gateway-${suite}-tests PRIVATE
      ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    atlas_target(order-gateway-${suite}-tests)
    add_test(NAME order-gateway-${suite} COMMAND order-gateway-${suite}-tests)
    set_tests_properties(order-gateway-${suite} PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE
      LABELS order_gateway)
  endforeach()

  # Gateway <-> core boundary: the REAL core runtime/OMS reducers driven by the REAL
  # Client, core-port adapter and integration/core_gateway_port.hpp over loopback sockets
  # to the scripted peer. Finance is the core's test FakeFinance (the ledger adapter is a
  # separate workstream). Before the branches merge, the core runtime is compiled from
  # ATLAS_CORE_OMS_SOURCE_DIR (a core-oms worktree checkout, read only); after the merge
  # the in-tree atlas::core_runtime target is used. Without either the suite is skipped
  # and a message says so: it is never reported as passing.
  set(ATLAS_CORE_OMS_SOURCE_DIR "" CACHE PATH
    "core-oms checkout whose execution/ runtime the boundary suite links (pre-merge only)")
  set(atlas_boundary_core "")
  if(TARGET atlas::core_runtime)
    set(atlas_boundary_core atlas::core_runtime)
    set(atlas_boundary_fixtures "${PROJECT_SOURCE_DIR}/tests/execution")
  elseif(ATLAS_CORE_OMS_SOURCE_DIR)
    set(core_src "${ATLAS_CORE_OMS_SOURCE_DIR}/execution")
    add_library(atlas_core_runtime_boundary STATIC
      "${core_src}/src/timers.cpp" "${core_src}/src/ports.cpp" "${core_src}/src/core_state.cpp"
      "${core_src}/src/transaction.cpp" "${core_src}/src/grants.cpp" "${core_src}/src/oms.cpp"
      "${core_src}/src/planning_coordinator.cpp" "${core_src}/src/projection.cpp"
      "${core_src}/src/core_journal.cpp" "${core_src}/src/core_runtime.cpp"
      "${core_src}/src/replay.cpp")
    target_include_directories(atlas_core_runtime_boundary PUBLIC "${core_src}/include")
    target_link_libraries(atlas_core_runtime_boundary PUBLIC atlas::execution atlas::config)
    atlas_target(atlas_core_runtime_boundary)
    set(atlas_boundary_core atlas_core_runtime_boundary)
    set(atlas_boundary_fixtures "${ATLAS_CORE_OMS_SOURCE_DIR}/tests/execution")
  endif()
  if(atlas_boundary_core)
    add_executable(order-gateway-core-integration-tests
      "${order_gateway_tests}/core_integration.cpp"
      "${order_gateway_tests}/scripted_peer.cpp")
    target_link_libraries(order-gateway-core-integration-tests PRIVATE atlas::order_gateway_io
      ${atlas_boundary_core} atlas::queues)
    target_include_directories(order-gateway-core-integration-tests PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}" "${atlas_boundary_fixtures}")
    target_compile_definitions(order-gateway-core-integration-tests PRIVATE
      ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    atlas_target(order-gateway-core-integration-tests)
    add_test(NAME order-gateway-core-integration COMMAND order-gateway-core-integration-tests)
    set_tests_properties(order-gateway-core-integration PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE
      LABELS "order_gateway;integration")
  else()
    message(STATUS "order-gateway-core-integration: no core runtime (set ATLAS_CORE_OMS_SOURCE_DIR); suite not built")
  endif()
endif()
