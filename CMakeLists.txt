# AtlasRoute's Task 1A build: dependency-free financial types, immutable contracts,
# cold configuration loading, and independent non-sending consumer/test programs.
# V2 pure native/financial boundaries remain downstream of immutable v1 contracts.
cmake_minimum_required(VERSION 3.30.5)
project(AtlasRoute VERSION 2.0.0 LANGUAGES CXX)
include(CTest)
include(CheckCXXSourceCompiles)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
option(ATLAS_WARNINGS_AS_ERRORS "Treat first-party warnings as errors" ON)
option(ATLAS_ALLOW_UNPINNED "Explicit non-authoritative native developer build" OFF)
set(ATLAS_SANITIZER "" CACHE STRING "address or thread")
set(ATLAS_TOOLCHAIN "$ENV{ATLAS_TOOLCHAIN}" CACHE PATH "Provisioned toolchain prefix")
if(NOT ATLAS_TOOLCHAIN)
  set(ATLAS_TOOLCHAIN "/opt/atlas")
endif()
find_package(Python3 3.12 REQUIRED COMPONENTS Interpreter)
if(NOT ATLAS_ALLOW_UNPINNED)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    message(FATAL_ERROR "Authoritative build requires Linux x86-64")
  endif()
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_CXX_COMPILER_VERSION VERSION_EQUAL "18.1.8"
     OR NOT CMAKE_VERSION VERSION_EQUAL "3.30.5" OR NOT Python3_VERSION VERSION_EQUAL "3.12.7")
    message(FATAL_ERROR "Task 1A toolchain pin mismatch")
  endif()
  if(NOT CMAKE_GENERATOR STREQUAL "Ninja")
    message(FATAL_ERROR "Authoritative build requires the pinned Ninja presets")
  endif()
  execute_process(COMMAND "${CMAKE_MAKE_PROGRAM}" --version OUTPUT_VARIABLE ninja_version OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT ninja_version STREQUAL "1.12.1")
    message(FATAL_ERROR "Ninja pin mismatch")
  endif()
  execute_process(COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/bootstrap" --verify-only
    RESULT_VARIABLE cache_status OUTPUT_VARIABLE cache_output ERROR_VARIABLE cache_error)
  if(NOT cache_status EQUAL 0)
    message(FATAL_ERROR "${cache_output}${cache_error}")
  endif()
endif()
if(NOT EXISTS "${ATLAS_TOOLCHAIN}/boost/boost/version.hpp" OR NOT EXISTS "${ATLAS_TOOLCHAIN}/json/include/nlohmann/json.hpp")
  message(FATAL_ERROR "MISSING_DEPENDENCY: provision the pinned Boost and JSON cache")
endif()
file(STRINGS "${ATLAS_TOOLCHAIN}/boost/boost/version.hpp" boost_version REGEX "^#define BOOST_VERSION ")
if(NOT boost_version STREQUAL "#define BOOST_VERSION 108600")
  message(FATAL_ERROR "Boost pin mismatch")
endif()
set(CMAKE_REQUIRED_FLAGS "-std=c++20")
set(CMAKE_REQUIRED_INCLUDES "${ATLAS_TOOLCHAIN}/json/include")
check_cxx_source_compiles("#include <nlohmann/json.hpp>
static_assert(NLOHMANN_JSON_VERSION_MAJOR==3 && NLOHMANN_JSON_VERSION_MINOR==11 && NLOHMANN_JSON_VERSION_PATCH==3);
int main(){}" ATLAS_JSON_PIN)
if(NOT ATLAS_JSON_PIN)
  message(FATAL_ERROR "JSON header pin mismatch")
endif()
unset(CMAKE_REQUIRED_INCLUDES)

check_cxx_source_compiles("int main(){ __int128 a=1; unsigned __int128 b=2; static_assert(sizeof(a)==16); return int(a+b)-3;}" ATLAS_HAS_INT128)
if(NOT ATLAS_HAS_INT128)
  message(FATAL_ERROR "Checked 128-bit arithmetic support is required")
endif()
# Every first-party target receives these options locally; no global ABI flags.
function(atlas_target target)
  target_compile_features(${target} PUBLIC cxx_std_20)
  set_target_properties(${target} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wconversion -Wsign-conversion -g)
  if(ATLAS_WARNINGS_AS_ERRORS)
    target_compile_options(${target} PRIVATE -Werror)
  endif()
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(${target} PRIVATE -fuse-ld=lld)
  endif()
  if(ATLAS_SANITIZER STREQUAL "address")
    target_compile_options(${target} PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(${target} PUBLIC -fsanitize=address,undefined)
  elseif(ATLAS_SANITIZER STREQUAL "thread")
    target_compile_options(${target} PUBLIC -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(${target} PUBLIC -fsanitize=thread)
  endif()
endfunction()
add_library(atlas_types core/src/numeric.cpp core/src/identity.cpp core/src/ticks.cpp)
add_library(atlas::types ALIAS atlas_types)
target_include_directories(atlas_types PUBLIC core/include)
atlas_target(atlas_types)
add_library(atlas_contracts core/src/catalog.cpp)
add_library(atlas::contracts ALIAS atlas_contracts)
target_link_libraries(atlas_contracts PUBLIC atlas::types)
atlas_target(atlas_contracts)
add_library(atlas_config core/src/config.cpp core/src/sha256.cpp core/src/contracts/native.cpp core/src/contracts/scenario.cpp)
add_library(atlas::config ALIAS atlas_config)
target_link_libraries(atlas_config PUBLIC atlas::contracts)
target_include_directories(atlas_config SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/contracts/schemas/foundations.schema.json")
file(SHA256 "${PROJECT_SOURCE_DIR}/contracts/schemas/foundations.schema.json" schema_hash)
target_compile_definitions(atlas_config PRIVATE ATLAS_SCHEMA_HASH="${schema_hash}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/contracts/schemas/foundations-v2.schema.json")
file(SHA256 "${PROJECT_SOURCE_DIR}/contracts/schemas/foundations-v2.schema.json" schema_v2_hash)
target_compile_definitions(atlas_config PRIVATE ATLAS_SCHEMA_V2_HASH="${schema_v2_hash}")
# P0 adds the tag-three foundation root and the native recovery aggregate schema. Both
# are compiled identities so an edited artifact cannot pass an unchanged binary.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/contracts/schemas/foundations-v3.schema.json")
file(SHA256 "${PROJECT_SOURCE_DIR}/contracts/schemas/foundations-v3.schema.json" schema_v3_hash)
target_compile_definitions(atlas_config PRIVATE ATLAS_SCHEMA_V3_HASH="${schema_v3_hash}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/contracts/native-market-snapshot-v2.schema.json")
file(SHA256 "${PROJECT_SOURCE_DIR}/contracts/native-market-snapshot-v2.schema.json" native_snapshot_v2_hash)
target_compile_definitions(atlas_config PRIVATE ATLAS_NATIVE_SNAPSHOT_V2_HASH="${native_snapshot_v2_hash}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/contracts/scenario-v1.schema.json")
file(SHA256 "${PROJECT_SOURCE_DIR}/contracts/scenario-v1.schema.json" scenario_schema_hash)
target_compile_definitions(atlas_config PRIVATE ATLAS_SCENARIO_SCHEMA_HASH="${scenario_schema_hash}")
# The proposed atlas-scenario/2 root, admitted only under a tag-three owning contract.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/contracts/scenario-v2.schema.json")
file(SHA256 "${PROJECT_SOURCE_DIR}/contracts/scenario-v2.schema.json" scenario_v2_schema_hash)
target_compile_definitions(atlas_config PRIVATE ATLAS_SCENARIO_V2_SCHEMA_HASH="${scenario_v2_schema_hash}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/protocol/lab-v1.json" "${PROJECT_SOURCE_DIR}/contracts/shared-v1.schema.json")
file(SHA256 "${PROJECT_SOURCE_DIR}/protocol/lab-v1.json" lab_hash)
target_compile_definitions(atlas_config PRIVATE ATLAS_LAB_HASH="${lab_hash}")
atlas_target(atlas_config)
add_executable(atlas-contract-probe tools/contract_probe.cpp)
target_link_libraries(atlas-contract-probe PRIVATE atlas::config)
atlas_target(atlas-contract-probe)
foreach(consumer engine simulator api_data)
  add_executable(${consumer}-foundation-consumer tests/contracts/${consumer}_consumer.cpp)
  target_link_libraries(${consumer}-foundation-consumer PRIVATE atlas::config)
  atlas_target(${consumer}-foundation-consumer)
  add_test(NAME consumer-${consumer} COMMAND ${consumer}-foundation-consumer "${PROJECT_SOURCE_DIR}/scenarios/foundations/bundle.json")
endforeach()
if(BUILD_TESTING)
  add_executable(foundation-tests tests/contracts/foundations.cpp)
  target_link_libraries(foundation-tests PRIVATE atlas::config)
  target_include_directories(foundation-tests SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/boost")
  atlas_target(foundation-tests)
  add_test(NAME foundations COMMAND foundation-tests "--" "${PROJECT_SOURCE_DIR}")
  add_executable(numeric-probe tests/contracts/numeric_probe.cpp)
  target_link_libraries(numeric-probe PRIVATE atlas::types)
  atlas_target(numeric-probe)
  # Separate translation units prove that each public header includes its own needs.
  file(GLOB public_headers CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/core/include/atlas/core/*.hpp")
  foreach(header IN LISTS public_headers)
    get_filename_component(name "${header}" NAME_WE)
    file(WRITE "${PROJECT_BINARY_DIR}/header_${name}.cpp" "#include <atlas/core/${name}.hpp>\n")
    add_library(header-${name} OBJECT "${PROJECT_BINARY_DIR}/header_${name}.cpp")
    target_link_libraries(header-${name} PRIVATE atlas::config)
    atlas_target(header-${name})
  endforeach()
  add_test(NAME python-reference COMMAND "${Python3_EXECUTABLE}" -m unittest discover -s tests/reference -v)
  set_tests_properties(python-reference PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" ENVIRONMENT "ATLAS_BUILD=${PROJECT_BINARY_DIR};ATLAS_CXX=${CMAKE_CXX_COMPILER}")
  add_test(NAME contract-fixtures COMMAND "${Python3_EXECUTABLE}" tools/check_contracts --build "${PROJECT_BINARY_DIR}")
  set_tests_properties(contract-fixtures PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
endif()
if(CMAKE_BUILD_TYPE STREQUAL "Fuzz")
  foreach(parser decimal config scenario)
    add_executable(fuzz-${parser} tests/fuzz/${parser}.cpp)
    target_link_libraries(fuzz-${parser} PRIVATE atlas::config)
    atlas_target(fuzz-${parser})
    target_compile_options(fuzz-${parser} PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_options(fuzz-${parser} PRIVATE -fsanitize=fuzzer,address,undefined)
  endforeach()
endif()
add_custom_target(format-check COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/format_check.py" "${ATLAS_TOOLCHAIN}/llvm/bin/clang-format" WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")

# Fuzzer feedback must instrument the parsers inside static libraries as well as drivers.
if(CMAKE_BUILD_TYPE STREQUAL "Fuzz")
  foreach(library atlas_types atlas_contracts atlas_config)
    target_compile_options(${library} PRIVATE -fsanitize=fuzzer-no-link)
  endforeach()
endif()

# Operational contracts remain downstream of immutable Task 1A libraries. Boost is
# exposed only by the queue adapter; JSON remains a private cold-boundary detail.
add_library(atlas_operational core/src/contracts/domain.cpp core/src/contracts/api.cpp core/src/contracts/financial.cpp core/src/contracts/execution_v2.cpp)
add_library(atlas::operational ALIAS atlas_operational)
target_link_libraries(atlas_operational PUBLIC atlas::config)
target_include_directories(atlas_operational SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
atlas_target(atlas_operational)
add_library(atlas_wire core/src/contracts/codec.cpp core/src/contracts/journal_json.cpp)
add_library(atlas::wire ALIAS atlas_wire)
target_link_libraries(atlas_wire PUBLIC atlas::operational)
target_include_directories(atlas_wire SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
atlas_target(atlas_wire)
add_library(atlas_queues INTERFACE)
add_library(atlas::queues ALIAS atlas_queues)
target_include_directories(atlas_queues SYSTEM INTERFACE "${ATLAS_TOOLCHAIN}/boost")
target_link_libraries(atlas_queues INTERFACE atlas::operational)
if(BUILD_TESTING)
  file(GLOB_RECURSE shared_headers CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/core/include/atlas/contracts/*.hpp" "${PROJECT_SOURCE_DIR}/core/include/atlas/wire/*.hpp" "${PROJECT_SOURCE_DIR}/core/include/atlas/queues/*.hpp")
  foreach(header IN LISTS shared_headers)
    file(RELATIVE_PATH relative "${PROJECT_SOURCE_DIR}/core/include" "${header}")
    string(REPLACE "/" "_" name "${relative}")
    file(WRITE "${PROJECT_BINARY_DIR}/header_${name}.cpp" "#include <${relative}>\n")
    add_library(header-${name} OBJECT "${PROJECT_BINARY_DIR}/header_${name}.cpp")
    target_link_libraries(header-${name} PRIVATE atlas::wire atlas::queues)
    atlas_target(header-${name})
  endforeach()
endif()
# The receiver journal is ATJR file version two, file kind three. It is a sibling of
# the version-one codec rather than a change to it, so every version-one byte, dataset
# and validator stays exactly as released.
add_library(atlas_trace core/src/contracts/export.cpp core/src/contracts/receiver_journal.cpp)
add_library(atlas::trace ALIAS atlas_trace)
target_link_libraries(atlas_trace PUBLIC atlas::wire)
target_include_directories(atlas_trace SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
atlas_target(atlas_trace)
if(BUILD_TESTING)
  find_package(Threads REQUIRED)
  add_executable(shared-contract-tests tests/shared/contracts.cpp)
  target_link_libraries(shared-contract-tests PRIVATE atlas::trace atlas::queues Threads::Threads)
  target_compile_definitions(shared-contract-tests PRIVATE ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  atlas_target(shared-contract-tests)
  add_test(NAME shared-contracts COMMAND shared-contract-tests)
endif()
add_executable(atlas-trace-export tools/shared/trace_export.cpp)
target_link_libraries(atlas-trace-export PRIVATE atlas::trace)
atlas_target(atlas-trace-export)
add_executable(shared-wire-probe tools/shared/wire_probe.cpp)
target_link_libraries(shared-wire-probe PRIVATE atlas::wire)
atlas_target(shared-wire-probe)
foreach(consumer engine simulator api)
  add_executable(${consumer}-contract-consumer tests/shared/${consumer}_consumer.cpp)
  target_link_libraries(${consumer}-contract-consumer PRIVATE atlas::wire)
  atlas_target(${consumer}-contract-consumer)
  add_test(NAME shared-${consumer}-consumer COMMAND ${consumer}-contract-consumer "${PROJECT_SOURCE_DIR}/scenarios/shared/bundle.json" "${PROJECT_BINARY_DIR}/contract-exchange")
endforeach()
set_tests_properties(shared-engine-consumer PROPERTIES FIXTURES_SETUP engine-command)
set_tests_properties(shared-simulator-consumer PROPERTIES FIXTURES_REQUIRED engine-command FIXTURES_SETUP simulator-report)
set_tests_properties(shared-api-consumer PROPERTIES FIXTURES_REQUIRED simulator-report)

# The receiver's published contracts must be readable by a program that is not the
# receiver. This consumer links the shared contract and wire libraries only; it would
# fail to compile if either contract needed a receiver header.
add_executable(atlas-receiver-consumer tests/contracts/receiver_consumer.cpp)
target_link_libraries(atlas-receiver-consumer PRIVATE atlas::config atlas::trace)
atlas_target(atlas-receiver-consumer)
if(BUILD_TESTING)
  add_test(NAME shared-receiver-consumer COMMAND atlas-receiver-consumer
    "${PROJECT_SOURCE_DIR}/scenarios/catalog-contract-v2/publisher/receiver-binding.json")
  set_tests_properties(shared-receiver-consumer PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
endif()
if(CMAKE_BUILD_TYPE STREQUAL "Fuzz")
  add_executable(fuzz-wire tests/fuzz/wire.cpp)
  target_link_libraries(fuzz-wire PRIVATE atlas::trace)
  atlas_target(fuzz-wire)
  target_compile_options(fuzz-wire PRIVATE -fsanitize=fuzzer,address,undefined)
  target_link_options(fuzz-wire PRIVATE -fsanitize=fuzzer,address,undefined)
  foreach(library atlas_operational atlas_wire atlas_trace)
    target_compile_options(${library} PRIVATE -fsanitize=fuzzer-no-link)
  endforeach()
endif()

# Engine correction ownership remains downstream of shared wire contracts and separate from marketlab.
# Ledger/risk (docs/specs/ledger-risk.md) extends the same target: one core-owned financial
# state staged through FinancialPort, reusing correction accounting rather than a new package.
add_library(atlas_execution core/src/execution/correction_accounting.cpp core/src/execution/gateway_recovery.cpp
  core/src/execution/financial_policy.cpp core/src/execution/risk.cpp
  core/src/execution/reservations.cpp core/src/execution/liquidity.cpp
  core/src/execution/ledger.cpp)
add_library(atlas::execution ALIAS atlas_execution)
target_include_directories(atlas_execution SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
target_link_libraries(atlas_execution PUBLIC atlas::wire)
atlas_target(atlas_execution)
if(BUILD_TESTING)
  add_executable(correction-accounting-tests tests/contracts/correction_accounting.cpp)
  target_link_libraries(correction-accounting-tests PRIVATE atlas::execution atlas::queues)
  target_compile_definitions(correction-accounting-tests PRIVATE ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  atlas_target(correction-accounting-tests)
  add_test(NAME correction-accounting COMMAND correction-accounting-tests)
  # Ledger/risk transition, reservation, envelope and liquidity tests (no marketlab linkage).
  add_executable(ledger-risk-tests tests/execution/ledger_risk.cpp)
  target_link_libraries(ledger-risk-tests PRIVATE atlas::execution atlas::queues)
  target_compile_definitions(ledger-risk-tests PRIVATE ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  atlas_target(ledger-risk-tests)
  add_test(NAME ledger-risk COMMAND ledger-risk-tests)
  # Probe that evaluates oracle-generated cases; the Python oracle never calls production code.
  add_executable(ledger-risk-probe tests/execution/ledger_risk_probe.cpp)
  target_link_libraries(ledger-risk-probe PRIVATE atlas::execution)
  target_include_directories(ledger-risk-probe SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/json/include")
  target_compile_definitions(ledger-risk-probe PRIVATE ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  atlas_target(ledger-risk-probe)
  add_test(NAME ledger-risk-reference COMMAND "${Python3_EXECUTABLE}" -m unittest discover -s tests/reference -p test_ledger_risk.py -v)
  set_tests_properties(ledger-risk-reference PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    ENVIRONMENT "ATLAS_BUILD=${PROJECT_BINARY_DIR}")
endif()

# FinancialPortV1 production adapter. The canonical seam header is owned by the core/OMS
# workstream (execution/include/atlas/execution/financial_port.hpp) and is never copied here.
# The adapter builds only when that header is available: in-tree after integration, or via an
# explicit -DATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE=<dir> compatibility configuration. Without
# it the standalone build above is unchanged.
set(ATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE "" CACHE PATH
  "Directory containing atlas/execution/financial_port.hpp (core/OMS canonical seam)")
if(NOT ATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE AND
   EXISTS "${PROJECT_SOURCE_DIR}/execution/include/atlas/execution/financial_port.hpp")
  set(ATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE "${PROJECT_SOURCE_DIR}/execution/include")
endif()
if(ATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE)
  if(NOT EXISTS "${ATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE}/atlas/execution/financial_port.hpp")
    message(FATAL_ERROR "ATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE has no atlas/execution/financial_port.hpp")
  endif()
  add_library(atlas_ledger_financial_port core/src/execution/ledger_financial_port.cpp)
  add_library(atlas::ledger_financial_port ALIAS atlas_ledger_financial_port)
  target_include_directories(atlas_ledger_financial_port PUBLIC "${ATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE}")
  target_link_libraries(atlas_ledger_financial_port PUBLIC atlas::execution)
  atlas_target(atlas_ledger_financial_port)
  if(BUILD_TESTING)
    add_executable(ledger-financial-port-tests tests/execution/ledger_financial_port.cpp)
    target_link_libraries(ledger-financial-port-tests PRIVATE atlas::ledger_financial_port atlas::queues)
    target_compile_definitions(ledger-financial-port-tests PRIVATE ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    atlas_target(ledger-financial-port-tests)
    add_test(NAME ledger-financial-port COMMAND ledger-financial-port-tests)
  endif()
endif()

# The independent exchange simulator links only the shared contract and wire libraries.
add_subdirectory(marketlab)

# V2 pure contracts are tested independently from simulator runtime qualification.
if(BUILD_TESTING)
  add_executable(catalog-v2-contract-tests tests/shared/catalog_v2.cpp)
  target_link_libraries(catalog-v2-contract-tests PRIVATE atlas::operational atlas::queues)
  atlas_target(catalog-v2-contract-tests)
  add_test(NAME catalog-v2-contracts COMMAND catalog-v2-contract-tests)
  # Proposed atlas-scenario/2 under the v3 owning contract, over run-time derived bundles.
  add_executable(scenario-v2-contract-tests tests/shared/scenario_v2.cpp)
  target_link_libraries(scenario-v2-contract-tests PRIVATE atlas::config)
  target_include_directories(scenario-v2-contract-tests SYSTEM PRIVATE
    "${ATLAS_TOOLCHAIN}/json/include" "${ATLAS_TOOLCHAIN}/boost")
  target_compile_definitions(scenario-v2-contract-tests PRIVATE ATLAS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  atlas_target(scenario-v2-contract-tests)
  add_test(NAME shared-scenario-v2 COMMAND scenario-v2-contract-tests)
  add_test(NAME catalog-v2-corpus COMMAND "${Python3_EXECUTABLE}" tools/check_contracts --build "${PROJECT_BINARY_DIR}" --corpus catalog-contract-v2)
  set_tests_properties(catalog-v2-corpus PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
endif()

# HTTP/SSE API adapter (single-threaded Boost.Beast reactor + SPSC descriptors).
# Threads is looked up here, outside the test block above, so that configuring with
# BUILD_TESTING=OFF (the deploy/demo image) still resolves Threads::Threads.
find_package(Threads REQUIRED)
add_library(atlas_api core/src/api/server.cpp)
add_library(atlas::api ALIAS atlas_api)
target_include_directories(atlas_api SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/boost" "${ATLAS_TOOLCHAIN}/json/include")
target_link_libraries(atlas_api PUBLIC atlas::operational atlas::queues Threads::Threads)
atlas_target(atlas_api)
if(BUILD_TESTING)
  add_executable(api-adapter-tests tests/api/api_adapter_tests.cpp)
  target_include_directories(api-adapter-tests SYSTEM PRIVATE "${ATLAS_TOOLCHAIN}/boost" "${ATLAS_TOOLCHAIN}/json/include")
  target_link_libraries(api-adapter-tests PRIVATE atlas::api)
  atlas_target(api-adapter-tests)
  add_test(NAME api-adapter COMMAND api-adapter-tests)
endif()
# The engine market-data receiver is downstream of the shared contract/wire libraries
# and strictly independent of marketlab: tests may launch that simulator as a separate
# process, but no receiver library includes its headers or links its targets.
add_subdirectory(market_data)

# The engine core runtime/OMS consumes finance and gateway interfaces only; it links no
# marketlab target and creates no ledger or socket authority.
add_subdirectory(execution)

# Denomination planner: a pure PlannerPort implementation over core PlanningJobs; it
# links the core runtime seam and ledger fee arithmetic only, never a socket or ledger owner.
add_subdirectory(planner)

# The ticker plant consumes receiver publications and shared contracts only; it is
# downstream of market_data and links no simulator, OMS, risk or gateway target.
add_subdirectory(implied)

# Order matters: execution/order_gateway builds its real-core boundary suite only when
# the atlas::core_runtime target already exists, so it follows execution/.
# Shared engine reactor host (one io_context thread for engine transport services) and
# the engine-side order gateway client. Both are independent of marketlab: tests drive
# an in-process scripted LAB peer, never the simulator's libraries.
add_subdirectory(engine_io)
add_subdirectory(execution/order_gateway)

# Engine host (atlas-engine): composes receiver, ticker, core, ledger adapter, gateway and
# planner worker. Last, because it consumes every target above.
add_subdirectory(engine)
