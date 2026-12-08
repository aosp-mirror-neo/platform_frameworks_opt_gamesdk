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

#include <android/log.h>
#include <android/looper.h>
#include <errno.h>
#include <gtest/gtest.h>
#include <pthread.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "game_activity_host_fixture.h"
#include "game_activity_host_hooks.h"

namespace {

using game_activity_host::AdvanceVirtualClockMs;
using game_activity_host::ClearCapturedLogs;
using game_activity_host::ClearWriteFault;
using game_activity_host::FaultMode;
using game_activity_host::GetCapturedLogs;
using game_activity_host::GetLiveConfigurationCount;
using game_activity_host::GetLiveLooperCount;
using game_activity_host::GetLiveNativeWindowCount;
using game_activity_host::GetMaxConcurrentAndroidMain;
using game_activity_host::GetNativeWindowViolationCount;
using game_activity_host::GetReadFaultTriggers;
using game_activity_host::GetTimedWaitTimeoutCount;
using game_activity_host::GetTotalActivityInternalRefCount;
using game_activity_host::GetWriteFaultTriggers;
using game_activity_host::InjectReadFault;
using game_activity_host::InjectWriteFault;
using game_activity_host::IsConfigurationAliveForAssetManager;
using game_activity_host::SetTimeScale;
using game_activity_host::VirtualNowMs;
using game_activity_host::WaitForActivityAndConfigReleased;
using game_activity_host::WaitForAllNativeThreadsExited;
using game_activity_host::WaitForCondTimedWaitEntry;
using game_activity_host::WaitForUntimedCondWaitCount;

using game_activity_host_test::AssignSavedState;
using game_activity_host_test::CapturedSavedState;
using game_activity_host_test::CaptureSavedStateRecallback;
using game_activity_host_test::GameActivityHostTest;
using game_activity_host_test::Gate;
using game_activity_host_test::HostActivitySession;
using game_activity_host_test::kTestTimeScale;
using game_activity_host_test::kWaitBudgetVirtualMs;
using game_activity_host_test::LifecycleStressState;
using game_activity_host_test::NativeLoopController;
using game_activity_host_test::ScopedLooperRef;
using game_activity_host_test::ScopedWindow;

class GameActivityAnrHostTest : public GameActivityHostTest {};

// Budget accounting tests.

TEST_F(GameActivityAnrHostTest, StalledBackgroundTransitionSharesSingleBudget) {
    SetTimeScale(kTestTimeScale);
    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [](struct android_app* app, int8_t cmd) {
        if (cmd == APP_CMD_SAVE_STATE) {
            AssignSavedState(app, "late-dropped-state");
        }
    };
    HostActivitySession* session = CreateRunningSession(controller);

    ScopedWindow window;
    session->WindowCreated(window.get());
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_INIT_WINDOW, 1));
    ASSERT_TRUE(session->StallNative());

    CapturedSavedState saved_state;
    const double transition_start_ms = VirtualNowMs();
    session->Pause();
    const double pause_ms = VirtualNowMs() - transition_start_ms;
    const int timeouts_after_pause = GetTimedWaitTimeoutCount();

    session->WindowDestroyed(window.get());
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_after_pause);

    session->SaveInstanceState(CaptureSavedStateRecallback, &saved_state);
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_after_pause);

    session->Stop();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_after_pause);

    const double total_ms = VirtualNowMs() - transition_start_ms;

    EXPECT_DOUBLE_EQ(pause_ms, kWaitBudgetVirtualMs);
    EXPECT_DOUBLE_EQ(total_ms, kWaitBudgetVirtualMs);
    EXPECT_FALSE(saved_state.called);

    session->ResumeNative();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_STOP, 1));
}

TEST_F(GameActivityAnrHostTest, IdlePauseDoesNotChargeBackgroundBudget) {
    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [](struct android_app* app, int8_t cmd) {
        if (cmd == APP_CMD_SAVE_STATE) {
            const bool entered = WaitForCondTimedWaitEntry(&app->cond, 5000);
            EXPECT_TRUE(entered);
            if (entered) {
                AdvanceVirtualClockMs(500.0);
            }
            AssignSavedState(app, "idle-pause-state");
        }
    };
    HostActivitySession* session = CreateRunningSession(controller);

    ScopedWindow window;
    session->WindowCreated(window.get());
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_INIT_WINDOW, 1));

    const int timeouts_before_pause = GetTimedWaitTimeoutCount();
    session->Pause();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_pause);
    EXPECT_EQ(controller->CountCmd(APP_CMD_PAUSE), 1U);

    AdvanceVirtualClockMs(2500.0);

    const int timeouts_before_destroy_window = GetTimedWaitTimeoutCount();
    session->WindowDestroyed(window.get());
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_destroy_window);
    EXPECT_EQ(controller->CountCmd(APP_CMD_TERM_WINDOW), 1U);

    CapturedSavedState saved_state;
    const int timeouts_before_save = GetTimedWaitTimeoutCount();
    const double save_state_start_ms = VirtualNowMs();
    session->SaveInstanceState(CaptureSavedStateRecallback, &saved_state);
    const double save_state_ms = VirtualNowMs() - save_state_start_ms;
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_save);
    EXPECT_DOUBLE_EQ(save_state_ms, 500.0);
    EXPECT_TRUE(saved_state.called);
    EXPECT_EQ(saved_state.bytes, "idle-pause-state");

    const int timeouts_before_stop = GetTimedWaitTimeoutCount();
    session->Stop();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_stop);
    EXPECT_EQ(controller->CountCmd(APP_CMD_STOP), 1U);
}

TEST_F(GameActivityAnrHostTest, NonWaitingStartAndResumeReturnPromptlyWhileStalled) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    const int timeouts_before = GetTimedWaitTimeoutCount();
    session->Start();
    session->Resume();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before);

    session->ResumeNative();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_RESUME, 1));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_START), 1U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_RESUME), 1U);
}

TEST_F(GameActivityAnrHostTest, PostExhaustionRecoveryResetsBudgetOnForegroundReturn) {
    SetTimeScale(kTestTimeScale);
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    const double first_pause_start_ms = VirtualNowMs();
    session->Pause();
    EXPECT_DOUBLE_EQ(VirtualNowMs() - first_pause_start_ms, kWaitBudgetVirtualMs);

    const int timeouts_before_stop = GetTimedWaitTimeoutCount();
    session->Stop();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_stop);

    session->ResumeNative();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_STOP, 1));
    ASSERT_TRUE(session->controller()->WaitForPostProcessCount(2));

    session->Start();
    session->Resume();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_RESUME, 1));

    ASSERT_TRUE(session->StallNative());
    const double second_pause_start_ms = VirtualNowMs();
    session->Pause();
    const double second_pause_ms = VirtualNowMs() - second_pause_start_ms;

    EXPECT_DOUBLE_EQ(second_pause_ms, kWaitBudgetVirtualMs);
}

TEST_F(GameActivityAnrHostTest, DeferredForegroundResetAppliesWhenNativeCatchesUp) {
    SetTimeScale(kTestTimeScale);
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    session->Pause();  // Exhausts the budget while APP_CMD_PAUSE is unread.
    session->Resume(); // Defers the reset because APP_CMD_PAUSE is still pending.

    session->ResumeNative();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_RESUME, 1));
    ASSERT_TRUE(session->controller()->WaitForPostProcessCount(2));

    ASSERT_TRUE(session->StallNative());
    const double start_ms = VirtualNowMs();
    session->Pause();
    const double elapsed_ms = VirtualNowMs() - start_ms;

    EXPECT_DOUBLE_EQ(elapsed_ms, kWaitBudgetVirtualMs);
}

// Regression test: onResume during an active stall must not reset the shared
// background budget (backgroundWaitSpentNs) before the native thread catches up.
TEST_F(GameActivityAnrHostTest, PauseResumePauseDuringContinuousStallStaysWithinOneBudget) {
    SetTimeScale(kTestTimeScale);
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    const double first_pause_start_ms = VirtualNowMs();
    session->Pause();
    const double first_pause_ms = VirtualNowMs() - first_pause_start_ms;
    EXPECT_DOUBLE_EQ(first_pause_ms, kWaitBudgetVirtualMs);

    session->Resume();

    const int timeouts_before_second_pause = GetTimedWaitTimeoutCount();
    session->Pause();
    const double total_ms = VirtualNowMs() - first_pause_start_ms;

    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_second_pause)
            << "onResume during an active stall must not reset backgroundWaitSpentNs";
    EXPECT_DOUBLE_EQ(total_ms, kWaitBudgetVirtualMs)
            << "cumulative wait across onPause->onResume->onPause exceeded one budget";

    const int timeouts_before_stop = GetTimedWaitTimeoutCount();
    session->ResumeNative();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_PAUSE, 2));
    ASSERT_TRUE(session->controller()->WaitForPostProcessCount(3));

    ASSERT_TRUE(session->StallNative());
    session->Stop();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_stop)
            << "second onPause must cancel the deferred foreground budget reset";
}

// Regression test: onNativeWindowCreated during an active stall must not reset
// backgroundWaitSpentNs before the native thread catches up.
TEST_F(GameActivityAnrHostTest, SurfaceReplacementDuringStallStaysWithinOneBudget) {
    SetTimeScale(kTestTimeScale);
    HostActivitySession* session = CreateRunningSession();

    ScopedWindow window1;
    ScopedWindow window2;
    session->WindowCreated(window1.get());
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_INIT_WINDOW, 1));
    ASSERT_TRUE(session->StallNative());

    const double destroy_start_ms = VirtualNowMs();
    session->WindowDestroyed(window1.get());
    const double destroy_ms = VirtualNowMs() - destroy_start_ms;
    EXPECT_DOUBLE_EQ(destroy_ms, kWaitBudgetVirtualMs);

    session->WindowCreated(window2.get());

    const int timeouts_before_pause = GetTimedWaitTimeoutCount();
    session->Pause();
    const double total_ms = VirtualNowMs() - destroy_start_ms;

    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_pause)
            << "onNativeWindowCreated during an active stall must not reset "
               "backgroundWaitSpentNs";
    EXPECT_DOUBLE_EQ(total_ms, kWaitBudgetVirtualMs)
            << "cumulative wait across surface replacement + onPause exceeded one budget";
}

// Regression test: a failed onResume command write must not reset backgroundWaitSpentNs.
TEST_F(GameActivityAnrHostTest, FailedWriteOnResumeDoesNotResetBudget) {
    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [](struct android_app* app, int8_t cmd) {
        if (cmd == APP_CMD_PAUSE) {
            const bool entered = WaitForCondTimedWaitEntry(&app->cond, 5000);
            EXPECT_TRUE(entered);
            if (entered) {
                AdvanceVirtualClockMs(1200.0);
            }
        }
    };
    HostActivitySession* session = CreateRunningSession(controller);

    const double pause_start_ms = VirtualNowMs();
    session->Pause();
    const double pause_ms = VirtualNowMs() - pause_start_ms;
    ASSERT_DOUBLE_EQ(pause_ms, 1200.0);

    InjectWriteFault(FaultMode::kOneShot, EAGAIN, session->msgwrite());
    session->Resume();
    EXPECT_EQ(GetWriteFaultTriggers(), 1);

    ASSERT_TRUE(session->StallNative());
    SetTimeScale(kTestTimeScale);
    const double stop_start_ms = VirtualNowMs();
    session->Stop();
    const double stop_ms = VirtualNowMs() - stop_start_ms;
    const double total_ms = pause_ms + stop_ms;

    EXPECT_EQ(GetTimedWaitTimeoutCount(), 1);
    EXPECT_DOUBLE_EQ(stop_ms, 800.0)
            << "failed android_app_write_cmd on onResume must not reset backgroundWaitSpentNs";
    EXPECT_DOUBLE_EQ(total_ms, kWaitBudgetVirtualMs);
}

// Regression test: a failed onNativeWindowCreated command write must not reset
// backgroundWaitSpentNs.
TEST_F(GameActivityAnrHostTest, FailedWriteOnWindowCreatedDoesNotResetBudget) {
    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [](struct android_app* app, int8_t cmd) {
        if (cmd == APP_CMD_PAUSE) {
            const bool entered = WaitForCondTimedWaitEntry(&app->cond, 5000);
            EXPECT_TRUE(entered);
            if (entered) {
                AdvanceVirtualClockMs(1200.0);
            }
        }
    };
    HostActivitySession* session = CreateRunningSession(controller);

    const double pause_start_ms = VirtualNowMs();
    session->Pause();
    const double pause_ms = VirtualNowMs() - pause_start_ms;
    ASSERT_DOUBLE_EQ(pause_ms, 1200.0);

    ScopedWindow window;
    InjectWriteFault(FaultMode::kOneShot, EAGAIN, session->msgwrite());
    session->WindowCreated(window.get());
    EXPECT_EQ(GetWriteFaultTriggers(), 1);
    EXPECT_EQ(window.refCount(), 1);

    ASSERT_TRUE(session->StallNative());
    SetTimeScale(kTestTimeScale);
    const double stop_start_ms = VirtualNowMs();
    session->Stop();
    const double stop_ms = VirtualNowMs() - stop_start_ms;
    const double total_ms = pause_ms + stop_ms;

    EXPECT_EQ(GetTimedWaitTimeoutCount(), 1);
    EXPECT_DOUBLE_EQ(stop_ms, 800.0)
            << "failed android_app_write_cmd on onNativeWindowCreated must not reset "
               "backgroundWaitSpentNs";
    EXPECT_DOUBLE_EQ(total_ms, kWaitBudgetVirtualMs);
}

// Multi-generation race tests.

TEST_F(GameActivityAnrHostTest, NormalRecreateAfterTimedOutDestroySerializesAndroidMain) {
    SetTimeScale(kTestTimeScale);
    auto gen1_gate = CreateGate(false);
    auto gen1_controller = std::make_shared<NativeLoopController>();
    gen1_controller->entry_gate = gen1_gate;

    HostActivitySession* gen1 = CreateSession(gen1_controller);
    ASSERT_TRUE(gen1->WaitUntilRunning());
    ASSERT_TRUE(gen1_controller->WaitUntilEnteredMain());

    const double gen1_destroy_start_ms = VirtualNowMs();
    gen1->Destroy();
    // Only gen1's destroy must time out; later waits need real-time headroom.
    SetTimeScale(1);
    EXPECT_DOUBLE_EQ(VirtualNowMs() - gen1_destroy_start_ms, kWaitBudgetVirtualMs);

    auto gen2_controller = std::make_shared<NativeLoopController>();
    HostActivitySession* gen2 = CreateSession(gen2_controller);
    ASSERT_TRUE(gen2->WaitUntilRunning());

    ASSERT_TRUE(WaitForUntimedCondWaitCount(1, 5000));
    EXPECT_FALSE(gen2_controller->entered_main.load(std::memory_order_acquire));

    gen1_gate->Open();
    ASSERT_TRUE(gen1_controller->WaitUntilExitedMain());
    ASSERT_TRUE(gen2_controller->WaitUntilEnteredMain());
    EXPECT_EQ(GetMaxConcurrentAndroidMain(), 1);

    const int timeouts_before_gen2_destroy = GetTimedWaitTimeoutCount();
    gen2->Destroy();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_gen2_destroy);
    ASSERT_TRUE(gen2_controller->WaitUntilExitedMain());
}

// Regression test: onDestroy of a generation queued on g_android_main_cond must wake it
// promptly and skip android_main rather than timing out.
TEST_F(GameActivityAnrHostTest, DestroyedQueuedGenerationReturnsPromptlyAndSkipsMain) {
    SetTimeScale(kTestTimeScale);
    auto gen1_gate = CreateGate(false);
    auto gen1_controller = std::make_shared<NativeLoopController>();
    gen1_controller->entry_gate = gen1_gate;

    HostActivitySession* gen1 = CreateSession(gen1_controller);
    ASSERT_TRUE(gen1->WaitUntilRunning());
    ASSERT_TRUE(gen1_controller->WaitUntilEnteredMain());

    gen1->Destroy();
    // Only gen1's destroy must time out; later waits need real-time headroom.
    SetTimeScale(1);

    auto gen2_controller = std::make_shared<NativeLoopController>();
    HostActivitySession* gen2 = CreateSession(gen2_controller);
    ASSERT_TRUE(gen2->WaitUntilRunning());
    ASSERT_TRUE(WaitForUntimedCondWaitCount(1, 5000));
    EXPECT_FALSE(gen2_controller->entered_main.load(std::memory_order_acquire));

    const int timeouts_before_gen2_destroy = GetTimedWaitTimeoutCount();
    gen2->Destroy();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_gen2_destroy)
            << "onDestroy of a generation queued on g_android_main_cond must not hit the "
               "2,000 ms destroy timeout";

    gen1_gate->Open();
    ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));
    EXPECT_FALSE(gen2_controller->entered_main.load(std::memory_order_acquire));
    EXPECT_EQ(GetMaxConcurrentAndroidMain(), 1);
}

// Regression test: a destroyed queued generation must release its GameActivity internal ref
// and AConfiguration before the active generation exits android_main.
TEST_F(GameActivityAnrHostTest, DoubleRecreationReleasesDestroyedGen2ResourcesBeforeGen1Exits) {
    SetTimeScale(kTestTimeScale);
    auto gen1_gate = CreateGate(false);
    auto gen1_controller = std::make_shared<NativeLoopController>();
    gen1_controller->entry_gate = gen1_gate;

    HostActivitySession* gen1 = CreateSession(gen1_controller);
    ASSERT_TRUE(gen1->WaitUntilRunning());
    ASSERT_TRUE(gen1_controller->WaitUntilEnteredMain());

    gen1->Destroy();
    // Only gen1's destroy must time out; later waits need real-time headroom.
    SetTimeScale(1);

    auto gen2_controller = std::make_shared<NativeLoopController>();
    HostActivitySession* gen2 = CreateSession(gen2_controller);
    ASSERT_TRUE(gen2->WaitUntilRunning());
    ASSERT_TRUE(WaitForUntimedCondWaitCount(1, 5000));
    EXPECT_FALSE(gen2_controller->entered_main.load(std::memory_order_acquire));
    gen2->Destroy();

    auto gen3_controller = std::make_shared<NativeLoopController>();
    HostActivitySession* gen3 = CreateSession(gen3_controller);
    ASSERT_TRUE(gen3->WaitUntilRunning());

    EXPECT_TRUE(WaitForActivityAndConfigReleased(gen2->activity(), gen2->assetManager(), 5000));

    EXPECT_EQ(gen2->internalRefCount(), 0)
            << "destroyed gen 2 must release its GameActivity internal ref before gen 1 exits";
    EXPECT_FALSE(IsConfigurationAliveForAssetManager(gen2->assetManager()))
            << "destroyed gen 2 must delete its AConfiguration before gen 1 exits";

    gen1_gate->Open();
    ASSERT_TRUE(gen1_controller->WaitUntilExitedMain());
    ASSERT_TRUE(gen3_controller->WaitUntilEnteredMain());
    EXPECT_FALSE(gen2_controller->entered_main.load(std::memory_order_acquire));
    EXPECT_TRUE(gen3_controller->entered_main.load(std::memory_order_acquire));
    EXPECT_EQ(GetMaxConcurrentAndroidMain(), 1);

    gen3->Destroy();
    ASSERT_TRUE(gen3_controller->WaitUntilExitedMain());
}

// Window handoff tests.

TEST_F(GameActivityAnrHostTest, SingleUnreadInitWindowCancelledBeforeNativeReads) {
    struct WindowCancelState {
        std::shared_ptr<Gate> config_fence_gate;
        std::atomic<int> read_cmd_result{99};
        std::atomic<bool> window_was_null{false};
        std::atomic<int> delivered_window_cmds{0};
    };

    auto state = std::make_shared<WindowCancelState>();
    state->config_fence_gate = CreateGate(false);

    GatedSession gated = CreateGatedSession([state](struct android_app* app) {
        app->userData = state.get();
        app->onAppCmd = [](struct android_app* callback_app, int32_t cmd) {
            auto* cancel_state = static_cast<WindowCancelState*>(callback_app->userData);
            if (cmd == APP_CMD_INIT_WINDOW || cmd == APP_CMD_TERM_WINDOW ||
                cmd == APP_CMD_WINDOW_RESIZED || cmd == APP_CMD_WINDOW_REDRAW_NEEDED) {
                cancel_state->delivered_window_cmds.fetch_add(1, std::memory_order_acq_rel);
            } else if (cmd == APP_CMD_CONFIG_CHANGED) {
                cancel_state->config_fence_gate->Open();
            }
        };

        int events = 0;
        struct android_poll_source* source = nullptr;
        const int ident =
                ALooper_pollOnce(1000, nullptr, &events, reinterpret_cast<void**>(&source));
        EXPECT_EQ(ident, LOOPER_ID_MAIN);
        const int8_t cmd = android_app_read_cmd(app);
        state->read_cmd_result.store(cmd, std::memory_order_release);
        state->window_was_null.store(app->window == nullptr, std::memory_order_release);
        if (cmd >= 0) {
            android_app_pre_exec_cmd(app, cmd);
            android_app_post_exec_cmd(app, cmd);
        }
    });
    HostActivitySession* session = gated.session;
    ASSERT_TRUE(session->WaitUntilRunning());
    ASSERT_TRUE(gated.entered->WaitFor(5000));

    ScopedWindow window;
    session->WindowCreated(window.get());
    EXPECT_EQ(window.refCount(), 2);

    const int timeouts_before_destroy = GetTimedWaitTimeoutCount();
    session->WindowDestroyed(window.get());
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_destroy);
    EXPECT_EQ(window.refCount(), 1);

    gated.run->Open();
    ASSERT_TRUE(gated.done->WaitFor(5000));

    session->ConfigurationChanged();
    ASSERT_TRUE(state->config_fence_gate->WaitFor(5000));

    EXPECT_EQ(state->read_cmd_result.load(std::memory_order_acquire), -1);
    EXPECT_TRUE(state->window_was_null.load(std::memory_order_acquire));
    EXPECT_EQ(state->delivered_window_cmds.load(std::memory_order_acquire), 0);
    EXPECT_EQ(window.refCount(), 1);

    session->Destroy();
    ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));

    window.ReleaseOwnerRef();
    EXPECT_EQ(GetLiveNativeWindowCount(), 0);
}

TEST_F(GameActivityAnrHostTest, MultipleUnreadInitsCancelledInFifoOrder) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    ScopedWindow window1;
    ScopedWindow window2;
    ScopedWindow window3;

    const int timeouts_before_sequence = GetTimedWaitTimeoutCount();
    session->WindowCreated(window1.get());
    session->WindowDestroyed(window1.get());
    session->WindowCreated(window2.get());
    session->WindowDestroyed(window2.get());
    session->WindowFocusChanged(true);
    session->WindowCreated(window3.get());
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_sequence);

    EXPECT_EQ(window1.refCount(), 1);
    EXPECT_EQ(window2.refCount(), 1);
    EXPECT_EQ(window3.refCount(), 2);

    session->ResumeNative();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_INIT_WINDOW, 1));
    session->ConfigurationChanged();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_CONFIG_CHANGED, 1));
    ASSERT_TRUE(session->controller()->WaitForPostProcessCount(3));

    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_INIT_WINDOW), 1U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_TERM_WINDOW), 0U);
    {
        std::lock_guard<std::mutex> lock(session->controller()->state_mutex);
        const std::vector<int8_t> expected_cmds = {
                APP_CMD_GAINED_FOCUS,
                APP_CMD_INIT_WINDOW,
                APP_CMD_CONFIG_CHANGED,
        };
        EXPECT_EQ(session->controller()->received_cmds, expected_cmds);
        ASSERT_EQ(session->controller()->init_windows_seen.size(), 1U);
        EXPECT_EQ(session->controller()->init_windows_seen[0], window3.get());
    }
    EXPECT_EQ(window3.refCount(), 3);

    session->WindowDestroyed(window3.get());
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_TERM_WINDOW, 1));
    ASSERT_TRUE(session->controller()->WaitForPostProcessCount(4));
    EXPECT_EQ(window1.refCount(), 1);
    EXPECT_EQ(window2.refCount(), 1);
    EXPECT_EQ(window3.refCount(), 1);

    window1.ReleaseOwnerRef();
    window2.ReleaseOwnerRef();
    window3.ReleaseOwnerRef();
    EXPECT_EQ(GetLiveNativeWindowCount(), 0);
}

TEST_F(GameActivityAnrHostTest, EmptyPipeAfterWindowlessCommandDropReturnsMinusOneWithoutBlocking) {
    auto read_cmd_result = std::make_shared<std::atomic<int>>(99);

    GatedSession gated = CreateGatedSession([read_cmd_result](struct android_app* app) {
        int events = 0;
        struct android_poll_source* source = nullptr;
        const int ident =
                ALooper_pollOnce(1000, nullptr, &events, reinterpret_cast<void**>(&source));
        EXPECT_EQ(ident, LOOPER_ID_MAIN);
        const int8_t cmd = android_app_read_cmd(app);
        read_cmd_result->store(cmd, std::memory_order_release);
        if (cmd >= 0) {
            android_app_pre_exec_cmd(app, cmd);
            android_app_post_exec_cmd(app, cmd);
        }
    });
    HostActivitySession* session = gated.session;
    ASSERT_TRUE(session->WaitUntilRunning());
    ASSERT_TRUE(gated.entered->WaitFor(5000));

    ClearCapturedLogs();
    session->WindowResized(nullptr, 800, 600);
    session->WindowRedrawNeeded(nullptr);

    gated.run->Open();
    ASSERT_TRUE(gated.done->WaitFor(5000));
    EXPECT_EQ(read_cmd_result->load(std::memory_order_acquire), -1);
    for (const auto& entry : GetCapturedLogs()) {
        EXPECT_NE(entry.priority, ANDROID_LOG_ERROR)
                << "Unexpected error log on non-blocking EAGAIN: " << entry.message;
        EXPECT_EQ(entry.message.find("No data on command pipe"), std::string::npos)
                << "Unexpected pipe-empty error log on non-blocking EAGAIN: " << entry.message;
    }

    session->Destroy();
    ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));
}

TEST_F(GameActivityAnrHostTest, WindowResizedAndRedrawDroppedWhenWindowNullDeliveredWhenNonNull) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    ScopedWindow cancelled_window;
    session->WindowCreated(cancelled_window.get());
    session->WindowResized(cancelled_window.get(), 800, 600);
    session->WindowRedrawNeeded(cancelled_window.get());
    session->WindowDestroyed(cancelled_window.get());
    session->ConfigurationChanged();

    session->ResumeNative();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_CONFIG_CHANGED, 1));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_INIT_WINDOW), 0U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_WINDOW_RESIZED), 0U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_WINDOW_REDRAW_NEEDED), 0U);

    ScopedWindow live_window;
    session->WindowCreated(live_window.get());
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_INIT_WINDOW, 1));

    session->WindowResized(live_window.get(), 1280, 720);
    session->WindowRedrawNeeded(live_window.get());
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_WINDOW_RESIZED, 1));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_WINDOW_REDRAW_NEEDED, 1));

    {
        std::lock_guard<std::mutex> lock(session->controller()->state_mutex);
        ASSERT_EQ(session->controller()->resized_windows_seen.size(), 1U);
        EXPECT_EQ(session->controller()->resized_windows_seen[0], live_window.get());
        ASSERT_EQ(session->controller()->redraw_windows_seen.size(), 1U);
        EXPECT_EQ(session->controller()->redraw_windows_seen[0], live_window.get());
    }

    session->WindowDestroyed(live_window.get());
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_TERM_WINDOW, 1));
}

TEST_F(GameActivityAnrHostTest, NativeWindowRefcountBalanceAcrossAllLifecyclePaths) {
    HostActivitySession* session = CreateRunningSession();

    // Path 1: Normal init and terminate.
    {
        ScopedWindow window1;
        session->WindowCreated(window1.get());
        ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_INIT_WINDOW, 1));
        EXPECT_EQ(window1.refCount(), 3);
        session->WindowDestroyed(window1.get());
        ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_TERM_WINDOW, 1));
        ASSERT_TRUE(session->controller()->WaitForPostProcessCount(2));
        EXPECT_EQ(window1.refCount(), 1);
    }
    EXPECT_EQ(GetLiveNativeWindowCount(), 0);

    // Path 2: Direct window replacement without explicit destroy in between.
    {
        ScopedWindow window2;
        ScopedWindow window3;
        session->WindowCreated(window2.get());
        ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_INIT_WINDOW, 2));
        session->WindowCreated(window3.get());
        ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_TERM_WINDOW, 2));
        ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_INIT_WINDOW, 3));
        EXPECT_EQ(window2.refCount(), 1);
        session->WindowDestroyed(window3.get());
        ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_TERM_WINDOW, 3));
        ASSERT_TRUE(session->controller()->WaitForPostProcessCount(6));
        EXPECT_EQ(window3.refCount(), 1);
    }
    EXPECT_EQ(GetLiveNativeWindowCount(), 0);

    // Path 3: Unread init cancelled before native reads it.
    {
        ASSERT_TRUE(session->StallNative());
        ScopedWindow window4;
        session->WindowCreated(window4.get());
        EXPECT_EQ(window4.refCount(), 2);
        session->WindowDestroyed(window4.get());
        EXPECT_EQ(window4.refCount(), 1);
        session->ResumeNative();
        session->ConfigurationChanged();
        ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_CONFIG_CHANGED, 1));
    }
    EXPECT_EQ(GetLiveNativeWindowCount(), 0);

    // Path 4: Early android_main exit while a window is active.
    {
        ScopedWindow window5;
        session->WindowCreated(window5.get());
        ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_INIT_WINDOW, 4));
        EXPECT_EQ(window5.refCount(), 3);

        session->controller()->stop_early.store(true, std::memory_order_release);
        session->ResumeNative();
        ASSERT_TRUE(session->controller()->WaitUntilExitedMain());

        session->Destroy();
        ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));
        EXPECT_EQ(window5.refCount(), 1);
    }
    EXPECT_EQ(GetLiveNativeWindowCount(), 0);
    EXPECT_EQ(GetNativeWindowViolationCount(), 0);
}

// savedState ownership tests.

TEST_F(GameActivityAnrHostTest, NormalSaveInstanceStateDeliversExactBytesOutsideMutex) {
    const std::string expected_payload("binary\0state\xffpayload-42", 23);
    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [expected_payload](struct android_app* app, int8_t cmd) {
        if (cmd == APP_CMD_SAVE_STATE) {
            AssignSavedState(app, expected_payload);
        }
    };
    HostActivitySession* session = CreateRunningSession(controller);

    CapturedSavedState captured;
    captured.app_to_lock = session->app();
    session->SaveInstanceState(CaptureSavedStateRecallback, &captured);
    EXPECT_EQ(GetTimedWaitTimeoutCount(), 0);

    EXPECT_TRUE(captured.called);
    EXPECT_EQ(captured.call_count, 1);
    EXPECT_EQ(captured.bytes, expected_payload);
    EXPECT_TRUE(captured.mutex_lock_succeeded);

    pthread_mutex_lock(&session->app()->mutex);
    EXPECT_EQ(session->app()->savedState, nullptr);
    EXPECT_EQ(session->app()->savedStateSize, 0U);
    pthread_mutex_unlock(&session->app()->mutex);
}

TEST_F(GameActivityAnrHostTest, LateSaveStateAfterTimeoutFreedByPostExecCmd) {
    SetTimeScale(kTestTimeScale);
    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [](struct android_app* app, int8_t cmd) {
        if (cmd == APP_CMD_SAVE_STATE) {
            AssignSavedState(app, std::string(256, 'L'));
        }
    };
    HostActivitySession* session = CreateRunningSession(controller);
    ASSERT_TRUE(session->StallNative());

    CapturedSavedState captured;
    const double save_start_ms = VirtualNowMs();
    session->SaveInstanceState(CaptureSavedStateRecallback, &captured);
    EXPECT_DOUBLE_EQ(VirtualNowMs() - save_start_ms, kWaitBudgetVirtualMs);
    EXPECT_FALSE(captured.called);

    const size_t processed_before = controller->TotalPostProcessCount();
    session->ResumeNative();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_SAVE_STATE, 1));
    ASSERT_TRUE(controller->WaitForPostProcessCount(processed_before + 1));

    pthread_mutex_lock(&session->app()->mutex);
    EXPECT_EQ(session->app()->savedState, nullptr);
    EXPECT_EQ(session->app()->savedStateSize, 0U);
    pthread_mutex_unlock(&session->app()->mutex);
    EXPECT_FALSE(captured.called);
}

TEST_F(GameActivityAnrHostTest, BackToBackSaveStateFreesStaleFirstPayloadAndDeliversSecond) {
    auto save_count = std::make_shared<std::atomic<int>>(0);
    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [save_count](struct android_app* app, int8_t cmd) {
        if (cmd == APP_CMD_SAVE_STATE) {
            pthread_mutex_lock(&app->mutex);
            EXPECT_EQ(app->savedState, nullptr);
            EXPECT_EQ(app->savedStateSize, 0U);
            pthread_mutex_unlock(&app->mutex);
            const int seq = save_count->fetch_add(1, std::memory_order_acq_rel) + 1;
            AssignSavedState(app, seq == 1 ? "stale-first-payload" : "fresh-second-payload");
        }
    };

    const std::string initial_state = "initial-create-state";
    HostActivitySession* session =
            CreateSession(controller, nullptr, const_cast<char*>(initial_state.data()),
                          initial_state.size());
    ASSERT_TRUE(session->WaitUntilRunning());
    ASSERT_TRUE(controller->WaitUntilEnteredMain());
    ASSERT_TRUE(session->StallNative());

    SetTimeScale(kTestTimeScale);
    CapturedSavedState first_capture;
    session->SaveInstanceState(CaptureSavedStateRecallback, &first_capture);
    EXPECT_FALSE(first_capture.called);
    SetTimeScale(1);

    const size_t processed_before = controller->TotalPostProcessCount();
    session->ResumeNative();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_SAVE_STATE, 1));
    ASSERT_TRUE(controller->WaitForPostProcessCount(processed_before + 1));

    pthread_mutex_lock(&session->app()->mutex);
    EXPECT_EQ(session->app()->savedState, nullptr);
    EXPECT_EQ(session->app()->savedStateSize, 0U);
    pthread_mutex_unlock(&session->app()->mutex);

    // Return to foreground after the first save drains so budget resets legitimately.
    session->Start();
    session->Resume();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_RESUME, 1));

    CapturedSavedState second_capture;
    session->SaveInstanceState(CaptureSavedStateRecallback, &second_capture);
    EXPECT_TRUE(second_capture.called);
    EXPECT_EQ(second_capture.bytes, "fresh-second-payload");
    EXPECT_EQ(save_count->load(std::memory_order_acquire), 2);
}

// Syscall fault injection tests.

TEST_F(GameActivityAnrHostTest, ReadEintrRetriesAndDeliversCommand) {
    HostActivitySession* session = CreateRunningSession();

    ClearCapturedLogs();
    InjectReadFault(FaultMode::kOneShot, EINTR, session->msgread());
    session->ConfigurationChanged();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_CONFIG_CHANGED, 1));
    ASSERT_TRUE(session->controller()->WaitForPostProcessCount(1));
    EXPECT_EQ(GetReadFaultTriggers(), 1);
    EXPECT_EQ(session->controller()->TotalPostProcessCount(), 1U);
    EXPECT_EQ(session->controller()->CountCmd(static_cast<int8_t>(-1)), 0U);
    for (const auto& entry : GetCapturedLogs()) {
        EXPECT_EQ(entry.message.find("No data on command pipe"), std::string::npos)
                << "Unexpected pipe-empty error log on EINTR retry: " << entry.message;
    }
}

TEST_F(GameActivityAnrHostTest,
       ReadEintrAndEagainAfterDroppedWindowlessCommandPreservesQueuedCommand) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    // 1. One-shot EINTR on non-blocking read() retries and delivers the queued
    //    APP_CMD_CONFIG_CHANGED after dropping the windowless resize command.
    ClearCapturedLogs();
    session->WindowResized(nullptr, 640, 480);
    session->ConfigurationChanged();

    InjectReadFault(FaultMode::kOneShot, EINTR, session->msgread(), /*skip_calls=*/1);
    session->ResumeNative();

    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_CONFIG_CHANGED, 1));
    ASSERT_TRUE(session->controller()->WaitForPostProcessCount(1));
    EXPECT_EQ(GetReadFaultTriggers(), 1);
    EXPECT_EQ(session->controller()->TotalPostProcessCount(), 1U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_WINDOW_RESIZED), 0U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_CONFIG_CHANGED), 1U);
    for (const auto& entry : GetCapturedLogs()) {
        EXPECT_NE(entry.priority, ANDROID_LOG_ERROR)
                << "Unexpected error log after EINTR retry: " << entry.message;
        EXPECT_EQ(entry.message.find("No data on command pipe"), std::string::npos)
                << "Unexpected pipe-empty error log after EINTR retry: " << entry.message;
    }

    // 2. Transient EAGAIN/EWOULDBLOCK on non-blocking read() returns cleanly
    //    without error logging and preserves the queued commands for the next poll.
    ASSERT_TRUE(session->StallNative());
    const size_t post_before_eagain = session->controller()->TotalPostProcessCount();
    ClearCapturedLogs();
    session->WindowResized(nullptr, 640, 480);
    session->ConfigurationChanged();

    InjectReadFault(FaultMode::kOneShot, EAGAIN, session->msgread(), /*skip_calls=*/1);
    session->ResumeNative();

    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_CONFIG_CHANGED, 2));
    ASSERT_TRUE(session->controller()->WaitForPostProcessCount(post_before_eagain + 2));
    EXPECT_EQ(GetReadFaultTriggers(), 2);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_WINDOW_RESIZED), 0U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_CONFIG_CHANGED), 2U);
    for (const auto& entry : GetCapturedLogs()) {
        EXPECT_NE(entry.priority, ANDROID_LOG_ERROR)
                << "Unexpected error log on non-blocking EAGAIN: " << entry.message;
        EXPECT_EQ(entry.message.find("No data on command pipe"), std::string::npos)
                << "Unexpected pipe-empty error log on non-blocking EAGAIN: " << entry.message;
    }

    // 3. Dropping a windowless command that leaves the pipe empty hits real
    //    EAGAIN/EWOULDBLOCK without emitting a pipe-empty error log.
    ASSERT_TRUE(session->StallNative());
    const size_t post_before_empty = session->controller()->TotalPostProcessCount();
    ClearCapturedLogs();
    session->WindowResized(nullptr, 320, 240);
    session->ResumeNative();

    ASSERT_TRUE(session->controller()->WaitForPostProcessCount(post_before_empty + 1));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_WINDOW_RESIZED), 0U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_CONFIG_CHANGED), 2U);
    for (const auto& entry : GetCapturedLogs()) {
        EXPECT_NE(entry.priority, ANDROID_LOG_ERROR)
                << "Unexpected error log when pipe empties after windowless drop: "
                << entry.message;
        EXPECT_EQ(entry.message.find("No data on command pipe"), std::string::npos)
                << "Unexpected pipe-empty error log after windowless drop: " << entry.message;
    }
}

TEST_F(GameActivityAnrHostTest, WriteFailureReleasesWindowAndSkipsWait) {
    HostActivitySession* session = CreateRunningSession();

    // 1. Direct android_app_write_cmd returns false on EAGAIN and EPIPE.
    InjectWriteFault(FaultMode::kOneShot, EAGAIN, session->msgwrite());
    EXPECT_FALSE(android_app_write_cmd(session->app(), APP_CMD_CONFIG_CHANGED));
    EXPECT_EQ(GetWriteFaultTriggers(), 1);

    InjectWriteFault(FaultMode::kOneShot, EPIPE, session->msgwrite());
    EXPECT_FALSE(android_app_write_cmd(session->app(), APP_CMD_CONFIG_CHANGED));
    EXPECT_EQ(GetWriteFaultTriggers(), 2);

    // 2. onNativeWindowCreated releases acquired ANativeWindow ref when write fails.
    ScopedWindow window;
    InjectWriteFault(FaultMode::kOneShot, EAGAIN, session->msgwrite());
    session->WindowCreated(window.get());
    EXPECT_EQ(GetWriteFaultTriggers(), 3);
    EXPECT_EQ(window.refCount(), 1);

    // 3. write_cmd_and_wait_locked (via onPause) returns false promptly without blocking.
    InjectWriteFault(FaultMode::kOneShot, EPIPE, session->msgwrite());
    const int timeouts_before_pause = GetTimedWaitTimeoutCount();
    session->Pause();
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_pause);
    EXPECT_EQ(GetWriteFaultTriggers(), 4);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_PAUSE), 0U);

    ClearWriteFault();
}

// Seeded randomized stalled lifecycle stress test. The UI-thread operation sequence is
// reproducible; native-thread delays, stalls, and early exits depend on thread timing.

TEST_F(GameActivityAnrHostTest, RandomizedStalledLifecycleConcurrencyStress) {
    SetTimeScale(kTestTimeScale);
    std::mt19937 rng(0x5A17C0DEu);
    constexpr int kGenerations = 8;
    constexpr int kStepsPerGeneration = 28;

    HostActivitySession* held_session = nullptr;
    for (int generation = 0; generation < kGenerations; ++generation) {
        auto controller = std::make_shared<NativeLoopController>();
        const uint32_t native_seed = rng();
        auto native_rng = std::make_shared<std::mt19937>(native_seed);
        auto active_controller_weak = std::weak_ptr<NativeLoopController>(controller);
        controller->custom_on_cmd = [native_rng, active_controller_weak](struct android_app* app,
                                                                         int8_t cmd) {
            const uint32_t roll = (*native_rng)() % 100;
            if (cmd == APP_CMD_SAVE_STATE) {
                AssignSavedState(app, "stress-state-" + std::to_string(roll));
            }
            if (roll < 12) {
                AdvanceVirtualClockMs(static_cast<double>(25 + (roll * 20)));
                std::this_thread::yield();
            }
            if (cmd == APP_CMD_TOUCH_EVENT || cmd == APP_CMD_KEY_EVENT) {
                struct android_input_buffer* input_buffer = android_app_swap_input_buffers(app);
                if (input_buffer != nullptr) {
                    android_app_clear_motion_events(input_buffer);
                    android_app_clear_key_events(input_buffer);
                }
            }
            if (roll == 99) {
                if (auto active_controller = active_controller_weak.lock()) {
                    active_controller->stop_early.store(true, std::memory_order_release);
                }
            }
        };

        const bool hold_entry = (generation % 3) == 2;
        if (hold_entry) {
            // Block android_main so Destroy() times out and the next generation queues behind it.
            controller->entry_gate = CreateGate(false);
        }

        HostActivitySession* session = CreateSession(controller);
        ASSERT_TRUE(session->WaitUntilRunning());
        if (generation == 0) {
            ASSERT_TRUE(controller->WaitUntilEnteredMain());
        }

        LifecycleStressState stress;

        for (int step = 0; step < kStepsPerGeneration; ++step) {
            const uint32_t operation = rng() % 14;
            if (operation < 12) {
                stress.RunOperation(session, operation, step, /*expect_saved_state=*/false);
            } else if (operation == 12) {
                // Non-blocking stall: StallNative() waits 5 s if roll == 99 already exited
                // android_main.
                controller->SetCommandReadOpen(false);
                ScopedLooperRef looper = session->AcquireLooper();
                if (looper.get() != nullptr) {
                    ALooper_wake(looper.get());
                }
            } else {
                session->ResumeNative();
            }
        }

        if ((generation % 3) == 1) {
            controller->stop_early.store(true, std::memory_order_release);
        }
        if (!hold_entry) {
            session->ResumeNative();
        }
        session->Destroy();
        stress.windows.clear();
        if (held_session != nullptr) {
            held_session->UnblockNative();
            held_session = nullptr;
        }
        if (hold_entry) {
            held_session = session;
        }
    }
    if (held_session != nullptr) {
        held_session->UnblockNative();
    }

    ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));
    EXPECT_EQ(GetMaxConcurrentAndroidMain(), 1);
    EXPECT_EQ(GetLiveNativeWindowCount(), 0);
    EXPECT_EQ(GetNativeWindowViolationCount(), 0);
    EXPECT_EQ(GetLiveConfigurationCount(), 0);
    EXPECT_EQ(GetTotalActivityInternalRefCount(), 0);
    EXPECT_EQ(GetLiveLooperCount(), 0);
}

} // namespace
