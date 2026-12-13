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

/**
 * @addtogroup GameActivity Game Activity Events Internal
 * These functions are internal details of Game Activity Events.
 * Please do not rely on anything in this file as this can be changed
 * without notice.
 * @{
 */

/**
 * @file GameActivityEvents_internal.h
 */
#ifndef ANDROID_GAME_SDK_GAME_ACTIVITY_EVENTS_INTERNAL_H
#define ANDROID_GAME_SDK_GAME_ACTIVITY_EVENTS_INTERNAL_H

#include <game-activity/GameActivityEvents.h>
#include <jni.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** \brief Performs necessary initialization steps for GameActivityEvents.
 *
 * User must call this function before calling any other functions of this unit.
 * If you use GameActivity it will call this function for you.
 */
void GameActivityEventsInit(JNIEnv* env);

/**
 * \brief Returns the active axes bitmask for the given MotionEvent source.
 */
uint64_t GameActivityEvents_getActiveAxesMaskForSource(int32_t source);

/**
 * \brief Unpack Java-marshaled `MotionEvent` pointer and history arrays into
 * `out_event`.
 *
 * `packedPointerCount` is the pointer stride used to pack `packedInts` and
 * `packedFloats`; at most `GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT`
 * pointers are stored in `out_event`. `activeAxesMask` must be the exact
 * bitmask used by Java when packing `packedFloats` so concurrent
 * `GameActivityPointerAxes_enableAxis` / `disableAxis` calls cannot
 * desynchronize the layout; `out_event->source` is not read.
 *
 * All required regions are copied out of the Java arrays before returning, with
 * no calls back into Java. Ownership of `out_event` stays with the caller.
 * Returns `false` (leaving `pointerCount == 0`, `historySize == 0`, and null
 * historical pointers) on invalid counts, invalid `activeAxesMask` bits, null
 * or undersized arrays, or a JNI exception (preserving any pending exception).
 */
bool GameActivityMotionEvent_fromPackedJava(JNIEnv* env, GameActivityMotionEvent* out_event,
                                            int packedPointerCount, int historySize,
                                            uint64_t activeAxesMask, jintArray packedInts,
                                            jfloatArray packedFloats, jlongArray packedHistTimes);

/**
 * \brief Deep-copy a `GameActivityMotionEvent`, including any historical
 * axis and timestamp buffers.
 *
 * `dst` must not own unfreed historical buffers. The caller owns `dst`. This
 * function keeps all non-historical fields if history copying fails. On invalid
 * counts, size overflow, allocation failure, or `NULL` source history pointers,
 * it sets `dst->historySize` to `0` and nulls `dst` historical pointers.
 */
void GameActivityMotionEvent_copy(GameActivityMotionEvent* dst, const GameActivityMotionEvent* src);

/**
 * \brief Convert a Java `KeyEvent` to a `GameActivityKeyEvent`.
 *
 * This is done automatically by the GameActivity: see `onKeyUp` and `onKeyDown`
 * to set a callback to consume the received events.
 * This function can be used if you re-implement events handling in your own
 * activity.
 * Ownership of out_event is maintained by the caller.
 */
void GameActivityKeyEvent_fromJava(JNIEnv* env, jobject motionEvent,
                                   GameActivityKeyEvent* out_event);

#ifdef __cplusplus
}
#endif

/** @} */

#endif // ANDROID_GAME_SDK_GAME_ACTIVITY_EVENTS_INTERNAL_H
