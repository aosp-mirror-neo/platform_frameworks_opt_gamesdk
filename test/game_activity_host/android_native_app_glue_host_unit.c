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

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <android/configuration.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../game-activity/prefab-src/modules/game-activity/src/game-activity/GameActivityEvents_internal.h"
#include "../../game-activity/prefab-src/modules/game-activity/src/game-activity/GameActivity_internal.h"
#include "game-activity/native_app_glue/android_native_app_glue.h"
#include "game_activity_host_hooks.h"

#define write(fd, buf, count) game_activity_host_write((fd), (buf), (count))
#define read(fd, buf, count) game_activity_host_read((fd), (buf), (count))
#define fcntl game_activity_host_fcntl
#define malloc(size) game_activity_host_malloc((size))
#define realloc(ptr, size) game_activity_host_realloc((ptr), (size))
#define clock_gettime(clk_id, tp) game_activity_host_clock_gettime((clk_id), (tp))
#define pthread_cond_timedwait(cond, mutex, abstime) \
    game_activity_host_pthread_cond_timedwait((cond), (mutex), (abstime))
#define pthread_cond_wait(cond, mutex) game_activity_host_pthread_cond_wait((cond), (mutex))

#include "../../game-activity/prefab-src/modules/game-activity/src/game-activity/native_app_glue/android_native_app_glue.c"
#undef malloc

struct game_activity_host_test_arena {
    android_input_arena arena;
};

struct game_activity_host_test_arena* game_activity_host_arena_create(void) {
    return (struct game_activity_host_test_arena*)
            calloc(1, sizeof(struct game_activity_host_test_arena));
}

void game_activity_host_arena_destroy(struct game_activity_host_test_arena* handle) {
    if (handle == NULL) {
        return;
    }
    android_input_arena_destroy(&handle->arena);
    free(handle);
}

void game_activity_host_arena_reset(struct game_activity_host_test_arena* handle) {
    android_input_arena_reset(&handle->arena);
}

void* game_activity_host_arena_alloc(struct game_activity_host_test_arena* handle,
                                     size_t size_bytes) {
    return android_input_arena_alloc(&handle->arena, size_bytes);
}

void game_activity_host_arena_copy_motion_event(GameActivityMotionEvent* dst,
                                                const GameActivityMotionEvent* src,
                                                struct game_activity_host_test_arena* handle) {
    copy_motion_event_to_arena(dst, src, &handle->arena);
}

void game_activity_host_arena_get_stats(const struct game_activity_host_test_arena* handle,
                                        size_t* total_allocated, size_t* compacted_bytes) {
    if (total_allocated != NULL) {
        *total_allocated = handle->arena.totalAllocatedBytes;
    }
    if (compacted_bytes != NULL) {
        *compacted_bytes = handle->arena.compactedBytes;
    }
}

void game_activity_host_app_get_arena_stats(const struct android_app* app, int buf_ix,
                                            size_t* total_allocated, size_t* compacted_bytes) {
    const android_input_arena* arena = &to_impl_const(app)->inputArenas[buf_ix];
    if (total_allocated != NULL) {
        *total_allocated = arena->totalAllocatedBytes;
    }
    if (compacted_bytes != NULL) {
        *compacted_bytes = arena->compactedBytes;
    }
}
