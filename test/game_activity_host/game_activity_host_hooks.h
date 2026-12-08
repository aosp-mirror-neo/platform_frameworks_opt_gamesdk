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

#ifndef GAME_ACTIVITY_HOST_HOOKS_H
#define GAME_ACTIVITY_HOST_HOOKS_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

ssize_t game_activity_host_write(int fd, const void* buf, size_t count);
int game_activity_host_clock_gettime(clockid_t clock_id, struct timespec* tp);
int game_activity_host_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
                                              const struct timespec* abstime);

#ifdef __cplusplus
} // extern "C"

#include <android/asset_manager.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <game-activity/GameActivity.h>
#include <game-activity/native_app_glue/android_native_app_glue.h>

#include <functional>

namespace game_activity_host {

enum class FaultMode {
    kNone = 0,
    kOneShot = 1,
};

void SetTimeScale(uint32_t scale);
double VirtualNowMs();
void AdvanceVirtualClockMs(double virtual_ms);
int GetTimedWaitTimeoutCount();

void InjectWriteFault(FaultMode mode, int err_no, int target_fd = -1);
void ClearWriteFault();
int GetWriteFaultTriggers();

void ResetAllFaults();

ANativeWindow* CreateNativeWindow();
int GetNativeWindowRefCount(ANativeWindow* window);
int GetLiveNativeWindowCount();
int GetNativeWindowViolationCount();

int GetLiveConfigurationCount();
int GetConfigurationViolationCount();
bool IsConfigurationAliveForAssetManager(AAssetManager* asset_manager);

int GetLiveLooperCount();
int GetLooperWakeCount(ALooper* looper);
bool WaitForLooperBlockingInPoll(ALooper* looper, int timeout_real_ms);

void RegisterActivity(GameActivity* activity);
void UnregisterActivity(GameActivity* activity);
int GetActivityInternalRefCount(GameActivity* activity);
int GetTotalActivityInternalRefCount();
int GetActivityViolationCount();

using AndroidMainHandler = std::function<void(struct android_app*)>;
void SetAndroidMainHandler(GameActivity* activity, AndroidMainHandler handler);
void ClearAndroidMainHandler(GameActivity* activity);

bool WaitForAllNativeThreadsExited(int timeout_real_ms);
void ResetHostEnvironment();

} // namespace game_activity_host
#endif // __cplusplus

#endif // GAME_ACTIVITY_HOST_HOOKS_H
