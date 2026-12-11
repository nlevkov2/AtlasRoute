# Engine denomination planner (master spec §8.6 common planner, demo scope item 5).
#
# atlas_planner   DenominationPlanner: a pure, deterministic, node-bounded implementation
#                 of atlas::execution::PlannerPort that enumerates legal integer bundle
#                 allocations over at most twelve frozen CandidateViews of one PlanningJob
#                 (for example ES/MES/NES delivering one exposure basis) and returns the
#                 lexicographically best plan: maximum progress within the grant, then
#                 minimum comparable friction in exact Money units. It links the core
#                 runtime seam (PlannerPort, PlanningJob contracts) and the ledger's exact
#                 cumulative fee function only; it owns no scheduler, ledger, reservation,
#                 socket or core state, and links no marketlab target.
#
# Tests are pure planner calculations over hand-built PlanningJobs with independently
# derived expectations (spec fixtures, brute-force oracle, scheduler chaining through the
# core's existing ReleaseScheduler). They carry the CTest label "planner".
add_library(atlas_planner src/denomination_planner.cpp)
add_library(atlas::planner ALIAS atlas_planner)
target_include_directories(atlas_planner PUBLIC include)
target_link_libraries(atlas_planner PUBLIC atlas::core_runtime)
atlas_target(atlas_planner)

if(BUILD_TESTING)
  # One Boost.Test executable per planner suite; header-only Boost comes via atlas::queues.
  function(atlas_planner_suite name source)
    add_executable(${name}-tests ${PROJECT_SOURCE_DIR}/tests/planner/${source})
    target_link_libraries(${name}-tests PRIVATE atlas::planner atlas::queues)
    atlas_target(${name}-tests)
    add_test(NAME ${name} COMMAND ${name}-tests)
    set_tests_properties(${name} PROPERTIES LABELS "planner")
  endfunction()
  atlas_planner_suite(planner-denomination denomination_planner.cpp)
  atlas_planner_suite(planner-schedule-chain schedule_chain.cpp)
endif()
