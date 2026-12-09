# ghimera-native: the one collector's native core (docs/NATIVE.md).
# TAIPAN native conventions (native/BUILD.md there): CMake >= 3.20, Ninja, -Wall -Wextra,
# a sanitizer option, ctest. C++20 (not TAIPAN's C++17) for std::chrono time zones.
cmake_minimum_required(VERSION 3.20)
project(ghimera_native LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(GHN_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
option(GHN_IMPERSONATE "Link libcurl-impersonate (a real browser's TLS/HTTP2 fingerprint)" OFF)
set(GHN_IMPERSONATE_DIR "" CACHE PATH "Directory holding libcurl-impersonate.so and include/")

if(GHN_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBXML2 REQUIRED IMPORTED_TARGET libxml-2.0)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(PCRE2 REQUIRED IMPORTED_TARGET libpcre2-8)
pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib)
pkg_check_modules(OPENSSL REQUIRED IMPORTED_TARGET libcrypto)
find_package(Threads REQUIRED)

add_library(ghn_core STATIC
  src/json.cpp src/util.cpp src/rx.cpp src/url.cpp src/schedule.cpp src/spec.cpp src/dates.cpp
  src/html.cpp src/state.cpp src/policy.cpp src/fetch.cpp src/pace.cpp src/forum.cpp src/item.cpp
  src/sink.cpp src/runner.cpp src/worker.cpp)
target_include_directories(ghn_core PUBLIC src)
target_link_libraries(ghn_core PUBLIC PkgConfig::LIBXML2 PkgConfig::SQLITE3 PkgConfig::PCRE2 PkgConfig::ZLIB
  PkgConfig::OPENSSL Threads::Threads)

if(GHN_IMPERSONATE)
  if(NOT GHN_IMPERSONATE_DIR)
    message(FATAL_ERROR "GHN_IMPERSONATE needs GHN_IMPERSONATE_DIR (libcurl-impersonate release directory)")
  endif()
  target_include_directories(ghn_core PUBLIC ${GHN_IMPERSONATE_DIR}/include)
  target_compile_definitions(ghn_core PUBLIC GHN_IMPERSONATE=1)
  target_link_libraries(ghn_core PUBLIC ${GHN_IMPERSONATE_DIR}/libcurl-impersonate.so)
  # the build finds the release directory; an installed bundle finds lib/ beside bin/
  set(CMAKE_BUILD_RPATH "${GHN_IMPERSONATE_DIR};\$ORIGIN/../lib")
else()
  pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
  target_link_libraries(ghn_core PUBLIC PkgConfig::CURL)
endif()

add_executable(ghimera-native src/main.cpp)
target_link_libraries(ghimera-native PRIVATE ghn_core)

enable_testing()
add_executable(ghn_tests tests/test_main.cpp tests/test_core.cpp tests/test_runner.cpp tests/test_forum.cpp
  tests/test_sink.cpp)
target_link_libraries(ghn_tests PRIVATE ghn_core)
target_compile_definitions(ghn_tests PRIVATE GHN_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
add_test(NAME ghn_tests COMMAND ghn_tests)
