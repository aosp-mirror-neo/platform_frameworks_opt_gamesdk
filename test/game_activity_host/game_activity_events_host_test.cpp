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

#include <android/input.h>
#include <android/log.h>
#include <game-activity/GameActivityEvents.h>
#include <gtest/gtest.h>
#include <stdlib.h>
#include <string.h>

#include <climits>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "../../game-activity/prefab-src/modules/game-activity/src/game-activity/GameActivityEvents_internal.h"
#include "game_activity_host_hooks.h"

extern "C" bool game_activity_events_host_alloc_historical_buffers(GameActivityMotionEvent* event,
                                                                   size_t pointer_count,
                                                                   int history_size);

namespace {

using game_activity_host::ClearCapturedLogs;
using game_activity_host::CountCapturedLogs;
using game_activity_host::FaultMode;
using game_activity_host::GetMallocFaultTriggers;
using game_activity_host::InjectMallocFault;
using game_activity_host::ResetAllFaults;
using game_activity_host::ResetHostEnvironment;

class ScopedMotionEventDestroy {
public:
    explicit ScopedMotionEventDestroy(GameActivityMotionEvent* event) : event_(event) {}
    ScopedMotionEventDestroy(const ScopedMotionEventDestroy&) = delete;
    ScopedMotionEventDestroy& operator=(const ScopedMotionEventDestroy&) = delete;
    ~ScopedMotionEventDestroy() {
        GameActivityMotionEvent_destroy(event_);
    }

private:
    GameActivityMotionEvent* event_;
};

class GameActivityEventsHostTest : public ::testing::Test {
protected:
    void SetUp() override {
        ResetHostEnvironment();
        RestoreDefaultEnabledAxes();
    }

    void TearDown() override {
        RestoreDefaultEnabledAxes();
        ResetHostEnvironment();
    }

    static void RestoreDefaultEnabledAxes() {
        for (int32_t axis = 0; axis < GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT; ++axis) {
            if (axis == AMOTION_EVENT_AXIS_X || axis == AMOTION_EVENT_AXIS_Y) {
                GameActivityPointerAxes_enableAxis(axis);
            } else {
                GameActivityPointerAxes_disableAxis(axis);
            }
        }
    }
};

TEST_F(GameActivityEventsHostTest, MotionEventDestroyHandlesNullAndIsIdempotent) {
    GameActivityMotionEvent_destroy(nullptr);

    GameActivityMotionEvent event{};
    ScopedMotionEventDestroy cleanup(&event);
    ASSERT_TRUE(game_activity_events_host_alloc_historical_buffers(&event, 2, 3));
    ASSERT_NE(event.historicalAxisValues, nullptr);
    ASSERT_NE(event.historicalEventTimesMillis, nullptr);
    ASSERT_NE(event.historicalEventTimesNanos, nullptr);
    EXPECT_EQ(event.historySize, 3);

    GameActivityMotionEvent_destroy(&event);
    EXPECT_EQ(event.historySize, 0);
    EXPECT_EQ(event.historicalAxisValues, nullptr);
    EXPECT_EQ(event.historicalEventTimesMillis, nullptr);
    EXPECT_EQ(event.historicalEventTimesNanos, nullptr);

    // Second destroy on already-cleared struct must be a safe no-op.
    GameActivityMotionEvent_destroy(&event);
    EXPECT_EQ(event.historySize, 0);
}

TEST_F(GameActivityEventsHostTest, MotionEventCopyDeepCopiesHistoryAndAxisIndexingMatches) {
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_PRESSURE);

    constexpr uint32_t kPointers = 3;
    constexpr int kHistory = 4;
    GameActivityMotionEvent src{};
    ScopedMotionEventDestroy src_cleanup(&src);
    src.deviceId = 7;
    src.source = 0x00001002;
    src.action = AMOTION_EVENT_ACTION_MOVE;
    src.eventTime = 123456789LL;
    src.pointerCount = kPointers;
    ASSERT_TRUE(game_activity_events_host_alloc_historical_buffers(&src, kPointers, kHistory));

    for (int h = 0; h < kHistory; ++h) {
        src.historicalEventTimesMillis[h] = 1000 + h;
        src.historicalEventTimesNanos[h] = (1000 + h) * 1000000LL;
        for (uint32_t p = 0; p < kPointers; ++p) {
            const size_t base =
                    static_cast<size_t>(h) * kPointers * GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT +
                    static_cast<size_t>(p) * GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT;
            src.historicalAxisValues[base + AMOTION_EVENT_AXIS_X] =
                    static_cast<float>(h * 100 + p * 10 + 1);
            src.historicalAxisValues[base + AMOTION_EVENT_AXIS_Y] =
                    static_cast<float>(h * 100 + p * 10 + 2);
            src.historicalAxisValues[base + AMOTION_EVENT_AXIS_PRESSURE] =
                    static_cast<float>(h * 100 + p * 10 + 3) * 0.001f;
        }
    }

    GameActivityMotionEvent dst{};
    ScopedMotionEventDestroy dst_cleanup(&dst);
    GameActivityMotionEvent_copy(&dst, &src);

    EXPECT_EQ(dst.deviceId, src.deviceId);
    EXPECT_EQ(dst.source, src.source);
    EXPECT_EQ(dst.action, src.action);
    EXPECT_EQ(dst.eventTime, src.eventTime);
    EXPECT_EQ(dst.pointerCount, kPointers);
    ASSERT_EQ(dst.historySize, kHistory);
    ASSERT_NE(dst.historicalAxisValues, nullptr);
    ASSERT_NE(dst.historicalEventTimesMillis, nullptr);
    ASSERT_NE(dst.historicalEventTimesNanos, nullptr);
    EXPECT_NE(dst.historicalAxisValues, src.historicalAxisValues);
    EXPECT_NE(dst.historicalEventTimesMillis, src.historicalEventTimesMillis);
    EXPECT_NE(dst.historicalEventTimesNanos, src.historicalEventTimesNanos);

    // Mutate source after copy to prove deep ownership.
    src.historicalAxisValues[0] = -999.0f;
    src.historicalEventTimesMillis[0] = -1;
    GameActivityMotionEvent_destroy(&src);

    for (int h = 0; h < kHistory; ++h) {
        EXPECT_EQ(dst.historicalEventTimesMillis[h], 1000 + h);
        EXPECT_EQ(dst.historicalEventTimesNanos[h], (1000 + h) * 1000000LL);
        for (int p = 0; p < static_cast<int>(kPointers); ++p) {
            EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&dst,
                                                                           AMOTION_EVENT_AXIS_X, p,
                                                                           h),
                            static_cast<float>(h * 100 + p * 10 + 1));
            EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&dst,
                                                                           AMOTION_EVENT_AXIS_Y, p,
                                                                           h),
                            static_cast<float>(h * 100 + p * 10 + 2));
            EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(
                                    &dst, AMOTION_EVENT_AXIS_PRESSURE, p, h),
                            static_cast<float>(h * 100 + p * 10 + 3) * 0.001f);
        }
    }

    // Invalid bounds and disabled axis checks.
    ClearCapturedLogs();
    EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&dst, -1, 0, 0), -1.0f);
    EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(
                            &dst, GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT, 0, 0),
                    -1.0f);
    EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&dst, AMOTION_EVENT_AXIS_X, -1,
                                                                   0),
                    -1.0f);
    EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&dst, AMOTION_EVENT_AXIS_X,
                                                                   static_cast<int>(kPointers), 0),
                    -1.0f);
    EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&dst, AMOTION_EVENT_AXIS_X, 0,
                                                                   -1),
                    -1.0f);
    EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&dst, AMOTION_EVENT_AXIS_X, 0,
                                                                   kHistory),
                    -1.0f);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR, "Invalid"), 6U);

    // Disabled axis returns 0 and warns.
    ClearCapturedLogs();
    EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&dst,
                                                                   AMOTION_EVENT_AXIS_ORIENTATION,
                                                                   0, 0),
                    0.0f);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "must be enabled"), 1U);

    GameActivityMotionEvent_destroy(&dst);
}

TEST_F(GameActivityEventsHostTest, CopyHandlesNullPointersAndNonPositiveCounts) {
    float dummy_axis[GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT]{};
    int64_t dummy_millis[1]{10};
    int64_t dummy_nanos[1]{10000000};

    // Case 1..3: Any of the three historical source pointers is NULL.
    for (int null_which = 0; null_which < 3; ++null_which) {
        GameActivityMotionEvent src{};
        src.deviceId = 10 + null_which;
        src.pointerCount = 1;
        src.historySize = 1;
        src.historicalAxisValues = (null_which == 0) ? nullptr : dummy_axis;
        src.historicalEventTimesMillis = (null_which == 1) ? nullptr : dummy_millis;
        src.historicalEventTimesNanos = (null_which == 2) ? nullptr : dummy_nanos;

        GameActivityMotionEvent dst{};
        GameActivityMotionEvent_copy(&dst, &src);
        EXPECT_EQ(dst.deviceId, 10 + null_which);
        EXPECT_EQ(dst.historySize, 0);
        EXPECT_EQ(dst.historicalAxisValues, nullptr);
        EXPECT_EQ(dst.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(dst.historicalEventTimesNanos, nullptr);
    }

    // Case 4: Negative historySize.
    {
        GameActivityMotionEvent src{};
        src.deviceId = 42;
        src.pointerCount = 1;
        src.historySize = -5;
        src.historicalAxisValues = dummy_axis;
        src.historicalEventTimesMillis = dummy_millis;
        src.historicalEventTimesNanos = dummy_nanos;

        GameActivityMotionEvent dst{};
        GameActivityMotionEvent_copy(&dst, &src);
        EXPECT_EQ(dst.deviceId, 42);
        EXPECT_EQ(dst.historySize, 0);
        EXPECT_EQ(dst.historicalAxisValues, nullptr);
        EXPECT_EQ(dst.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(dst.historicalEventTimesNanos, nullptr);
    }

    // Case 5: Zero historySize and zero pointerCount.
    {
        GameActivityMotionEvent event{};
        EXPECT_FALSE(game_activity_events_host_alloc_historical_buffers(&event, 1, 0));
        EXPECT_FALSE(game_activity_events_host_alloc_historical_buffers(&event, 0, 2));
        EXPECT_FALSE(game_activity_events_host_alloc_historical_buffers(&event, 1, -1));
        EXPECT_EQ(event.historySize, 0);
        EXPECT_EQ(event.historicalAxisValues, nullptr);
        EXPECT_EQ(event.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(event.historicalEventTimesNanos, nullptr);
    }
}

TEST_F(GameActivityEventsHostTest, OverflowChecksDropHistoryWithoutAllocation) {
    float dummy_axis[1]{};
    int64_t dummy_millis[1]{};
    int64_t dummy_nanos[1]{};

    // 1. Copy path overflow: historyCount > SIZE_MAX / (pointerCount * AXIS_COUNT).
    ClearCapturedLogs();
    ResetAllFaults();
    InjectMallocFault(FaultMode::kSticky);
    {
        GameActivityMotionEvent src{};
        src.deviceId = 77;
        src.pointerCount = std::numeric_limits<uint32_t>::max();
        src.historySize = INT_MAX;
        src.historicalAxisValues = dummy_axis;
        src.historicalEventTimesMillis = dummy_millis;
        src.historicalEventTimesNanos = dummy_nanos;

        GameActivityMotionEvent dst{};
        GameActivityMotionEvent_copy(&dst, &src);
        EXPECT_EQ(dst.deviceId, 77);
        EXPECT_EQ(dst.historySize, 0);
        EXPECT_EQ(dst.historicalAxisValues, nullptr);
        EXPECT_EQ(dst.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(dst.historicalEventTimesNanos, nullptr);
    }
    EXPECT_EQ(GetMallocFaultTriggers(), 0);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN,
                                "Overflow computing historical motion buffer size"),
              1U);

    // 2. Direct allocHistoricalBuffers check for pointerCount > SIZE_MAX / AXIS_COUNT.
    ClearCapturedLogs();
    ResetAllFaults();
    InjectMallocFault(FaultMode::kSticky);
    {
        GameActivityMotionEvent event{};
        const size_t huge_pointers = (SIZE_MAX / GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT) + 1;
        EXPECT_FALSE(game_activity_events_host_alloc_historical_buffers(&event, huge_pointers, 1));
        EXPECT_EQ(event.historySize, 0);
        EXPECT_EQ(event.historicalAxisValues, nullptr);
    }
    EXPECT_EQ(GetMallocFaultTriggers(), 0);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN,
                                "Overflow computing historical motion buffer size"),
              1U);

    // 3. Direct allocHistoricalBuffers check for axisValuesCount > SIZE_MAX / sizeof(float).
    ClearCapturedLogs();
    ResetAllFaults();
    InjectMallocFault(FaultMode::kSticky);
    {
        GameActivityMotionEvent event{};
        const size_t pointers_for_float_overflow =
                (SIZE_MAX / (sizeof(float) * GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT)) + 1;
        EXPECT_FALSE(game_activity_events_host_alloc_historical_buffers(&event,
                                                                        pointers_for_float_overflow,
                                                                        1));
        EXPECT_EQ(event.historySize, 0);
        EXPECT_EQ(event.historicalAxisValues, nullptr);
    }
    EXPECT_EQ(GetMallocFaultTriggers(), 0);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN,
                                "Overflow computing historical motion buffer size"),
              1U);
}

TEST_F(GameActivityEventsHostTest, MallocFailureOnAnyHistoricalBufferCleansUpWithoutLeaks) {
    GameActivityMotionEvent src{};
    ScopedMotionEventDestroy src_cleanup(&src);
    src.deviceId = 99;
    src.action = AMOTION_EVENT_ACTION_MOVE;
    src.pointerCount = 2;
    ASSERT_TRUE(game_activity_events_host_alloc_historical_buffers(&src, 2, 3));

    // Fail the 1st (axisValues), 2nd (millis), and 3rd (nanos) malloc in turn.
    for (int skip_calls = 0; skip_calls < 3; ++skip_calls) {
        ClearCapturedLogs();
        InjectMallocFault(FaultMode::kOneShot, static_cast<uint32_t>(skip_calls));

        GameActivityMotionEvent dst{};
        GameActivityMotionEvent_copy(&dst, &src);

        EXPECT_EQ(GetMallocFaultTriggers(), skip_calls + 1);
        EXPECT_EQ(dst.deviceId, 99);
        EXPECT_EQ(dst.action, AMOTION_EVENT_ACTION_MOVE);
        EXPECT_EQ(dst.historySize, 0);
        EXPECT_EQ(dst.historicalAxisValues, nullptr);
        EXPECT_EQ(dst.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(dst.historicalEventTimesNanos, nullptr);
        EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN,
                                    "Failed to allocate historical motion buffers"),
                  1U);
    }

    GameActivityMotionEvent_destroy(&src);
}

} // namespace
