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

#include "../../game-activity/prefab-src/modules/game-activity/src/game-activity/GameActivityEvents_internal.h"
#include "system_utils.h"

extern "C" void* game_activity_host_malloc(size_t size);

static void* game_activity_host_calloc(size_t count, size_t size) {
    if (size != 0 && count > SIZE_MAX / size) {
        return nullptr;
    }
    const size_t total = count * size;
    void* ptr = game_activity_host_malloc(total);
    if (ptr != nullptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}

#define malloc(sz) game_activity_host_malloc((sz))
#define calloc(n, sz) game_activity_host_calloc((n), (sz))
#include "../../game-activity/prefab-src/modules/game-activity/src/game-activity/GameActivityEvents.cpp"
#undef calloc
#undef malloc

extern "C" bool game_activity_events_host_alloc_historical_buffers(GameActivityMotionEvent* event,
                                                                   size_t pointer_count,
                                                                   int history_size) {
    return allocHistoricalBuffers(event, pointer_count, history_size);
}
