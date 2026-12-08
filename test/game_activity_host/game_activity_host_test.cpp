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

#include <errno.h>
#include <gtest/gtest.h>
#include <pthread.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#include "game_activity_host_fixture.h"
#include "game_activity_host_hooks.h"

namespace {

using game_activity_host::ClearWriteFault;
using game_activity_host::FaultMode;
using game_activity_host::GetLiveConfigurationCount;
using game_activity_host::GetLiveLooperCount;
using game_activity_host::GetLiveNativeWindowCount;
using game_activity_host::GetLooperWakeCount;
using game_activity_host::GetNativeWindowViolationCount;
using game_activity_host::GetTimedWaitTimeoutCount;
using game_activity_host::GetTotalActivityInternalRefCount;
using game_activity_host::GetWriteFaultTriggers;
using game_activity_host::InjectWriteFault;
using game_activity_host::IsConfigurationAliveForAssetManager;
using game_activity_host::SetTimeScale;
using game_activity_host::VirtualNowMs;
using game_activity_host::WaitForAllNativeThreadsExited;
using game_activity_host::WaitForLooperBlockingInPoll;

using game_activity_host_test::AssignSavedState;
using game_activity_host_test::GameActivityHostTest;
using game_activity_host_test::HostActivitySession;
using game_activity_host_test::kTestTimeScale;
using game_activity_host_test::kWaitBudgetVirtualMs;
using game_activity_host_test::LifecycleStressState;
using game_activity_host_test::NativeLoopController;
using game_activity_host_test::ScopedLooperRef;
using game_activity_host_test::ScopedWindow;

TEST_F(GameActivityHostTest, ResponsiveLifecycleFullTransitionAndCleanTeardown) {
    const std::string initial_state = "initial-create-state";
    struct ObservedInitialState {
        std::mutex mutex;
        std::string bytes;
    };
    auto observed = std::make_shared<ObservedInitialState>();

    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [observed](struct android_app* app, int8_t cmd) {
        if (cmd == APP_CMD_START) {
            pthread_mutex_lock(&app->mutex);
            if (app->savedState != nullptr && app->savedStateSize > 0) {
                std::lock_guard<std::mutex> lock(observed->mutex);
                observed->bytes.assign(static_cast<const char*>(app->savedState),
                                       app->savedStateSize);
            }
            pthread_mutex_unlock(&app->mutex);
        }
    };

    HostActivitySession* session =
            CreateSession(controller, nullptr, const_cast<char*>(initial_state.data()),
                          initial_state.size());
    ASSERT_TRUE(session->WaitUntilRunning());
    ASSERT_TRUE(controller->WaitUntilEnteredMain());
    EXPECT_EQ(session->internalRefCount(), 1);
    EXPECT_TRUE(IsConfigurationAliveForAssetManager(session->assetManager()));

    session->Start();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_START, 1));
    {
        std::lock_guard<std::mutex> lock(observed->mutex);
        EXPECT_EQ(observed->bytes, initial_state);
    }

    session->Resume();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_RESUME, 1));
    ASSERT_TRUE(controller->WaitForPostProcessCount(2));
    {
        pthread_mutex_lock(&session->app()->mutex);
        EXPECT_EQ(session->app()->savedState, nullptr);
        EXPECT_EQ(session->app()->savedStateSize, 0U);
        pthread_mutex_unlock(&session->app()->mutex);
    }

    session->Pause();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_PAUSE, 1));

    session->Stop();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_STOP, 1));

    session->Destroy();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), 0);

    ASSERT_TRUE(controller->WaitUntilExitedMain());
    ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));

    {
        std::lock_guard<std::mutex> lock(controller->state_mutex);
        const std::vector<int8_t> expected_cmds = {
                APP_CMD_START, APP_CMD_RESUME, APP_CMD_PAUSE, APP_CMD_STOP, APP_CMD_DESTROY,
        };
        EXPECT_EQ(controller->received_cmds, expected_cmds);
    }
    EXPECT_EQ(session->internalRefCount(), 0);
    EXPECT_FALSE(IsConfigurationAliveForAssetManager(session->assetManager()));
    EXPECT_EQ(GetLiveConfigurationCount(), 0);
    EXPECT_EQ(GetLiveLooperCount(), 0);
}

TEST_F(GameActivityHostTest, ResponsiveWindowLifecycleAndRefcountBalance) {
    HostActivitySession* session = CreateRunningSession();
    const auto& controller = session->controller();

    ScopedWindow window1;
    ScopedWindow window2;

    session->WindowCreated(window1.get());
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_INIT_WINDOW, 1));

    session->WindowResized(window1.get(), 1280, 720);
    session->WindowRedrawNeeded(window1.get());
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_WINDOW_RESIZED, 1));
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_WINDOW_REDRAW_NEEDED, 1));

    // Direct window replacement without an explicit destroy in between.
    session->WindowCreated(window2.get());
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_TERM_WINDOW, 1));
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_INIT_WINDOW, 2));
    EXPECT_EQ(window1.refCount(), 1);

    session->WindowDestroyed(window2.get());
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_TERM_WINDOW, 2));
    ASSERT_TRUE(controller->WaitForPostProcessCount(6));
    EXPECT_EQ(window2.refCount(), 1);

    {
        std::lock_guard<std::mutex> lock(controller->state_mutex);
        ASSERT_EQ(controller->init_windows_seen.size(), 2U);
        EXPECT_EQ(controller->init_windows_seen[0], window1.get());
        EXPECT_EQ(controller->init_windows_seen[1], window2.get());

        ASSERT_EQ(controller->term_windows_seen.size(), 2U);
        EXPECT_EQ(controller->term_windows_seen[0], window1.get());
        EXPECT_EQ(controller->term_windows_seen[1], window2.get());

        ASSERT_EQ(controller->resized_windows_seen.size(), 1U);
        EXPECT_EQ(controller->resized_windows_seen[0], window1.get());

        ASSERT_EQ(controller->redraw_windows_seen.size(), 1U);
        EXPECT_EQ(controller->redraw_windows_seen[0], window1.get());
    }

    window1.ReleaseOwnerRef();
    window2.ReleaseOwnerRef();
    EXPECT_EQ(GetLiveNativeWindowCount(), 0);
    EXPECT_EQ(GetNativeWindowViolationCount(), 0);
}

TEST_F(GameActivityHostTest, EarlyAndroidMainExitWithActiveWindowReleasesRefsPromptly) {
    HostActivitySession* session = CreateRunningSession();
    const auto& controller = session->controller();

    ScopedWindow window;
    session->WindowCreated(window.get());
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_INIT_WINDOW, 1));

    controller->stop_early.store(true, std::memory_order_release);
    session->ResumeNative();
    ASSERT_TRUE(controller->WaitUntilExitedMain());

    session->WindowDestroyed(window.get());
    EXPECT_EQ(GetTimedWaitTimeoutCount(), 0);

    session->Destroy();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), 0);
    ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));

    EXPECT_EQ(window.refCount(), 1);
    window.ReleaseOwnerRef();
    EXPECT_EQ(GetLiveNativeWindowCount(), 0);
    EXPECT_EQ(GetNativeWindowViolationCount(), 0);
}

TEST_F(GameActivityHostTest, DestroyTimeoutRetainsInternalRefUntilNativeThreadExits) {
    SetTimeScale(kTestTimeScale);
    auto entered_destroy = CreateGate(false);
    auto release_destroy = CreateGate(false);
    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [entered_destroy, release_destroy](struct android_app* /*app*/,
                                                                   int8_t cmd) {
        if (cmd == APP_CMD_DESTROY) {
            entered_destroy->Open();
            release_destroy->Wait();
        }
    };
    HostActivitySession* session = CreateRunningSession(controller);

    const double destroy_start_ms = VirtualNowMs();
    session->Destroy();
    const double destroy_elapsed_ms = VirtualNowMs() - destroy_start_ms;

    EXPECT_DOUBLE_EQ(destroy_elapsed_ms, kWaitBudgetVirtualMs);
    ASSERT_TRUE(entered_destroy->WaitFor(5000));

    EXPECT_EQ(session->internalRefCount(), 1);
    EXPECT_TRUE(IsConfigurationAliveForAssetManager(session->assetManager()));
    EXPECT_GE(GetLiveLooperCount(), 1);

    release_destroy->Open();
    ASSERT_TRUE(controller->WaitUntilExitedMain());
    ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));

    EXPECT_EQ(session->internalRefCount(), 0);
    EXPECT_FALSE(IsConfigurationAliveForAssetManager(session->assetManager()));
    EXPECT_EQ(GetLiveConfigurationCount(), 0);
    EXPECT_EQ(GetLiveLooperCount(), 0);
}

TEST_F(GameActivityHostTest, DestroyWriteFailureFallsBackToDestroyRequestedAndLooperWake) {
    HostActivitySession* session = CreateRunningSession();

    ScopedLooperRef looper = session->AcquireLooper();
    ASSERT_NE(looper.get(), nullptr);
    ASSERT_TRUE(WaitForLooperBlockingInPoll(looper.get(), 2000));
    const int wake_before = GetLooperWakeCount(looper.get());

    InjectWriteFault(FaultMode::kOneShot, EPIPE, session->msgwrite());
    session->Destroy();

    EXPECT_EQ(GetTimedWaitTimeoutCount(), 0);
    EXPECT_EQ(GetWriteFaultTriggers(), 1);
    EXPECT_GT(GetLooperWakeCount(looper.get()), wake_before);
    ASSERT_TRUE(session->controller()->WaitUntilExitedMain());
    EXPECT_TRUE(session->controller()->saw_poll_wake.load(std::memory_order_acquire));
    EXPECT_TRUE(session->controller()->saw_destroy_requested.load(std::memory_order_acquire));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_DESTROY), 0U);

    looper.Reset();
    ClearWriteFault();
}

TEST_F(GameActivityHostTest, AuxiliaryCallbacksAndCustomNegativeCommandsDeliverCleanly) {
    auto drained_motion_events = std::make_shared<std::atomic<int>>(0);
    auto drained_key_events = std::make_shared<std::atomic<int>>(0);
    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [drained_motion_events, drained_key_events](struct android_app* app,
                                                                            int8_t cmd) {
        if (cmd == APP_CMD_TOUCH_EVENT || cmd == APP_CMD_KEY_EVENT) {
            struct android_input_buffer* input_buffer = android_app_swap_input_buffers(app);
            if (input_buffer != nullptr) {
                drained_motion_events->fetch_add(static_cast<int>(input_buffer->motionEventsCount),
                                                 std::memory_order_acq_rel);
                drained_key_events->fetch_add(static_cast<int>(input_buffer->keyEventsCount),
                                              std::memory_order_acq_rel);
                android_app_clear_motion_events(input_buffer);
                android_app_clear_key_events(input_buffer);
            }
        }
    };
    HostActivitySession* session = CreateRunningSession(controller);

    session->ConfigurationChanged();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_CONFIG_CHANGED, 1));

    session->WindowFocusChanged(true);
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_GAINED_FOCUS, 1));

    session->WindowFocusChanged(false);
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_LOST_FOCUS, 1));

    session->TrimMemory(GAMEACTIVITY_TRIM_MEMORY_BACKGROUND);
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_LOW_MEMORY, 1));
    {
        pthread_mutex_lock(&session->app()->mutex);
        EXPECT_EQ(session->app()->trimMemoryLevel, GAMEACTIVITY_TRIM_MEMORY_BACKGROUND);
        pthread_mutex_unlock(&session->app()->mutex);
    }

    const ARect expected_rect{10, 20, 1910, 1060};
    session->ContentRectChanged(&expected_rect);
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_CONTENT_RECT_CHANGED, 1));
    {
        pthread_mutex_lock(&session->app()->mutex);
        EXPECT_EQ(session->app()->contentRect.left, expected_rect.left);
        EXPECT_EQ(session->app()->contentRect.top, expected_rect.top);
        EXPECT_EQ(session->app()->contentRect.right, expected_rect.right);
        EXPECT_EQ(session->app()->contentRect.bottom, expected_rect.bottom);
        pthread_mutex_unlock(&session->app()->mutex);
    }

    session->SoftwareKeyboardVisibilityChanged(true);
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_SOFTWARE_KB_VIS_CHANGED, 1));
    {
        pthread_mutex_lock(&session->app()->mutex);
        EXPECT_TRUE(session->app()->softwareKeyboardVisible);
        pthread_mutex_unlock(&session->app()->mutex);
    }

    EXPECT_TRUE(session->EditorAction(5));
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 1));
    {
        pthread_mutex_lock(&session->app()->mutex);
        EXPECT_EQ(session->app()->editorAction, 5);
        pthread_mutex_unlock(&session->app()->mutex);
    }

    session->WindowInsetsChanged();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_WINDOW_INSETS_CHANGED, 1));

    EXPECT_TRUE(android_app_write_cmd(session->app(), static_cast<int8_t>(-1)));
    EXPECT_TRUE(android_app_write_cmd(session->app(), static_cast<int8_t>(-42)));
    ASSERT_TRUE(controller->WaitForCmdCount(static_cast<int8_t>(-1), 1));
    ASSERT_TRUE(controller->WaitForCmdCount(static_cast<int8_t>(-42), 1));

    GameActivityMotionEvent filtered_motion{};
    filtered_motion.source = 0;
    EXPECT_FALSE(session->TouchEvent(&filtered_motion));

    GameActivityMotionEvent touch_motion{};
    touch_motion.source = 0x00001002;
    EXPECT_TRUE(session->TouchEvent(&touch_motion));
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_TOUCH_EVENT, 1));
    EXPECT_EQ(drained_motion_events->load(std::memory_order_acquire), 1);

    GameActivityKeyEvent volume_key{};
    volume_key.keyCode = 25;
    EXPECT_FALSE(session->KeyDown(&volume_key));

    GameActivityKeyEvent regular_key{};
    regular_key.keyCode = 66;
    EXPECT_TRUE(session->KeyDown(&regular_key));
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_KEY_EVENT, 1));
    EXPECT_EQ(drained_key_events->load(std::memory_order_acquire), 1);
}

TEST_F(GameActivityHostTest, ResponsiveRandomizedLifecycleConcurrencyStress) {
    std::mt19937 rng(0x5A17C0DEu);
    constexpr int kGenerations = 8;
    constexpr int kStepsPerGeneration = 28;

    for (int generation = 0; generation < kGenerations; ++generation) {
        auto controller = std::make_shared<NativeLoopController>();
        const uint32_t native_seed = rng();
        auto native_rng = std::make_shared<std::mt19937>(native_seed);
        controller->custom_on_cmd = [native_rng](struct android_app* app, int8_t cmd) {
            const uint32_t roll = (*native_rng)() % 100;
            if (cmd == APP_CMD_SAVE_STATE) {
                AssignSavedState(app, "baseline-stress-" + std::to_string(roll));
            }
            if (cmd == APP_CMD_TOUCH_EVENT || cmd == APP_CMD_KEY_EVENT) {
                struct android_input_buffer* input_buffer = android_app_swap_input_buffers(app);
                if (input_buffer != nullptr) {
                    android_app_clear_motion_events(input_buffer);
                    android_app_clear_key_events(input_buffer);
                }
            }
        };

        HostActivitySession* session = CreateRunningSession(controller);

        LifecycleStressState stress;

        for (int step = 0; step < kStepsPerGeneration; ++step) {
            stress.RunOperation(session, rng() % 12, step, /*expect_saved_state=*/true);
        }

        session->Destroy();
        ASSERT_TRUE(controller->WaitUntilExitedMain());
        ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));
        stress.windows.clear();
    }

    EXPECT_EQ(GetLiveNativeWindowCount(), 0);
    EXPECT_EQ(GetNativeWindowViolationCount(), 0);
    EXPECT_EQ(GetLiveConfigurationCount(), 0);
    EXPECT_EQ(GetTotalActivityInternalRefCount(), 0);
    EXPECT_EQ(GetLiveLooperCount(), 0);
}

} // namespace
