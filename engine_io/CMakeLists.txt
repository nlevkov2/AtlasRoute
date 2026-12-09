# Shared engine market/order I/O reactor host (docs/specs/order-gateway-client.md §4.2).
#
# Purpose and ownership
#   atlas_engine_io owns the single engine I/O context/thread, the bounded service pump,
#   coalesced wakes and the staged quiesce/close/retire stop. Joint receiver/integration
#   ownership: the receiver adopts it through a separately reviewed borrowed-host
#   construction route (integration dependency G1); the order gateway attaches today.
#
# Dependencies
#   Boost.Asio headers from the pinned toolchain only (via atlas::queues' include path)
#   and Threads. No receiver, gateway, OMS or marketlab target is linked.
add_library(atlas_engine_io src/host.cpp)
add_library(atlas::engine_io ALIAS atlas_engine_io)
target_include_directories(atlas_engine_io PUBLIC include)
target_include_directories(atlas_engine_io SYSTEM PUBLIC "${ATLAS_TOOLCHAIN}/boost")
find_package(Threads REQUIRED)
target_link_libraries(atlas_engine_io PUBLIC Threads::Threads)
atlas_target(atlas_engine_io)

if(BUILD_TESTING)
  # Each public header compiles on its own.
  file(GLOB engine_io_headers CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/include/atlas/engine_io/*.hpp")
  foreach(header IN LISTS engine_io_headers)
    get_filename_component(name "${header}" NAME_WE)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/header_engine_io_${name}.cpp"
      "#include <atlas/engine_io/${name}.hpp>\n")
    add_library(header-engine-io-${name} OBJECT "${CMAKE_CURRENT_BINARY_DIR}/header_engine_io_${name}.cpp")
    target_link_libraries(header-engine-io-${name} PRIVATE atlas::engine_io)
    atlas_target(header-engine-io-${name})
  endforeach()
endif()
