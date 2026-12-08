/*
 * Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef GAME_ACTIVITY_HOST_INTERNAL_H
#define GAME_ACTIVITY_HOST_INTERNAL_H

#include <stdint.h>
#include <time.h>

#include <atomic>

namespace game_activity_host::internal {

inline constexpr uint64_t kNsPerMs = 1000000ULL;
inline constexpr uint64_t kNsPerSec = 1000000000ULL;

inline uint64_t RealMonotonicNowNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * kNsPerSec + static_cast<uint64_t>(ts.tv_nsec);
}

inline std::atomic<uint64_t>& TestEpochCounter() {
    static std::atomic<uint64_t> epoch{1};
    return epoch;
}

inline uint64_t CurrentTestEpoch() {
    return TestEpochCounter().load(std::memory_order_acquire);
}

inline void AdvanceTestEpoch() {
    TestEpochCounter().fetch_add(1, std::memory_order_acq_rel);
}

// Per-thread epoch tag set by ALooper_prepare and android_main so log and
// clock TUs stay independently linkable without referencing ALooper.
inline uint64_t& ThreadEpochSlot() {
    static thread_local uint64_t epoch = 0;
    return epoch;
}

inline uint64_t CurrentThreadEpoch() {
    const uint64_t epoch = ThreadEpochSlot();
    return epoch != 0 ? epoch : CurrentTestEpoch();
}

void ResetClockState();
void OnLooperCreated(uint64_t epoch);
void OnLooperDestroyed(uint64_t epoch);

} // namespace game_activity_host::internal

#endif // GAME_ACTIVITY_HOST_INTERNAL_H
