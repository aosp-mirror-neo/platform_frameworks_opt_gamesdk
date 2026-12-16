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

#include <android/input.h>
#include <android/log.h>
#include <android/looper.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "../../game-activity/prefab-src/modules/game-activity/src/game-activity/GameActivityEvents_internal.h"
#include "game_activity_host_fixture.h"
#include "game_activity_host_hooks.h"

namespace {

using game_activity_host::ClearCapturedLogs;
using game_activity_host::ClearFcntlFault;
using game_activity_host::ClearReadFault;
using game_activity_host::ClearReallocFault;
using game_activity_host::ClearWriteFault;
using game_activity_host::CountCapturedLogs;
using game_activity_host::FaultMode;
using game_activity_host::GetFcntlFaultTriggers;
using game_activity_host::GetLiveConfigurationCount;
using game_activity_host::GetLiveLooperCount;
using game_activity_host::GetLiveNativeWindowCount;
using game_activity_host::GetMallocFaultTriggers;
using game_activity_host::GetNativeWindowViolationCount;
using game_activity_host::GetReadFaultTriggers;
using game_activity_host::GetReallocFaultTriggers;
using game_activity_host::GetTimedWaitTimeoutCount;
using game_activity_host::GetTotalActivityInternalRefCount;
using game_activity_host::GetWriteFaultTriggers;
using game_activity_host::InjectFcntlFault;
using game_activity_host::InjectMallocFault;
using game_activity_host::InjectReadFault;
using game_activity_host::InjectReallocFault;
using game_activity_host::InjectWriteFault;
using game_activity_host::ResetAllFaults;
using game_activity_host::ScopedTestArena;
using game_activity_host::SetTimeScale;
using game_activity_host::WaitForAllNativeThreadsExited;

using game_activity_host_test::DrainLooperUntilDestroy;
using game_activity_host_test::GameActivityHostTest;
using game_activity_host_test::Gate;
using game_activity_host_test::HostActivitySession;
using game_activity_host_test::kTestTimeScale;
using game_activity_host_test::NativeLoopController;
using game_activity_host_test::ScopedWindow;

constexpr int32_t kSourceTouchscreen = 0x00001002;
constexpr int32_t kSourceTouchscreenStylus = 0x00005002;
constexpr uint64_t kDefaultMotionCap = 16;
constexpr uint64_t kMaxMotionCap = 1024;
constexpr uint64_t kDefaultKeyCap = 4;
constexpr uint64_t kMaxKeyCap = 256;

class GameActivityCommandPipeHostTest : public GameActivityHostTest {};

int CountOpenFds() {
    DIR* dir = opendir("/proc/self/fd");
    if (dir == nullptr) {
        return -1;
    }
    const int dir_fd = dirfd(dir);
    int count = 0;
    while (struct dirent* entry = readdir(dir)) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        const int fd = atoi(entry->d_name);
        if (fd == dir_fd) {
            continue;
        }
        count++;
    }
    closedir(dir);
    return count;
}

class ScopedPthreadLock {
public:
    explicit ScopedPthreadLock(pthread_mutex_t* mutex) : mutex_(mutex) {
        pthread_mutex_lock(mutex_);
    }
    ScopedPthreadLock(const ScopedPthreadLock&) = delete;
    ScopedPthreadLock& operator=(const ScopedPthreadLock&) = delete;
    ~ScopedPthreadLock() {
        pthread_mutex_unlock(mutex_);
    }

private:
    pthread_mutex_t* mutex_;
};

// RAII wrapper for a GameActivityMotionEvent with optional historical buffers.
class ScopedMotionEvent {
public:
    ScopedMotionEvent() = default;

    ScopedMotionEvent(int32_t action, int64_t seq_id, uint32_t pointer_count = 1,
                      int history_size = 0, int32_t device_id = 1,
                      int32_t source = kSourceTouchscreen, int32_t button_state = 0) {
        event_.deviceId = device_id;
        event_.source = source;
        event_.action = action;
        event_.eventTime = seq_id;
        event_.downTime = seq_id;
        event_.buttonState = button_state;
        event_.pointerCount = pointer_count;

        const uint32_t safe_pointers =
                pointer_count <= GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT
                ? pointer_count
                : static_cast<uint32_t>(GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT);
        for (uint32_t p = 0; p < safe_pointers; ++p) {
            event_.pointers[p].id = static_cast<int32_t>(p);
            event_.pointers[p].toolType = 1;
            event_.pointers[p].axisValues[AMOTION_EVENT_AXIS_X] =
                    static_cast<float>(seq_id) + static_cast<float>(p);
            event_.pointers[p].axisValues[AMOTION_EVENT_AXIS_Y] =
                    static_cast<float>(seq_id * 2) + static_cast<float>(p);
        }

        if (history_size > 0 && pointer_count > 0 &&
            pointer_count <= GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT) {
            const size_t h_count = static_cast<size_t>(history_size);
            const size_t axis_count = h_count * static_cast<size_t>(pointer_count) *
                    GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT;
            event_.historicalAxisValues = static_cast<float*>(calloc(axis_count, sizeof(float)));
            event_.historicalEventTimesMillis =
                    static_cast<int64_t*>(calloc(h_count, sizeof(int64_t)));
            event_.historicalEventTimesNanos =
                    static_cast<int64_t*>(calloc(h_count, sizeof(int64_t)));
            EXPECT_NE(event_.historicalAxisValues, nullptr);
            EXPECT_NE(event_.historicalEventTimesMillis, nullptr);
            EXPECT_NE(event_.historicalEventTimesNanos, nullptr);
            event_.historySize = history_size;

            for (int h = 0; h < history_size; ++h) {
                event_.historicalEventTimesMillis[h] = ExpectedHistoricalMillis(seq_id, h);
                event_.historicalEventTimesNanos[h] = ExpectedHistoricalNanos(seq_id, h);
                for (uint32_t p = 0; p < pointer_count; ++p) {
                    const size_t base = static_cast<size_t>(h) * pointer_count *
                                    GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT +
                            static_cast<size_t>(p) * GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT;
                    event_.historicalAxisValues[base + AMOTION_EVENT_AXIS_X] =
                            ExpectedHistoricalX(seq_id, p, h);
                    event_.historicalAxisValues[base + AMOTION_EVENT_AXIS_Y] =
                            ExpectedHistoricalY(seq_id, p, h);
                }
            }
        }
    }

    ScopedMotionEvent(const ScopedMotionEvent&) = delete;
    ScopedMotionEvent& operator=(const ScopedMotionEvent&) = delete;

    ~ScopedMotionEvent() {
        GameActivityMotionEvent_destroy(&event_);
    }

    GameActivityMotionEvent* mutable_event() {
        return &event_;
    }

    const GameActivityMotionEvent* event() const {
        return &event_;
    }

    static int64_t ExpectedHistoricalMillis(int64_t seq_id, int h) {
        return seq_id * 100 + h + 1;
    }

    static int64_t ExpectedHistoricalNanos(int64_t seq_id, int h) {
        return ExpectedHistoricalMillis(seq_id, h) * 1000000LL;
    }

    static float ExpectedHistoricalX(int64_t seq_id, uint32_t p, int h) {
        return static_cast<float>(seq_id) + static_cast<float>(p) * 0.25f +
                static_cast<float>(h) * 0.5f;
    }

    static float ExpectedHistoricalY(int64_t seq_id, uint32_t p, int h) {
        return static_cast<float>(seq_id) * 2.0f + static_cast<float>(p) * 0.75f +
                static_cast<float>(h) * 0.25f;
    }

private:
    GameActivityMotionEvent event_{};
};

void VerifyHistoricalMotionEvent(const GameActivityMotionEvent& event, int64_t expected_seq_id,
                                 uint32_t expected_pointers, int expected_history) {
    EXPECT_EQ(event.eventTime, expected_seq_id);
    EXPECT_EQ(event.pointerCount, expected_pointers);
    ASSERT_EQ(event.historySize, expected_history);
    if (expected_history <= 0) {
        return;
    }
    ASSERT_NE(event.historicalAxisValues, nullptr);
    ASSERT_NE(event.historicalEventTimesMillis, nullptr);
    ASSERT_NE(event.historicalEventTimesNanos, nullptr);
    for (int h = 0; h < expected_history; ++h) {
        EXPECT_EQ(event.historicalEventTimesMillis[h],
                  ScopedMotionEvent::ExpectedHistoricalMillis(expected_seq_id, h));
        EXPECT_EQ(event.historicalEventTimesNanos[h],
                  ScopedMotionEvent::ExpectedHistoricalNanos(expected_seq_id, h));
        for (uint32_t p = 0; p < expected_pointers; ++p) {
            const size_t base = static_cast<size_t>(h) * expected_pointers *
                            GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT +
                    static_cast<size_t>(p) * GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT;
            EXPECT_FLOAT_EQ(event.historicalAxisValues[base + AMOTION_EVENT_AXIS_X],
                            ScopedMotionEvent::ExpectedHistoricalX(expected_seq_id, p, h));
            EXPECT_FLOAT_EQ(event.historicalAxisValues[base + AMOTION_EVENT_AXIS_Y],
                            ScopedMotionEvent::ExpectedHistoricalY(expected_seq_id, p, h));
        }
    }
}

GameActivityKeyEvent MakeKeyEvent(int32_t seq_id, int32_t key_code = 66) {
    GameActivityKeyEvent key{};
    key.deviceId = 1;
    key.keyCode = key_code;
    key.scanCode = seq_id;
    key.eventTime = seq_id;
    return key;
}

// (a) Pipe O_NONBLOCK setup & fcntl failure cleanup.

TEST_F(GameActivityCommandPipeHostTest, CommandPipeEndpointsHaveNonBlockingFlagSet) {
    HostActivitySession* session = CreateRunningSession();

    const int read_flags = fcntl(session->msgread(), F_GETFL, 0);
    ASSERT_GE(read_flags, 0);
    EXPECT_NE(read_flags & O_NONBLOCK, 0);

    const int write_flags = fcntl(session->msgwrite(), F_GETFL, 0);
    ASSERT_GE(write_flags, 0);
    EXPECT_NE(write_flags & O_NONBLOCK, 0);
}

TEST_F(GameActivityCommandPipeHostTest, CreateFailsCleanlyWhenFcntlFailsOnEitherPipeEnd) {
    struct FcntlCase {
        int cmd;
        uint32_t skip_matches;
        int err_no;
        const char* label;
    };
    const FcntlCase cases[] = {
            {F_GETFL, 0, EBADF, "F_GETFL on msgread"},
            {F_SETFL, 0, EINVAL, "F_SETFL on msgread"},
            {F_GETFL, 1, EBADF, "F_GETFL on msgwrite"},
            {F_SETFL, 1, EPERM, "F_SETFL on msgwrite"},
    };

    const std::string saved_state = "saved-state-freed-on-fcntl-failure";
    int expected_triggers = 0;

    for (const auto& test_case : cases) {
        SCOPED_TRACE(test_case.label);
        const int fds_before = CountOpenFds();
        ClearCapturedLogs();

        InjectFcntlFault(FaultMode::kOneShot, test_case.err_no, -1, test_case.cmd,
                         test_case.skip_matches);
        HostActivitySession* session =
                CreateSession(nullptr, nullptr, const_cast<char*>(saved_state.data()),
                              saved_state.size());
        expected_triggers++;

        EXPECT_EQ(session->app(), nullptr);
        EXPECT_EQ(session->activity()->instance, nullptr);
        EXPECT_EQ(GetFcntlFaultTriggers(), expected_triggers);
        EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR, "could not set command pipe non-blocking"),
                  1U);
        EXPECT_EQ(session->internalRefCount(), 0);
        EXPECT_EQ(GetLiveConfigurationCount(), 0);
        EXPECT_EQ(GetLiveLooperCount(), 0);

        ASSERT_GE(fds_before, 0) << "Failed to open /proc/self/fd on " << test_case.label;
        EXPECT_EQ(CountOpenFds(), fds_before) << "Leaked pipe fd on " << test_case.label;
    }
    ClearFcntlFault();
}

// (b) Non-blocking android_app_write_cmd: EINTR, EAGAIN/EWOULDBLOCK, LOGW_ONCE, EPIPE, saturation.

TEST_F(GameActivityCommandPipeHostTest, WriteCmdRetriesOnEintrAndDeliversCommand) {
    HostActivitySession* session = CreateRunningSession();

    ClearCapturedLogs();
    InjectWriteFault(FaultMode::kOneShot, EINTR, session->msgwrite());
    EXPECT_TRUE(android_app_write_cmd(session->app(), APP_CMD_CONFIG_CHANGED));
    EXPECT_EQ(GetWriteFaultTriggers(), 1);
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_CONFIG_CHANGED, 1));
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR), 0U);
}

TEST_F(GameActivityCommandPipeHostTest, ConcurrentFullPipeNonCriticalWritesAreRaceFreeUnderTsan) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    ClearCapturedLogs();
    InjectWriteFault(FaultMode::kSticky, EAGAIN, session->msgwrite());

    constexpr int kThreads = 6;
    constexpr int kWritesPerThread = 40;
    auto start_gate = CreateGate(false);
    std::atomic<int> ready_threads{0};
    std::atomic<int> false_returns{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    struct android_app* app = session->app();
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            ready_threads.fetch_add(1, std::memory_order_acq_rel);
            start_gate->Wait();
            const int8_t cmd = (t % 2 == 0) ? APP_CMD_CONFIG_CHANGED : APP_CMD_TOUCH_EVENT;
            for (int i = 0; i < kWritesPerThread; ++i) {
                if (!android_app_write_cmd(app, cmd)) {
                    false_returns.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    while (ready_threads.load(std::memory_order_acquire) < kThreads) {
        std::this_thread::yield();
    }
    start_gate->Open();
    for (auto& worker : workers) {
        worker.join();
    }
    ClearWriteFault();

    EXPECT_EQ(false_returns.load(std::memory_order_acquire), kThreads * kWritesPerThread);
    EXPECT_EQ(GetWriteFaultTriggers(), kThreads * kWritesPerThread);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR), 0U);
    // LOGW_ONCE uses a process-wide static latch that is never reset within a process, so this
    // assertion expects a fresh process via ctest (not direct invocation or --gtest_repeat > 1).
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Command pipe full while writing"), 1U);
}

TEST_F(GameActivityCommandPipeHostTest,
       WriteCmdFullPipeLogsErrorForCriticalAndAtMostOnceWarnForNonCritical) {
    HostActivitySession* session = CreateRunningSession();

    struct CriticalCmd {
        int8_t cmd;
        const char* name;
    };
    const CriticalCmd critical_cmds[] = {
            {APP_CMD_INIT_WINDOW, "APP_CMD_INIT_WINDOW"},
            {APP_CMD_TERM_WINDOW, "APP_CMD_TERM_WINDOW"},
            {APP_CMD_START, "APP_CMD_START"},
            {APP_CMD_RESUME, "APP_CMD_RESUME"},
            {APP_CMD_PAUSE, "APP_CMD_PAUSE"},
            {APP_CMD_STOP, "APP_CMD_STOP"},
            {APP_CMD_SAVE_STATE, "APP_CMD_SAVE_STATE"},
            {APP_CMD_DESTROY, "APP_CMD_DESTROY"},
    };

    const int full_errnos[] = {EAGAIN, EWOULDBLOCK};
    int expected_triggers = 0;

    // All 8 critical commands must log ANDROID_LOG_ERROR every single time with their name.
    for (int err : full_errnos) {
        for (const auto& item : critical_cmds) {
            SCOPED_TRACE(item.name);
            ClearCapturedLogs();
            InjectWriteFault(FaultMode::kOneShot, err, session->msgwrite());
            EXPECT_FALSE(android_app_write_cmd(session->app(), item.cmd));
            expected_triggers++;
            EXPECT_EQ(GetWriteFaultTriggers(), expected_triggers);
            EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR,
                                        std::string("Command pipe full while writing ") +
                                                item.name),
                      1U);
        }
    }

    // Non-critical commands must emit ANDROID_LOG_WARN at most once process-wide (LOGW_ONCE)
    // and never emit ANDROID_LOG_ERROR on EAGAIN/EWOULDBLOCK. Because LOGW_ONCE's static latch is
    // never reset within a process, the count-of-1 assertion below expects a fresh process via
    // ctest (not direct invocation or --gtest_repeat > 1).
    const int8_t non_critical_cmds[] = {
            APP_CMD_CONFIG_CHANGED,
            APP_CMD_TOUCH_EVENT,
            APP_CMD_KEY_EVENT,
            APP_CMD_GAINED_FOCUS,
            APP_CMD_LOST_FOCUS,
            APP_CMD_WINDOW_RESIZED,
            APP_CMD_WINDOW_REDRAW_NEEDED,
            APP_CMD_LOW_MEMORY,
            APP_CMD_WINDOW_INSETS_CHANGED,
            APP_CMD_CONTENT_RECT_CHANGED,
            APP_CMD_SOFTWARE_KB_VIS_CHANGED,
            APP_CMD_EDITOR_ACTION,
            static_cast<int8_t>(-2),
    };

    ClearCapturedLogs();

    InjectWriteFault(FaultMode::kOneShot, EAGAIN, session->msgwrite());
    EXPECT_FALSE(android_app_write_cmd(session->app(), non_critical_cmds[0]));
    expected_triggers++;

    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR), 0U);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN,
                                "Command pipe full while writing APP_CMD_CONFIG_CHANGED"),
              1U);

    ClearCapturedLogs();
    for (size_t i = 0; i < sizeof(non_critical_cmds) / sizeof(non_critical_cmds[0]); ++i) {
        const int err = (i % 2 == 0) ? EAGAIN : EWOULDBLOCK;
        InjectWriteFault(FaultMode::kOneShot, err, session->msgwrite());
        EXPECT_FALSE(android_app_write_cmd(session->app(), non_critical_cmds[i]));
        expected_triggers++;
    }
    EXPECT_EQ(GetWriteFaultTriggers(), expected_triggers);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR), 0U);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Command pipe full while writing"), 0U);
}

TEST_F(GameActivityCommandPipeHostTest, WriteCmdEpipeLogsErrorWithCommandName) {
    HostActivitySession* session = CreateRunningSession();

    struct EpipeCase {
        int8_t cmd;
        const char* expected_name;
    };
    const EpipeCase cases[] = {
            {APP_CMD_PAUSE, "APP_CMD_PAUSE"},
            {APP_CMD_CONFIG_CHANGED, "APP_CMD_CONFIG_CHANGED"},
            {static_cast<int8_t>(-2), "UNKNOWN"},
    };

    int expected_triggers = 0;
    for (const auto& item : cases) {
        SCOPED_TRACE(item.expected_name);
        ClearCapturedLogs();
        InjectWriteFault(FaultMode::kOneShot, EPIPE, session->msgwrite());
        EXPECT_FALSE(android_app_write_cmd(session->app(), item.cmd));
        expected_triggers++;
        EXPECT_EQ(GetWriteFaultTriggers(), expected_triggers);
        EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR,
                                    std::string("Failure writing android_app ") +
                                            item.expected_name),
                  1U);
    }
}

TEST_F(GameActivityCommandPipeHostTest,
       SaturatingRealNonBlockingPipeReturnsFalsePromptlyAndDrainsCleanly) {
    struct SaturationState {
        std::shared_ptr<Gate> entered_gate;
        std::shared_ptr<Gate> drain_gate;
        std::shared_ptr<Gate> drained_gate;
        std::shared_ptr<Gate> sentinel_gate;
        std::atomic<size_t> expected_minus_two_count{0};
        std::atomic<size_t> minus_two_count{0};
        std::atomic<size_t> unexpected_cmd_count{0};
    };

    auto state = std::make_shared<SaturationState>();
    state->entered_gate = CreateGate(false);
    state->drain_gate = CreateGate(false);
    state->drained_gate = CreateGate(false);
    state->sentinel_gate = CreateGate(false);

    HostActivitySession* session = CreateSession(nullptr, [state](struct android_app* app) {
        app->userData = state.get();
        app->onAppCmd = [](struct android_app* callback_app, int32_t cmd) {
            auto* sat = static_cast<SaturationState*>(callback_app->userData);
            if (cmd == -2) {
                const size_t count =
                        sat->minus_two_count.fetch_add(1, std::memory_order_acq_rel) + 1;
                if (count == sat->expected_minus_two_count.load(std::memory_order_acquire)) {
                    sat->drained_gate->Open();
                }
            } else if (cmd == -3) {
                sat->sentinel_gate->Open();
            } else if (cmd != APP_CMD_DESTROY) {
                sat->unexpected_cmd_count.fetch_add(1, std::memory_order_acq_rel);
            }
        };
        state->entered_gate->Open();
        state->drain_gate->Wait();

        DrainLooperUntilDestroy(app);
    });
    ASSERT_TRUE(session->WaitUntilRunning());
    ASSERT_TRUE(state->entered_gate->WaitFor(5000));

    // Saturate the real kernel pipe with uncoalesced custom commands (-2).
    const int timeouts_before_writes = GetTimedWaitTimeoutCount();
    constexpr size_t kMaxPipeFillAttempts = 1024U * 1024U;
    size_t written_count = 0;
    bool hit_full = false;
    for (size_t i = 0; i < kMaxPipeFillAttempts; ++i) {
        if (!android_app_write_cmd(session->app(), static_cast<int8_t>(-2))) {
            hit_full = true;
            break;
        }
        written_count++;
    }
    ASSERT_TRUE(hit_full) << "Expected real non-blocking pipe to saturate";
    ASSERT_GE(written_count, 4096U);
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_writes);

    // Additional writes while full must also return false promptly without blocking.
    for (int i = 0; i < 8; ++i) {
        EXPECT_FALSE(android_app_write_cmd(session->app(), static_cast<int8_t>(-2)));
    }
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_writes);

    // Resume native thread and verify every written byte drains cleanly.
    state->expected_minus_two_count.store(written_count, std::memory_order_release);
    state->drain_gate->Open();
    ASSERT_TRUE(state->drained_gate->WaitFor(15000));
    EXPECT_EQ(state->minus_two_count.load(std::memory_order_acquire), written_count);
    EXPECT_EQ(state->unexpected_cmd_count.load(std::memory_order_acquire), 0U);

    // Confirm the pipe accepts new commands after draining.
    ASSERT_TRUE(android_app_write_cmd(session->app(), static_cast<int8_t>(-3)));
    ASSERT_TRUE(state->sentinel_gate->WaitFor(5000));

    session->Destroy();
    ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));
}

// (c) Non-blocking android_app_try_read_cmd: EAGAIN/EWOULDBLOCK vs EIO/EOF, custom negatives.

TEST_F(GameActivityCommandPipeHostTest, ReadCmdOnEmptyPipeAndEagainReturnsMinusOneWithoutErrorLog) {
    struct DirectReadState {
        std::atomic<int> empty_rc{99};
        std::atomic<int> eagain_rc{99};
        std::atomic<int> ewouldblock_rc{99};
    };

    auto state = std::make_shared<DirectReadState>();

    GatedSession gated = CreateGatedSession([state](struct android_app* app) {
        const int8_t empty_cmd = android_app_read_cmd(app);
        state->empty_rc.store(empty_cmd, std::memory_order_release);
        if (empty_cmd >= 0) {
            android_app_pre_exec_cmd(app, empty_cmd);
            android_app_post_exec_cmd(app, empty_cmd);
            if (empty_cmd == APP_CMD_DESTROY) {
                return;
            }
        }

        InjectReadFault(FaultMode::kOneShot, EAGAIN, app->msgread);
        state->eagain_rc.store(android_app_read_cmd(app), std::memory_order_release);

        InjectReadFault(FaultMode::kOneShot, EWOULDBLOCK, app->msgread);
        state->ewouldblock_rc.store(android_app_read_cmd(app), std::memory_order_release);
    });
    HostActivitySession* session = gated.session;
    ASSERT_TRUE(session->WaitUntilRunning());
    ASSERT_TRUE(gated.entered->WaitFor(5000));

    ClearCapturedLogs();
    const int timeouts_before_reads = GetTimedWaitTimeoutCount();
    gated.run->Open();
    ASSERT_TRUE(gated.done->WaitFor(5000));

    EXPECT_EQ(state->empty_rc.load(std::memory_order_acquire), -1);
    EXPECT_EQ(state->eagain_rc.load(std::memory_order_acquire), -1);
    EXPECT_EQ(state->ewouldblock_rc.load(std::memory_order_acquire), -1);
    EXPECT_EQ(GetTimedWaitTimeoutCount(), timeouts_before_reads);
    EXPECT_EQ(GetReadFaultTriggers(), 2);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR, "No data on command pipe"), 0U);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_ERROR), 0U);

    ClearReadFault();
    session->Destroy();
    ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));
}

TEST_F(GameActivityCommandPipeHostTest, ReadCmdLogsErrorOnIoErrorAndEof) {
    struct ErrorReadState {
        std::atomic<int> eio_rc{99};
        std::atomic<int> eof_rc{99};
        std::atomic<size_t> eio_error_logs{0};
        std::atomic<size_t> eof_error_logs{0};
    };

    auto state = std::make_shared<ErrorReadState>();

    GatedSession gated = CreateGatedSession([state](struct android_app* app) {
        // 1. Injected EIO triggers ANDROID_LOG_ERROR "No data on command pipe!".
        ClearCapturedLogs();
        InjectReadFault(FaultMode::kOneShot, EIO, app->msgread);
        state->eio_rc.store(android_app_read_cmd(app), std::memory_order_release);
        state->eio_error_logs.store(CountCapturedLogs(ANDROID_LOG_ERROR,
                                                      "No data on command pipe!"),
                                    std::memory_order_release);

        // 2. Real EOF (write end closed) triggers ANDROID_LOG_ERROR "No data on command pipe!".
        int eof_pipe[2] = {-1, -1};
        if (pipe(eof_pipe) == 0) {
            close(eof_pipe[1]);
            const int saved_msgread = app->msgread;
            app->msgread = eof_pipe[0];
            ClearCapturedLogs();
            state->eof_rc.store(android_app_read_cmd(app), std::memory_order_release);
            state->eof_error_logs.store(CountCapturedLogs(ANDROID_LOG_ERROR,
                                                          "No data on command pipe!"),
                                        std::memory_order_release);
            app->msgread = saved_msgread;
            close(eof_pipe[0]);
        }
    });
    HostActivitySession* session = gated.session;
    ASSERT_TRUE(session->WaitUntilRunning());
    ASSERT_TRUE(gated.entered->WaitFor(5000));

    gated.run->Open();
    ASSERT_TRUE(gated.done->WaitFor(5000));

    EXPECT_EQ(state->eio_rc.load(std::memory_order_acquire), -1);
    EXPECT_EQ(GetReadFaultTriggers(), 1);
    EXPECT_EQ(state->eio_error_logs.load(std::memory_order_acquire), 1U);

    EXPECT_EQ(state->eof_rc.load(std::memory_order_acquire), -1);
    EXPECT_EQ(state->eof_error_logs.load(std::memory_order_acquire), 1U);

    session->Destroy();
    ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));
}

TEST_F(GameActivityCommandPipeHostTest, CustomNegativeCommandsBypassCoalescingAndPreserveOrder) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    const std::vector<int8_t> custom_seq = {
            static_cast<int8_t>(-2),  static_cast<int8_t>(-2),   static_cast<int8_t>(-2),
            static_cast<int8_t>(-42), static_cast<int8_t>(-42),  static_cast<int8_t>(-1),
            static_cast<int8_t>(-1),  static_cast<int8_t>(-128), static_cast<int8_t>(-2),
            static_cast<int8_t>(-42),
    };
    for (int8_t cmd : custom_seq) {
        ASSERT_TRUE(android_app_write_cmd(session->app(), cmd));
    }
    EXPECT_TRUE(session->EditorAction(7));

    session->ResumeNative();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 1));

    std::vector<int8_t> expected = custom_seq;
    expected.push_back(APP_CMD_EDITOR_ACTION);
    {
        std::lock_guard<std::mutex> lock(session->controller()->state_mutex);
        EXPECT_EQ(session->controller()->received_cmds, expected);
    }
}

// (d) pendingCmdMask coalescing & INIT_WINDOW bit clearing.

TEST_F(GameActivityCommandPipeHostTest,
       AllNineCoalescedCommandsCollapseBurstsRetainLatestStateAndRearm) {
    auto total_motion_drained = std::make_shared<std::atomic<uint64_t>>(0);
    auto total_key_drained = std::make_shared<std::atomic<uint64_t>>(0);
    auto controller = std::make_shared<NativeLoopController>();
    controller->custom_on_cmd = [total_motion_drained, total_key_drained](struct android_app* app,
                                                                          int8_t cmd) {
        if (cmd == APP_CMD_TOUCH_EVENT || cmd == APP_CMD_KEY_EVENT) {
            struct android_input_buffer* buf = android_app_swap_input_buffers(app);
            if (buf != nullptr) {
                total_motion_drained->fetch_add(buf->motionEventsCount, std::memory_order_acq_rel);
                total_key_drained->fetch_add(buf->keyEventsCount, std::memory_order_acq_rel);
                android_app_clear_motion_events(buf);
                android_app_clear_key_events(buf);
            }
        }
    };

    HostActivitySession* session = CreateRunningSession(controller);
    ScopedWindow window;
    session->WindowCreated(window.get());
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_INIT_WINDOW, 1));

    const int8_t coalesced_cmds[] = {
            APP_CMD_CONFIG_CHANGED,
            APP_CMD_LOW_MEMORY,
            APP_CMD_WINDOW_REDRAW_NEEDED,
            APP_CMD_WINDOW_RESIZED,
            APP_CMD_TOUCH_EVENT,
            APP_CMD_KEY_EVENT,
            APP_CMD_WINDOW_INSETS_CHANGED,
            APP_CMD_CONTENT_RECT_CHANGED,
            APP_CMD_SOFTWARE_KB_VIS_CHANGED,
    };

    // Wave 1: Burst all 9 coalesced commands 20x each while native is stalled.
    ASSERT_TRUE(session->StallNative());
    constexpr int kBurstSize = 20;
    for (int i = 0; i < kBurstSize; ++i) {
        session->ConfigurationChanged();
        session->TrimMemory(i + 1 == kBurstSize ? GAMEACTIVITY_TRIM_MEMORY_COMPLETE
                                                : GAMEACTIVITY_TRIM_MEMORY_RUNNING_MODERATE);
        session->WindowRedrawNeeded(window.get());
        session->WindowResized(window.get(), 800 + i, 600 + i);

        ScopedMotionEvent motion(AMOTION_EVENT_ACTION_DOWN, i);
        ASSERT_TRUE(session->TouchEvent(motion.event()));

        GameActivityKeyEvent key = MakeKeyEvent(i);
        ASSERT_TRUE(session->KeyDown(&key));

        session->WindowInsetsChanged();
        const ARect rect{i, i + 1, 100 + i, 200 + i};
        session->ContentRectChanged(&rect);
        session->SoftwareKeyboardVisibilityChanged(i + 1 == kBurstSize ? true : (i % 2 == 0));
    }
    EXPECT_TRUE(session->EditorAction(1));

    session->ResumeNative();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 1));

    for (int8_t cmd : coalesced_cmds) {
        EXPECT_EQ(controller->CountCmd(cmd), 1U)
                << "Expected coalesced cmd " << static_cast<int>(cmd) << " once in wave 1";
    }
    EXPECT_EQ(total_motion_drained->load(std::memory_order_acquire),
              static_cast<uint64_t>(kBurstSize));
    EXPECT_EQ(total_key_drained->load(std::memory_order_acquire),
              static_cast<uint64_t>(kBurstSize));
    {
        ScopedPthreadLock lock(&session->app()->mutex);
        EXPECT_EQ(session->app()->trimMemoryLevel, GAMEACTIVITY_TRIM_MEMORY_COMPLETE);
        EXPECT_EQ(session->app()->contentRect.left, kBurstSize - 1);
        EXPECT_EQ(session->app()->contentRect.top, kBurstSize);
        EXPECT_EQ(session->app()->contentRect.right, 100 + kBurstSize - 1);
        EXPECT_EQ(session->app()->contentRect.bottom, 200 + kBurstSize - 1);
        EXPECT_TRUE(session->app()->softwareKeyboardVisible);
    }

    // Wave 2: Verify every coalesced command bit re-armed after being read.
    ASSERT_TRUE(session->StallNative());
    session->ConfigurationChanged();
    session->TrimMemory(GAMEACTIVITY_TRIM_MEMORY_BACKGROUND);
    session->WindowRedrawNeeded(window.get());
    session->WindowResized(window.get(), 1920, 1080);
    {
        ScopedMotionEvent motion(AMOTION_EVENT_ACTION_DOWN, 999);
        ASSERT_TRUE(session->TouchEvent(motion.event()));
    }
    {
        GameActivityKeyEvent key = MakeKeyEvent(999);
        ASSERT_TRUE(session->KeyDown(&key));
    }
    session->WindowInsetsChanged();
    const ARect updated_rect{1, 2, 3, 4};
    session->ContentRectChanged(&updated_rect);
    session->SoftwareKeyboardVisibilityChanged(false);
    EXPECT_TRUE(session->EditorAction(2));

    session->ResumeNative();
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 2));

    for (int8_t cmd : coalesced_cmds) {
        EXPECT_EQ(controller->CountCmd(cmd), 2U)
                << "Expected coalesced cmd " << static_cast<int>(cmd) << " re-armed in wave 2";
    }
    EXPECT_EQ(total_motion_drained->load(std::memory_order_acquire),
              static_cast<uint64_t>(kBurstSize + 1));
    EXPECT_EQ(total_key_drained->load(std::memory_order_acquire),
              static_cast<uint64_t>(kBurstSize + 1));
    {
        ScopedPthreadLock lock(&session->app()->mutex);
        EXPECT_EQ(session->app()->trimMemoryLevel, GAMEACTIVITY_TRIM_MEMORY_BACKGROUND);
        EXPECT_EQ(session->app()->contentRect.left, 1);
        EXPECT_EQ(session->app()->contentRect.top, 2);
        EXPECT_EQ(session->app()->contentRect.right, 3);
        EXPECT_EQ(session->app()->contentRect.bottom, 4);
        EXPECT_FALSE(session->app()->softwareKeyboardVisible);
    }

    session->WindowDestroyed(window.get());
    ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_TERM_WINDOW, 1));
}

TEST_F(GameActivityCommandPipeHostTest, FailedCoalescedWriteDoesNotSetPendingCmdMaskBit) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    // 1. write_coalesced_cmd (CONFIG_CHANGED): EAGAIN must leave bit clear.
    InjectWriteFault(FaultMode::kOneShot, EAGAIN, session->msgwrite());
    session->ConfigurationChanged();
    EXPECT_EQ(GetWriteFaultTriggers(), 1);
    session->ConfigurationChanged(); // Must succeed now that pipe has space.

    // 2. write_coalesced_cmd_locked (CONTENT_RECT_CHANGED): EAGAIN must leave bit clear.
    const ARect rect{5, 6, 70, 80};
    InjectWriteFault(FaultMode::kOneShot, EAGAIN, session->msgwrite());
    session->ContentRectChanged(&rect);
    EXPECT_EQ(GetWriteFaultTriggers(), 2);
    session->ContentRectChanged(&rect);

    // 3. write_coalesced_cmd_locked (TOUCH_EVENT & KEY_EVENT): EAGAIN must leave bits clear.
    ScopedMotionEvent motion(AMOTION_EVENT_ACTION_DOWN, 1);
    InjectWriteFault(FaultMode::kOneShot, EAGAIN, session->msgwrite());
    ASSERT_TRUE(session->TouchEvent(motion.event()));
    EXPECT_EQ(GetWriteFaultTriggers(), 3);
    ASSERT_TRUE(session->TouchEvent(motion.event()));

    GameActivityKeyEvent key = MakeKeyEvent(1);
    InjectWriteFault(FaultMode::kOneShot, EAGAIN, session->msgwrite());
    ASSERT_TRUE(session->KeyDown(&key));
    EXPECT_EQ(GetWriteFaultTriggers(), 4);
    ASSERT_TRUE(session->KeyDown(&key));

    session->ResumeNative();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_CONFIG_CHANGED, 1));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_CONTENT_RECT_CHANGED, 1));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_TOUCH_EVENT, 1));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_KEY_EVENT, 1));
}

TEST_F(GameActivityCommandPipeHostTest,
       InitWindowClearsUnreadResizeAndRedrawMaskBitsOnlyOnWriteSuccess) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    ScopedWindow window1;
    ScopedWindow window2;

    // Queue unread resize + redraw for window1, then cancel window1 before native reads it.
    session->WindowCreated(window1.get());
    session->WindowResized(window1.get(), 800, 600);
    session->WindowRedrawNeeded(window1.get());
    session->WindowDestroyed(window1.get());
    EXPECT_EQ(window1.refCount(), 1);

    // Failed INIT_WINDOW write (EAGAIN) must NOT clear WINDOW_RESIZED / WINDOW_REDRAW_NEEDED bits.
    InjectWriteFault(FaultMode::kOneShot, EAGAIN, session->msgwrite());
    session->WindowCreated(window2.get());
    EXPECT_EQ(GetWriteFaultTriggers(), 1);
    EXPECT_EQ(window2.refCount(), 1);

    // Prove bits stayed set: sticky write fault must NOT trigger because coalescing skips write().
    InjectWriteFault(FaultMode::kSticky, EPIPE, session->msgwrite());
    session->WindowResized(window2.get(), 900, 700);
    session->WindowRedrawNeeded(window2.get());
    EXPECT_EQ(GetWriteFaultTriggers(), 1);
    ClearWriteFault();

    // Successful INIT_WINDOW clears both bits so window2 can queue its own resize + redraw.
    session->WindowCreated(window2.get());
    EXPECT_EQ(window2.refCount(), 2);
    session->WindowResized(window2.get(), 1280, 720);
    session->WindowRedrawNeeded(window2.get());

    session->ResumeNative();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_INIT_WINDOW, 1));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_WINDOW_RESIZED, 1));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_WINDOW_REDRAW_NEEDED, 1));
    EXPECT_TRUE(session->EditorAction(11));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 1));

    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_INIT_WINDOW), 1U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_WINDOW_RESIZED), 1U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_WINDOW_REDRAW_NEEDED), 1U);
    {
        std::lock_guard<std::mutex> lock(session->controller()->state_mutex);
        ASSERT_EQ(session->controller()->init_windows_seen.size(), 1U);
        EXPECT_EQ(session->controller()->init_windows_seen[0], window2.get());
        ASSERT_EQ(session->controller()->resized_windows_seen.size(), 1U);
        EXPECT_EQ(session->controller()->resized_windows_seen[0], window2.get());
        ASSERT_EQ(session->controller()->redraw_windows_seen.size(), 1U);
        EXPECT_EQ(session->controller()->redraw_windows_seen[0], window2.get());
    }

    session->WindowDestroyed(window2.get());
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_TERM_WINDOW, 1));
}

// (e) Input buffer caps (1,024 motion / 256 key), realloc failure fallback, bulk-half eviction,
//     per-instance warning latches.

TEST_F(GameActivityCommandPipeHostTest, KeyBufferGrowthCapAndBulkHalfEviction) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());
    ClearCapturedLogs();

    struct android_app* app = session->app();

    // Verify 2x growth from 4 -> 8 -> 16 -> 32 -> 64 -> 128 -> 256 with no warnings.
    uint64_t expected_cap = kDefaultKeyCap;
    for (int32_t i = 0; i < static_cast<int32_t>(kMaxKeyCap); ++i) {
        GameActivityKeyEvent key = MakeKeyEvent(i);
        ASSERT_TRUE(session->KeyDown(&key));
        if (static_cast<uint64_t>(i + 1) > expected_cap && expected_cap < kMaxKeyCap) {
            expected_cap *= 2;
        }
        if (static_cast<uint64_t>(i + 1) == expected_cap || i == 4 || i == 8 || i == 16 ||
            i == 32 || i == 64 || i == 128) {
            ScopedPthreadLock lock(&app->mutex);
            const auto& buf = app->inputBuffers[app->currentInputBuffer];
            EXPECT_EQ(buf.keyEventsBufferSize, expected_cap);
            EXPECT_EQ(buf.keyEventsCount, static_cast<uint64_t>(i + 1));
        }
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        EXPECT_EQ(buf.keyEventsBufferSize, kMaxKeyCap);
        EXPECT_EQ(buf.keyEventsCount, kMaxKeyCap);
        EXPECT_EQ(buf.keyEvents[0].scanCode, 0);
        EXPECT_EQ(buf.keyEvents[kMaxKeyCap - 1].scanCode, static_cast<int32_t>(kMaxKeyCap - 1));
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Key event buffer reached capacity"), 0U);

    // 257th event evicts oldest 128 ([0..127]), leaving 129 events ([128..256]).
    {
        GameActivityKeyEvent key = MakeKeyEvent(256);
        ASSERT_TRUE(session->KeyDown(&key));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        EXPECT_EQ(buf.keyEventsBufferSize, kMaxKeyCap);
        ASSERT_EQ(buf.keyEventsCount, 129U);
        EXPECT_EQ(buf.keyEvents[0].scanCode, 128);
        EXPECT_EQ(buf.keyEvents[128].scanCode, 256);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Key event buffer reached capacity (256)"), 1U);

    // Push events 257..383 (384 total): buffer refills to 256 ([128..383]) with newest intact.
    for (int32_t i = 257; i < 384; ++i) {
        GameActivityKeyEvent key = MakeKeyEvent(i);
        ASSERT_TRUE(session->KeyDown(&key));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        EXPECT_EQ(buf.keyEventsBufferSize, kMaxKeyCap);
        ASSERT_EQ(buf.keyEventsCount, kMaxKeyCap);
        EXPECT_EQ(buf.keyEvents[0].scanCode, 128);
        EXPECT_EQ(buf.keyEvents[255].scanCode, 383);
    }

    // Another overflow triggers eviction again without emitting a second warning.
    {
        GameActivityKeyEvent key = MakeKeyEvent(384);
        ASSERT_TRUE(session->KeyDown(&key));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        ASSERT_EQ(buf.keyEventsCount, 129U);
        EXPECT_EQ(buf.keyEvents[0].scanCode, 256);
        EXPECT_EQ(buf.keyEvents[128].scanCode, 384);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Key event buffer reached capacity"), 1U);

    struct android_input_buffer* swapped = android_app_swap_input_buffers(app);
    ASSERT_NE(swapped, nullptr);
    android_app_clear_key_events(swapped);
    EXPECT_EQ(swapped->keyEventsCount, 0U);
}

TEST_F(GameActivityCommandPipeHostTest, KeyBufferDropsRepeatEventsAtCapAndSharesOverflowWarning) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());
    ClearCapturedLogs();

    struct android_app* app = session->app();
    constexpr int32_t kRepeatIndex = static_cast<int32_t>(kMaxKeyCap) - 1;
    constexpr int32_t kBelowCapRepeatCount = 3;

    // Below cap: repeat keys are buffered with scanCode and repeatCount intact and no warning.
    for (int32_t i = 0; i < static_cast<int32_t>(kMaxKeyCap); ++i) {
        GameActivityKeyEvent key = MakeKeyEvent(i);
        if (i == kRepeatIndex) {
            key.repeatCount = kBelowCapRepeatCount;
        }
        ASSERT_TRUE(session->KeyDown(&key));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        ASSERT_EQ(buf.keyEventsCount, kMaxKeyCap);
        EXPECT_EQ(buf.keyEvents[0].scanCode, 0);
        EXPECT_EQ(buf.keyEvents[kRepeatIndex].scanCode, kRepeatIndex);
        EXPECT_EQ(buf.keyEvents[kRepeatIndex].repeatCount, kBelowCapRepeatCount);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Key event buffer reached capacity"), 0U);

    // First repeat key at cap: dropped with return true, no eviction, and one warning.
    {
        GameActivityKeyEvent key = MakeKeyEvent(1000);
        key.repeatCount = 1;
        ASSERT_TRUE(session->KeyDown(&key));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        ASSERT_EQ(buf.keyEventsCount, kMaxKeyCap);
        EXPECT_EQ(buf.keyEvents[0].scanCode, 0);
        EXPECT_EQ(buf.keyEvents[kMaxKeyCap - 1].scanCode, static_cast<int32_t>(kMaxKeyCap - 1));
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "dropping repeat events"), 1U);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Key event buffer reached capacity"), 1U);

    // Second repeat key at cap: dropped without eviction or a second warning.
    {
        GameActivityKeyEvent key = MakeKeyEvent(1001);
        key.repeatCount = 2;
        ASSERT_TRUE(session->KeyDown(&key));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        ASSERT_EQ(buf.keyEventsCount, kMaxKeyCap);
        EXPECT_EQ(buf.keyEvents[0].scanCode, 0);
        EXPECT_EQ(buf.keyEvents[kMaxKeyCap - 1].scanCode, static_cast<int32_t>(kMaxKeyCap - 1));
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "dropping repeat events"), 1U);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Key event buffer reached capacity"), 1U);

    // Subsequent non-repeat key at cap triggers bulk-half eviction, but emits no second warning
    // because impl->keyOverflowWarned is shared with the repeat-drop branch above.
    constexpr int32_t kNonRepeatScanCode = 2000;
    {
        GameActivityKeyEvent key = MakeKeyEvent(kNonRepeatScanCode);
        ASSERT_TRUE(session->KeyDown(&key));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        ASSERT_EQ(buf.keyEventsCount, 129U);
        EXPECT_EQ(buf.keyEvents[0].scanCode, 128);
        EXPECT_EQ(buf.keyEvents[128].scanCode, kNonRepeatScanCode);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Key event buffer reached capacity"), 1U);
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "evicting oldest events"), 0U);

    struct android_input_buffer* swapped = android_app_swap_input_buffers(app);
    ASSERT_NE(swapped, nullptr);
    android_app_clear_key_events(swapped);
    EXPECT_EQ(swapped->keyEventsCount, 0U);
}

TEST_F(GameActivityCommandPipeHostTest,
       MotionBufferNonCoalescingCapAndBulkHalfEvictionPreservesHistory) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());
    ClearCapturedLogs();

    struct android_app* app = session->app();
    constexpr uint32_t kPointers = 2;
    constexpr int kHistory = 2;

    for (int64_t i = 0; i < static_cast<int64_t>(kMaxMotionCap); ++i) {
        ScopedMotionEvent motion(AMOTION_EVENT_ACTION_DOWN, i, kPointers, kHistory);
        ASSERT_TRUE(session->TouchEvent(motion.event()));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        EXPECT_EQ(buf.motionEventsBufferSize, kMaxMotionCap);
        EXPECT_EQ(buf.motionEventsCount, kMaxMotionCap);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Motion event buffer reached capacity"), 0U);

    // 1,025th non-coalescable event evicts oldest 512 ([0..511]), leaving 513 ([512..1024]).
    {
        ScopedMotionEvent motion(AMOTION_EVENT_ACTION_DOWN, 1024, kPointers, kHistory);
        ASSERT_TRUE(session->TouchEvent(motion.event()));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        EXPECT_EQ(buf.motionEventsBufferSize, kMaxMotionCap);
        ASSERT_EQ(buf.motionEventsCount, 513U);
        VerifyHistoricalMotionEvent(buf.motionEvents[0], 512, kPointers, kHistory);
        VerifyHistoricalMotionEvent(buf.motionEvents[256], 768, kPointers, kHistory);
        VerifyHistoricalMotionEvent(buf.motionEvents[512], 1024, kPointers, kHistory);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Motion event buffer reached capacity (1024)"),
              1U);

    // Push through a second eviction (1025..1536) and verify exact history and warning latch.
    for (int64_t i = 1025; i <= 1536; ++i) {
        ScopedMotionEvent motion(AMOTION_EVENT_ACTION_DOWN, i, kPointers, kHistory);
        ASSERT_TRUE(session->TouchEvent(motion.event()));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        ASSERT_EQ(buf.motionEventsCount, 513U);
        VerifyHistoricalMotionEvent(buf.motionEvents[0], 1024, kPointers, kHistory);
        VerifyHistoricalMotionEvent(buf.motionEvents[512], 1536, kPointers, kHistory);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Motion event buffer reached capacity"), 1U);

    struct android_input_buffer* swapped = android_app_swap_input_buffers(app);
    ASSERT_NE(swapped, nullptr);
    android_app_clear_motion_events(swapped);
    EXPECT_EQ(swapped->motionEventsCount, 0U);
}

TEST_F(GameActivityCommandPipeHostTest,
       ReallocFailureFallsBackToInPlaceHalfEvictionForMotionAndKey) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());
    ClearCapturedLogs();

    struct android_app* app = session->app();
    constexpr uint32_t kPointers = 1;
    constexpr int kHistory = 2;

    // 1. Motion buffer at default capacity 16 with identical ACTION_MOVE events:
    //    because capacity (16) < 1,024, tail-coalescing must NOT trigger; realloc fails and
    //    falls back to in-place half eviction without abort() or leaks.
    for (int64_t i = 0; i < static_cast<int64_t>(kDefaultMotionCap); ++i) {
        ScopedMotionEvent motion(AMOTION_EVENT_ACTION_MOVE, i, kPointers, kHistory);
        ASSERT_TRUE(session->TouchEvent(motion.event()));
    }

    InjectReallocFault(FaultMode::kSticky, 0);
    {
        ScopedMotionEvent motion(AMOTION_EVENT_ACTION_MOVE, 16, kPointers, kHistory);
        ASSERT_TRUE(session->TouchEvent(motion.event()));
    }
    EXPECT_EQ(GetReallocFaultTriggers(), 1);
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        EXPECT_EQ(buf.motionEventsBufferSize, kDefaultMotionCap);
        ASSERT_EQ(buf.motionEventsCount, 9U);
        VerifyHistoricalMotionEvent(buf.motionEvents[0], 8, kPointers, kHistory);
        VerifyHistoricalMotionEvent(buf.motionEvents[8], 16, kPointers, kHistory);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN,
                                "Failed to grow Motion event buffer beyond 16 (cap 1024)"),
              1U);

    // Push 8 more (17..24) to trigger a second realloc failure and verify warning latches once.
    for (int64_t i = 17; i <= 24; ++i) {
        ScopedMotionEvent motion(AMOTION_EVENT_ACTION_MOVE, i, kPointers, kHistory);
        ASSERT_TRUE(session->TouchEvent(motion.event()));
    }
    EXPECT_EQ(GetReallocFaultTriggers(), 2);
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        EXPECT_EQ(buf.motionEventsBufferSize, kDefaultMotionCap);
        ASSERT_EQ(buf.motionEventsCount, 9U);
        VerifyHistoricalMotionEvent(buf.motionEvents[0], 16, kPointers, kHistory);
        VerifyHistoricalMotionEvent(buf.motionEvents[8], 24, kPointers, kHistory);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Failed to grow Motion event buffer"), 1U);

    // 2. Key buffer at default capacity 4 with sticky realloc failure.
    for (int32_t i = 0; i < static_cast<int32_t>(kDefaultKeyCap); ++i) {
        GameActivityKeyEvent key = MakeKeyEvent(i);
        ASSERT_TRUE(session->KeyDown(&key));
    }
    {
        GameActivityKeyEvent key = MakeKeyEvent(4);
        ASSERT_TRUE(session->KeyDown(&key));
    }
    EXPECT_EQ(GetReallocFaultTriggers(), 3);
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        EXPECT_EQ(buf.keyEventsBufferSize, kDefaultKeyCap);
        ASSERT_EQ(buf.keyEventsCount, 3U);
        EXPECT_EQ(buf.keyEvents[0].scanCode, 2);
        EXPECT_EQ(buf.keyEvents[2].scanCode, 4);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN,
                                "Failed to grow Key event buffer beyond 4 (cap 256)"),
              1U);

    // Second key realloc failure evicts in place without a second warning.
    for (int32_t i = 5; i <= 6; ++i) {
        GameActivityKeyEvent key = MakeKeyEvent(i);
        ASSERT_TRUE(session->KeyDown(&key));
    }
    EXPECT_EQ(GetReallocFaultTriggers(), 4);
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        EXPECT_EQ(buf.keyEventsBufferSize, kDefaultKeyCap);
        ASSERT_EQ(buf.keyEventsCount, 3U);
        EXPECT_EQ(buf.keyEvents[0].scanCode, 4);
        EXPECT_EQ(buf.keyEvents[2].scanCode, 6);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Failed to grow Key event buffer"), 1U);

    ClearReallocFault();
    struct android_input_buffer* swapped = android_app_swap_input_buffers(app);
    ASSERT_NE(swapped, nullptr);
    android_app_clear_motion_events(swapped);
    android_app_clear_key_events(swapped);
}

TEST_F(GameActivityCommandPipeHostTest, OverflowWarningLatchesArePerInstance) {
    // Instance 1: motion coalescing + motion eviction => 1 motion warning; 2 key evictions => 1 key
    // warning.
    {
        HostActivitySession* session1 = CreateRunningSession();
        ASSERT_TRUE(session1->StallNative());
        ClearCapturedLogs();

        for (int64_t i = 0; i < static_cast<int64_t>(kMaxMotionCap); ++i) {
            ScopedMotionEvent move(AMOTION_EVENT_ACTION_MOVE, i);
            ASSERT_TRUE(session1->TouchEvent(move.event()));
        }
        // Trigger motion coalescing (1st warning) followed by non-coalescing eviction (no 2nd).
        {
            ScopedMotionEvent move_coalesce(AMOTION_EVENT_ACTION_MOVE, 2000);
            ASSERT_TRUE(session1->TouchEvent(move_coalesce.event()));
            ScopedMotionEvent down_evict(AMOTION_EVENT_ACTION_DOWN, 2001);
            ASSERT_TRUE(session1->TouchEvent(down_evict.event()));
        }
        EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Motion event buffer reached capacity"), 1U);

        for (int32_t i = 0; i < static_cast<int32_t>(kMaxKeyCap + 200); ++i) {
            GameActivityKeyEvent key = MakeKeyEvent(i);
            ASSERT_TRUE(session1->KeyDown(&key));
        }
        EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Key event buffer reached capacity"), 1U);

        session1->UnblockNative();
        session1->Destroy();
        ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));
    }

    // Instance 2: fresh latches emit their own motion and key overflow warnings.
    {
        HostActivitySession* session2 = CreateRunningSession();
        ASSERT_TRUE(session2->StallNative());
        ClearCapturedLogs();

        for (int64_t i = 0; i <= static_cast<int64_t>(kMaxMotionCap); ++i) {
            ScopedMotionEvent down(AMOTION_EVENT_ACTION_DOWN, i);
            ASSERT_TRUE(session2->TouchEvent(down.event()));
        }
        EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Motion event buffer reached capacity"), 1U);

        for (int32_t i = 0; i <= static_cast<int32_t>(kMaxKeyCap); ++i) {
            GameActivityKeyEvent key = MakeKeyEvent(i);
            ASSERT_TRUE(session2->KeyDown(&key));
        }
        EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "Key event buffer reached capacity"), 1U);
    }
}

// (f) Motion tail-coalescing boundaries & mismatch matrix.

TEST_F(GameActivityCommandPipeHostTest, MotionTailCoalescingMatchesAndMismatchMatrix) {
    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());

    struct android_app* app = session->app();

    auto drain_current_buffer = [&]() {
        struct android_input_buffer* swapped = android_app_swap_input_buffers(app);
        if (swapped != nullptr) {
            android_app_clear_motion_events(swapped);
            android_app_clear_key_events(swapped);
        }
    };

    // 1. Below cap (< 1,024): identical ACTION_MOVE events append instead of coalescing.
    for (int64_t i = 0; i < static_cast<int64_t>(kMaxMotionCap); ++i) {
        ScopedMotionEvent move(AMOTION_EVENT_ACTION_MOVE, i, /*pointer_count=*/2,
                               /*history_size=*/(i == 1023 ? 2 : 0));
        ASSERT_TRUE(session->TouchEvent(move.event()));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        EXPECT_EQ(buf.motionEventsBufferSize, kMaxMotionCap);
        ASSERT_EQ(buf.motionEventsCount, kMaxMotionCap);
        VerifyHistoricalMotionEvent(buf.motionEvents[1023], 1023, 2, 2);
    }

    // 2. At cap (1,024): matching ACTION_MOVE replaces tail in place and deep-copies new history.
    ClearCapturedLogs();
    {
        ScopedMotionEvent replacement(AMOTION_EVENT_ACTION_MOVE, 2000, /*pointer_count=*/2,
                                      /*history_size=*/3);
        ASSERT_TRUE(session->TouchEvent(replacement.event()));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        ASSERT_EQ(buf.motionEventsCount, kMaxMotionCap);
        VerifyHistoricalMotionEvent(buf.motionEvents[1023], 2000, 2, 3);
    }
    EXPECT_EQ(CountCapturedLogs(ANDROID_LOG_WARN, "coalescing/evicting events"), 1U);

    // Upper action bits (masked by AMOTION_EVENT_ACTION_MASK) still coalesce as ACTION_MOVE.
    {
        ScopedMotionEvent masked_move(AMOTION_EVENT_ACTION_MOVE | 0x0100, 2001, /*pointer_count=*/2,
                                      /*history_size=*/2);
        ASSERT_TRUE(session->TouchEvent(masked_move.event()));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        ASSERT_EQ(buf.motionEventsCount, kMaxMotionCap);
        VerifyHistoricalMotionEvent(buf.motionEvents[1023], 2001, 2, 2);
    }
    drain_current_buffer();

    // 3. At cap (1,024): matching ACTION_HOVER_MOVE coalesces in place with history replacement.
    for (int64_t i = 0; i < static_cast<int64_t>(kMaxMotionCap); ++i) {
        ScopedMotionEvent hover(AMOTION_EVENT_ACTION_HOVER_MOVE, i, /*pointer_count=*/1,
                                /*history_size=*/(i == 1023 ? 2 : 0));
        ASSERT_TRUE(session->TouchEvent(hover.event()));
    }
    {
        ScopedMotionEvent hover_replacement(AMOTION_EVENT_ACTION_HOVER_MOVE, 3000,
                                            /*pointer_count=*/1, /*history_size=*/3);
        ASSERT_TRUE(session->TouchEvent(hover_replacement.event()));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[app->currentInputBuffer];
        ASSERT_EQ(buf.motionEventsCount, kMaxMotionCap);
        VerifyHistoricalMotionEvent(buf.motionEvents[1023], 3000, 1, 3);
    }
    drain_current_buffer();

    // 4. Mismatch matrix: none of these pairs may coalesce at cap; each must trigger bulk-half
    //    eviction to 513, preserving prev tail at [511] and new event at [512].
    auto verify_no_coalesce = [&](const char* label, const GameActivityMotionEvent& prev_tail,
                                  const GameActivityMotionEvent& next_event) {
        SCOPED_TRACE(label);
        drain_current_buffer();

        ScopedMotionEvent filler(AMOTION_EVENT_ACTION_DOWN, 0);
        for (uint64_t i = 0; i + 1 < kMaxMotionCap; ++i) {
            filler.mutable_event()->eventTime = static_cast<int64_t>(i);
            ASSERT_TRUE(session->TouchEvent(filler.event()));
        }
        ASSERT_TRUE(session->TouchEvent(&prev_tail));
        ASSERT_TRUE(session->TouchEvent(&next_event));

        {
            ScopedPthreadLock lock(&app->mutex);
            const auto& buf = app->inputBuffers[app->currentInputBuffer];
            ASSERT_EQ(buf.motionEventsCount, 513U) << "Mismatch unexpectedly coalesced: " << label;
            EXPECT_EQ(buf.motionEvents[511].eventTime, prev_tail.eventTime);
            EXPECT_EQ(buf.motionEvents[512].eventTime, next_event.eventTime);
        }

        drain_current_buffer();
    };

    // (a) ACTION_MOVE vs ACTION_HOVER_MOVE and vice versa.
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_MOVE, 1023, 1, 1);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_HOVER_MOVE, 9999, 1, 1);
        verify_no_coalesce("ACTION_MOVE vs ACTION_HOVER_MOVE", *a.event(), *b.event());
        verify_no_coalesce("ACTION_HOVER_MOVE vs ACTION_MOVE", *b.event(), *a.event());
    }
    // (b) Non-move actions.
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_DOWN, 1023, 1, 1);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_DOWN, 9999, 1, 1);
        verify_no_coalesce("ACTION_DOWN + ACTION_DOWN", *a.event(), *b.event());
    }
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_UP, 1023, 1, 1);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_UP, 9999, 1, 1);
        verify_no_coalesce("ACTION_UP + ACTION_UP", *a.event(), *b.event());
    }
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_POINTER_DOWN, 1023, 2, 1);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_POINTER_DOWN, 9999, 2, 1);
        verify_no_coalesce("ACTION_POINTER_DOWN + ACTION_POINTER_DOWN", *a.event(), *b.event());
    }
    // (c) Different deviceId.
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_MOVE, 1023, 1, 1, /*device_id=*/1);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_MOVE, 9999, 1, 1, /*device_id=*/2);
        verify_no_coalesce("different deviceId", *a.event(), *b.event());
    }
    // (d) Different source (both pass default_motion_filter).
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_MOVE, 1023, 1, 1, 1, kSourceTouchscreen);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_MOVE, 9999, 1, 1, 1, kSourceTouchscreenStylus);
        verify_no_coalesce("different source", *a.event(), *b.event());
    }
    // (e) Different buttonState.
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_MOVE, 1023, 1, 1, 1, kSourceTouchscreen, 0);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_MOVE, 9999, 1, 1, 1, kSourceTouchscreen, 1);
        verify_no_coalesce("different buttonState", *a.event(), *b.event());
    }
    // (f) Different pointerCount (1 vs 2).
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_MOVE, 1023, 1, 1);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_MOVE, 9999, 2, 1);
        verify_no_coalesce("different pointerCount", *a.event(), *b.event());
    }
    // (g) Multi-pointer: different 2nd pointer id.
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_MOVE, 1023, 2, 1);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_MOVE, 9999, 2, 1);
        b.mutable_event()->pointers[1].id = 42;
        verify_no_coalesce("different 2nd pointer id", *a.event(), *b.event());
    }
    // (h) Multi-pointer: different 2nd pointer toolType.
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_MOVE, 1023, 2, 1);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_MOVE, 9999, 2, 1);
        b.mutable_event()->pointers[1].toolType = 3;
        verify_no_coalesce("different 2nd pointer toolType", *a.event(), *b.event());
    }
    // (i) Out-of-range pointerCount > GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT (no OOB read).
    {
        ScopedMotionEvent a(AMOTION_EVENT_ACTION_MOVE, 1023,
                            GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT + 1, 0);
        ScopedMotionEvent b(AMOTION_EVENT_ACTION_MOVE, 9999,
                            GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT + 1, 0);
        verify_no_coalesce("out-of-range pointerCount", *a.event(), *b.event());
    }
}

// (h) Concurrent stalled command-pipe & input-burst sanitizer stress test.

TEST_F(GameActivityCommandPipeHostTest, StalledCommandPipeAndInputBurstConcurrencyStress) {
    SetTimeScale(kTestTimeScale);
    std::mt19937 rng(0xC0DE4004u);
    constexpr int kGenerations = 4;

    for (int generation = 0; generation < kGenerations; ++generation) {
        auto controller = std::make_shared<NativeLoopController>();
        const uint32_t native_seed = rng();
        auto native_rng = std::make_shared<std::mt19937>(native_seed);
        auto observed_bad_history = std::make_shared<std::atomic<int>>(0);

        controller->custom_on_cmd = [native_rng, observed_bad_history](struct android_app* app,
                                                                       int8_t cmd) {
            if (((*native_rng)() % 10) == 0) {
                std::this_thread::yield();
            }
            if (cmd == APP_CMD_TOUCH_EVENT || cmd == APP_CMD_KEY_EVENT ||
                cmd == APP_CMD_CONFIG_CHANGED) {
                struct android_input_buffer* buf = android_app_swap_input_buffers(app);
                if (buf != nullptr) {
                    for (uint64_t i = 0; i < buf->motionEventsCount; ++i) {
                        const auto& ev = buf->motionEvents[i];
                        if (ev.historySize > 0 &&
                            (ev.historicalAxisValues == nullptr ||
                             ev.historicalEventTimesMillis == nullptr ||
                             ev.historicalEventTimesNanos == nullptr)) {
                            observed_bad_history->fetch_add(1, std::memory_order_acq_rel);
                        }
                    }
                    android_app_clear_motion_events(buf);
                    android_app_clear_key_events(buf);
                }
            }
        };

        HostActivitySession* session = CreateRunningSession(controller);
        std::vector<ScopedWindow> windows;
        ANativeWindow* current_window = nullptr;
        int64_t motion_seq = 1;
        int32_t key_seq = 1;

        for (int round = 0; round < 3; ++round) {
            // Alternate between stalled bursts (forcing caps/coalescing/eviction) and live bursts.
            const bool stall_round = (round % 2 == 0);
            if (stall_round) {
                ASSERT_TRUE(session->StallNative());
            }

            if (round == 1 && (generation % 2 == 0)) {
                InjectReallocFault(FaultMode::kOneShot, 0);
            }

            // Motion burst > 1,024 mixing coalescable and non-coalescable historical events.
            const int motion_burst = stall_round ? 1100 : 120;
            for (int m = 0; m < motion_burst; ++m) {
                const uint32_t kind = rng() % 5;
                int32_t action = AMOTION_EVENT_ACTION_MOVE;
                int32_t device_id = 1;
                uint32_t pointers = 1;
                if (kind == 1) {
                    action = AMOTION_EVENT_ACTION_HOVER_MOVE;
                } else if (kind == 2) {
                    action = AMOTION_EVENT_ACTION_DOWN;
                } else if (kind == 3) {
                    device_id = 2;
                    pointers = 2;
                }
                const int history = ((m % 4) == 0) ? 2 : 0;
                ScopedMotionEvent ev(action, motion_seq++, pointers, history, device_id);
                ASSERT_TRUE(session->TouchEvent(ev.event()));
            }

            // Key burst > 256.
            const int key_burst = stall_round ? 300 : 40;
            for (int k = 0; k < key_burst; ++k) {
                GameActivityKeyEvent key = MakeKeyEvent(key_seq++);
                ASSERT_TRUE(session->KeyDown(&key));
            }

            // Coalesced notifications and surface lifecycle churn.
            for (int n = 0; n < 10; ++n) {
                session->ConfigurationChanged();
                session->TrimMemory(GAMEACTIVITY_TRIM_MEMORY_BACKGROUND);
                const ARect rect{n, n, 1000 + n, 800 + n};
                session->ContentRectChanged(&rect);
                session->SoftwareKeyboardVisibilityChanged((n % 2) == 0);
                session->WindowInsetsChanged();
                session->WindowResized(current_window, 1000 + n, 800 + n);
                session->WindowRedrawNeeded(current_window);
            }

            if ((rng() % 2) == 0) {
                windows.emplace_back();
                current_window = windows.back().get();
                session->WindowCreated(current_window);
            } else if (current_window != nullptr) {
                session->WindowDestroyed(current_window);
                current_window = nullptr;
            }

            ClearReallocFault();
            if (stall_round) {
                session->ResumeNative();
                EXPECT_TRUE(session->EditorAction(round));
                ASSERT_TRUE(controller->WaitForCmdCount(APP_CMD_EDITOR_ACTION,
                                                        static_cast<size_t>((round / 2) + 1)));
            }
        }

        EXPECT_EQ(observed_bad_history->load(std::memory_order_acquire), 0);
        session->Destroy();
        ASSERT_TRUE(WaitForAllNativeThreadsExited(5000));
        windows.clear();
    }

    EXPECT_EQ(GetLiveNativeWindowCount(), 0);
    EXPECT_EQ(GetNativeWindowViolationCount(), 0);
    EXPECT_EQ(GetLiveConfigurationCount(), 0);
    EXPECT_EQ(GetTotalActivityInternalRefCount(), 0);
    EXPECT_EQ(GetLiveLooperCount(), 0);
}

// (i) APP_CMD_TOUCH_EVENT wakeup opt-out and re-enable signalling.

TEST_F(GameActivityCommandPipeHostTest, TouchWakeupDefaultNullAndConcurrentRead) {
    EXPECT_EQ(ANDROID_APP_HAS_TOUCH_WAKEUP_CONTROL, 1);
    EXPECT_FALSE(android_app_is_touch_wakeup_enabled(nullptr));
    android_app_set_touch_wakeup_enabled(nullptr, false);
    android_app_set_touch_wakeup_enabled(nullptr, true);
    EXPECT_FALSE(android_app_is_touch_wakeup_enabled(nullptr));

    HostActivitySession* session = CreateRunningSession();
    struct android_app* app = session->app();
    EXPECT_TRUE(android_app_is_touch_wakeup_enabled(app));

    android_app_set_touch_wakeup_enabled(app, false);
    EXPECT_FALSE(android_app_is_touch_wakeup_enabled(app));
    android_app_set_touch_wakeup_enabled(app, true);
    EXPECT_TRUE(android_app_is_touch_wakeup_enabled(app));

    // Exercise lock-free acquire reads concurrently with locked release writes under TSan.
    auto reader_started = CreateGate(false);
    std::atomic<bool> done{false};
    std::thread reader([app, reader_started, &done]() {
        reader_started->Open();
        do {
            (void)android_app_is_touch_wakeup_enabled(app);
        } while (!done.load(std::memory_order_acquire));
    });
    reader_started->Wait();
    for (int i = 0; i < 64; ++i) {
        android_app_set_touch_wakeup_enabled(app, (i % 2) == 0);
    }
    done.store(true, std::memory_order_release);
    reader.join();
}

TEST_F(GameActivityCommandPipeHostTest, TouchWakeupOptOutSuppressesTouchCmdButKeepsQueueAndKeys) {
    HostActivitySession* session = CreateRunningSession();
    struct android_app* app = session->app();

    android_app_set_touch_wakeup_enabled(app, false);
    ASSERT_FALSE(android_app_is_touch_wakeup_enabled(app));

    ScopedMotionEvent down(AMOTION_EVENT_ACTION_DOWN, 1);
    ScopedMotionEvent up(AMOTION_EVENT_ACTION_UP, 2);
    ASSERT_TRUE(session->TouchEvent(down.event()));
    ASSERT_TRUE(session->TouchEvent(up.event()));
    ASSERT_TRUE(session->EditorAction(1));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 1));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_TOUCH_EVENT), 0U);

    GameActivityKeyEvent key = MakeKeyEvent(100);
    ASSERT_TRUE(session->KeyDown(&key));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_KEY_EVENT, 1));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_TOUCH_EVENT), 0U);

    struct android_input_buffer* buf = android_app_swap_input_buffers(app);
    ASSERT_NE(buf, nullptr);
    ASSERT_EQ(buf->motionEventsCount, 2U);
    EXPECT_EQ(buf->motionEvents[0].eventTime, 1);
    EXPECT_EQ(buf->motionEvents[1].eventTime, 2);
    ASSERT_EQ(buf->keyEventsCount, 1U);
    EXPECT_EQ(buf->keyEvents[0].eventTime, 100);
    android_app_clear_motion_events(buf);
    android_app_clear_key_events(buf);
}

TEST_F(GameActivityCommandPipeHostTest, TouchWakeupReenableSignalsQueuedMotionAndCoalesces) {
    HostActivitySession* session = CreateRunningSession();
    struct android_app* app = session->app();

    // Queue multiple motion events while disabled, then re-enable with no new touch.
    android_app_set_touch_wakeup_enabled(app, false);
    ScopedMotionEvent down(AMOTION_EVENT_ACTION_DOWN, 10);
    ScopedMotionEvent up(AMOTION_EVENT_ACTION_UP, 11);
    ASSERT_TRUE(session->TouchEvent(down.event()));
    ASSERT_TRUE(session->TouchEvent(up.event()));
    ASSERT_TRUE(session->EditorAction(1));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 1));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_TOUCH_EVENT), 0U);

    android_app_set_touch_wakeup_enabled(app, true);
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_TOUCH_EVENT, 1));
    ASSERT_TRUE(session->EditorAction(2));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 2));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_TOUCH_EVENT), 1U);

    struct android_input_buffer* buf = android_app_swap_input_buffers(app);
    ASSERT_NE(buf, nullptr);
    ASSERT_EQ(buf->motionEventsCount, 2U);
    EXPECT_EQ(buf->motionEvents[0].eventTime, 10);
    EXPECT_EQ(buf->motionEvents[1].eventTime, 11);
    android_app_clear_motion_events(buf);

    // Re-enabling while APP_CMD_TOUCH_EVENT is already pending must stay coalesced.
    ASSERT_TRUE(session->StallNative());
    ScopedMotionEvent pending_down(AMOTION_EVENT_ACTION_DOWN, 20);
    ASSERT_TRUE(session->TouchEvent(pending_down.event()));
    android_app_set_touch_wakeup_enabled(app, false);
    ScopedMotionEvent suppressed_up(AMOTION_EVENT_ACTION_UP, 21);
    ASSERT_TRUE(session->TouchEvent(suppressed_up.event()));
    android_app_set_touch_wakeup_enabled(app, true);
    ASSERT_TRUE(session->EditorAction(3));
    session->ResumeNative();
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 3));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_TOUCH_EVENT), 2U);

    buf = android_app_swap_input_buffers(app);
    ASSERT_NE(buf, nullptr);
    ASSERT_EQ(buf->motionEventsCount, 2U);
    EXPECT_EQ(buf->motionEvents[0].eventTime, 20);
    EXPECT_EQ(buf->motionEvents[1].eventTime, 21);
    android_app_clear_motion_events(buf);
}

TEST_F(GameActivityCommandPipeHostTest, TouchWakeupNoSpuriousCmdWhenEmptyOrAlreadyEnabled) {
    HostActivitySession* session = CreateRunningSession();
    struct android_app* app = session->app();

    // Re-enable with no queued events.
    android_app_set_touch_wakeup_enabled(app, false);
    android_app_set_touch_wakeup_enabled(app, true);
    ASSERT_TRUE(session->EditorAction(1));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 1));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_TOUCH_EVENT), 0U);

    // Re-enable with only a queued key event and no motion events.
    android_app_set_touch_wakeup_enabled(app, false);
    GameActivityKeyEvent key = MakeKeyEvent(1);
    ASSERT_TRUE(session->KeyDown(&key));
    android_app_set_touch_wakeup_enabled(app, true);
    ASSERT_TRUE(session->EditorAction(2));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 2));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_KEY_EVENT), 1U);
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_TOUCH_EVENT), 0U);
    struct android_input_buffer* buf = android_app_swap_input_buffers(app);
    ASSERT_NE(buf, nullptr);
    EXPECT_EQ(buf->motionEventsCount, 0U);
    ASSERT_EQ(buf->keyEventsCount, 1U);
    android_app_clear_key_events(buf);

    // Re-enable after swapping queued motion into the consumer slot (current slot is empty).
    android_app_set_touch_wakeup_enabled(app, false);
    ScopedMotionEvent swapped_motion(AMOTION_EVENT_ACTION_DOWN, 1);
    ASSERT_TRUE(session->TouchEvent(swapped_motion.event()));
    struct android_input_buffer* consumer_buf = android_app_swap_input_buffers(app);
    ASSERT_NE(consumer_buf, nullptr);
    ASSERT_EQ(consumer_buf->motionEventsCount, 1U);
    android_app_set_touch_wakeup_enabled(app, true);
    ASSERT_TRUE(session->EditorAction(3));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 3));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_TOUCH_EVENT), 0U);
    android_app_clear_motion_events(consumer_buf);

    // Calling set(true) while already enabled after APP_CMD_TOUCH_EVENT was read does not re-emit.
    ScopedMotionEvent unread_motion(AMOTION_EVENT_ACTION_DOWN, 2);
    ASSERT_TRUE(session->TouchEvent(unread_motion.event()));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_TOUCH_EVENT, 1));
    android_app_set_touch_wakeup_enabled(app, true);
    ASSERT_TRUE(session->EditorAction(4));
    ASSERT_TRUE(session->controller()->WaitForCmdCount(APP_CMD_EDITOR_ACTION, 4));
    EXPECT_EQ(session->controller()->CountCmd(APP_CMD_TOUCH_EVENT), 1U);

    buf = android_app_swap_input_buffers(app);
    ASSERT_NE(buf, nullptr);
    ASSERT_EQ(buf->motionEventsCount, 1U);
    EXPECT_EQ(buf->motionEvents[0].eventTime, 2);
    android_app_clear_motion_events(buf);
}

TEST_F(GameActivityCommandPipeHostTest,
       MotionArenaCompactionTracksGrowthAboveThresholdAndAfterOom) {
    constexpr size_t kCompactThreshold = 4U * 1024U * 1024U;
    constexpr size_t kBytesPerSample =
            2U * sizeof(int64_t) + GAME_ACTIVITY_POINTER_INFO_AXIS_COUNT * sizeof(float);
    constexpr int kLargeHistory = static_cast<int>((kCompactThreshold / kBytesPerSample) + 2048U);
    constexpr size_t kLargeEventBytes = static_cast<size_t>(kLargeHistory) * kBytesPerSample;
    static_assert(kLargeEventBytes > kCompactThreshold);

    HostActivitySession* session = CreateRunningSession();
    ASSERT_TRUE(session->StallNative());
    struct android_app* app = session->app();

    // Fill the motion buffer to cap: slot 0 holds >4 MB of live history; remaining 1,023 are
    // zero-history ACTION_MOVE events so totalAllocatedBytes starts above the 4 MB threshold.
    {
        ScopedMotionEvent heavy(AMOTION_EVENT_ACTION_MOVE, 0, /*pointer_count=*/1, kLargeHistory);
        ASSERT_TRUE(session->TouchEvent(heavy.event()));
    }
    ScopedMotionEvent empty_move(AMOTION_EVENT_ACTION_MOVE, 1);
    for (uint64_t i = 1; i < kMaxMotionCap; ++i) {
        empty_move.mutable_event()->eventTime = static_cast<int64_t>(i);
        ASSERT_TRUE(session->TouchEvent(empty_move.event()));
    }

    int buf_ix = 0;
    const float* initial_slot0_axes = nullptr;
    size_t total_bytes = 0;
    size_t compacted_bytes = 0;
    {
        ScopedPthreadLock lock(&app->mutex);
        buf_ix = app->currentInputBuffer;
        const auto& buf = app->inputBuffers[buf_ix];
        ASSERT_EQ(buf.motionEventsCount, kMaxMotionCap);
        initial_slot0_axes = buf.motionEvents[0].historicalAxisValues;
        ASSERT_NE(initial_slot0_axes, nullptr);
        game_activity_host_app_get_arena_stats(app, buf_ix, &total_bytes, &compacted_bytes);
    }
    EXPECT_EQ(total_bytes, kLargeEventBytes);
    EXPECT_EQ(compacted_bytes, 0U);

    // 1. Injected OOM during the first compaction leaves pointers intact and sets
    //    compactedBytes = totalAllocatedBytes so subsequent coalesces do not thrash.
    ResetAllFaults();
    InjectMallocFault(FaultMode::kOneShot, 0);
    empty_move.mutable_event()->eventTime = 2000;
    ASSERT_TRUE(session->TouchEvent(empty_move.event()));
    EXPECT_EQ(GetMallocFaultTriggers(), 1);
    {
        ScopedPthreadLock lock(&app->mutex);
        EXPECT_EQ(app->inputBuffers[buf_ix].motionEvents[0].historicalAxisValues,
                  initial_slot0_axes);
        game_activity_host_app_get_arena_stats(app, buf_ix, &total_bytes, &compacted_bytes);
    }
    EXPECT_EQ(total_bytes, kLargeEventBytes);
    EXPECT_EQ(compacted_bytes, kLargeEventBytes);

    ResetAllFaults();
    InjectMallocFault(FaultMode::kSticky);
    for (int i = 0; i < 5; ++i) {
        empty_move.mutable_event()->eventTime = 2001 + i;
        ASSERT_TRUE(session->TouchEvent(empty_move.event()));
    }
    EXPECT_EQ(GetMallocFaultTriggers(), 0);
    ResetAllFaults();

    // 2. Sub-threshold growth during coalescing must not trigger compaction.
    {
        ScopedMotionEvent small1(AMOTION_EVENT_ACTION_MOVE, 3000, /*pointer_count=*/1,
                                 /*history_size=*/200);
        ASSERT_TRUE(session->TouchEvent(small1.event()));
        ScopedMotionEvent small2(AMOTION_EVENT_ACTION_MOVE, 3001, /*pointer_count=*/1,
                                 /*history_size=*/300);
        ASSERT_TRUE(session->TouchEvent(small2.event()));
    }
    {
        ScopedPthreadLock lock(&app->mutex);
        EXPECT_EQ(app->inputBuffers[buf_ix].motionEvents[0].historicalAxisValues,
                  initial_slot0_axes);
        game_activity_host_app_get_arena_stats(app, buf_ix, &total_bytes, &compacted_bytes);
    }
    EXPECT_GT(total_bytes, kLargeEventBytes);
    EXPECT_LE(total_bytes - compacted_bytes, kCompactThreshold);
    EXPECT_EQ(compacted_bytes, kLargeEventBytes);

    // 3. Growing past another 4 MB triggers compaction, reclaims dead slabs, and records
    //    compactedBytes = totalAllocatedBytes so further zero-history coalesces do not recopy.
    {
        ScopedMotionEvent heavy_tail(AMOTION_EVENT_ACTION_MOVE, 4000, /*pointer_count=*/1,
                                     kLargeHistory);
        ASSERT_TRUE(session->TouchEvent(heavy_tail.event()));
    }
    const float* compacted_slot0_axes = nullptr;
    {
        ScopedPthreadLock lock(&app->mutex);
        const auto& buf = app->inputBuffers[buf_ix];
        compacted_slot0_axes = buf.motionEvents[0].historicalAxisValues;
        ASSERT_NE(compacted_slot0_axes, nullptr);
        EXPECT_NE(compacted_slot0_axes, initial_slot0_axes);
        EXPECT_EQ(buf.motionEvents[0].historySize, kLargeHistory);
        EXPECT_FLOAT_EQ(buf.motionEvents[0].historicalAxisValues[AMOTION_EVENT_AXIS_X],
                        ScopedMotionEvent::ExpectedHistoricalX(0, 0, 0));
        game_activity_host_app_get_arena_stats(app, buf_ix, &total_bytes, &compacted_bytes);
    }
    EXPECT_FALSE(GameActivityMotionEvent_isArenaPointer(initial_slot0_axes));
    EXPECT_TRUE(GameActivityMotionEvent_isArenaPointer(compacted_slot0_axes));
    EXPECT_EQ(total_bytes, 2U * kLargeEventBytes);
    EXPECT_EQ(compacted_bytes, 2U * kLargeEventBytes);

    ResetAllFaults();
    InjectMallocFault(FaultMode::kSticky);
    for (int i = 0; i < 5; ++i) {
        empty_move.mutable_event()->eventTime = 4001 + i;
        ASSERT_TRUE(session->TouchEvent(empty_move.event()));
    }
    EXPECT_EQ(GetMallocFaultTriggers(), 0);
    ResetAllFaults();
    {
        ScopedPthreadLock lock(&app->mutex);
        EXPECT_EQ(app->inputBuffers[buf_ix].motionEvents[0].historicalAxisValues,
                  compacted_slot0_axes);
    }

    // Swapping and clearing destroys the oversized (>256 KB) arena and unregisters its chunk.
    struct android_input_buffer* swapped = android_app_swap_input_buffers(app);
    ASSERT_NE(swapped, nullptr);
    android_app_clear_motion_events(swapped);
    game_activity_host_app_get_arena_stats(app, buf_ix, &total_bytes, &compacted_bytes);
    EXPECT_EQ(total_bytes, 0U);
    EXPECT_EQ(compacted_bytes, 0U);
    EXPECT_FALSE(GameActivityMotionEvent_isArenaPointer(compacted_slot0_axes));
}

TEST_F(GameActivityCommandPipeHostTest, MotionArenaResetRetainsAtOrBelowCapAndDestroysAboveCap) {
    constexpr size_t kMaxRetainedBytes = 256U * 1024U;
    constexpr size_t kDefaultChunkBytes = 16384U;

    // 1. Exactly at the 256 KB cap: reset retains the chunk and reuses it without malloc.
    {
        ScopedTestArena arena;
        ASSERT_NE(arena.get(), nullptr);
        void* first = game_activity_host_arena_alloc(arena.get(), kMaxRetainedBytes);
        ASSERT_NE(first, nullptr);
        EXPECT_TRUE(GameActivityMotionEvent_isArenaPointer(first));

        game_activity_host_arena_reset(arena.get());
        size_t total = 0;
        size_t compacted = 999;
        game_activity_host_arena_get_stats(arena.get(), &total, &compacted);
        EXPECT_EQ(total, kMaxRetainedBytes);
        EXPECT_EQ(compacted, 0U);
        EXPECT_TRUE(GameActivityMotionEvent_isArenaPointer(first));

        ResetAllFaults();
        InjectMallocFault(FaultMode::kSticky);
        void* reused = game_activity_host_arena_alloc(arena.get(), kMaxRetainedBytes);
        EXPECT_EQ(GetMallocFaultTriggers(), 0);
        EXPECT_EQ(reused, first);
        ResetAllFaults();
    }

    // 2. Just above the 256 KB cap (single oversized chunk): reset destroys and unregisters it.
    {
        ScopedTestArena arena;
        ASSERT_NE(arena.get(), nullptr);
        void* oversized = game_activity_host_arena_alloc(arena.get(), kMaxRetainedBytes + 8U);
        ASSERT_NE(oversized, nullptr);
        EXPECT_TRUE(GameActivityMotionEvent_isArenaPointer(oversized));

        game_activity_host_arena_reset(arena.get());
        size_t total = 999;
        size_t compacted = 999;
        game_activity_host_arena_get_stats(arena.get(), &total, &compacted);
        EXPECT_EQ(total, 0U);
        EXPECT_EQ(compacted, 0U);
        EXPECT_FALSE(GameActivityMotionEvent_isArenaPointer(oversized));
    }

    // 3. Multiple default chunks totaling above 256 KB: reset destroys and unregisters all chunks.
    {
        ScopedTestArena arena;
        ASSERT_NE(arena.get(), nullptr);
        void* first_chunk = nullptr;
        void* last_chunk = nullptr;
        for (size_t i = 0; i < (kMaxRetainedBytes / kDefaultChunkBytes) + 1U; ++i) {
            void* p = game_activity_host_arena_alloc(arena.get(), kDefaultChunkBytes);
            ASSERT_NE(p, nullptr);
            if (i == 0) {
                first_chunk = p;
            }
            last_chunk = p;
        }
        EXPECT_TRUE(GameActivityMotionEvent_isArenaPointer(first_chunk));
        EXPECT_TRUE(GameActivityMotionEvent_isArenaPointer(last_chunk));

        game_activity_host_arena_reset(arena.get());
        size_t total = 999;
        game_activity_host_arena_get_stats(arena.get(), &total, nullptr);
        EXPECT_EQ(total, 0U);
        EXPECT_FALSE(GameActivityMotionEvent_isArenaPointer(first_chunk));
        EXPECT_FALSE(GameActivityMotionEvent_isArenaPointer(last_chunk));
    }

    // 4. End-to-end clear retains a small arena (<= 256 KB) and clears non-zero compactedBytes on
    //    android_app_clear_motion_events.
    {
        HostActivitySession* session = CreateRunningSession();
        ASSERT_TRUE(session->StallNative());
        struct android_app* app = session->app();

        ScopedMotionEvent empty_move(AMOTION_EVENT_ACTION_MOVE, 0);
        for (uint64_t i = 0; i < kMaxMotionCap - 1U; ++i) {
            empty_move.mutable_event()->eventTime = static_cast<int64_t>(i);
            ASSERT_TRUE(session->TouchEvent(empty_move.event()));
        }
        {
            ScopedMotionEvent small(AMOTION_EVENT_ACTION_MOVE,
                                    static_cast<int64_t>(kMaxMotionCap - 1U),
                                    /*pointer_count=*/1, /*history_size=*/2);
            ASSERT_TRUE(session->TouchEvent(small.event()));
        }
        ScopedMotionEvent up(AMOTION_EVENT_ACTION_UP, static_cast<int64_t>(kMaxMotionCap));
        ASSERT_TRUE(session->TouchEvent(up.event()));

        int buf_ix = 0;
        const float* axes = nullptr;
        size_t total_before = 0;
        size_t compacted_before = 0;
        {
            ScopedPthreadLock lock(&app->mutex);
            buf_ix = app->currentInputBuffer;
            const auto& buf = app->inputBuffers[buf_ix];
            ASSERT_EQ(buf.motionEventsCount, kMaxMotionCap / 2U + 1U);
            axes = buf.motionEvents[kMaxMotionCap / 2U - 1U].historicalAxisValues;
            game_activity_host_app_get_arena_stats(app, buf_ix, &total_before, &compacted_before);
        }
        ASSERT_NE(axes, nullptr);
        EXPECT_EQ(total_before, kDefaultChunkBytes);
        EXPECT_EQ(compacted_before, kDefaultChunkBytes);

        struct android_input_buffer* swapped = android_app_swap_input_buffers(app);
        ASSERT_NE(swapped, nullptr);
        android_app_clear_motion_events(swapped);

        size_t total = 0;
        size_t compacted = 999;
        game_activity_host_app_get_arena_stats(app, buf_ix, &total, &compacted);
        EXPECT_EQ(total, kDefaultChunkBytes);
        EXPECT_EQ(compacted, 0U);
        EXPECT_TRUE(GameActivityMotionEvent_isArenaPointer(axes));
    }
}

} // namespace
