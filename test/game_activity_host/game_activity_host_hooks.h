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
ssize_t game_activity_host_read(int fd, void* buf, size_t count);
int game_activity_host_fcntl(int fd, int cmd, ...);
void* game_activity_host_malloc(size_t size);
void* game_activity_host_realloc(void* ptr, size_t size);
int game_activity_host_clock_gettime(clockid_t clock_id, struct timespec* tp);
int game_activity_host_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
                                              const struct timespec* abstime);
int game_activity_host_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex);

struct GameActivityMotionEvent;
struct android_app;
struct game_activity_host_test_arena;

struct game_activity_host_test_arena* game_activity_host_arena_create(void);
void game_activity_host_arena_destroy(struct game_activity_host_test_arena* handle);
void game_activity_host_arena_reset(struct game_activity_host_test_arena* handle);
void* game_activity_host_arena_alloc(struct game_activity_host_test_arena* handle,
                                     size_t size_bytes);
void game_activity_host_arena_copy_motion_event(struct GameActivityMotionEvent* dst,
                                                const struct GameActivityMotionEvent* src,
                                                struct game_activity_host_test_arena* handle);
void game_activity_host_arena_get_stats(const struct game_activity_host_test_arena* handle,
                                        size_t* total_allocated, size_t* compacted_bytes);
void game_activity_host_app_get_arena_stats(const struct android_app* app, int buf_ix,
                                            size_t* total_allocated, size_t* compacted_bytes);

#ifdef __cplusplus
} // extern "C"

#include <android/asset_manager.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <game-activity/GameActivity.h>
#include <game-activity/native_app_glue/android_native_app_glue.h>

#include <functional>
#include <string>
#include <vector>

namespace game_activity_host {

enum class FaultMode {
    kNone = 0,
    kOneShot = 1,
    kSticky = 2,
};

struct LogEntry {
    int priority;
    std::string tag;
    std::string message;
};

void SetTimeScale(uint32_t scale);
double VirtualNowMs();
void AdvanceVirtualClockMs(double virtual_ms);
int GetTimedWaitTimeoutCount();
bool WaitForCondTimedWaitEntry(pthread_cond_t* cond, int timeout_real_ms);
bool WaitForUntimedCondWaitCount(int min_waiters, int timeout_real_ms);
void CancelTimedWaitObservers();

void InjectWriteFault(FaultMode mode, int err_no, int target_fd = -1);
void ClearWriteFault();
int GetWriteFaultTriggers();

void InjectReadFault(FaultMode mode, int err_no, int target_fd = -1, uint32_t skip_calls = 0);
void ClearReadFault();
int GetReadFaultTriggers();

void InjectFcntlFault(FaultMode mode, int err_no, int target_fd = -1, int target_cmd = -1,
                      uint32_t skip_matches = 0);
void ClearFcntlFault();
int GetFcntlFaultTriggers();

void InjectMallocFault(FaultMode mode, uint32_t skip_calls = 0);
int GetMallocFaultTriggers();

void InjectReallocFault(FaultMode mode, uint32_t skip_calls = 0);
void ClearReallocFault();
int GetReallocFaultTriggers();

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
int GetMaxConcurrentAndroidMain();

std::vector<LogEntry> GetCapturedLogs();
size_t CountCapturedLogs(int priority, const std::string& substring = {});
void ClearCapturedLogs();

// Waits until GameActivity_releaseInternal reduces the activity's internal
// refcount to 0 and its AConfiguration is deleted. Does not wait for
// android_app->destroyed, ANativeWindow release, or android_app_release_ref;
// use WaitForAllNativeThreadsExited for full teardown.
bool WaitForActivityAndConfigReleased(GameActivity* activity, AAssetManager* asset_manager,
                                      int timeout_real_ms);
bool WaitForAllNativeThreadsExited(int timeout_real_ms);
void ResetHostEnvironment();

class ScopedTestArena {
public:
    ScopedTestArena() : arena_(game_activity_host_arena_create()) {}
    ScopedTestArena(const ScopedTestArena&) = delete;
    ScopedTestArena& operator=(const ScopedTestArena&) = delete;
    ~ScopedTestArena() {
        game_activity_host_arena_destroy(arena_);
    }

    game_activity_host_test_arena* get() const {
        return arena_;
    }

private:
    game_activity_host_test_arena* arena_;
};

} // namespace game_activity_host
#endif // __cplusplus

#endif // GAME_ACTIVITY_HOST_HOOKS_H
