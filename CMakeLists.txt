cmake_minimum_required(VERSION 3.22)
project(uber_lite LANGUAGES CXX VERSION 0.1.0)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(UL_BUILD_SERVER "Build the Drogon server and simulator" ON)
option(UL_BUILD_TESTS  "Build unit tests" ON)
set(UL_SANITIZE "none" CACHE STRING "Sanitizer: none|address|thread|undefined")

add_compile_options(-Wall -Wextra -Wno-unused-parameter)
if(UL_SANITIZE STREQUAL "address")
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
elseif(UL_SANITIZE STREQUAL "thread")
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
elseif(UL_SANITIZE STREQUAL "undefined")
  add_compile_options(-fsanitize=undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=undefined)
endif()
# Keep frame pointers in all builds so `perf record -g` gives good flame graphs.
add_compile_options(-fno-omit-frame-pointer)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
# Ubuntu's libh3-dev ships a broken CMake config (it references a missing
# /usr/lib/bin/h3 binary), so we locate the library directly.
find_path(H3_INCLUDE_DIR h3api.h PATH_SUFFIXES h3 REQUIRED)  # Ubuntu: /usr/include, upstream: include/h3
find_library(H3_LIBRARY NAMES h3 REQUIRED)
add_library(h3_lib INTERFACE)
target_include_directories(h3_lib INTERFACE ${H3_INCLUDE_DIR})
target_link_libraries(h3_lib INTERFACE ${H3_LIBRARY})

# ---- optional: liburing (io_uring) and lz4 ----
find_package(PkgConfig)
if(PkgConfig_FOUND)
  pkg_check_modules(URING IMPORTED_TARGET liburing)
  pkg_check_modules(LZ4 IMPORTED_TARGET liblz4)
  pkg_check_modules(JSONCPP REQUIRED IMPORTED_TARGET jsoncpp)
endif()

# ---------------------------------------------------------------------------
# ul_core: everything that does not need the web framework (unit-testable)
# ---------------------------------------------------------------------------
add_library(ul_core STATIC
  src/core/auth/jwt.cpp
  src/core/auth/revocation.cpp
  src/core/concurrency/ebr.cpp
  src/core/geo/geo_index.cpp
  src/core/geo/road_graph.cpp
  src/core/matching/assignment.cpp
  src/core/observability/metrics.cpp
  src/core/pricing/surge.cpp
  src/core/storage/crc32c.cpp
  src/core/storage/trace_format.cpp
  src/core/storage/trace_archiver.cpp
)
target_include_directories(ul_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ul_core PUBLIC h3_lib Threads::Threads OpenSSL::Crypto PkgConfig::JSONCPP)
if(URING_FOUND)
  target_compile_definitions(ul_core PUBLIC UL_HAVE_URING=1)
  target_link_libraries(ul_core PUBLIC PkgConfig::URING)
  message(STATUS "io_uring: enabled (liburing ${URING_VERSION})")
else()
  message(STATUS "io_uring: liburing not found, trace archiver uses pwrite()")
endif()
if(LZ4_FOUND)
  target_compile_definitions(ul_core PUBLIC UL_HAVE_LZ4=1)
  target_link_libraries(ul_core PUBLIC PkgConfig::LZ4)
  message(STATUS "lz4: enabled")
endif()

add_executable(trace_reader tools/trace_reader.cpp)
target_link_libraries(trace_reader PRIVATE ul_core)

add_executable(bench_core tools/bench_core.cpp)
target_link_libraries(bench_core PRIVATE ul_core)

# Optional: road graph builder (needs libosmium: apt install libosmium2-dev libprotozero-dev libbz2-dev libexpat1-dev)
find_path(OSMIUM_INCLUDE_DIR osmium/osm.hpp)
find_package(BZip2 QUIET)
find_package(EXPAT QUIET)
find_package(ZLIB QUIET)
if(OSMIUM_INCLUDE_DIR AND BZIP2_FOUND AND EXPAT_FOUND AND ZLIB_FOUND)
  add_executable(build_road_graph tools/build_road_graph.cpp)
  target_include_directories(build_road_graph PRIVATE ${OSMIUM_INCLUDE_DIR})
  target_link_libraries(build_road_graph PRIVATE ul_core BZip2::BZip2 EXPAT::EXPAT ZLIB::ZLIB Threads::Threads)
  message(STATUS "libosmium found: building build_road_graph")
else()
  message(STATUS "libosmium not found: build_road_graph skipped (only needed to build data/roads.bin)")
endif()

# ---------------------------------------------------------------------------
# Server + simulator (Drogon)
# ---------------------------------------------------------------------------
if(UL_BUILD_SERVER)
  find_package(Drogon CONFIG REQUIRED)
  add_executable(uberlite_server
    src/server/main.cpp
    src/server/app.cpp
    src/server/http_api.cpp
    src/server/ws_driver.cpp
    src/server/ws_rider.cpp
    src/server/dispatcher.cpp
    src/server/trip_repo.cpp
    src/server/background.cpp
    src/server/recovery.cpp
    src/server/auth.cpp
    src/server/auth_api.cpp
    src/server/cluster.cpp
  )
  target_link_libraries(uberlite_server PRIVATE ul_core Drogon::Drogon)

  add_executable(uberlite_sim sim/simulator.cpp)
  target_link_libraries(uberlite_sim PRIVATE ul_core Drogon::Drogon)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(UL_BUILD_TESTS)
  find_package(GTest REQUIRED)
  enable_testing()
  add_executable(ul_tests
    tests/test_state_machine.cpp
    tests/test_pricing.cpp
    tests/test_concurrency.cpp
    tests/test_geo.cpp
    tests/test_storage.cpp
    tests/test_histogram.cpp
    tests/test_matching.cpp
    tests/test_auth.cpp
    tests/test_assignment.cpp
    tests/test_road_graph.cpp
    tests/test_shard_map.cpp
  )
  target_link_libraries(ul_tests PRIVATE ul_core GTest::gtest GTest::gtest_main)
  target_compile_definitions(ul_tests PRIVATE UL_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  include(GoogleTest)
  gtest_discover_tests(ul_tests DISCOVERY_TIMEOUT 30)
endif()
