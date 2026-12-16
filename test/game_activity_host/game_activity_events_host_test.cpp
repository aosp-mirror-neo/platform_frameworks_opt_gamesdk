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
#include <jni.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <deque>
#include <ios>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../../game-activity/prefab-src/modules/game-activity/src/game-activity/GameActivityEvents_internal.h"
#include "game_activity_host_hooks.h"

extern "C" {
bool game_activity_events_host_alloc_historical_buffers(GameActivityMotionEvent* event,
                                                        size_t pointer_count, int history_size);
}

namespace {

using game_activity_host::ClearCapturedLogs;
using game_activity_host::CountCapturedLogs;
using game_activity_host::FaultMode;
using game_activity_host::GetMallocFaultTriggers;
using game_activity_host::InjectMallocFault;
using game_activity_host::ResetAllFaults;
using game_activity_host::ResetHostEnvironment;
using game_activity_host::ScopedTestArena;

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

TEST_F(GameActivityEventsHostTest, CopyMotionEventToArenaDeepCopiesHistoryAndAxisIndexingMatches) {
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

    ScopedTestArena arena;
    ASSERT_NE(arena.get(), nullptr);
    GameActivityMotionEvent dst{};
    ScopedMotionEventDestroy dst_cleanup(&dst);
    game_activity_host_arena_copy_motion_event(&dst, &src, arena.get());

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
    EXPECT_TRUE(GameActivityMotionEvent_isArenaPointer(dst.historicalAxisValues));
    EXPECT_TRUE(GameActivityMotionEvent_isArenaPointer(dst.historicalEventTimesMillis));
    EXPECT_TRUE(GameActivityMotionEvent_isArenaPointer(dst.historicalEventTimesNanos));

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

    // Destroy on an arena-backed event must skip free() without crashing; arena owns the slabs.
    GameActivityMotionEvent_destroy(&dst);
    EXPECT_EQ(dst.historySize, 0);
}

TEST_F(GameActivityEventsHostTest, CopyToArenaAndAllocHandleNullPointersAndNonPositiveCounts) {
    float dummy_axis[GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT]{};
    int64_t dummy_millis[1]{10};
    int64_t dummy_nanos[1]{10000000};
    ScopedTestArena arena;
    ASSERT_NE(arena.get(), nullptr);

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
        dst.historySize = 9;
        dst.historicalAxisValues = dummy_axis;
        dst.historicalEventTimesMillis = dummy_millis;
        dst.historicalEventTimesNanos = dummy_nanos;
        game_activity_host_arena_copy_motion_event(&dst, &src, arena.get());
        EXPECT_EQ(dst.deviceId, 10 + null_which);
        EXPECT_EQ(dst.historySize, 0);
        EXPECT_EQ(dst.historicalAxisValues, nullptr);
        EXPECT_EQ(dst.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(dst.historicalEventTimesNanos, nullptr);
    }

    // Case 4: Non-positive historySize or zero pointerCount on copy_motion_event_to_arena.
    constexpr std::array<std::pair<uint32_t, int>, 3> kInvalidCounts = {{
            {1U, -5},
            {1U, 0},
            {0U, 2},
    }};
    for (const auto& [pointers, history] : kInvalidCounts) {
        GameActivityMotionEvent src{};
        src.deviceId = 42;
        src.pointerCount = pointers;
        src.historySize = history;
        src.historicalAxisValues = dummy_axis;
        src.historicalEventTimesMillis = dummy_millis;
        src.historicalEventTimesNanos = dummy_nanos;

        GameActivityMotionEvent dst{};
        game_activity_host_arena_copy_motion_event(&dst, &src, arena.get());
        EXPECT_EQ(dst.deviceId, 42);
        EXPECT_EQ(dst.historySize, 0);
        EXPECT_EQ(dst.historicalAxisValues, nullptr);
        EXPECT_EQ(dst.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(dst.historicalEventTimesNanos, nullptr);
    }

    // Case 5: Zero historySize, zero pointerCount, and negative historySize on
    // allocHistoricalBuffers.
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
    // 1. Direct allocHistoricalBuffers check for historyCount > SIZE_MAX / (pointerCount * AXIS).
    ClearCapturedLogs();
    ResetAllFaults();
    InjectMallocFault(FaultMode::kSticky);
    {
        GameActivityMotionEvent event{};
        EXPECT_FALSE(game_activity_events_host_alloc_historical_buffers(&event,
                                                                        std::numeric_limits<
                                                                                uint32_t>::max(),
                                                                        INT_MAX));
        EXPECT_EQ(event.historySize, 0);
        EXPECT_EQ(event.historicalAxisValues, nullptr);
        EXPECT_EQ(event.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(event.historicalEventTimesNanos, nullptr);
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

    // 4. Arena copy path overflow via shared GameActivityMotionEvent_computeHistoricalAxisCount.
    float dummy_axis[1]{};
    int64_t dummy_millis[1]{};
    int64_t dummy_nanos[1]{};
    ScopedTestArena arena;
    ASSERT_NE(arena.get(), nullptr);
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
        game_activity_host_arena_copy_motion_event(&dst, &src, arena.get());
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
}

TEST_F(GameActivityEventsHostTest, MallocFailureOnAnyHistoricalBufferCleansUpWithoutLeaks) {
    // Fail the 1st (axisValues), 2nd (millis), and 3rd (nanos) allocation in turn.
    for (int skip_calls = 0; skip_calls < 3; ++skip_calls) {
        ClearCapturedLogs();
        InjectMallocFault(FaultMode::kOneShot, static_cast<uint32_t>(skip_calls));

        GameActivityMotionEvent event{};
        EXPECT_FALSE(game_activity_events_host_alloc_historical_buffers(&event, 2, 3));

        EXPECT_EQ(GetMallocFaultTriggers(), skip_calls + 1);
        EXPECT_EQ(event.historySize, 0);
        EXPECT_EQ(event.historicalAxisValues, nullptr);
        EXPECT_EQ(event.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(event.historicalEventTimesNanos, nullptr);
        EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN,
                                    "Failed to allocate historical motion buffers"),
                  1U);
    }
}

TEST_F(GameActivityEventsHostTest, CopyMotionEventToArenaMallocFailureDropsHistoryWithoutLeaks) {
    // historySize=4096 makes timesBytes (32 KB) and axisBytes (864 KB) exceed the 16 KB default
    // chunk so millis, nanos, and axisValues each trigger their own chunk malloc.
    constexpr int kLargeHistory = 4096;
    GameActivityMotionEvent src{};
    ScopedMotionEventDestroy src_cleanup(&src);
    src.deviceId = 99;
    src.action = AMOTION_EVENT_ACTION_MOVE;
    src.pointerCount = 1;
    ASSERT_TRUE(game_activity_events_host_alloc_historical_buffers(&src, 1, kLargeHistory));

    for (int skip_calls = 0; skip_calls < 3; ++skip_calls) {
        ScopedTestArena arena;
        ASSERT_NE(arena.get(), nullptr);
        ClearCapturedLogs();
        ResetAllFaults();
        InjectMallocFault(FaultMode::kOneShot, static_cast<uint32_t>(skip_calls));

        GameActivityMotionEvent dst{};
        game_activity_host_arena_copy_motion_event(&dst, &src, arena.get());

        EXPECT_EQ(GetMallocFaultTriggers(), 1);
        EXPECT_EQ(dst.deviceId, 99);
        EXPECT_EQ(dst.action, AMOTION_EVENT_ACTION_MOVE);
        EXPECT_EQ(dst.historySize, 0);
        EXPECT_EQ(dst.historicalAxisValues, nullptr);
        EXPECT_EQ(dst.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(dst.historicalEventTimesNanos, nullptr);
        EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN,
                                    "Failed to allocate historical motion arena buffers"),
                  1U);
    }
}

enum class JniFailOp {
    kNone,
    kGetIntArrayRegion,
    kGetFloatArrayRegion,
    kGetLongArrayRegion,
};

// Minimal in-memory JNIEnv fake covering the array-region and exception calls
// exercised by GameActivityMotionEvent_fromPackedJava.
class FakePackedJniEnv {
public:
    FakePackedJniEnv() {
        table_.reserved0 = this;
        table_.GetArrayLength = &FakePackedJniEnv::GetArrayLength;
        table_.GetIntArrayRegion = &FakePackedJniEnv::GetIntArrayRegion;
        table_.GetFloatArrayRegion = &FakePackedJniEnv::GetFloatArrayRegion;
        table_.GetLongArrayRegion = &FakePackedJniEnv::GetLongArrayRegion;
        table_.ExceptionCheck = &FakePackedJniEnv::ExceptionCheck;
        table_.ExceptionClear = &FakePackedJniEnv::ExceptionClear;
        env_.functions = &table_;
    }

    FakePackedJniEnv(const FakePackedJniEnv&) = delete;
    FakePackedJniEnv& operator=(const FakePackedJniEnv&) = delete;

    JNIEnv* env() {
        return &env_;
    }

    jintArray MakeIntArray(std::vector<jint> values) {
        FakeArray& entry = arrays_.emplace_back();
        entry.kind = ArrayKind::kInt;
        entry.ints = std::move(values);
        return reinterpret_cast<jintArray>(&entry);
    }

    jfloatArray MakeFloatArray(std::vector<jfloat> values) {
        FakeArray& entry = arrays_.emplace_back();
        entry.kind = ArrayKind::kFloat;
        entry.floats = std::move(values);
        return reinterpret_cast<jfloatArray>(&entry);
    }

    jlongArray MakeLongArray(std::vector<jlong> values) {
        FakeArray& entry = arrays_.emplace_back();
        entry.kind = ArrayKind::kLong;
        entry.longs = std::move(values);
        return reinterpret_cast<jlongArray>(&entry);
    }

    void SetFailOp(JniFailOp op) {
        fail_op_ = op;
        fail_triggered_ = false;
    }

    bool fail_triggered() const {
        return fail_triggered_;
    }

    int exception_clear_count() const {
        return exception_clear_count_;
    }

private:
    enum class ArrayKind {
        kInt,
        kFloat,
        kLong,
    };

    struct FakeArray {
        ArrayKind kind = ArrayKind::kInt;
        std::vector<jint> ints;
        std::vector<jfloat> floats;
        std::vector<jlong> longs;
    };

    static FakePackedJniEnv* FromEnv(JNIEnv* env) {
        return static_cast<FakePackedJniEnv*>(env->functions->reserved0);
    }

    template <typename T, typename ArrayHandle>
    static void CopyArrayRegion(JNIEnv* env, ArrayHandle array, ArrayKind expected_kind,
                                JniFailOp op, jsize start, jsize len, T* buf,
                                const std::vector<T> FakeArray::* member) {
        FakePackedJniEnv* self = FromEnv(env);
        EXPECT_EQ(self->pending_exception_, JNI_FALSE) << "JNI region call with pending exception";
        if (array == nullptr) {
            ADD_FAILURE() << "Null array passed to Get*ArrayRegion";
            return;
        }
        const auto* entry = reinterpret_cast<const FakeArray*>(array);
        if (entry->kind != expected_kind) {
            ADD_FAILURE() << "Mismatched array kind in Get*ArrayRegion";
            return;
        }
        const std::vector<T>& data = entry->*member;
        if (start < 0 || len < 0 || static_cast<size_t>(start) > data.size() ||
            static_cast<size_t>(len) > data.size() - static_cast<size_t>(start)) {
            ADD_FAILURE() << "Out-of-bounds Get*ArrayRegion(" << start << ", " << len
                          << ") on length " << data.size();
            return;
        }
        if (self->fail_op_ == op) {
            self->fail_triggered_ = true;
            self->pending_exception_ = JNI_TRUE;
            return;
        }
        if (len > 0) {
            std::copy_n(data.data() + start, static_cast<size_t>(len), buf);
        }
    }

    static jsize JNICALL GetArrayLength(JNIEnv* env, jarray array) {
        FakePackedJniEnv* self = FromEnv(env);
        EXPECT_EQ(self->pending_exception_, JNI_FALSE) << "GetArrayLength with pending exception";
        if (array == nullptr) {
            ADD_FAILURE() << "Null array passed to GetArrayLength";
            return 0;
        }
        const auto* entry = reinterpret_cast<const FakeArray*>(array);
        switch (entry->kind) {
            case ArrayKind::kInt:
                return static_cast<jsize>(entry->ints.size());
            case ArrayKind::kFloat:
                return static_cast<jsize>(entry->floats.size());
            case ArrayKind::kLong:
                return static_cast<jsize>(entry->longs.size());
        }
        ADD_FAILURE() << "Unknown array kind in GetArrayLength";
        return 0;
    }

    static void JNICALL GetIntArrayRegion(JNIEnv* env, jintArray array, jsize start, jsize len,
                                          jint* buf) {
        CopyArrayRegion<jint>(env, array, ArrayKind::kInt, JniFailOp::kGetIntArrayRegion, start,
                              len, buf, &FakeArray::ints);
    }

    static void JNICALL GetFloatArrayRegion(JNIEnv* env, jfloatArray array, jsize start, jsize len,
                                            jfloat* buf) {
        CopyArrayRegion<jfloat>(env, array, ArrayKind::kFloat, JniFailOp::kGetFloatArrayRegion,
                                start, len, buf, &FakeArray::floats);
    }

    static void JNICALL GetLongArrayRegion(JNIEnv* env, jlongArray array, jsize start, jsize len,
                                           jlong* buf) {
        CopyArrayRegion<jlong>(env, array, ArrayKind::kLong, JniFailOp::kGetLongArrayRegion, start,
                               len, buf, &FakeArray::longs);
    }

    static jboolean JNICALL ExceptionCheck(JNIEnv* env) {
        return FromEnv(env)->pending_exception_;
    }

    static void JNICALL ExceptionClear(JNIEnv* env) {
        FakePackedJniEnv* self = FromEnv(env);
        ++self->exception_clear_count_;
        self->pending_exception_ = JNI_FALSE;
    }

    JNINativeInterface_ table_{};
    JNIEnv env_{};
    std::deque<FakeArray> arrays_;
    JniFailOp fail_op_ = JniFailOp::kNone;
    bool fail_triggered_ = false;
    jboolean pending_exception_ = JNI_FALSE;
    int exception_clear_count_ = 0;
};

void ExpectMotionEventReset(const GameActivityMotionEvent& event) {
    EXPECT_EQ(event.pointerCount, 0U);
    EXPECT_EQ(event.historySize, 0);
    EXPECT_EQ(event.historicalAxisValues, nullptr);
    EXPECT_EQ(event.historicalEventTimesMillis, nullptr);
    EXPECT_EQ(event.historicalEventTimesNanos, nullptr);
}

TEST_F(GameActivityEventsHostTest, FromPackedJavaUnpacksOverMaxPointersWithStride) {
    constexpr int kPackedPointers = GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT + 2;
    constexpr int kStoredPointers = GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT;
    // 10 * (2 + 4) + 6 * 10 * 4 = 300 floats (> 256) also exercises the heap buffer path.
    constexpr int kHistorySize = 6;
    constexpr std::array<int32_t, 4> kActiveAxes = {
            AMOTION_EVENT_AXIS_X,
            AMOTION_EVENT_AXIS_Y,
            AMOTION_EVENT_AXIS_PRESSURE,
            AMOTION_EVENT_AXIS_TILT,
    };
    constexpr uint64_t kActiveMask = (uint64_t{1} << AMOTION_EVENT_AXIS_X) |
            (uint64_t{1} << AMOTION_EVENT_AXIS_Y) | (uint64_t{1} << AMOTION_EVENT_AXIS_PRESSURE) |
            (uint64_t{1} << AMOTION_EVENT_AXIS_TILT);
    constexpr size_t kPtrFloatStride = 2U + kActiveAxes.size();

    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_PRESSURE);
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_TILT);

    auto expected_raw_x = [](int p) { return static_cast<float>(1000 + p * 10 + 1); };
    auto expected_raw_y = [](int p) { return static_cast<float>(1000 + p * 10 + 2); };
    auto expected_curr_axis = [](int p, size_t a) {
        return static_cast<float>(100 + p * 10 + static_cast<int>(a) + 1) * 0.25f;
    };
    auto expected_hist_axis = [](int h, int p, size_t a) {
        return static_cast<float>((h + 1) * 1000 + p * 20 + static_cast<int>(a) + 3) * 0.5f;
    };
    auto find_active_index = [&](int32_t axis) -> int {
        for (size_t a = 0; a < kActiveAxes.size(); ++a) {
            if (kActiveAxes[a] == axis) {
                return static_cast<int>(a);
            }
        }
        return -1;
    };

    std::vector<jint> raw_ints;
    raw_ints.reserve(static_cast<size_t>(kPackedPointers) * 2U);
    for (int p = 0; p < kPackedPointers; ++p) {
        raw_ints.push_back(p < kStoredPointers ? (50 + p) : (9000 + p));
        raw_ints.push_back(p < kStoredPointers ? (1 + (p % 4)) : 99);
    }

    std::vector<jfloat> raw_current_floats;
    raw_current_floats.reserve(static_cast<size_t>(kPackedPointers) * kPtrFloatStride);
    for (int p = 0; p < kPackedPointers; ++p) {
        if (p < kStoredPointers) {
            raw_current_floats.push_back(expected_raw_x(p));
            raw_current_floats.push_back(expected_raw_y(p));
            for (size_t a = 0; a < kActiveAxes.size(); ++a) {
                raw_current_floats.push_back(expected_curr_axis(p, a));
            }
        } else {
            // Distinct sentinels for dropped pointers 8..9 catch stride mismatches.
            for (size_t f = 0; f < kPtrFloatStride; ++f) {
                raw_current_floats.push_back(-10000.0f - static_cast<float>(p * 100 + f));
            }
        }
    }

    std::vector<jfloat> raw_all_floats = raw_current_floats;
    raw_all_floats.reserve(raw_current_floats.size() +
                           static_cast<size_t>(kHistorySize) * kPackedPointers *
                                   kActiveAxes.size());
    std::vector<jlong> raw_hist_times;
    raw_hist_times.reserve(static_cast<size_t>(kHistorySize));
    for (int h = 0; h < kHistorySize; ++h) {
        raw_hist_times.push_back(5000 + static_cast<jlong>(h) * 17);
        for (int p = 0; p < kPackedPointers; ++p) {
            for (size_t a = 0; a < kActiveAxes.size(); ++a) {
                if (p < kStoredPointers) {
                    raw_all_floats.push_back(expected_hist_axis(h, p, a));
                } else {
                    raw_all_floats.push_back(
                            -50000.0f -
                            static_cast<float>(h * 1000 + p * 10 + static_cast<int>(a)));
                }
            }
        }
    }

    FakePackedJniEnv jni;
    jintArray packed_ints = jni.MakeIntArray(raw_ints);
    jfloatArray packed_floats = jni.MakeFloatArray(raw_all_floats);
    jlongArray packed_hist_times = jni.MakeLongArray(raw_hist_times);

    auto init_poisoned_axes = [](GameActivityMotionEvent* event) {
        for (int p = 0; p < kStoredPointers; ++p) {
            std::fill(std::begin(event->pointers[p].axisValues),
                      std::end(event->pointers[p].axisValues), -777.0f);
        }
    };

    auto expect_current_pointers = [&](const GameActivityMotionEvent& event) {
        for (int p = 0; p < kStoredPointers; ++p) {
            const GameActivityPointerAxes& ptr = event.pointers[p];
            EXPECT_EQ(ptr.id, 50 + p);
            EXPECT_EQ(ptr.toolType, 1 + (p % 4));
            EXPECT_FLOAT_EQ(ptr.rawX, expected_raw_x(p));
            EXPECT_FLOAT_EQ(ptr.rawY, expected_raw_y(p));
            for (int32_t axis = 0; axis < GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT; ++axis) {
                const int active_idx = find_active_index(axis);
                const float expected = (active_idx >= 0)
                        ? expected_curr_axis(p, static_cast<size_t>(active_idx))
                        : 0.0f;
                EXPECT_FLOAT_EQ(ptr.axisValues[axis], expected) << "p=" << p << " axis=" << axis;
            }
        }
    };

    // 1. With history (packedPointerCount=10, storedPointerCount=8, historySize=6).
    {
        GameActivityMotionEvent event{};
        ScopedMotionEventDestroy cleanup(&event);
        init_poisoned_axes(&event);

        ASSERT_TRUE(GameActivityMotionEvent_fromPackedJava(jni.env(), &event, kPackedPointers,
                                                           kHistorySize, kActiveMask, packed_ints,
                                                           packed_floats, packed_hist_times));
        EXPECT_EQ(jni.env()->ExceptionCheck(), JNI_FALSE);
        ASSERT_EQ(event.pointerCount, static_cast<uint32_t>(kStoredPointers));
        ASSERT_EQ(event.historySize, kHistorySize);
        ASSERT_NE(event.historicalAxisValues, nullptr);
        ASSERT_NE(event.historicalEventTimesMillis, nullptr);
        ASSERT_NE(event.historicalEventTimesNanos, nullptr);

        SCOPED_TRACE("with history");
        expect_current_pointers(event);

        for (int h = 0; h < kHistorySize; ++h) {
            const int64_t expected_ms = 5000 + static_cast<int64_t>(h) * 17;
            EXPECT_EQ(event.historicalEventTimesMillis[h], expected_ms);
            EXPECT_EQ(event.historicalEventTimesNanos[h], expected_ms * 1000000LL);
            for (int p = 0; p < kStoredPointers; ++p) {
                const size_t base =
                        (static_cast<size_t>(h) * kStoredPointers + static_cast<size_t>(p)) *
                        GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT;
                for (int32_t axis = 0; axis < GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT; ++axis) {
                    const int active_idx = find_active_index(axis);
                    const float expected = (active_idx >= 0)
                            ? expected_hist_axis(h, p, static_cast<size_t>(active_idx))
                            : 0.0f;
                    EXPECT_FLOAT_EQ(event.historicalAxisValues[base + axis], expected)
                            << "h=" << h << " p=" << p << " axis=" << axis;
                }
                for (size_t a = 0; a < kActiveAxes.size(); ++a) {
                    EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&event,
                                                                                   kActiveAxes[a],
                                                                                   p, h),
                                    expected_hist_axis(h, p, a));
                }
            }
        }
    }

    // 2. Without history (packedPointerCount=10, historySize=0, null packedHistTimes).
    {
        jfloatArray packed_current_only = jni.MakeFloatArray(raw_current_floats);
        GameActivityMotionEvent event{};
        ScopedMotionEventDestroy cleanup(&event);
        init_poisoned_axes(&event);

        ASSERT_TRUE(GameActivityMotionEvent_fromPackedJava(jni.env(), &event, kPackedPointers, 0,
                                                           kActiveMask, packed_ints,
                                                           packed_current_only, nullptr));
        EXPECT_EQ(jni.env()->ExceptionCheck(), JNI_FALSE);
        ASSERT_EQ(event.pointerCount, static_cast<uint32_t>(kStoredPointers));
        EXPECT_EQ(event.historySize, 0);
        EXPECT_EQ(event.historicalAxisValues, nullptr);
        EXPECT_EQ(event.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(event.historicalEventTimesNanos, nullptr);

        SCOPED_TRACE("without history");
        expect_current_pointers(event);
    }
}

TEST_F(GameActivityEventsHostTest, ActiveAxesMaskFiltersPureTouchscreenButNotStylusTouchscreen) {
    constexpr std::array<int32_t, 11> kTouchscreenAxes = {
            AMOTION_EVENT_AXIS_X,           AMOTION_EVENT_AXIS_Y,
            AMOTION_EVENT_AXIS_PRESSURE,    AMOTION_EVENT_AXIS_SIZE,
            AMOTION_EVENT_AXIS_TOUCH_MAJOR, AMOTION_EVENT_AXIS_TOUCH_MINOR,
            AMOTION_EVENT_AXIS_TOOL_MAJOR,  AMOTION_EVENT_AXIS_TOOL_MINOR,
            AMOTION_EVENT_AXIS_ORIENTATION, AMOTION_EVENT_AXIS_DISTANCE,
            AMOTION_EVENT_AXIS_TILT,
    };
    // Disabled touchscreen axes must stay excluded (mask &= kTouchscreenAxesMask, not =).
    EXPECT_EQ(GameActivityEvents_getActiveAxesMaskForSource(AINPUT_SOURCE_TOUCHSCREEN),
              (uint64_t{1} << AMOTION_EVENT_AXIS_X) | (uint64_t{1} << AMOTION_EVENT_AXIS_Y));
    uint64_t expected_touch_mask = 0;
    for (int32_t axis : kTouchscreenAxes) {
        GameActivityPointerAxes_enableAxis(axis);
        expected_touch_mask |= (uint64_t{1} << axis);
    }
    constexpr uint64_t kNonTouchAxisBit = uint64_t{1} << AMOTION_EVENT_AXIS_Z;
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_Z);

    const uint64_t touch_mask =
            GameActivityEvents_getActiveAxesMaskForSource(AINPUT_SOURCE_TOUCHSCREEN);
    EXPECT_EQ(touch_mask, expected_touch_mask);
    EXPECT_NE(touch_mask & (uint64_t{1} << AMOTION_EVENT_AXIS_DISTANCE), 0U);
    EXPECT_NE(touch_mask & (uint64_t{1} << AMOTION_EVENT_AXIS_TILT), 0U);
    EXPECT_EQ(touch_mask & kNonTouchAxisBit, 0U);

    constexpr int32_t kTouchStylusSource = AINPUT_SOURCE_TOUCHSCREEN | AINPUT_SOURCE_STYLUS;
    static_assert(kTouchStylusSource == 0x00005002);
    const uint64_t touch_stylus_mask =
            GameActivityEvents_getActiveAxesMaskForSource(kTouchStylusSource);
    EXPECT_EQ(touch_stylus_mask, expected_touch_mask | kNonTouchAxisBit);
}

TEST_F(GameActivityEventsHostTest, FromPackedJavaRejectsNullAndUndersizedArrays) {
    constexpr uint64_t kMask =
            (uint64_t{1} << AMOTION_EVENT_AXIS_X) | (uint64_t{1} << AMOTION_EVENT_AXIS_Y);
    FakePackedJniEnv jni;

    auto expect_rejected = [&](const char* label, int packed_pointers, int history_size,
                               jintArray ints, jfloatArray floats, jlongArray hist_times) {
        SCOPED_TRACE(label);
        GameActivityMotionEvent event{};
        event.pointerCount = 5;
        event.historySize = 2;
        ScopedMotionEventDestroy cleanup(&event);

        EXPECT_FALSE(GameActivityMotionEvent_fromPackedJava(jni.env(), &event, packed_pointers,
                                                            history_size, kMask, ints, floats,
                                                            hist_times));
        ExpectMotionEventReset(event);
        EXPECT_EQ(jni.env()->ExceptionCheck(), JNI_FALSE);
    };

    // packedPointerCount=2, historySize=0: needInts=4, needFloats=2*(2+2)=8.
    jintArray ints_4 = jni.MakeIntArray(std::vector<jint>(4, 0));
    jintArray ints_3 = jni.MakeIntArray(std::vector<jint>(3, 0));
    jfloatArray floats_8 = jni.MakeFloatArray(std::vector<jfloat>(8, 0.0f));
    jfloatArray floats_7 = jni.MakeFloatArray(std::vector<jfloat>(7, 0.0f));
    expect_rejected("null packedInts", 2, 0, nullptr, floats_8, nullptr);
    expect_rejected("short packedInts", 2, 0, ints_3, floats_8, nullptr);
    expect_rejected("null packedFloats no history", 2, 0, ints_4, nullptr, nullptr);
    expect_rejected("short packedFloats no history", 2, 0, ints_4, floats_7, nullptr);

    // packedPointerCount=2, historySize=3: needInts=4, needFloats=8+3*2*2=20, needTimes=3.
    jfloatArray floats_20 = jni.MakeFloatArray(std::vector<jfloat>(20, 0.0f));
    jfloatArray floats_19 = jni.MakeFloatArray(std::vector<jfloat>(19, 0.0f));
    jlongArray times_3 = jni.MakeLongArray(std::vector<jlong>(3, 0));
    jlongArray times_2 = jni.MakeLongArray(std::vector<jlong>(2, 0));
    expect_rejected("null packedFloats with history", 2, 3, ints_4, nullptr, times_3);
    expect_rejected("short packedFloats with history", 2, 3, ints_4, floats_19, times_3);
    expect_rejected("null packedHistTimes", 2, 3, ints_4, floats_20, nullptr);
    expect_rejected("short packedHistTimes", 2, 3, ints_4, floats_20, times_2);

    // packedPointerCount=10 (> 8): must validate against packedPointerCount, not 8.
    constexpr int kOverPointers = GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT + 2;
    jintArray ints_20 = jni.MakeIntArray(std::vector<jint>(20, 0));
    jintArray ints_16 = jni.MakeIntArray(std::vector<jint>(16, 0));
    jintArray ints_19 = jni.MakeIntArray(std::vector<jint>(19, 0));
    jfloatArray floats_40 = jni.MakeFloatArray(std::vector<jfloat>(40, 0.0f));
    jfloatArray floats_32 = jni.MakeFloatArray(std::vector<jfloat>(32, 0.0f));
    jfloatArray floats_39 = jni.MakeFloatArray(std::vector<jfloat>(39, 0.0f));
    expect_rejected("over-max packedInts sized for storedPointerCount", kOverPointers, 0, ints_16,
                    floats_40, nullptr);
    expect_rejected("over-max packedInts short by 1", kOverPointers, 0, ints_19, floats_40,
                    nullptr);
    expect_rejected("over-max packedFloats sized for storedPointerCount", kOverPointers, 0, ints_20,
                    floats_32, nullptr);
    expect_rejected("over-max packedFloats short by 1", kOverPointers, 0, ints_20, floats_39,
                    nullptr);

    // packedPointerCount=10, historySize=2: needFloats=40+2*10*2=80.
    jfloatArray floats_72 = jni.MakeFloatArray(std::vector<jfloat>(72, 0.0f));
    jfloatArray floats_79 = jni.MakeFloatArray(std::vector<jfloat>(79, 0.0f));
    expect_rejected("over-max history packedFloats sized for storedPointerCount", kOverPointers, 2,
                    ints_20, floats_72, times_2);
    expect_rejected("over-max history packedFloats short by 1", kOverPointers, 2, ints_20,
                    floats_79, times_2);
}

TEST_F(GameActivityEventsHostTest, FromPackedJavaRejectsInvalidMaskBits) {
    static_assert(GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT < 64);
    constexpr std::array<uint64_t, 3> kInvalidMasks = {
            uint64_t{1} << GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT,
            uint64_t{1} << 63,
            (uint64_t{1} << AMOTION_EVENT_AXIS_X) |
                    (uint64_t{1} << GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT),
    };

    FakePackedJniEnv jni;
    jintArray ints = jni.MakeIntArray(std::vector<jint>(2, 0));
    jfloatArray floats = jni.MakeFloatArray(std::vector<jfloat>(4, 0.0f));

    for (uint64_t mask : kInvalidMasks) {
        SCOPED_TRACE(::testing::Message() << "mask=0x" << std::hex << mask);
        GameActivityMotionEvent event{};
        event.pointerCount = 5;
        event.historySize = 2;
        ScopedMotionEventDestroy cleanup(&event);

        EXPECT_FALSE(GameActivityMotionEvent_fromPackedJava(jni.env(), &event, 1, 0, mask, ints,
                                                            floats, nullptr));
        ExpectMotionEventReset(event);
        EXPECT_EQ(jni.env()->ExceptionCheck(), JNI_FALSE);
    }
}

TEST_F(GameActivityEventsHostTest, FromPackedJavaDestroysHistoryAndPreservesPendingJniException) {
    constexpr uint64_t kMask =
            (uint64_t{1} << AMOTION_EVENT_AXIS_X) | (uint64_t{1} << AMOTION_EVENT_AXIS_Y);
    constexpr std::array<std::pair<const char*, JniFailOp>, 3> kCases = {{
            {"GetIntArrayRegion", JniFailOp::kGetIntArrayRegion},
            {"GetFloatArrayRegion", JniFailOp::kGetFloatArrayRegion},
            {"GetLongArrayRegion", JniFailOp::kGetLongArrayRegion},
    }};

    for (const auto& [label, fail_op] : kCases) {
        SCOPED_TRACE(label);
        FakePackedJniEnv jni;
        // packedPointerCount=2, historySize=2: needInts=4, needFloats=2*4+2*2*2=16, needTimes=2.
        jintArray ints = jni.MakeIntArray(std::vector<jint>(4, 0));
        jfloatArray floats = jni.MakeFloatArray(std::vector<jfloat>(16, 0.0f));
        jlongArray hist_times = jni.MakeLongArray(std::vector<jlong>(2, 100));
        jni.SetFailOp(fail_op);

        GameActivityMotionEvent event{};
        event.pointerCount = 5;
        ScopedMotionEventDestroy cleanup(&event);

        EXPECT_FALSE(GameActivityMotionEvent_fromPackedJava(jni.env(), &event, 2, 2, kMask, ints,
                                                            floats, hist_times));
        EXPECT_TRUE(jni.fail_triggered());
        ExpectMotionEventReset(event);
        EXPECT_EQ(jni.env()->ExceptionCheck(), JNI_TRUE);
        EXPECT_EQ(jni.exception_clear_count(), 0);
    }
}

TEST_F(GameActivityEventsHostTest, FromPackedJavaScratchHistoryOomDropsHistoryAndPreservesBuffer) {
    constexpr uint64_t kMask =
            (uint64_t{1} << AMOTION_EVENT_AXIS_X) | (uint64_t{1} << AMOTION_EVENT_AXIS_Y);
    // 1 pointer, 2 axes, 3 history samples: 2 ints, 4 + 6 = 10 floats (fits in stack buffer).
    FakePackedJniEnv jni;
    jintArray ints = jni.MakeIntArray({11, 2});
    jfloatArray floats =
            jni.MakeFloatArray({10.0f, 20.0f, 1.5f, 2.5f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f});
    jlongArray hist_times = jni.MakeLongArray({100, 200, 300});

    // Fail millis (0), nanos (1), and axisValues (2) growth on fresh threads.
    for (uint32_t skip_calls = 0; skip_calls < 3; ++skip_calls) {
        SCOPED_TRACE(::testing::Message() << "skip_calls=" << skip_calls);
        ClearCapturedLogs();
        ResetAllFaults();
        InjectMallocFault(FaultMode::kOneShot, skip_calls);

        bool ok = false;
        GameActivityMotionEvent event{};
        std::thread worker([&]() {
            ok = GameActivityMotionEvent_fromPackedJavaScratch(jni.env(), &event, 1, 3, kMask, ints,
                                                               floats, hist_times);
        });
        worker.join();

        EXPECT_TRUE(ok);
        EXPECT_EQ(GetMallocFaultTriggers(), 1);
        EXPECT_EQ(event.pointerCount, 1U);
        EXPECT_EQ(event.pointers[0].id, 11);
        EXPECT_EQ(event.pointers[0].toolType, 2);
        EXPECT_FLOAT_EQ(event.pointers[0].rawX, 10.0f);
        EXPECT_FLOAT_EQ(event.pointers[0].rawY, 20.0f);
        EXPECT_FLOAT_EQ(event.pointers[0].axisValues[AMOTION_EVENT_AXIS_X], 1.5f);
        EXPECT_FLOAT_EQ(event.pointers[0].axisValues[AMOTION_EVENT_AXIS_Y], 2.5f);
        EXPECT_EQ(event.historySize, 0);
        EXPECT_EQ(event.historicalAxisValues, nullptr);
        EXPECT_EQ(event.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(event.historicalEventTimesNanos, nullptr);
        EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN,
                                    "Failed to allocate scratch historical motion buffers"),
                  1U);
    }

    // Failed growth must preserve the previously allocated scratch buffer and capacity.
    std::thread reuse_worker([&]() {
        jfloatArray large_floats = jni.MakeFloatArray(std::vector<jfloat>(4 + 8 * 2, 0.0f));
        jlongArray large_times = jni.MakeLongArray(std::vector<jlong>(8, 500));

        ResetAllFaults();
        GameActivityMotionEvent warm{};
        ASSERT_TRUE(GameActivityMotionEvent_fromPackedJavaScratch(jni.env(), &warm, 1, 2, kMask,
                                                                  ints, floats, hist_times));
        ASSERT_EQ(warm.historySize, 2);
        const int64_t* warm_millis = warm.historicalEventTimesMillis;
        const int64_t* warm_nanos = warm.historicalEventTimesNanos;
        const float* warm_axes = warm.historicalAxisValues;

        InjectMallocFault(FaultMode::kOneShot, 0);
        GameActivityMotionEvent failed_grow{};
        ASSERT_TRUE(GameActivityMotionEvent_fromPackedJavaScratch(jni.env(), &failed_grow, 1, 8,
                                                                  kMask, ints, large_floats,
                                                                  large_times));
        EXPECT_EQ(failed_grow.historySize, 0);
        EXPECT_EQ(failed_grow.historicalAxisValues, nullptr);
        EXPECT_EQ(failed_grow.historicalEventTimesMillis, nullptr);
        EXPECT_EQ(failed_grow.historicalEventTimesNanos, nullptr);
        EXPECT_EQ(GetMallocFaultTriggers(), 1);

        ResetAllFaults();
        InjectMallocFault(FaultMode::kSticky);
        GameActivityMotionEvent after{};
        ASSERT_TRUE(GameActivityMotionEvent_fromPackedJavaScratch(jni.env(), &after, 1, 2, kMask,
                                                                  ints, floats, hist_times));
        EXPECT_EQ(GetMallocFaultTriggers(), 0);
        EXPECT_EQ(after.historySize, 2);
        EXPECT_EQ(after.historicalEventTimesMillis, warm_millis);
        EXPECT_EQ(after.historicalEventTimesNanos, warm_nanos);
        EXPECT_EQ(after.historicalAxisValues, warm_axes);
    });
    reuse_worker.join();
}

TEST_F(GameActivityEventsHostTest, FromPackedJavaScratchPackedFloatsOomReturnsFalseAndResets) {
    constexpr uint64_t kMask =
            (uint64_t{1} << AMOTION_EVENT_AXIS_X) | (uint64_t{1} << AMOTION_EVENT_AXIS_Y);
    // 8 pointers, 2 axes, 16 history samples: 8*4 + 16*8*2 = 288 floats (> 256).
    constexpr int kPointers = 8;
    constexpr int kHistory = 16;
    FakePackedJniEnv jni;
    jintArray ints = jni.MakeIntArray(std::vector<jint>(kPointers * 2, 1));
    jfloatArray floats = jni.MakeFloatArray(std::vector<jfloat>(288, 3.0f));
    jlongArray hist_times = jni.MakeLongArray(std::vector<jlong>(kHistory, 42));

    // Scratch path: skip_calls=3 lets millis, nanos, axisValues succeed and fails packedFloats.
    ClearCapturedLogs();
    ResetAllFaults();
    InjectMallocFault(FaultMode::kOneShot, 3);
    bool ok = true;
    GameActivityMotionEvent event{};
    event.pointerCount = 5;
    std::thread scratch_worker([&]() {
        ok = GameActivityMotionEvent_fromPackedJavaScratch(jni.env(), &event, kPointers, kHistory,
                                                           kMask, ints, floats, hist_times);
    });
    scratch_worker.join();
    EXPECT_FALSE(ok);
    EXPECT_EQ(GetMallocFaultTriggers(), 1);
    ExpectMotionEventReset(event);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR,
                                "Failed to allocate packed MotionEvent float buffer"),
              1U);

    // Heap path: skip_calls=3 lets allocHistoricalBuffers succeed and frees it on packedFloats OOM.
    ClearCapturedLogs();
    ResetAllFaults();
    InjectMallocFault(FaultMode::kOneShot, 3);
    GameActivityMotionEvent heap_event{};
    ScopedMotionEventDestroy cleanup(&heap_event);
    std::thread heap_worker([&]() {
        ok = GameActivityMotionEvent_fromPackedJava(jni.env(), &heap_event, kPointers, kHistory,
                                                    kMask, ints, floats, hist_times);
    });
    heap_worker.join();
    EXPECT_FALSE(ok);
    EXPECT_EQ(GetMallocFaultTriggers(), 1);
    ExpectMotionEventReset(heap_event);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR,
                                "Failed to allocate packed MotionEvent float buffer"),
              1U);
}

TEST_F(GameActivityEventsHostTest, FromPackedJavaScratchReusesLargePackedFloatsBuffer) {
    constexpr uint64_t kMask =
            (uint64_t{1} << AMOTION_EVENT_AXIS_X) | (uint64_t{1} << AMOTION_EVENT_AXIS_Y);
    // 8 pointers, 2 axes: history=16 -> 288 floats; history=15 -> 272 floats (both > 256).
    constexpr int kPointers = 8;
    std::vector<jfloat> raw_floats(288, 0.0f);
    for (size_t i = 0; i < raw_floats.size(); ++i) {
        raw_floats[i] = static_cast<jfloat>(i + 1) * 0.5f;
    }
    FakePackedJniEnv jni;
    jintArray ints = jni.MakeIntArray(std::vector<jint>(kPointers * 2, 7));
    jfloatArray floats = jni.MakeFloatArray(raw_floats);
    jlongArray hist_times = jni.MakeLongArray(std::vector<jlong>(16, 999));

    std::thread worker([&]() {
        ResetAllFaults();
        GameActivityMotionEvent first{};
        ASSERT_TRUE(GameActivityMotionEvent_fromPackedJavaScratch(jni.env(), &first, kPointers, 16,
                                                                  kMask, ints, floats, hist_times));
        ASSERT_EQ(first.pointerCount, static_cast<uint32_t>(kPointers));
        ASSERT_EQ(first.historySize, 16);

        // Steady state: same and smaller >256 float counts must perform zero new mallocs.
        ResetAllFaults();
        InjectMallocFault(FaultMode::kSticky);

        GameActivityMotionEvent same{};
        ASSERT_TRUE(GameActivityMotionEvent_fromPackedJavaScratch(jni.env(), &same, kPointers, 16,
                                                                  kMask, ints, floats, hist_times));
        EXPECT_EQ(same.historySize, 16);
        EXPECT_FLOAT_EQ(same.pointers[0].rawX, 0.5f);
        EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&same, AMOTION_EVENT_AXIS_Y,
                                                                       7, 15),
                        144.0f);

        GameActivityMotionEvent smaller{};
        ASSERT_TRUE(GameActivityMotionEvent_fromPackedJavaScratch(jni.env(), &smaller, kPointers,
                                                                  15, kMask, ints, floats,
                                                                  hist_times));
        EXPECT_EQ(smaller.historySize, 15);
        EXPECT_FLOAT_EQ(smaller.pointers[0].rawY, 1.0f);
        EXPECT_FLOAT_EQ(GameActivityMotionEvent_getHistoricalAxisValue(&smaller,
                                                                       AMOTION_EVENT_AXIS_Y, 7, 14),
                        136.0f);
        EXPECT_EQ(GetMallocFaultTriggers(), 0);
    });
    worker.join();
}

} // namespace
