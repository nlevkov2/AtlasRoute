# Independent exchange simulator (spec §9). Shares immutable definitions and wire codecs with the
# engine; never links engine books, routing or risk.
# V2 financial preflight tests are separate from native publisher qualification.
find_package(Threads REQUIRED)
add_library(marketlab_core
  src/event_kernel.cpp src/allocation.cpp src/order_book.cpp src/segment_engine.cpp
  src/account.cpp src/stage_trace.cpp src/lab_segments.cpp src/gateway.cpp src/tcp_server.cpp src/background_generator.cpp
  src/md_publisher.cpp src/cme_publisher.cpp src/md_transport.cpp src/live_kernel.cpp src/scenario.cpp src/exchange.cpp
  src/fund_market.cpp src/option_activation.cpp src/broker.cpp src/public_feeds.cpp src/live_exchange.cpp src/virtual_run.cpp)
target_include_directories(marketlab_core PUBLIC include)
target_include_directories(marketlab_core SYSTEM PUBLIC "${ATLAS_TOOLCHAIN}/boost")
target_include_directories(marketlab_core SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
target_link_libraries(marketlab_core PUBLIC atlas::wire Threads::Threads)
atlas_target(marketlab_core)

add_executable(atlas-marketlab src/main.cpp)
target_link_libraries(atlas-marketlab PRIVATE marketlab_core)
target_include_directories(atlas-marketlab SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
atlas_target(atlas-marketlab)

if(BUILD_TESTING)
  foreach(t event_kernel order_book gateway tcp_server background_generator market_data segment_engine allocation exchange broker faults public_feeds virtual_run catalog_v2 native_v2 native_live options fx)
    add_executable(${t}_test tests/${t}_test.cpp)
    target_link_libraries(${t}_test PRIVATE marketlab_core)
    target_compile_definitions(${t}_test PRIVATE ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    atlas_target(${t}_test)
    if(NOT t STREQUAL "native_v2" AND NOT t STREQUAL "native_live")
    add_test(NAME marketlab-${t} COMMAND ${t}_test)
    set_tests_properties(marketlab-${t} PROPERTIES TIMEOUT 120)
    endif()
  endforeach()
  foreach(t gateway market_data broker faults public_feeds virtual_run catalog_v2 native_v2 native_live options fx)
    target_include_directories(${t}_test SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
  endforeach()
  target_link_libraries(gateway_test PRIVATE atlas::trace)
  target_link_libraries(catalog_v2_test PRIVATE atlas::execution)
  add_test(NAME marketlab-native-v2-capture COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/test_native_v2.py" $<TARGET_FILE:native_v2_test>)
  set_tests_properties(marketlab-native-v2-capture PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
  add_test(NAME marketlab-native-live COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/test_native_live.py" $<TARGET_FILE:native_live_test> $<TARGET_FILE:atlas-marketlab>)
  set_tests_properties(marketlab-native-live PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)
  add_executable(cme_dump tests/cme_dump.cpp)
  target_link_libraries(cme_dump PRIVATE marketlab_core)
  target_compile_definitions(cme_dump PRIVATE ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  atlas_target(cme_dump)
  add_test(NAME marketlab-cme-sbe COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/test_cme_sbe.py" $<TARGET_FILE:cme_dump>)
  set_tests_properties(marketlab-cme-sbe PROPERTIES TIMEOUT 120)
  add_test(NAME marketlab-mdp3-inspect COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/test_mdp3_inspect.py")
endif()
