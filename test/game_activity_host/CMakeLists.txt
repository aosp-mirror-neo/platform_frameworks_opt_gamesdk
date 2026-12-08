#
# Copyright 2026 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

cmake_minimum_required(VERSION 3.18.1)

project(game_activity_host_test C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "game_activity_host_test requires Linux (eventfd and pthread_condattr_setclock)")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(CheckCCompilerFlag)

set(GAME_ACTIVITY_HOST_C_STD_FLAG)
check_c_compiler_flag("-std=gnu23" GAME_ACTIVITY_HAS_C_GNU23)
if(GAME_ACTIVITY_HAS_C_GNU23)
  set(GAME_ACTIVITY_HOST_C_STD_FLAG -std=gnu23)
else()
  check_c_compiler_flag("-std=gnu2x" GAME_ACTIVITY_HAS_C_GNU2X)
  if(GAME_ACTIVITY_HAS_C_GNU2X)
    set(GAME_ACTIVITY_HOST_C_STD_FLAG -std=gnu2x)
  else()
    set(GAME_ACTIVITY_HOST_C_STD_FLAG -std=gnu11)
  endif()
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/../common/host_test_common.cmake")

include_directories(
  "${CMAKE_CURRENT_SOURCE_DIR}/stubs"
  "${CMAKE_CURRENT_SOURCE_DIR}"
  ../../game-activity/prefab-src/modules/game-activity/include
  ../../include
  ../../src/common
)
include_directories(SYSTEM
  ${AGDK_HOST_JNI_INCLUDE_DIRS}
)

set(GAME_ACTIVITY_EVENTS_SOURCE
  game_activity_events_host_unit.cpp
)

set(GAME_ACTIVITY_HOST_SOURCES
  android_native_app_glue_host_unit.c
  ${GAME_ACTIVITY_EVENTS_SOURCE}
  game_activity_host_clock.cpp
  game_activity_host_faults.cpp
  game_activity_host_log.cpp
  game_activity_host_looper.cpp
  game_activity_host_stubs.cpp
  game_activity_host_test.cpp
  game_activity_anr_host_test.cpp
  game_activity_command_pipe_host_test.cpp
  game_activity_events_host_test.cpp
)

set_source_files_properties(android_native_app_glue_host_unit.c PROPERTIES
  COMPILE_OPTIONS "${GAME_ACTIVITY_HOST_C_STD_FLAG};-Wall"
)
set_source_files_properties(${GAME_ACTIVITY_EVENTS_SOURCE} PROPERTIES
  COMPILE_OPTIONS "-Wno-sign-compare;-Wno-missing-field-initializers"
)

set(GAME_ACTIVITY_HOST_CXX_WARNING_OPTIONS
  $<$<COMPILE_LANGUAGE:CXX>:-Wall>
  $<$<COMPILE_LANGUAGE:CXX>:-Wextra>
)

set(GAME_ACTIVITY_HOST_TEST_LIBS
  GTest::gtest
  GTest::gtest_main
  Threads::Threads
)

enable_testing()
include(GoogleTest)

add_executable(game_activity_host_test ${GAME_ACTIVITY_HOST_SOURCES})
target_compile_options(game_activity_host_test PRIVATE ${GAME_ACTIVITY_HOST_CXX_WARNING_OPTIONS})
target_link_libraries(game_activity_host_test ${GAME_ACTIVITY_HOST_TEST_LIBS})
agdk_enable_host_coverage(game_activity_host_test)
# These test binaries (plain, TSan, and ASan) must be run through ctest for
# per-test process isolation rather than directly (unlike swappy_host_test),
# and without --gtest_repeat > 1, because LOGW_ONCE uses a process-wide static
# latch that is never reset within a process.
gtest_discover_tests(game_activity_host_test PROPERTIES TIMEOUT 30)

if(AGDK_HOST_HAS_TSAN)
  add_executable(game_activity_host_tsan_test ${GAME_ACTIVITY_HOST_SOURCES})
  target_compile_options(game_activity_host_tsan_test PRIVATE
    ${GAME_ACTIVITY_HOST_CXX_WARNING_OPTIONS} -fsanitize=thread -g -O1)
  target_link_options(game_activity_host_tsan_test PRIVATE -fsanitize=thread)
  target_link_libraries(game_activity_host_tsan_test ${GAME_ACTIVITY_HOST_TEST_LIBS})
  # Defer discovery to ctest so setarch -R covers both discovery and tests.
  # NDK 27 Clang 18 TSan fails under Linux 6.6+ ASLR during POST_BUILD.
  gtest_discover_tests(game_activity_host_tsan_test
    TEST_PREFIX "tsan."
    DISCOVERY_MODE PRE_TEST
    PROPERTIES
      TIMEOUT 30
      ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1")
endif()

# NDK 27 Linux x86_64 compiler-rt omits UBSan vptr handlers.
# Disable the vptr check in the probe and target so linking succeeds.
cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_FLAGS
  "-fsanitize=address,undefined -fno-sanitize=vptr -fno-sanitize-recover=undefined -fno-omit-frame-pointer")
set(CMAKE_REQUIRED_LINK_OPTIONS -fsanitize=address,undefined -fno-sanitize=vptr)
check_cxx_source_compiles("int main() { return 0; }" GAME_ACTIVITY_HAS_ASAN_UBSAN)
cmake_pop_check_state()

if(GAME_ACTIVITY_HAS_ASAN_UBSAN)
  add_executable(game_activity_host_asan_test ${GAME_ACTIVITY_HOST_SOURCES})
  target_compile_options(game_activity_host_asan_test PRIVATE
    ${GAME_ACTIVITY_HOST_CXX_WARNING_OPTIONS}
    -fsanitize=address,undefined -fno-sanitize=vptr -fno-sanitize-recover=undefined
    -fno-omit-frame-pointer -g -O1)
  target_link_options(game_activity_host_asan_test PRIVATE
    -fsanitize=address,undefined -fno-sanitize=vptr)
  target_link_libraries(game_activity_host_asan_test ${GAME_ACTIVITY_HOST_TEST_LIBS})
  set(GAME_ACTIVITY_ASAN_OPTIONS "detect_leaks=1:halt_on_error=1")
  set(GAME_ACTIVITY_UBSAN_OPTIONS "print_stacktrace=1:halt_on_error=1")
  gtest_discover_tests(game_activity_host_asan_test
    TEST_PREFIX "asan."
    TEST_LIST GAME_ACTIVITY_ASAN_TESTS
    PROPERTIES
      TIMEOUT 30)
  # gtest_discover_tests splits ';' inside PROPERTIES across multiple
  # unquoted list expansions in CMake 3.18-3.22; apply ENVIRONMENT to the
  # discovered TEST_LIST via a trailing include so both variables survive.
  set(GAME_ACTIVITY_ASAN_ENV_FILE
    "${CMAKE_CURRENT_BINARY_DIR}/game_activity_host_asan_env.cmake")
  file(WRITE "${GAME_ACTIVITY_ASAN_ENV_FILE}"
    "if(GAME_ACTIVITY_ASAN_TESTS)\n"
    "  set_tests_properties(\${GAME_ACTIVITY_ASAN_TESTS} PROPERTIES\n"
    "    ENVIRONMENT \"ASAN_OPTIONS=${GAME_ACTIVITY_ASAN_OPTIONS};UBSAN_OPTIONS=${GAME_ACTIVITY_UBSAN_OPTIONS}\")\n"
    "endif()\n")
  set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${GAME_ACTIVITY_ASAN_ENV_FILE}")
endif()
