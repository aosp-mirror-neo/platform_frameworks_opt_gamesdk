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

#include <android/configuration.h>
#include <android/native_window.h>
#include <stdint.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "../../game-activity/prefab-src/modules/game-activity/src/game-activity/GameActivity_internal.h"
#include "game_activity_host_hooks.h"
#include "game_activity_host_internal.h"
#include "system_utils.h"

struct ANativeWindow {
    std::atomic<int> ref_count{1};
    uint64_t epoch = 0;
};

struct AConfiguration {
    AAssetManager* owner_asset_manager = nullptr;
    uint64_t epoch = 0;
};

namespace {

using game_activity_host::internal::AdvanceTestEpoch;
using game_activity_host::internal::CurrentTestEpoch;
using game_activity_host::internal::ResetClockState;
using game_activity_host::internal::ThreadEpochSlot;

struct WindowRegistry {
    std::mutex mutex;
    std::unordered_set<ANativeWindow*> live_windows;
    std::unordered_map<uint64_t, int> violation_counts;
};

WindowRegistry& GetWindowRegistry() {
    static auto* const registry = new WindowRegistry();
    return *registry;
}

struct ActivityRecord {
    int internal_ref_count = 0;
    uint64_t epoch = 0;
};

// Single mutex and condition variable guarding activity refs, live configs,
// and live looper counts so teardown waiters observe consistent state without
// shadow counters. No callbacks or delete calls execute while holding mutex.
struct LifecycleRegistry {
    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_map<GameActivity*, ActivityRecord> activities;
    std::unordered_map<uint64_t, int> activity_violation_counts;
    std::unordered_set<AConfiguration*> live_configs;
    std::unordered_map<uint64_t, int> config_violation_counts;
    std::unordered_map<uint64_t, int> live_looper_counts;
};

LifecycleRegistry& GetLifecycleRegistry() {
    static auto* const registry = new LifecycleRegistry();
    return *registry;
}

int TotalActivityInternalRefsLocked(const LifecycleRegistry& registry, uint64_t epoch) {
    int total = 0;
    for (const auto& [activity, record] : registry.activities) {
        (void)activity;
        if (record.epoch == epoch) {
            total += record.internal_ref_count;
        }
    }
    return total;
}

int LiveLooperCountLocked(const LifecycleRegistry& registry, uint64_t epoch) {
    auto it = registry.live_looper_counts.find(epoch);
    return it != registry.live_looper_counts.end() ? it->second : 0;
}

bool IsConfigAliveForAssetManagerLocked(const LifecycleRegistry& registry, uint64_t epoch,
                                        AAssetManager* asset_manager) {
    if (asset_manager == nullptr) {
        return false;
    }
    for (const AConfiguration* config : registry.live_configs) {
        if (config->epoch == epoch && config->owner_asset_manager == asset_manager) {
            return true;
        }
    }
    return false;
}

struct EpochMainStats {
    int active_count = 0;
    int max_concurrent = 0;
};

struct MainDispatchState {
    std::mutex mutex;
    std::unordered_map<GameActivity*, std::pair<uint64_t, game_activity_host::AndroidMainHandler>>
            handlers;
    std::unordered_map<uint64_t, EpochMainStats> epoch_stats;
};

MainDispatchState& GetMainDispatchState() {
    static auto* const state = new MainDispatchState();
    return *state;
}

} // namespace

namespace gamesdk {

int GetSystemPropAsInt(const char* /*key*/, int default_value) {
    return default_value;
}

} // namespace gamesdk

extern "C" {

void ANativeWindow_acquire(ANativeWindow* window) {
    auto& registry = GetWindowRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    if (window == nullptr || registry.live_windows.find(window) == registry.live_windows.end()) {
        registry.violation_counts[CurrentTestEpoch()]++;
        return;
    }
    const int previous = window->ref_count.fetch_add(1, std::memory_order_acq_rel);
    if (previous <= 0) {
        registry.violation_counts[window->epoch]++;
    }
}

void ANativeWindow_release(ANativeWindow* window) {
    bool should_delete = false;
    {
        auto& registry = GetWindowRegistry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        if (window == nullptr) {
            registry.violation_counts[CurrentTestEpoch()]++;
            return;
        }
        auto it = registry.live_windows.find(window);
        if (it == registry.live_windows.end()) {
            registry.violation_counts[CurrentTestEpoch()]++;
            return;
        }
        const int previous = window->ref_count.fetch_sub(1, std::memory_order_acq_rel);
        if (previous <= 0) {
            registry.violation_counts[window->epoch]++;
            return;
        }
        if (previous == 1) {
            registry.live_windows.erase(it);
            should_delete = true;
        }
    }
    if (should_delete) {
        delete window;
    }
}

AConfiguration* AConfiguration_new(void) {
    auto* config = new AConfiguration();
    config->epoch = CurrentTestEpoch();
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.live_configs.insert(config);
    return config;
}

void AConfiguration_delete(AConfiguration* config) {
    if (config == nullptr) {
        return;
    }
    auto& registry = GetLifecycleRegistry();
    {
        std::lock_guard<std::mutex> lock(registry.mutex);
        auto it = registry.live_configs.find(config);
        if (it == registry.live_configs.end()) {
            registry.config_violation_counts[CurrentTestEpoch()]++;
            return;
        }
        registry.live_configs.erase(it);
    }
    delete config;
    registry.cv.notify_all();
}

void AConfiguration_fromAssetManager(AConfiguration* out, AAssetManager* am) {
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    if (out == nullptr || registry.live_configs.find(out) == registry.live_configs.end()) {
        registry.config_violation_counts[CurrentTestEpoch()]++;
        return;
    }
    out->owner_asset_manager = am;
}

int32_t AConfiguration_getMcc(AConfiguration* config) {
    (void)config;
    return 310;
}

int32_t AConfiguration_getMnc(AConfiguration* config) {
    (void)config;
    return 260;
}

void AConfiguration_getLanguage(AConfiguration* config, char* outLanguage) {
    (void)config;
    if (outLanguage != nullptr) {
        outLanguage[0] = 'e';
        outLanguage[1] = 'n';
    }
}

void AConfiguration_getCountry(AConfiguration* config, char* outCountry) {
    (void)config;
    if (outCountry != nullptr) {
        outCountry[0] = 'U';
        outCountry[1] = 'S';
    }
}

int32_t AConfiguration_getOrientation(AConfiguration* config) {
    (void)config;
    return 2;
}

int32_t AConfiguration_getTouchscreen(AConfiguration* config) {
    (void)config;
    return 3;
}

int32_t AConfiguration_getDensity(AConfiguration* config) {
    (void)config;
    return 420;
}

int32_t AConfiguration_getKeyboard(AConfiguration* config) {
    (void)config;
    return 1;
}

int32_t AConfiguration_getNavigation(AConfiguration* config) {
    (void)config;
    return 1;
}

int32_t AConfiguration_getKeysHidden(AConfiguration* config) {
    (void)config;
    return 1;
}

int32_t AConfiguration_getNavHidden(AConfiguration* config) {
    (void)config;
    return 1;
}

int32_t AConfiguration_getSdkVersion(AConfiguration* config) {
    (void)config;
    return 35;
}

int32_t AConfiguration_getScreenSize(AConfiguration* config) {
    (void)config;
    return 2;
}

int32_t AConfiguration_getScreenLong(AConfiguration* config) {
    (void)config;
    return 2;
}

int32_t AConfiguration_getUiModeType(AConfiguration* config) {
    (void)config;
    return 1;
}

int32_t AConfiguration_getUiModeNight(AConfiguration* config) {
    (void)config;
    return 1;
}

void GameActivity_retainInternal(GameActivity* activity) {
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    if (activity == nullptr) {
        registry.activity_violation_counts[CurrentTestEpoch()]++;
        return;
    }
    auto it = registry.activities.find(activity);
    if (it == registry.activities.end()) {
        registry.activity_violation_counts[CurrentTestEpoch()]++;
        return;
    }
    it->second.internal_ref_count++;
}

void GameActivity_releaseInternal(GameActivity* activity) {
    auto& registry = GetLifecycleRegistry();
    {
        std::lock_guard<std::mutex> lock(registry.mutex);
        if (activity == nullptr) {
            registry.activity_violation_counts[CurrentTestEpoch()]++;
            return;
        }
        auto it = registry.activities.find(activity);
        if (it == registry.activities.end()) {
            registry.activity_violation_counts[CurrentTestEpoch()]++;
            return;
        }
        if (it->second.internal_ref_count <= 0) {
            registry.activity_violation_counts[it->second.epoch]++;
            return;
        }
        it->second.internal_ref_count--;
    }
    registry.cv.notify_all();
}

void GameActivity_registerGlueTouchCallbackInternal(
        GameActivity* activity,
        bool (*glueOnTouchEvent)(GameActivity*, const GameActivityMotionEvent*)) {
    (void)activity;
    (void)glueOnTouchEvent;
}

void android_main(struct android_app* app) {
    auto& state = GetMainDispatchState();
    game_activity_host::AndroidMainHandler handler;
    uint64_t epoch = 0;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        auto it = state.handlers.find(app->activity);
        if (it != state.handlers.end()) {
            epoch = it->second.first;
            handler = it->second.second;
        } else {
            epoch = CurrentTestEpoch();
        }
        auto& stats = state.epoch_stats[epoch];
        stats.active_count++;
        if (stats.active_count > stats.max_concurrent) {
            stats.max_concurrent = stats.active_count;
        }
    }

    const uint64_t previous_epoch = ThreadEpochSlot();
    ThreadEpochSlot() = epoch;
    if (handler) {
        handler(app);
    }
    ThreadEpochSlot() = previous_epoch;

    {
        std::lock_guard<std::mutex> lock(state.mutex);
        auto it = state.epoch_stats.find(epoch);
        if (it != state.epoch_stats.end() && it->second.active_count > 0) {
            it->second.active_count--;
        }
    }
}

} // extern "C"

namespace game_activity_host {

namespace internal {

void OnLooperCreated(uint64_t epoch) {
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.live_looper_counts[epoch]++;
}

void OnLooperDestroyed(uint64_t epoch) {
    auto& registry = GetLifecycleRegistry();
    {
        std::lock_guard<std::mutex> lock(registry.mutex);
        auto it = registry.live_looper_counts.find(epoch);
        if (it != registry.live_looper_counts.end()) {
            if (--it->second <= 0) {
                registry.live_looper_counts.erase(it);
            }
        }
    }
    registry.cv.notify_all();
}

} // namespace internal

ANativeWindow* CreateNativeWindow() {
    auto* window = new ANativeWindow();
    window->epoch = CurrentTestEpoch();
    auto& registry = GetWindowRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.live_windows.insert(window);
    return window;
}

int GetNativeWindowRefCount(ANativeWindow* window) {
    if (window == nullptr) {
        return 0;
    }
    auto& registry = GetWindowRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    if (registry.live_windows.find(window) == registry.live_windows.end()) {
        return 0;
    }
    return window->ref_count.load(std::memory_order_acquire);
}

int GetLiveNativeWindowCount() {
    const uint64_t epoch = CurrentTestEpoch();
    auto& registry = GetWindowRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    int count = 0;
    for (const ANativeWindow* window : registry.live_windows) {
        if (window->epoch == epoch) {
            count++;
        }
    }
    return count;
}

int GetNativeWindowViolationCount() {
    const uint64_t epoch = CurrentTestEpoch();
    auto& registry = GetWindowRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.violation_counts.find(epoch);
    return it != registry.violation_counts.end() ? it->second : 0;
}

int GetLiveConfigurationCount() {
    const uint64_t epoch = CurrentTestEpoch();
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    int count = 0;
    for (const AConfiguration* config : registry.live_configs) {
        if (config->epoch == epoch) {
            count++;
        }
    }
    return count;
}

int GetConfigurationViolationCount() {
    const uint64_t epoch = CurrentTestEpoch();
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.config_violation_counts.find(epoch);
    return it != registry.config_violation_counts.end() ? it->second : 0;
}

bool IsConfigurationAliveForAssetManager(AAssetManager* asset_manager) {
    const uint64_t epoch = CurrentTestEpoch();
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    return IsConfigAliveForAssetManagerLocked(registry, epoch, asset_manager);
}

int GetLiveLooperCount() {
    const uint64_t epoch = CurrentTestEpoch();
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    return LiveLooperCountLocked(registry, epoch);
}

void RegisterActivity(GameActivity* activity) {
    bool notify = false;
    auto& registry = GetLifecycleRegistry();
    {
        std::lock_guard<std::mutex> lock(registry.mutex);
        auto it = registry.activities.find(activity);
        if (it != registry.activities.end() && it->second.internal_ref_count > 0) {
            notify = true;
        }
        registry.activities[activity] = ActivityRecord{0, CurrentTestEpoch()};
    }
    if (notify) {
        registry.cv.notify_all();
    }
}

void UnregisterActivity(GameActivity* activity) {
    bool notify = false;
    auto& registry = GetLifecycleRegistry();
    {
        std::lock_guard<std::mutex> lock(registry.mutex);
        auto it = registry.activities.find(activity);
        if (it == registry.activities.end()) {
            return;
        }
        if (it->second.internal_ref_count > 0) {
            registry.activity_violation_counts[it->second.epoch]++;
            notify = true;
        }
        registry.activities.erase(it);
    }
    if (notify) {
        registry.cv.notify_all();
    }
}

int GetActivityInternalRefCount(GameActivity* activity) {
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.activities.find(activity);
    return it != registry.activities.end() ? it->second.internal_ref_count : 0;
}

int GetTotalActivityInternalRefCount() {
    const uint64_t epoch = CurrentTestEpoch();
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    return TotalActivityInternalRefsLocked(registry, epoch);
}

int GetActivityViolationCount() {
    const uint64_t epoch = CurrentTestEpoch();
    auto& registry = GetLifecycleRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.activity_violation_counts.find(epoch);
    return it != registry.activity_violation_counts.end() ? it->second : 0;
}

void SetAndroidMainHandler(GameActivity* activity, AndroidMainHandler handler) {
    auto& state = GetMainDispatchState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.handlers[activity] = {CurrentTestEpoch(), std::move(handler)};
}

void ClearAndroidMainHandler(GameActivity* activity) {
    auto& state = GetMainDispatchState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.handlers.erase(activity);
}

int GetMaxConcurrentAndroidMain() {
    const uint64_t epoch = CurrentTestEpoch();
    auto& state = GetMainDispatchState();
    std::lock_guard<std::mutex> lock(state.mutex);
    auto it = state.epoch_stats.find(epoch);
    return it != state.epoch_stats.end() ? it->second.max_concurrent : 0;
}

bool WaitForActivityAndConfigReleased(GameActivity* activity, AAssetManager* asset_manager,
                                      int timeout_real_ms) {
    const uint64_t epoch = CurrentTestEpoch();
    auto& registry = GetLifecycleRegistry();
    std::unique_lock<std::mutex> lock(registry.mutex);
    return registry.cv.wait_for(lock, std::chrono::milliseconds(timeout_real_ms), [&]() {
        auto it = registry.activities.find(activity);
        const int refs = it != registry.activities.end() ? it->second.internal_ref_count : 0;
        return refs == 0 && !IsConfigAliveForAssetManagerLocked(registry, epoch, asset_manager);
    });
}

bool WaitForAllNativeThreadsExited(int timeout_real_ms) {
    const uint64_t epoch = CurrentTestEpoch();
    auto& registry = GetLifecycleRegistry();
    std::unique_lock<std::mutex> lock(registry.mutex);
    return registry.cv.wait_for(lock, std::chrono::milliseconds(timeout_real_ms), [&]() {
        return TotalActivityInternalRefsLocked(registry, epoch) == 0 &&
                LiveLooperCountLocked(registry, epoch) == 0;
    });
}

void ResetHostEnvironment() {
    AdvanceTestEpoch();
    ResetAllFaults();
    ResetClockState();
    ClearCapturedLogs();
}

} // namespace game_activity_host
