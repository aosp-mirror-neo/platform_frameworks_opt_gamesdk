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

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <unordered_map>

#include "game_activity_host_hooks.h"
#include "game_activity_host_internal.h"

namespace {

using game_activity_host::internal::CurrentTestEpoch;
using game_activity_host::internal::CurrentThreadEpoch;
using game_activity_host::internal::kNsPerMs;
using game_activity_host::internal::kNsPerSec;
using game_activity_host::internal::RealMonotonicNowNs;

constexpr uint64_t kInitialVirtualEpochNs = 1000ULL * kNsPerSec;
constexpr uint32_t kDefaultTimeScale = 1;

uint64_t TimespecToNs(const struct timespec& ts) {
    return static_cast<uint64_t>(ts.tv_sec) * kNsPerSec + static_cast<uint64_t>(ts.tv_nsec);
}

struct timespec NsToTimespec(uint64_t ns) {
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(ns / kNsPerSec);
    ts.tv_nsec = static_cast<long>(ns % kNsPerSec);
    return ts;
}

// Purely monotonic virtual clock: advances only via AdvanceVirtualClockMs and
// when game_activity_host_pthread_cond_timedwait times out to its deadline.
struct VirtualClockState {
    std::mutex mutex;
    uint32_t wait_scale = kDefaultTimeScale;
    uint64_t virtual_now_ns = kInitialVirtualEpochNs;
    int timed_wait_timeout_count = 0;
};

VirtualClockState& GetVirtualClockState() {
    static auto* const state = new VirtualClockState();
    return *state;
}

struct TimedWaitTracker {
    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_map<pthread_cond_t*, int> active_waiters;
    std::unordered_map<uint64_t, int> active_untimed_waiters;
    bool cancelled = false;
};

TimedWaitTracker& GetTimedWaitTracker() {
    static auto* const tracker = new TimedWaitTracker();
    return *tracker;
}

uint64_t VirtualNowNs() {
    auto& state = GetVirtualClockState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.virtual_now_ns;
}

} // namespace

extern "C" {

int game_activity_host_clock_gettime(clockid_t clock_id, struct timespec* tp) {
    if (tp == nullptr) {
        errno = EFAULT;
        return -1;
    }
    if (clock_id != CLOCK_MONOTONIC) {
        return clock_gettime(clock_id, tp);
    }
    *tp = NsToTimespec(VirtualNowNs());
    return 0;
}

int game_activity_host_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
                                              const struct timespec* abstime) {
    if (abstime == nullptr) {
        return EINVAL;
    }
    const uint64_t virtual_deadline_ns = TimespecToNs(*abstime);
    uint64_t virtual_enter_ns = 0;
    uint32_t wait_scale = kDefaultTimeScale;
    {
        auto& state = GetVirtualClockState();
        std::lock_guard<std::mutex> lock(state.mutex);
        virtual_enter_ns = state.virtual_now_ns;
        wait_scale = state.wait_scale;
        if (virtual_deadline_ns <= virtual_enter_ns) {
            state.timed_wait_timeout_count++;
            return ETIMEDOUT;
        }
    }
    const uint64_t virtual_remaining_ns = virtual_deadline_ns - virtual_enter_ns;
    const uint64_t real_remaining_ns =
            (virtual_remaining_ns + static_cast<uint64_t>(wait_scale) - 1ULL) /
            static_cast<uint64_t>(wait_scale);
    const struct timespec real_deadline = NsToTimespec(RealMonotonicNowNs() + real_remaining_ns);

    {
        auto& tracker = GetTimedWaitTracker();
        std::lock_guard<std::mutex> lock(tracker.mutex);
        tracker.active_waiters[cond]++;
        tracker.cv.notify_all();
    }

    const int rc = pthread_cond_timedwait(cond, mutex, &real_deadline);

    {
        auto& tracker = GetTimedWaitTracker();
        std::lock_guard<std::mutex> lock(tracker.mutex);
        auto it = tracker.active_waiters.find(cond);
        if (it != tracker.active_waiters.end() && --it->second <= 0) {
            tracker.active_waiters.erase(it);
        }
    }

    if (rc == ETIMEDOUT) {
        auto& state = GetVirtualClockState();
        std::lock_guard<std::mutex> lock(state.mutex);
        state.timed_wait_timeout_count++;
        if (state.virtual_now_ns < virtual_deadline_ns) {
            state.virtual_now_ns = virtual_deadline_ns;
        }
    }
    return rc;
}

int game_activity_host_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex) {
    const uint64_t epoch = CurrentThreadEpoch();
    {
        auto& tracker = GetTimedWaitTracker();
        std::lock_guard<std::mutex> lock(tracker.mutex);
        tracker.active_untimed_waiters[epoch]++;
        tracker.cv.notify_all();
    }

    const int rc = pthread_cond_wait(cond, mutex);

    {
        auto& tracker = GetTimedWaitTracker();
        std::lock_guard<std::mutex> lock(tracker.mutex);
        auto it = tracker.active_untimed_waiters.find(epoch);
        if (it != tracker.active_untimed_waiters.end() && --it->second <= 0) {
            tracker.active_untimed_waiters.erase(it);
        }
        tracker.cv.notify_all();
    }
    return rc;
}

} // extern "C"

namespace game_activity_host {

namespace internal {

void ResetClockState() {
    {
        auto& state = GetVirtualClockState();
        std::lock_guard<std::mutex> lock(state.mutex);
        state.wait_scale = kDefaultTimeScale;
        state.virtual_now_ns = kInitialVirtualEpochNs;
        state.timed_wait_timeout_count = 0;
    }
    {
        auto& tracker = GetTimedWaitTracker();
        std::lock_guard<std::mutex> lock(tracker.mutex);
        tracker.cancelled = false;
    }
}

} // namespace internal

void SetTimeScale(uint32_t scale) {
    if (scale == 0) {
        abort();
    }
    auto& state = GetVirtualClockState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.wait_scale = scale;
}

double VirtualNowMs() {
    return static_cast<double>(VirtualNowNs()) / static_cast<double>(kNsPerMs);
}

void AdvanceVirtualClockMs(double virtual_ms) {
    if (virtual_ms <= 0.0) {
        return;
    }
    const uint64_t delta_ns = static_cast<uint64_t>(virtual_ms * static_cast<double>(kNsPerMs));
    auto& state = GetVirtualClockState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.virtual_now_ns += delta_ns;
}

int GetTimedWaitTimeoutCount() {
    auto& state = GetVirtualClockState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.timed_wait_timeout_count;
}

bool WaitForCondTimedWaitEntry(pthread_cond_t* cond, int timeout_real_ms) {
    if (cond == nullptr) {
        return false;
    }
    auto& tracker = GetTimedWaitTracker();
    std::unique_lock<std::mutex> lock(tracker.mutex);
    bool entered = false;
    tracker.cv.wait_for(lock, std::chrono::milliseconds(timeout_real_ms), [&]() {
        auto it = tracker.active_waiters.find(cond);
        if (it != tracker.active_waiters.end() && it->second > 0) {
            entered = true;
            return true;
        }
        return tracker.cancelled;
    });
    return entered;
}

bool WaitForUntimedCondWaitCount(int min_waiters, int timeout_real_ms) {
    if (min_waiters <= 0) {
        return true;
    }
    const uint64_t epoch = CurrentTestEpoch();
    auto& tracker = GetTimedWaitTracker();
    std::unique_lock<std::mutex> lock(tracker.mutex);
    bool reached = false;
    tracker.cv.wait_for(lock, std::chrono::milliseconds(timeout_real_ms), [&]() {
        if (tracker.cancelled) {
            return true;
        }
        auto it = tracker.active_untimed_waiters.find(epoch);
        if (it != tracker.active_untimed_waiters.end() && it->second >= min_waiters) {
            reached = true;
            return true;
        }
        return false;
    });
    return reached;
}

void CancelTimedWaitObservers() {
    auto& tracker = GetTimedWaitTracker();
    std::lock_guard<std::mutex> lock(tracker.mutex);
    tracker.cancelled = true;
    tracker.cv.notify_all();
}

} // namespace game_activity_host
