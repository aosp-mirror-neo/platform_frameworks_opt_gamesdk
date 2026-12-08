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

#ifndef GAME_ACTIVITY_HOST_FIXTURE_H
#define GAME_ACTIVITY_HOST_FIXTURE_H

#include <android/looper.h>
#include <android/native_window.h>
#include <errno.h>
#include <game-activity/GameActivity.h>
#include <game-activity/native_app_glue/android_native_app_glue.h>
#include <gtest/gtest.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "game_activity_host_hooks.h"

struct AAssetManager {
    int id = 0;
};

namespace game_activity_host_test {

inline constexpr uint32_t kTestTimeScale = 25;
inline constexpr double kWaitBudgetVirtualMs = 2000.0;

class Gate {
public:
    explicit Gate(bool initially_open = false) : open_(initially_open) {}

    void Wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this]() { return open_; });
    }

    bool WaitFor(int timeout_real_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_real_ms),
                            [this]() { return open_; });
    }

    void Open() {
        std::lock_guard<std::mutex> lock(mutex_);
        open_ = true;
        cv_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool open_;
};

class ScopedWindow {
public:
    ScopedWindow() : window_(game_activity_host::CreateNativeWindow()) {}

    ScopedWindow(const ScopedWindow&) = delete;
    ScopedWindow& operator=(const ScopedWindow&) = delete;

    ScopedWindow(ScopedWindow&& other) noexcept : window_(other.window_) {
        other.window_ = nullptr;
    }

    ~ScopedWindow() {
        ReleaseOwnerRef();
    }

    ANativeWindow* get() const {
        return window_;
    }

    int refCount() const {
        return game_activity_host::GetNativeWindowRefCount(window_);
    }

    void ReleaseOwnerRef() {
        if (window_ != nullptr) {
            ANativeWindow_release(window_);
            window_ = nullptr;
        }
    }

private:
    ANativeWindow* window_ = nullptr;
};

class ScopedLooperRef {
public:
    explicit ScopedLooperRef(ALooper* looper = nullptr) : looper_(looper) {}

    ScopedLooperRef(const ScopedLooperRef&) = delete;
    ScopedLooperRef& operator=(const ScopedLooperRef&) = delete;

    ScopedLooperRef(ScopedLooperRef&& other) noexcept : looper_(other.looper_) {
        other.looper_ = nullptr;
    }

    ~ScopedLooperRef() {
        Reset();
    }

    ALooper* get() const {
        return looper_;
    }

    void Reset() {
        if (looper_ != nullptr) {
            ALooper_release(looper_);
            looper_ = nullptr;
        }
    }

private:
    ALooper* looper_ = nullptr;
};

inline bool IsDestroyRequested(struct android_app* app) {
    pthread_mutex_lock(&app->mutex);
    const bool requested = (app->destroyRequested != 0);
    pthread_mutex_unlock(&app->mutex);
    return requested;
}

inline void DrainLooperUntilDestroy(struct android_app* app) {
    while (!IsDestroyRequested(app)) {
        int events = 0;
        struct android_poll_source* source = nullptr;
        const int ident = ALooper_pollOnce(-1, nullptr, &events, reinterpret_cast<void**>(&source));
        if (ident >= 0 && source != nullptr) {
            source->process(app, source);
        }
    }
}

struct NativeLoopController {
    std::shared_ptr<Gate> entry_gate = std::make_shared<Gate>(true);
    std::atomic<bool> entered_main{false};
    std::atomic<bool> exited_main{false};
    std::atomic<bool> stop_early{false};
    std::atomic<bool> saw_poll_wake{false};
    std::atomic<bool> saw_destroy_requested{false};

    std::mutex state_mutex;
    std::condition_variable state_cv;
    bool command_read_open = true;
    bool waiting_at_command_gate = false;
    size_t post_process_count = 0;
    std::vector<int8_t> received_cmds;
    std::vector<ANativeWindow*> init_windows_seen;
    std::vector<ANativeWindow*> term_windows_seen;
    std::vector<ANativeWindow*> resized_windows_seen;
    std::vector<ANativeWindow*> redraw_windows_seen;

    std::function<void(struct android_app*, int8_t)> custom_on_cmd;

    void SetCommandReadOpen(bool open) {
        std::lock_guard<std::mutex> lock(state_mutex);
        command_read_open = open;
        if (open) {
            state_cv.notify_all();
        }
    }

    void UnblockAll() {
        entry_gate->Open();
        SetCommandReadOpen(true);
    }

    bool WaitUntilEnteredMain(int timeout_real_ms = 5000) {
        std::unique_lock<std::mutex> lock(state_mutex);
        return state_cv.wait_for(lock, std::chrono::milliseconds(timeout_real_ms),
                                 [this]() { return entered_main.load(std::memory_order_acquire); });
    }

    bool WaitUntilExitedMain(int timeout_real_ms = 5000) {
        std::unique_lock<std::mutex> lock(state_mutex);
        return state_cv.wait_for(lock, std::chrono::milliseconds(timeout_real_ms),
                                 [this]() { return exited_main.load(std::memory_order_acquire); });
    }

    bool WaitUntilStalledAtCommandGate(int timeout_real_ms = 5000) {
        std::unique_lock<std::mutex> lock(state_mutex);
        return state_cv.wait_for(lock, std::chrono::milliseconds(timeout_real_ms),
                                 [this]() { return waiting_at_command_gate; });
    }

    bool WaitForCmdCount(int8_t cmd, size_t expected_count, int timeout_real_ms = 5000) {
        std::unique_lock<std::mutex> lock(state_mutex);
        return state_cv.wait_for(lock, std::chrono::milliseconds(timeout_real_ms), [&]() {
            size_t count = 0;
            for (int8_t received : received_cmds) {
                if (received == cmd) {
                    count++;
                }
            }
            return count >= expected_count;
        });
    }

    bool WaitForPostProcessCount(size_t expected_count, int timeout_real_ms = 5000) {
        std::unique_lock<std::mutex> lock(state_mutex);
        return state_cv.wait_for(lock, std::chrono::milliseconds(timeout_real_ms),
                                 [&]() { return post_process_count >= expected_count; });
    }

    size_t CountCmd(int8_t cmd) {
        std::lock_guard<std::mutex> lock(state_mutex);
        size_t count = 0;
        for (int8_t received : received_cmds) {
            if (received == cmd) {
                count++;
            }
        }
        return count;
    }

    size_t TotalPostProcessCount() {
        std::lock_guard<std::mutex> lock(state_mutex);
        return post_process_count;
    }
};

inline void RunStandardNativeLoop(struct android_app* app,
                                  const std::shared_ptr<NativeLoopController>& controller) {
    app->userData = controller.get();
    app->onAppCmd = [](struct android_app* callback_app, int32_t cmd) {
        auto* loop_controller = static_cast<NativeLoopController*>(callback_app->userData);
        if (loop_controller->custom_on_cmd) {
            loop_controller->custom_on_cmd(callback_app, static_cast<int8_t>(cmd));
        }
        std::lock_guard<std::mutex> lock(loop_controller->state_mutex);
        loop_controller->received_cmds.push_back(static_cast<int8_t>(cmd));
        if (cmd == APP_CMD_INIT_WINDOW) {
            loop_controller->init_windows_seen.push_back(callback_app->window);
        } else if (cmd == APP_CMD_TERM_WINDOW) {
            loop_controller->term_windows_seen.push_back(callback_app->window);
        } else if (cmd == APP_CMD_WINDOW_RESIZED) {
            loop_controller->resized_windows_seen.push_back(callback_app->window);
        } else if (cmd == APP_CMD_WINDOW_REDRAW_NEEDED) {
            loop_controller->redraw_windows_seen.push_back(callback_app->window);
        }
        loop_controller->state_cv.notify_all();
    };

    {
        std::lock_guard<std::mutex> lock(controller->state_mutex);
        controller->entered_main.store(true, std::memory_order_release);
        controller->state_cv.notify_all();
    }

    controller->entry_gate->Wait();

    while (!IsDestroyRequested(app) && !controller->stop_early.load(std::memory_order_acquire)) {
        bool waited_at_gate = false;
        {
            std::unique_lock<std::mutex> lock(controller->state_mutex);
            if (!controller->command_read_open) {
                waited_at_gate = true;
                controller->waiting_at_command_gate = true;
                controller->state_cv.notify_all();
                controller->state_cv.wait(lock, [&]() { return controller->command_read_open; });
                controller->waiting_at_command_gate = false;
            }
        }
        if (waited_at_gate &&
            (IsDestroyRequested(app) || controller->stop_early.load(std::memory_order_acquire))) {
            break;
        }

        int events = 0;
        struct android_poll_source* source = nullptr;
        const int ident = ALooper_pollOnce(-1, nullptr, &events, reinterpret_cast<void**>(&source));
        if (ident == ALOOPER_POLL_WAKE) {
            controller->saw_poll_wake.store(true, std::memory_order_release);
        }
        if (ident >= 0 && source != nullptr) {
            source->process(app, source);
            std::lock_guard<std::mutex> lock(controller->state_mutex);
            controller->post_process_count++;
            controller->state_cv.notify_all();
        }
        if (IsDestroyRequested(app)) {
            controller->saw_destroy_requested.store(true, std::memory_order_release);
            break;
        }
    }

    if (IsDestroyRequested(app)) {
        controller->saw_destroy_requested.store(true, std::memory_order_release);
    }

    {
        std::lock_guard<std::mutex> lock(controller->state_mutex);
        controller->exited_main.store(true, std::memory_order_release);
        controller->state_cv.notify_all();
    }
}

class HostActivitySession {
public:
    HostActivitySession(int id, std::shared_ptr<NativeLoopController> controller,
                        game_activity_host::AndroidMainHandler custom_main = nullptr,
                        void* initial_saved_state = nullptr, size_t initial_saved_state_size = 0)
          : controller_(std::move(controller)) {
        asset_manager_tag_.id = id;
        memset(&callbacks_, 0, sizeof(callbacks_));
        memset(&activity_, 0, sizeof(activity_));
        activity_.callbacks = &callbacks_;
        activity_.assetManager = &asset_manager_tag_;

        game_activity_host::RegisterActivity(&activity_);
        registered_ = true;

        if (custom_main) {
            game_activity_host::SetAndroidMainHandler(&activity_, std::move(custom_main));
        } else {
            auto loop_controller = controller_;
            game_activity_host::SetAndroidMainHandler(&activity_,
                                                      [loop_controller](struct android_app* app) {
                                                          RunStandardNativeLoop(app,
                                                                                loop_controller);
                                                      });
        }

        GameActivity_onCreate(&activity_, initial_saved_state, initial_saved_state_size);
        app_ = static_cast<struct android_app*>(activity_.instance);
    }

    HostActivitySession(const HostActivitySession&) = delete;
    HostActivitySession& operator=(const HostActivitySession&) = delete;

    ~HostActivitySession() {
        if (registered_) {
            game_activity_host::ClearAndroidMainHandler(&activity_);
            game_activity_host::UnregisterActivity(&activity_);
            registered_ = false;
        }
    }

    bool WaitUntilRunning(int timeout_real_ms = 5000) {
        if (app_ == nullptr) {
            return false;
        }
        struct timespec deadline{};
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += timeout_real_ms / 1000;
        deadline.tv_nsec += static_cast<long>(timeout_real_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&app_->mutex);
        while (app_->running == 0 && app_->destroyed == 0) {
            if (pthread_cond_timedwait(&app_->cond, &app_->mutex, &deadline) == ETIMEDOUT) {
                break;
            }
        }
        const bool ready = (app_->running != 0 || app_->destroyed != 0);
        pthread_mutex_unlock(&app_->mutex);
        return ready;
    }

    ScopedLooperRef AcquireLooper() {
        if (app_ == nullptr) {
            return ScopedLooperRef(nullptr);
        }
        pthread_mutex_lock(&app_->mutex);
        ALooper* looper = app_->looper;
        if (looper != nullptr) {
            ALooper_acquire(looper);
        }
        pthread_mutex_unlock(&app_->mutex);
        return ScopedLooperRef(looper);
    }

    bool StallNative(int timeout_real_ms = 5000) {
        controller_->SetCommandReadOpen(false);
        ScopedLooperRef looper = AcquireLooper();
        if (looper.get() != nullptr) {
            ALooper_wake(looper.get());
        }
        return controller_->WaitUntilStalledAtCommandGate(timeout_real_ms);
    }

    void ResumeNative() {
        controller_->SetCommandReadOpen(true);
        ScopedLooperRef looper = AcquireLooper();
        if (looper.get() != nullptr) {
            ALooper_wake(looper.get());
        }
    }

    void UnblockNative() {
        if (controller_) {
            controller_->UnblockAll();
        }
        ScopedLooperRef looper = AcquireLooper();
        if (looper.get() != nullptr) {
            ALooper_wake(looper.get());
        }
    }

    void Start() {
        callbacks_.onStart(&activity_);
    }
    void Resume() {
        callbacks_.onResume(&activity_);
    }
    void Pause() {
        callbacks_.onPause(&activity_);
    }
    void Stop() {
        callbacks_.onStop(&activity_);
    }

    void Destroy() {
        if (destroyed_) {
            return;
        }
        destroyed_ = true;
        callbacks_.onDestroy(&activity_);
        app_ = nullptr;
    }

    void WindowCreated(ANativeWindow* window) {
        callbacks_.onNativeWindowCreated(&activity_, window);
    }
    void WindowDestroyed(ANativeWindow* window) {
        callbacks_.onNativeWindowDestroyed(&activity_, window);
    }
    void WindowResized(ANativeWindow* window, int32_t width, int32_t height) {
        callbacks_.onNativeWindowResized(&activity_, window, width, height);
    }
    void WindowRedrawNeeded(ANativeWindow* window) {
        callbacks_.onNativeWindowRedrawNeeded(&activity_, window);
    }
    void SaveInstanceState(SaveInstanceStateRecallback recallback, void* context) {
        callbacks_.onSaveInstanceState(&activity_, recallback, context);
    }
    void ConfigurationChanged() {
        callbacks_.onConfigurationChanged(&activity_);
    }
    void TrimMemory(int level) {
        callbacks_.onTrimMemory(&activity_, level);
    }
    void WindowFocusChanged(bool focused) {
        callbacks_.onWindowFocusChanged(&activity_, focused);
    }
    void ContentRectChanged(const ARect* rect) {
        callbacks_.onContentRectChanged(&activity_, rect);
    }
    void SoftwareKeyboardVisibilityChanged(bool visible) {
        callbacks_.onSoftwareKeyboardVisibilityChanged(&activity_, visible);
    }
    bool EditorAction(int action) {
        return callbacks_.onEditorAction(&activity_, action);
    }
    void WindowInsetsChanged() {
        callbacks_.onWindowInsetsChanged(&activity_);
    }
    bool TouchEvent(const GameActivityMotionEvent* event) {
        return callbacks_.onTouchEvent(&activity_, event);
    }
    bool KeyDown(const GameActivityKeyEvent* event) {
        return callbacks_.onKeyDown(&activity_, event);
    }

    struct android_app* app() const {
        return app_;
    }
    GameActivity* activity() {
        return &activity_;
    }
    AAssetManager* assetManager() {
        return &asset_manager_tag_;
    }
    const std::shared_ptr<NativeLoopController>& controller() const {
        return controller_;
    }
    int internalRefCount() {
        return game_activity_host::GetActivityInternalRefCount(&activity_);
    }
    bool isDestroyed() const {
        return destroyed_;
    }

    int msgread() const {
        return app_ != nullptr ? app_->msgread : -1;
    }
    int msgwrite() const {
        return app_ != nullptr ? app_->msgwrite : -1;
    }

private:
    AAssetManager asset_manager_tag_{};
    GameActivityCallbacks callbacks_{};
    GameActivity activity_{};
    struct android_app* app_ = nullptr;
    std::shared_ptr<NativeLoopController> controller_;
    bool registered_ = false;
    bool destroyed_ = false;
};

struct CapturedSavedState {
    bool called = false;
    int call_count = 0;
    std::string bytes;
    struct android_app* app_to_lock = nullptr;
    bool mutex_lock_succeeded = false;
};

inline void CaptureSavedStateRecallback(const char* bytes, int len, void* context) {
    auto* state = static_cast<CapturedSavedState*>(context);
    state->called = true;
    state->call_count++;
    if (bytes != nullptr && len > 0) {
        state->bytes.assign(bytes, static_cast<size_t>(len));
    } else {
        state->bytes.clear();
    }
    if (state->app_to_lock != nullptr) {
        state->mutex_lock_succeeded = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        for (;;) {
            const int rc = pthread_mutex_trylock(&state->app_to_lock->mutex);
            if (rc == 0) {
                state->mutex_lock_succeeded = true;
                pthread_mutex_unlock(&state->app_to_lock->mutex);
                break;
            }
            if (rc != EBUSY || std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

inline void AssignSavedState(struct android_app* app, const std::string& payload) {
    void* copy = malloc(payload.size());
    ASSERT_NE(copy, nullptr);
    memcpy(copy, payload.data(), payload.size());
    app->savedState = copy;
    app->savedStateSize = payload.size();
}

struct LifecycleStressState {
    std::vector<ScopedWindow> windows;
    ANativeWindow* current_window = nullptr;
    ARect rect{0, 0, 1920, 1080};

    void RunOperation(HostActivitySession* session, uint32_t op, int step,
                      bool expect_saved_state) {
        switch (op) {
            case 0:
                session->Start();
                break;
            case 1:
                session->Resume();
                break;
            case 2:
                session->Pause();
                break;
            case 3:
                session->Stop();
                break;
            case 4: {
                windows.emplace_back();
                current_window = windows.back().get();
                session->WindowCreated(current_window);
                break;
            }
            case 5: {
                session->WindowDestroyed(current_window);
                current_window = nullptr;
                break;
            }
            case 6:
                session->WindowResized(current_window, 1000 + step, 800 + step);
                break;
            case 7:
                session->WindowRedrawNeeded(current_window);
                break;
            case 8: {
                CapturedSavedState state;
                session->SaveInstanceState(CaptureSavedStateRecallback, &state);
                if (expect_saved_state) {
                    EXPECT_TRUE(state.called);
                }
                break;
            }
            case 9:
                session->ConfigurationChanged();
                session->TrimMemory(GAMEACTIVITY_TRIM_MEMORY_BACKGROUND);
                session->WindowFocusChanged((step % 2) == 0);
                break;
            case 10: {
                rect.right = 1920 - step;
                session->ContentRectChanged(&rect);
                session->SoftwareKeyboardVisibilityChanged((step % 2) == 1);
                session->EditorAction(step % 4);
                session->WindowInsetsChanged();
                break;
            }
            case 11: {
                GameActivityMotionEvent motion{};
                motion.source = 0x00001002;
                session->TouchEvent(&motion);
                GameActivityKeyEvent key{};
                key.keyCode = 66;
                session->KeyDown(&key);
                break;
            }
            default:
                ADD_FAILURE() << "Unexpected lifecycle stress op: " << op;
                break;
        }
    }
};

class GameActivityHostTest : public ::testing::Test {
protected:
    void SetUp() override {
        game_activity_host::ResetHostEnvironment();
    }

    void TearDown() override {
        game_activity_host::ResetAllFaults();
        game_activity_host::SetTimeScale(1);
        game_activity_host::CancelTimedWaitObservers();
        tearing_down_->store(true, std::memory_order_release);
        for (const auto& gate : tracked_gates_) {
            gate->Open();
        }
        for (const auto& session : sessions_) {
            session->UnblockNative();
        }
        for (const auto& session : sessions_) {
            if (!session->isDestroyed()) {
                session->Destroy();
            }
        }
        const bool all_exited = game_activity_host::WaitForAllNativeThreadsExited(5000);
        EXPECT_TRUE(all_exited) << "Native threads failed to exit cleanly during teardown";

        if (!all_exited) {
            // Avoid heap-use-after-free if a detached native thread outlived the
            // teardown timeout and still holds pointers into HostActivitySession.
            for (auto& session : sessions_) {
                session.release();
            }
        }
        sessions_.clear();
        tracked_gates_.clear();

        EXPECT_EQ(game_activity_host::GetLiveNativeWindowCount(), 0)
                << "Leaked ANativeWindow references";
        EXPECT_EQ(game_activity_host::GetNativeWindowViolationCount(), 0)
                << "Detected ANativeWindow double-release or use-after-free";
        EXPECT_EQ(game_activity_host::GetLiveConfigurationCount(), 0)
                << "Leaked AConfiguration allocations";
        EXPECT_EQ(game_activity_host::GetConfigurationViolationCount(), 0)
                << "Detected AConfiguration misuse";
        EXPECT_EQ(game_activity_host::GetTotalActivityInternalRefCount(), 0)
                << "Leaked GameActivity internal references";
        EXPECT_EQ(game_activity_host::GetActivityViolationCount(), 0)
                << "Detected GameActivity refcount violation";
        EXPECT_EQ(game_activity_host::GetLiveLooperCount(), 0) << "Leaked ALooper instances";

        game_activity_host::ResetHostEnvironment();
    }

    std::shared_ptr<Gate> CreateGate(bool initially_open = false) {
        auto gate = std::make_shared<Gate>(initially_open);
        tracked_gates_.push_back(gate);
        return gate;
    }

    HostActivitySession* CreateSession(std::shared_ptr<NativeLoopController> controller = nullptr,
                                       game_activity_host::AndroidMainHandler custom_main = nullptr,
                                       void* initial_saved_state = nullptr,
                                       size_t initial_saved_state_size = 0) {
        if (!controller) {
            controller = std::make_shared<NativeLoopController>();
        }
        const int id = next_activity_id_++;
        auto session =
                std::make_unique<HostActivitySession>(id, std::move(controller),
                                                      std::move(custom_main), initial_saved_state,
                                                      initial_saved_state_size);
        HostActivitySession* raw = session.get();
        sessions_.push_back(std::move(session));
        return raw;
    }

    struct GatedSession {
        HostActivitySession* session = nullptr;
        std::shared_ptr<Gate> entered;
        std::shared_ptr<Gate> run;
        std::shared_ptr<Gate> done;
    };

    GatedSession CreateGatedSession(std::function<void(struct android_app*)> step) {
        GatedSession gated;
        gated.entered = CreateGate(false);
        gated.run = CreateGate(false);
        gated.done = CreateGate(false);
        gated.session = CreateSession(nullptr,
                                      [entered = gated.entered, run = gated.run, done = gated.done,
                                       tearing_down = tearing_down_,
                                       step = std::move(step)](struct android_app* app) {
                                          entered->Open();
                                          run->Wait();
                                          if (tearing_down->load(std::memory_order_acquire) ||
                                              IsDestroyRequested(app)) {
                                              return;
                                          }
                                          step(app);
                                          done->Open();
                                          DrainLooperUntilDestroy(app);
                                      });
        return gated;
    }

    HostActivitySession* CreateRunningSession(
            std::shared_ptr<NativeLoopController> controller = nullptr) {
        HostActivitySession* session = CreateSession(std::move(controller));
        EXPECT_TRUE(session->WaitUntilRunning());
        EXPECT_TRUE(session->controller()->WaitUntilEnteredMain());
        return session;
    }

private:
    int next_activity_id_ = 1;
    std::shared_ptr<std::atomic<bool>> tearing_down_ = std::make_shared<std::atomic<bool>>(false);
    std::vector<std::shared_ptr<Gate>> tracked_gates_;
    std::vector<std::unique_ptr<HostActivitySession>> sessions_;
};

} // namespace game_activity_host_test

#endif // GAME_ACTIVITY_HOST_FIXTURE_H
