# Engine ticker plant and basic implied computation (ticker-plant spec §12).
#
# atlas_implied is downstream of the receiver: it reuses `atlas::market_data`
# published books, the shared operational contracts and the reference machinery, and
# adds downstream views, legal depth-one implied computation, provenance, capacity,
# validity, invalidation and planner-facing candidates. It links no marketlab target,
# no transport library and no core/OMS, risk or gateway implementation: those are
# separate workstreams consumed only through the agreed shared contracts.
add_library(atlas_implied
  src/canonical.cpp
  src/reference_compiler.cpp
  src/resource_model.cpp
  src/receiver_adapter.cpp
  src/basic_valuation.cpp
  src/ticker_plant.cpp
  src/planner_projection.cpp
  src/trace_adapter.cpp)
add_library(atlas::implied ALIAS atlas_implied)
target_include_directories(atlas_implied PUBLIC include)
target_link_libraries(atlas_implied PUBLIC atlas::operational atlas::market_data)
atlas_target(atlas_implied)

if(BUILD_TESTING)
  # Every public header compiles as its own translation unit.
  file(GLOB implied_headers CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/atlas/implied/*.hpp")
  foreach(header IN LISTS implied_headers)
    get_filename_component(name "${header}" NAME_WE)
    file(WRITE "${PROJECT_BINARY_DIR}/header_implied_${name}.cpp"
      "#include <atlas/implied/${name}.hpp>\n")
    add_library(header-implied-${name} OBJECT "${PROJECT_BINARY_DIR}/header_implied_${name}.cpp")
    target_link_libraries(header-implied-${name} PRIVATE atlas::implied)
    atlas_target(header-implied-${name})
  endforeach()

  # One Boost.Test executable per spec CTest name (§12).
  function(atlas_implied_test test_name source)
    add_executable(${test_name}-tests "${PROJECT_SOURCE_DIR}/tests/${source}")
    target_link_libraries(${test_name}-tests PRIVATE atlas::implied)
    target_include_directories(${test_name}-tests SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/boost")
    target_include_directories(${test_name}-tests PRIVATE "${PROJECT_SOURCE_DIR}/tests/implied")
    target_compile_definitions(${test_name}-tests PRIVATE ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    atlas_target(${test_name}-tests)
    add_test(NAME ${test_name} COMMAND ${test_name}-tests)
  endfunction()
  atlas_implied_test(implied-reference-compiler implied/reference_compiler.cpp)
  atlas_implied_test(implied-basic implied/basic_valuation.cpp)
  atlas_implied_test(ticker-state implied/ticker_state.cpp)
  atlas_implied_test(ticker-holds implied/resource_holds.cpp)
  atlas_implied_test(ticker-planner-contract implied/planner_projection.cpp)
  atlas_implied_test(ticker-replay implied/replay.cpp)
  # The replay test reads the shared vector JSON with the pinned header-only parser.
  target_include_directories(ticker-replay-tests SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
  atlas_implied_test(ticker-consumer contracts/ticker_consumer.cpp)
  # DEEP_CL_DEPTH2_V1 and LAB_EQUITY_DIRECT_V1 (two receiver channels, one plant).
  atlas_implied_test(ticker-deep-equity implied/deep_equity.cpp)
  # Independent exact-rational oracle over the shared vectors.
  add_test(NAME ticker-python-reference COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/reference/test_ticker_plant.py"
    --vectors "${PROJECT_SOURCE_DIR}/scenarios/ticker-plant/vectors")
endif()
