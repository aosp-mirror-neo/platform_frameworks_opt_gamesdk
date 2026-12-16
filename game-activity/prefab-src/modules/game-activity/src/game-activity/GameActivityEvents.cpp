/*
 * Copyright (C) 2022 The Android Open Source Project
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

#include <game-activity/GameActivityEvents.h>
#include <game-activity/GameActivityLog.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "GameActivityEvents_internal.h"
#include "system_utils.h"

static_assert(GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT <= 64,
              "enabledAxes bitmask requires <= 64 axes");

// Axes populated for pure AINPUT_SOURCE_TOUCHSCREEN events, including
// AXIS_DISTANCE and AXIS_TILT. Skipping joystick, gamepad, mouse, scroll, and
// other non-touchscreen axes avoids wasted marshaling on pure touchscreen
// events while preserving full axis reporting for other input sources
// (including combined stylus sources).
static constexpr uint64_t kTouchscreenAxesMask = (1ULL << AMOTION_EVENT_AXIS_X) |
        (1ULL << AMOTION_EVENT_AXIS_Y) | (1ULL << AMOTION_EVENT_AXIS_PRESSURE) |
        (1ULL << AMOTION_EVENT_AXIS_SIZE) | (1ULL << AMOTION_EVENT_AXIS_TOUCH_MAJOR) |
        (1ULL << AMOTION_EVENT_AXIS_TOUCH_MINOR) | (1ULL << AMOTION_EVENT_AXIS_TOOL_MAJOR) |
        (1ULL << AMOTION_EVENT_AXIS_TOOL_MINOR) | (1ULL << AMOTION_EVENT_AXIS_ORIENTATION) |
        (1ULL << AMOTION_EVENT_AXIS_DISTANCE) | (1ULL << AMOTION_EVENT_AXIS_TILT);

static std::atomic<uint64_t> gEnabledAxesMask{(1ULL << AMOTION_EVENT_AXIS_X) |
                                              (1ULL << AMOTION_EVENT_AXIS_Y)};

static inline bool isAxisEnabled(int32_t axis) {
    if (axis < 0 || axis >= GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT) {
        return false;
    }
    return (gEnabledAxesMask.load(std::memory_order_acquire) & (1ULL << axis)) != 0;
}

static inline uint64_t getActiveAxesMaskForSource(int32_t source) {
    uint64_t mask = gEnabledAxesMask.load(std::memory_order_acquire);
    if (source == AINPUT_SOURCE_TOUCHSCREEN) {
        mask &= kTouchscreenAxesMask;
    }
    return mask;
}

extern "C" uint64_t GameActivityEvents_getActiveAxesMaskForSource(int32_t source) {
    return getActiveAxesMaskForSource(source);
}

extern "C" void GameActivityPointerAxes_enableAxis(int32_t axis) {
    if (axis < 0 || axis >= GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT) {
        return;
    }

    gEnabledAxesMask.fetch_or(1ULL << axis, std::memory_order_acq_rel);
}

float GameActivityPointerAxes_getAxisValue(const GameActivityPointerAxes* pointerInfo,
                                           int32_t axis) {
    if (axis < 0 || axis >= GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT) {
        return 0;
    }

    if (!isAxisEnabled(axis)) {
        ALOGW("Axis %d must be enabled before it can be accessed.", axis);
        return 0;
    }

    return pointerInfo->axisValues[axis];
}

extern "C" void GameActivityPointerAxes_disableAxis(int32_t axis) {
    if (axis < 0 || axis >= GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT) {
        return;
    }

    gEnabledAxesMask.fetch_and(~(1ULL << axis), std::memory_order_acq_rel);
}

float GameActivityMotionEvent_getHistoricalAxisValue(const GameActivityMotionEvent* event, int axis,
                                                     int pointerIndex, int historyPos) {
    if (axis < 0 || axis >= GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT) {
        ALOGE("Invalid axis %d", axis);
        return -1;
    }
    if (pointerIndex < 0 || pointerIndex >= static_cast<int>(event->pointerCount)) {
        ALOGE("Invalid pointer index %d", pointerIndex);
        return -1;
    }
    if (historyPos < 0 || historyPos >= event->historySize) {
        ALOGE("Invalid history index %d", historyPos);
        return -1;
    }
    if (!isAxisEnabled(axis)) {
        ALOGW("Axis %d must be enabled before it can be accessed.", axis);
        return 0;
    }
    if (event->historicalAxisValues == nullptr) {
        return 0;
    }

    const size_t pointerOffset =
            static_cast<size_t>(pointerIndex) * GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT;
    const size_t historyValuesOffset = static_cast<size_t>(historyPos) *
            static_cast<size_t>(event->pointerCount) * GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT;
    return event
            ->historicalAxisValues[historyValuesOffset + pointerOffset + static_cast<size_t>(axis)];
}

// Computes historical axis value count for pointerCount * historySize with
// overflow checks. Returns false on invalid counts or size_t overflow.
extern "C" bool GameActivityMotionEvent_computeHistoricalAxisCount(size_t pointerCount,
                                                                   int historySize,
                                                                   size_t* outAxisValuesCount) {
    if (historySize <= 0 || pointerCount == 0) {
        return false;
    }

    const size_t historyCount = static_cast<size_t>(historySize);
    size_t axisValuesCount = 0;
    bool overflow = historyCount > SIZE_MAX / sizeof(int64_t) ||
            pointerCount > SIZE_MAX / GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT;
    if (!overflow) {
        const size_t axesPerSample = pointerCount * GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT;
        overflow = historyCount > SIZE_MAX / axesPerSample;
        if (!overflow) {
            axisValuesCount = historyCount * axesPerSample;
            overflow = axisValuesCount > SIZE_MAX / sizeof(float);
        }
    }
    if (overflow) {
        ALOGW("Overflow computing historical motion buffer size (historySize=%d, pointerCount=%zu);"
              " dropping history",
              historySize, pointerCount);
        return false;
    }
    *outAxisValuesCount = axisValuesCount;
    return true;
}

// Resets historical buffer fields on event and allocates zeroed axis and
// timestamp arrays for pointerCount * historySize samples with overflow checks.
// Returns false (leaving fields nulled and historySize set to 0) on invalid
// counts, overflow, or allocation failure. Logs a warning on overflow or
// allocation failure.
static bool allocHistoricalBuffers(GameActivityMotionEvent* event, size_t pointerCount,
                                   int historySize) {
    event->historySize = 0;
    event->historicalAxisValues = nullptr;
    event->historicalEventTimesMillis = nullptr;
    event->historicalEventTimesNanos = nullptr;

    size_t axisValuesCount = 0;
    if (!GameActivityMotionEvent_computeHistoricalAxisCount(pointerCount, historySize,
                                                            &axisValuesCount)) {
        return false;
    }
    const size_t historyCount = static_cast<size_t>(historySize);
    float* historicalAxisValues = static_cast<float*>(calloc(axisValuesCount, sizeof(float)));
    int64_t* historicalMillis = static_cast<int64_t*>(malloc(sizeof(int64_t) * historyCount));
    int64_t* historicalNanos = static_cast<int64_t*>(malloc(sizeof(int64_t) * historyCount));
    if (historicalAxisValues == nullptr || historicalMillis == nullptr ||
        historicalNanos == nullptr) {
        ALOGW("Failed to allocate historical motion buffers (historySize=%d, pointerCount=%zu);"
              " dropping history",
              historySize, pointerCount);
        free(historicalAxisValues);
        free(historicalMillis);
        free(historicalNanos);
        return false;
    }

    event->historySize = historySize;
    event->historicalAxisValues = historicalAxisValues;
    event->historicalEventTimesMillis = historicalMillis;
    event->historicalEventTimesNanos = historicalNanos;
    return true;
}

namespace {

template <typename T>
class ScratchArray {
public:
    ScratchArray() = default;
    ~ScratchArray() {
        free(data_);
    }

    ScratchArray(const ScratchArray&) = delete;
    ScratchArray& operator=(const ScratchArray&) = delete;
    ScratchArray(ScratchArray&&) = delete;
    ScratchArray& operator=(ScratchArray&&) = delete;

    bool ensureCapacity(size_t count) {
        if (count <= capacity_) {
            return true;
        }
        if (count > SIZE_MAX / sizeof(T)) {
            return false;
        }
        T* next = static_cast<T*>(malloc(count * sizeof(T)));
        if (next == nullptr) {
            return false;
        }
        free(data_);
        data_ = next;
        capacity_ = count;
        return true;
    }

    T* data() {
        return data_;
    }

private:
    T* data_ = nullptr;
    size_t capacity_ = 0;
};

struct MotionEventHistoryScratch {
    ScratchArray<int64_t> millis;
    ScratchArray<int64_t> nanos;
    ScratchArray<float> axisValues;
    ScratchArray<jfloat> packedFloats;
};

thread_local MotionEventHistoryScratch gHistoryScratch;

struct ArenaChunkRange {
    uintptr_t start;
    uintptr_t end;
};

struct ArenaChunkRegistry {
    std::mutex mutex;
    std::vector<ArenaChunkRange> chunks;
};

ArenaChunkRegistry& getArenaChunkRegistry() {
    static ArenaChunkRegistry* const registry = new ArenaChunkRegistry();
    return *registry;
}

static std::atomic<size_t> gArenaChunkCount{0};

} // namespace

extern "C" void GameActivityMotionEvent_registerArenaChunk(const void* start, size_t sizeBytes) {
    if (start == nullptr || sizeBytes == 0) {
        return;
    }
    const uintptr_t begin = reinterpret_cast<uintptr_t>(start);
    ArenaChunkRegistry& registry = getArenaChunkRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.chunks.push_back({begin, begin + sizeBytes});
    gArenaChunkCount.store(registry.chunks.size(), std::memory_order_release);
}

extern "C" void GameActivityMotionEvent_unregisterArenaChunk(const void* start) {
    if (start == nullptr) {
        return;
    }
    const uintptr_t begin = reinterpret_cast<uintptr_t>(start);
    ArenaChunkRegistry& registry = getArenaChunkRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    for (size_t i = 0; i < registry.chunks.size(); ++i) {
        if (registry.chunks[i].start == begin) {
            registry.chunks[i] = registry.chunks.back();
            registry.chunks.pop_back();
            break;
        }
    }
    gArenaChunkCount.store(registry.chunks.size(), std::memory_order_release);
}

extern "C" bool GameActivityMotionEvent_isArenaPointer(const void* ptr) {
    if (ptr == nullptr || gArenaChunkCount.load(std::memory_order_acquire) == 0) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    ArenaChunkRegistry& registry = getArenaChunkRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    for (const ArenaChunkRange& range : registry.chunks) {
        if (addr >= range.start && addr < range.end) {
            return true;
        }
    }
    return false;
}

extern "C" void GameActivityMotionEvent_destroy(GameActivityMotionEvent* c_event) {
    if (c_event == nullptr) {
        return;
    }
    if (c_event->historicalAxisValues != nullptr &&
        !GameActivityMotionEvent_isArenaPointer(c_event->historicalAxisValues)) {
        free(c_event->historicalAxisValues);
    }
    if (c_event->historicalEventTimesMillis != nullptr &&
        !GameActivityMotionEvent_isArenaPointer(c_event->historicalEventTimesMillis)) {
        free(c_event->historicalEventTimesMillis);
    }
    if (c_event->historicalEventTimesNanos != nullptr &&
        !GameActivityMotionEvent_isArenaPointer(c_event->historicalEventTimesNanos)) {
        free(c_event->historicalEventTimesNanos);
    }
    c_event->historicalAxisValues = nullptr;
    c_event->historicalEventTimesMillis = nullptr;
    c_event->historicalEventTimesNanos = nullptr;
    c_event->historySize = 0;
}

static bool populateMotionEventFromPackedJava(JNIEnv* env, GameActivityMotionEvent* out_event,
                                              int packedPointerCount, int historySize,
                                              uint64_t activeAxesMask, jintArray packedInts,
                                              jfloatArray packedFloats, jlongArray packedHistTimes,
                                              bool useScratchHistory) {
    out_event->pointerCount = 0;
    out_event->historySize = 0;
    out_event->historicalAxisValues = nullptr;
    out_event->historicalEventTimesMillis = nullptr;
    out_event->historicalEventTimesNanos = nullptr;

    if (packedPointerCount < 0 || historySize < 0) {
        ALOGE("Invalid packed MotionEvent counts (packedPointerCount=%d, historySize=%d)",
              packedPointerCount, historySize);
        return false;
    }

    constexpr uint64_t kValidAxesMask = (GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT == 64)
            ? ~uint64_t{0}
            : ((uint64_t{1} << GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT) - 1U);
    if ((activeAxesMask & ~kValidAxesMask) != 0) {
        ALOGE("Invalid packed MotionEvent activeAxesMask: 0x%llx",
              static_cast<unsigned long long>(activeAxesMask));
        return false;
    }

    if (packedPointerCount == 0) {
        return true;
    }

    int activeAxes[GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT];
    int activeAxisCount = 0;
    {
        uint64_t m = activeAxesMask;
        while (m != 0) {
            int axis = __builtin_ctzll(m);
            m &= m - 1;
            activeAxes[activeAxisCount++] = axis;
        }
    }

    const int storedPointerCount =
            std::min(packedPointerCount, GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT);
    const size_t packedPtrSz = static_cast<size_t>(packedPointerCount);
    const size_t storedPtrSz = static_cast<size_t>(storedPointerCount);
    const size_t histSz = static_cast<size_t>(historySize);
    const size_t axisSz = static_cast<size_t>(activeAxisCount);
    const size_t ptrFloatStride = 2U + axisSz;
    constexpr size_t kMaxJSize = static_cast<size_t>(INT32_MAX);

    if (packedPtrSz > kMaxJSize / 2U || packedPtrSz > kMaxJSize / ptrFloatStride) {
        ALOGE("Overflow computing packed MotionEvent buffer size (pointers=%d, axes=%d)",
              packedPointerCount, activeAxisCount);
        return false;
    }
    const size_t packedCurrentFloats = packedPtrSz * ptrFloatStride;
    size_t packedHistFloats = 0;
    if (histSz > 0 && axisSz > 0) {
        if (packedPtrSz > kMaxJSize / axisSz ||
            histSz > (kMaxJSize - packedCurrentFloats) / (packedPtrSz * axisSz)) {
            ALOGE("Overflow computing packed MotionEvent history size (pointers=%d, history=%d,"
                  " axes=%d)",
                  packedPointerCount, historySize, activeAxisCount);
            return false;
        }
        packedHistFloats = histSz * packedPtrSz * axisSz;
    }

    const jsize needInts = static_cast<jsize>(packedPtrSz * 2U);
    const jsize needFloats = static_cast<jsize>(packedCurrentFloats + packedHistFloats);
    if (packedInts == nullptr || env->GetArrayLength(packedInts) < needInts) {
        ALOGE("Invalid packed MotionEvent int array (need %d)", static_cast<int>(needInts));
        return false;
    }
    if (packedFloats == nullptr || env->GetArrayLength(packedFloats) < needFloats) {
        ALOGE("Invalid packed MotionEvent float array (need %d)", static_cast<int>(needFloats));
        return false;
    }
    if (historySize > 0 &&
        (packedHistTimes == nullptr ||
         env->GetArrayLength(packedHistTimes) < static_cast<jsize>(historySize))) {
        ALOGE("Invalid packed MotionEvent historical timestamp array (need %d)", historySize);
        return false;
    }

    int storedHistorySize = historySize;
    if (storedHistorySize > 0) {
        if (useScratchHistory) {
            size_t totalHistFloats = 0;
            if (!GameActivityMotionEvent_computeHistoricalAxisCount(storedPtrSz, storedHistorySize,
                                                                    &totalHistFloats)) {
                storedHistorySize = 0;
            } else {
                const size_t historyCount = static_cast<size_t>(storedHistorySize);
                if (!gHistoryScratch.millis.ensureCapacity(historyCount) ||
                    !gHistoryScratch.nanos.ensureCapacity(historyCount) ||
                    !gHistoryScratch.axisValues.ensureCapacity(totalHistFloats)) {
                    ALOGW("Failed to allocate scratch historical motion buffers (historySize=%d,"
                          " pointerCount=%zu); dropping history",
                          storedHistorySize, storedPtrSz);
                    storedHistorySize = 0;
                } else {
                    out_event->historySize = storedHistorySize;
                    out_event->historicalEventTimesMillis = gHistoryScratch.millis.data();
                    out_event->historicalEventTimesNanos = gHistoryScratch.nanos.data();
                    out_event->historicalAxisValues = gHistoryScratch.axisValues.data();
                    std::memset(out_event->historicalAxisValues, 0,
                                totalHistFloats * sizeof(float));
                }
            }
        } else if (!allocHistoricalBuffers(out_event, storedPtrSz, storedHistorySize)) {
            storedHistorySize = 0;
        }
    }

    auto resetHistoryOnError = [&]() {
        if (useScratchHistory) {
            out_event->historySize = 0;
            out_event->historicalAxisValues = nullptr;
            out_event->historicalEventTimesMillis = nullptr;
            out_event->historicalEventTimesNanos = nullptr;
        } else {
            GameActivityMotionEvent_destroy(out_event);
        }
    };

    jint ints[GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT * 2];
    env->GetIntArrayRegion(packedInts, 0, static_cast<jsize>(storedPtrSz * 2U), ints);
    if (env->ExceptionCheck()) {
        ALOGE("JNI exception reading packed MotionEvent int array");
        resetHistoryOnError();
        return false;
    }

    const size_t copyFloatsSz = (storedHistorySize > 0) ? (packedCurrentFloats + packedHistFloats)
                                                        : (storedPtrSz * ptrFloatStride);
    constexpr size_t kStackFloatCapacity = 256;
    jfloat stackFloats[kStackFloatCapacity];
    jfloat* floats = stackFloats;
    if (copyFloatsSz > kStackFloatCapacity) {
        if (!gHistoryScratch.packedFloats.ensureCapacity(copyFloatsSz)) {
            ALOGE("Failed to allocate packed MotionEvent float buffer (%zu floats)", copyFloatsSz);
            resetHistoryOnError();
            return false;
        }
        floats = gHistoryScratch.packedFloats.data();
    }
    env->GetFloatArrayRegion(packedFloats, 0, static_cast<jsize>(copyFloatsSz), floats);
    if (env->ExceptionCheck()) {
        ALOGE("JNI exception reading packed MotionEvent float array");
        resetHistoryOnError();
        return false;
    }

    if (storedHistorySize > 0) {
        static_assert(sizeof(jlong) == sizeof(int64_t), "jlong must match int64_t size");
        static_assert(alignof(jlong) == alignof(int64_t), "jlong must match int64_t alignment");
        env->GetLongArrayRegion(packedHistTimes, 0, static_cast<jsize>(storedHistorySize),
                                reinterpret_cast<jlong*>(out_event->historicalEventTimesMillis));
        if (env->ExceptionCheck()) {
            ALOGE("JNI exception reading packed MotionEvent historical timestamp array");
            resetHistoryOnError();
            return false;
        }
    }

    for (int i = 0; i < storedPointerCount; ++i) {
        const size_t intBase = static_cast<size_t>(i) * 2U;
        const size_t floatBase = static_cast<size_t>(i) * ptrFloatStride;
        GameActivityPointerAxes& ptr = out_event->pointers[i];
        ptr.id = ints[intBase];
        ptr.toolType = ints[intBase + 1];
        std::memset(ptr.axisValues, 0, sizeof(ptr.axisValues));
        ptr.rawX = floats[floatBase];
        ptr.rawY = floats[floatBase + 1];
        for (int a = 0; a < activeAxisCount; ++a) {
            ptr.axisValues[activeAxes[a]] = floats[floatBase + 2U + static_cast<size_t>(a)];
        }
    }

    for (int h = 0; h < storedHistorySize; ++h) {
        out_event->historicalEventTimesNanos[h] =
                out_event->historicalEventTimesMillis[h] * 1000000LL;
        const size_t outHistBase =
                static_cast<size_t>(h) * storedPtrSz * GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT;
        const size_t inHistBase =
                packedCurrentFloats + static_cast<size_t>(h) * packedPtrSz * axisSz;
        for (int i = 0; i < storedPointerCount; ++i) {
            float* axisValues =
                    &out_event->historicalAxisValues[outHistBase +
                                                     static_cast<size_t>(i) *
                                                             GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT];
            const size_t inPtrBase = inHistBase + static_cast<size_t>(i) * axisSz;
            for (int a = 0; a < activeAxisCount; ++a) {
                axisValues[activeAxes[a]] = floats[inPtrBase + static_cast<size_t>(a)];
            }
        }
    }

    out_event->pointerCount = static_cast<uint32_t>(storedPointerCount);
    return true;
}

extern "C" bool GameActivityMotionEvent_fromPackedJava(
        JNIEnv* env, GameActivityMotionEvent* out_event, int packedPointerCount, int historySize,
        uint64_t activeAxesMask, jintArray packedInts, jfloatArray packedFloats,
        jlongArray packedHistTimes) {
    return populateMotionEventFromPackedJava(env, out_event, packedPointerCount, historySize,
                                             activeAxesMask, packedInts, packedFloats,
                                             packedHistTimes, /*useScratchHistory=*/false);
}

extern "C" bool GameActivityMotionEvent_fromPackedJavaScratch(
        JNIEnv* env, GameActivityMotionEvent* out_event, int packedPointerCount, int historySize,
        uint64_t activeAxesMask, jintArray packedInts, jfloatArray packedFloats,
        jlongArray packedHistTimes) {
    return populateMotionEventFromPackedJava(env, out_event, packedPointerCount, historySize,
                                             activeAxesMask, packedInts, packedFloats,
                                             packedHistTimes, /*useScratchHistory=*/true);
}

static struct {
    jmethodID getDeviceId;
    jmethodID getSource;
    jmethodID getAction;

    jmethodID getEventTime;
    jmethodID getDownTime;

    jmethodID getFlags;
    jmethodID getMetaState;

    jmethodID getModifiers;
    jmethodID getRepeatCount;
    jmethodID getKeyCode;
    jmethodID getScanCode;
    jmethodID getUnicodeChar;
} gKeyEventClassInfo;

static void initKeyEvents(JNIEnv* env) {
    int sdkVersion = gamesdk::GetSystemPropAsInt("ro.build.version.sdk");
    gKeyEventClassInfo = {0};
    jclass keyEventClass = env->FindClass("android/view/KeyEvent");
    gKeyEventClassInfo.getDeviceId = env->GetMethodID(keyEventClass, "getDeviceId", "()I");
    gKeyEventClassInfo.getSource = env->GetMethodID(keyEventClass, "getSource", "()I");
    gKeyEventClassInfo.getAction = env->GetMethodID(keyEventClass, "getAction", "()I");
    gKeyEventClassInfo.getEventTime = env->GetMethodID(keyEventClass, "getEventTime", "()J");
    gKeyEventClassInfo.getDownTime = env->GetMethodID(keyEventClass, "getDownTime", "()J");
    gKeyEventClassInfo.getFlags = env->GetMethodID(keyEventClass, "getFlags", "()I");
    gKeyEventClassInfo.getMetaState = env->GetMethodID(keyEventClass, "getMetaState", "()I");
    if (sdkVersion >= 13) {
        gKeyEventClassInfo.getModifiers = env->GetMethodID(keyEventClass, "getModifiers", "()I");
    }
    gKeyEventClassInfo.getRepeatCount = env->GetMethodID(keyEventClass, "getRepeatCount", "()I");
    gKeyEventClassInfo.getKeyCode = env->GetMethodID(keyEventClass, "getKeyCode", "()I");
    gKeyEventClassInfo.getScanCode = env->GetMethodID(keyEventClass, "getScanCode", "()I");
    gKeyEventClassInfo.getUnicodeChar = env->GetMethodID(keyEventClass, "getUnicodeChar", "()I");
}

extern "C" void GameActivityKeyEvent_fromJava(JNIEnv* env, jobject keyEvent,
                                              GameActivityKeyEvent* out_event) {
    *out_event = {/*deviceId=*/env->CallIntMethod(keyEvent, gKeyEventClassInfo.getDeviceId),
                  /*source=*/env->CallIntMethod(keyEvent, gKeyEventClassInfo.getSource),
                  /*action=*/env->CallIntMethod(keyEvent, gKeyEventClassInfo.getAction),
                  // TODO: introduce a millisecondsToNanoseconds helper:
                  /*eventTime=*/
                  env->CallLongMethod(keyEvent, gKeyEventClassInfo.getEventTime) * 1000000,
                  /*downTime=*/
                  env->CallLongMethod(keyEvent, gKeyEventClassInfo.getDownTime) * 1000000,
                  /*flags=*/env->CallIntMethod(keyEvent, gKeyEventClassInfo.getFlags),
                  /*metaState=*/
                  env->CallIntMethod(keyEvent, gKeyEventClassInfo.getMetaState),
                  /*modifiers=*/gKeyEventClassInfo.getModifiers
                          ? env->CallIntMethod(keyEvent, gKeyEventClassInfo.getModifiers)
                          : 0,
                  /*repeatCount=*/
                  env->CallIntMethod(keyEvent, gKeyEventClassInfo.getRepeatCount),
                  /*keyCode=*/
                  env->CallIntMethod(keyEvent, gKeyEventClassInfo.getKeyCode),
                  /*scanCode=*/
                  env->CallIntMethod(keyEvent, gKeyEventClassInfo.getScanCode),
                  /*unicodeChar=*/
                  env->CallIntMethod(keyEvent, gKeyEventClassInfo.getUnicodeChar)};
}

extern "C" void GameActivityEventsInit(JNIEnv* env) {
    initKeyEvents(env);
}
