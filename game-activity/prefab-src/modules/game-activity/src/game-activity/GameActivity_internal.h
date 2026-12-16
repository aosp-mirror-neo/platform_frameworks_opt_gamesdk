/*
 * Copyright (C) 2026 The Android Open Source Project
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

#ifndef ANDROID_GAME_SDK_GAME_ACTIVITY_INTERNAL_H
#define ANDROID_GAME_SDK_GAME_ACTIVITY_INTERNAL_H

#include <game-activity/GameActivity.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Retains an additional ownership reference to the NativeCode backing
 * `activity` so fields accessed by a background native game thread (`vm`,
 * `javaGameActivity`, `assetManager`, data directory strings, and work-pipe
 * descriptors) remain valid if the thread outlives `terminateNativeCode`.
 */
void GameActivity_retainInternal(GameActivity* activity);

/**
 * Releases an ownership reference previously acquired via
 * `GameActivity_retainInternal`, freeing JNI global references and the
 * `NativeCode` allocation when the final reference drops.
 */
void GameActivity_releaseInternal(GameActivity* activity);

/**
 * Registers the android_native_app_glue `onTouchEvent` callback pointer on
 * `activity` so `GameActivity` can marshal historical motion samples through
 * reusable UI-thread scratch storage directly into the glue's per-buffer arena
 * without per-event heap allocations.
 */
void GameActivity_registerGlueTouchCallbackInternal(
        GameActivity* activity,
        bool (*glueOnTouchEvent)(GameActivity*, const GameActivityMotionEvent*));

#ifdef __cplusplus
}
#endif

#endif // ANDROID_GAME_SDK_GAME_ACTIVITY_INTERNAL_H
