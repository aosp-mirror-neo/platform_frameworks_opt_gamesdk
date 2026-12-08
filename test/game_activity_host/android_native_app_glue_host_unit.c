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
#define realloc(ptr, size) game_activity_host_realloc((ptr), (size))
#define clock_gettime(clk_id, tp) game_activity_host_clock_gettime((clk_id), (tp))
#define pthread_cond_timedwait(cond, mutex, abstime) \
    game_activity_host_pthread_cond_timedwait((cond), (mutex), (abstime))
#define pthread_cond_wait(cond, mutex) game_activity_host_pthread_cond_wait((cond), (mutex))

#include "../../game-activity/prefab-src/modules/game-activity/src/game-activity/native_app_glue/android_native_app_glue.c"
