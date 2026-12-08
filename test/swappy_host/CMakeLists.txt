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

project(swappy_host_test CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include("${CMAKE_CURRENT_SOURCE_DIR}/../common/host_test_common.cmake")

set(SWAPPY_HOST_VULKAN_INCLUDE_DIR)
if(AGDK_PREBUILTS_DIR)
  foreach(ndk_ver r23 r21 r20)
    if(EXISTS "${AGDK_PREBUILTS_DIR}/ndk/${ndk_ver}/sources/third_party/vulkan/src/include/vulkan/vulkan.h")
      set(SWAPPY_HOST_VULKAN_INCLUDE_DIR
        "${AGDK_PREBUILTS_DIR}/ndk/${ndk_ver}/sources/third_party/vulkan/src/include")
      break()
    endif()
  endforeach()
endif()
if(NOT SWAPPY_HOST_VULKAN_INCLUDE_DIR)
  find_package(Vulkan REQUIRED)
  set(SWAPPY_HOST_VULKAN_INCLUDE_DIR ${Vulkan_INCLUDE_DIRS})
endif()

include_directories(
  ../../games-frame-pacing/common
  ../../games-frame-pacing/vulkan
  ../../include
  ../../src/common
  ../../test/common
)
include_directories(SYSTEM
  ${AGDK_HOST_JNI_INCLUDE_DIRS}
  ${SWAPPY_HOST_VULKAN_INCLUDE_DIR}
)

set(SWAPPY_HOST_COMMON_SOURCES
  swappy_host_test.cpp
  choreographerfilter_test.cpp
  choreographertimer_test.cpp
  classicpacingimpl_test.cpp
  clock_test.cpp
  displayratecontroller_test.cpp
  framedurations_test.cpp
  framestatistics_test.cpp
  pacingsim_test.cpp
  refreshperiodset_test.cpp
  swapintervalladder_test.cpp
  swappy_c_test.cpp
  swappycommon_test.cpp
  swappyvk_host_test.cpp
  jniutil_test.cpp
  jniutil_no_dex_test.cpp
  scoped_jni_env_test.cpp
  ../../games-frame-pacing/common/CPUTracer.cpp
  ../../games-frame-pacing/common/ChoreographerFilter.cpp
  ../../games-frame-pacing/common/FrameStatistics.cpp
  ../../games-frame-pacing/common/Settings.cpp
  ../../games-frame-pacing/common/SwappyCommon.cpp
  ../../games-frame-pacing/common/Thread.cpp
  ../../games-frame-pacing/common/swappy_c.cpp
  ../../games-frame-pacing/vulkan/SwappyVk.cpp
  ../../games-frame-pacing/vulkan/SwappyVkBase.cpp
  ../../games-frame-pacing/vulkan/SwappyVkFallback.cpp
  ../../games-frame-pacing/vulkan/SwappyVkGoogleDisplayTiming.cpp
  ../../games-frame-pacing/vulkan/swappyVk_c.cpp
)

set(SWAPPY_HOST_TEST_SOURCES
  ${SWAPPY_HOST_COMMON_SOURCES}
  ../common/trace_test.cpp
  cputracer_test.cpp
  swappy_trace_test.cpp
  swappycommon_trace_test.cpp
)

set(SWAPPY_HOST_TRACE_OFF_TEST_SOURCES
  ${SWAPPY_HOST_COMMON_SOURCES}
  ../common/trace_off_test.cpp
  swappy_trace_off_test.cpp
)

set(SWAPPY_HOST_TEST_LIBS
  GTest::gtest
  GTest::gtest_main
  Threads::Threads
  ${CMAKE_DL_LIBS}
)

cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_FLAGS "-Wthread-safety -Werror=thread-safety -D_LIBCPP_ENABLE_THREAD_SAFETY_ANNOTATIONS")
check_cxx_source_compiles("
  #include <mutex>
  struct S { std::mutex m; int x __attribute__((guarded_by(m))) = 0; };
  int main() { S s; std::lock_guard<std::mutex> l(s.m); return s.x; }
" SWAPPY_HAS_THREAD_SAFETY)
cmake_pop_check_state()

set(SWAPPY_HOST_TEST_COMPILE_OPTIONS)
set(SWAPPY_HOST_TEST_COMPILE_DEFINITIONS)
if(SWAPPY_HAS_THREAD_SAFETY)
  list(APPEND SWAPPY_HOST_TEST_COMPILE_OPTIONS -Wthread-safety)
  if(NOT AGDK_ENABLE_COVERAGE)
    list(APPEND SWAPPY_HOST_TEST_COMPILE_OPTIONS -Werror=thread-safety)
  endif()
  list(APPEND SWAPPY_HOST_TEST_COMPILE_DEFINITIONS _LIBCPP_ENABLE_THREAD_SAFETY_ANNOTATIONS)
endif()

enable_testing()
include(GoogleTest)

add_executable(swappy_host_test ${SWAPPY_HOST_TEST_SOURCES})
target_compile_options(swappy_host_test PRIVATE ${SWAPPY_HOST_TEST_COMPILE_OPTIONS})
target_compile_definitions(swappy_host_test PRIVATE ${SWAPPY_HOST_TEST_COMPILE_DEFINITIONS})
target_link_libraries(swappy_host_test ${SWAPPY_HOST_TEST_LIBS})
agdk_enable_host_coverage(swappy_host_test)
gtest_discover_tests(swappy_host_test PROPERTIES TIMEOUT 10)

add_executable(swappy_host_trace_off_test ${SWAPPY_HOST_TRACE_OFF_TEST_SOURCES})
target_compile_options(swappy_host_trace_off_test PRIVATE ${SWAPPY_HOST_TEST_COMPILE_OPTIONS})
target_compile_definitions(swappy_host_trace_off_test PRIVATE ${SWAPPY_HOST_TEST_COMPILE_DEFINITIONS} AGDK_TRACE=0)
target_link_libraries(swappy_host_trace_off_test ${SWAPPY_HOST_TEST_LIBS})
agdk_enable_host_coverage(swappy_host_trace_off_test)
gtest_discover_tests(swappy_host_trace_off_test TEST_PREFIX "trace_off." PROPERTIES TIMEOUT 10)

if(UNIX AND NOT AGDK_ENABLE_COVERAGE AND AGDK_HOST_HAS_TSAN)
  add_executable(swappy_host_tsan_test ${SWAPPY_HOST_TEST_SOURCES})
  target_compile_options(swappy_host_tsan_test PRIVATE
    ${SWAPPY_HOST_TEST_COMPILE_OPTIONS} -fsanitize=thread -g -O1)
  target_compile_definitions(swappy_host_tsan_test PRIVATE
    ${SWAPPY_HOST_TEST_COMPILE_DEFINITIONS})
  target_link_options(swappy_host_tsan_test PRIVATE -fsanitize=thread)
  target_link_libraries(swappy_host_tsan_test ${SWAPPY_HOST_TEST_LIBS})
  gtest_discover_tests(swappy_host_tsan_test TEST_PREFIX "tsan." PROPERTIES TIMEOUT 10)
endif()
