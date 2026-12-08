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

# Shared CMake bootstrap for AGDK host unit test projects.
# Sets ANDROID_GTEST_DIR, AGDK_PREBUILTS_DIR, AGDK_HOST_JNI_INCLUDE_DIRS,
# and AGDK_HOST_HAS_TSAN, configures Threads and GTest, and defines
# agdk_enable_host_coverage(target) for opt-in per-target coverage flags.

foreach(repo_root_rel "../../.." "../../../.." "../../../../..")
  if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/${repo_root_rel}/external/googletest")
    set(ANDROID_GTEST_DIR "${CMAKE_CURRENT_LIST_DIR}/${repo_root_rel}/external/googletest")
    break()
  endif()
endforeach()

find_package(Threads REQUIRED)

if(ANDROID_GTEST_DIR)
  set(BUILD_GMOCK OFF)
  set(INSTALL_GTEST OFF)
  add_subdirectory("${ANDROID_GTEST_DIR}" googletest-build)
else()
  # Without the AOSP checkout around gamesdk, use an installed googletest,
  # such as the one from `brew install googletest`.
  find_package(GTest REQUIRED)
endif()

function(agdk_enable_host_coverage target)
  if(AGDK_ENABLE_COVERAGE)
    target_compile_options(${target} PRIVATE --coverage -O0 -g -Wno-error)
    target_link_options(${target} PRIVATE --coverage)
  endif()
endfunction()

if(DEFINED ENV{PREBUILTS_DIR} AND EXISTS "$ENV{PREBUILTS_DIR}")
  set(AGDK_PREBUILTS_DIR "$ENV{PREBUILTS_DIR}")
else()
  foreach(repo_root_rel "../../.." "../../../.." "../../../../..")
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/${repo_root_rel}/prebuilts")
      set(AGDK_PREBUILTS_DIR "${CMAKE_CURRENT_LIST_DIR}/${repo_root_rel}/prebuilts")
      break()
    endif()
  endforeach()
endif()

if(APPLE)
  set(AGDK_HOST_JDK_ARCHS darwin-arm64 darwin-x86)
  set(AGDK_HOST_JNI_MD_DIR darwin)
elseif(WIN32)
  set(AGDK_HOST_JDK_ARCHS windows-x86)
  set(AGDK_HOST_JNI_MD_DIR win32)
else()
  set(AGDK_HOST_JDK_ARCHS linux-x86)
  set(AGDK_HOST_JNI_MD_DIR linux)
endif()

set(AGDK_HOST_JNI_INCLUDE_DIRS)
if(AGDK_PREBUILTS_DIR)
  foreach(jdk_ver jdk21 jdk17)
    foreach(jdk_arch ${AGDK_HOST_JDK_ARCHS})
      set(jdk_inc "${AGDK_PREBUILTS_DIR}/jdk/${jdk_ver}/${jdk_arch}/include")
      if(EXISTS "${jdk_inc}/jni.h")
        set(AGDK_HOST_JNI_INCLUDE_DIRS "${jdk_inc}" "${jdk_inc}/${AGDK_HOST_JNI_MD_DIR}")
        break()
      endif()
    endforeach()
    if(AGDK_HOST_JNI_INCLUDE_DIRS)
      break()
    endif()
  endforeach()
endif()
if(NOT AGDK_HOST_JNI_INCLUDE_DIRS)
  find_package(JNI REQUIRED)
  set(AGDK_HOST_JNI_INCLUDE_DIRS ${JNI_INCLUDE_DIRS})
endif()

include(CheckCXXSourceCompiles)
include(CMakePushCheckState)

if(UNIX)
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_FLAGS "-fsanitize=thread")
  set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=thread")
  check_cxx_source_compiles("int main() { return 0; }" AGDK_HOST_HAS_TSAN)
  cmake_pop_check_state()
endif()
