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

#include "ClassicPacingImpl.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <utility>

using namespace swappy;
using namespace std::chrono_literals;

using std::chrono::nanoseconds;
using TimePoint = std::chrono::steady_clock::time_point;

namespace {

constexpr nanoseconds k60Hz = 16666667ns;
constexpr nanoseconds k40Hz = 25000000ns;
constexpr nanoseconds k30Hz = 33333334ns;
constexpr nanoseconds k120Hz = 8333333ns;
constexpr VotableRefreshPeriods kSetFrameRateVotable{.usesSetFrameRate = true};

// Enough 60 Hz frames to span strictly more than FrameDurations' 2 s sample
// window (> 120 intervals), so the window is full.
constexpr int kFramesToFillWindow = 130;

TimePoint feed(PacingImplementation& pacing, TimePoint start, int count, nanoseconds spacing,
               nanoseconds cpu, nanoseconds gpu = 0ns, bool miss = false) {
    TimePoint now = start;
    for (int i = 0; i < count; ++i) {
        pacing.onFrameCompleted(FrameSample{
                .timestamp = now,
                .cpuTime = cpu,
                .gpuTime = gpu,
                .pipelineMode = PipelineMode::Off,
                .frameMissed = miss,
        });
        now += spacing;
    }
    return now;
}

RefreshPeriodMap makePhysical60And120HzPeriods() {
    RefreshPeriodMap periods;
    insertRefreshPeriod(periods, k120Hz, 1);
    insertRefreshPeriod(periods, k60Hz, 2);
    return periods;
}

} // namespace

TEST(ClassicPacingImplTest, InsufficientSamplesReturnsEmptyDecision) {
    ClassicPacingImplementation pacing;

    const PacingResult result = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .state = PacingState{.swapInterval = 2, .pipelineMode = PipelineMode::Off},
            .votableRefreshPeriods = kSetFrameRateVotable,
    });

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::Off);
    EXPECT_FALSE(result.vote.emitted());
}

TEST(ClassicPacingImplTest, OverBudgetAdvancesIntervalAndClearsDurations) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms, 0ns, /*miss=*/true);

    const PacingResult result = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });

    EXPECT_TRUE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);

    // The miss window was reset, so an immediate follow-up decision is empty.
    pacing.onWindowChanged();
    const PacingResult followUp = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .state = result.state,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_FALSE(followUp.configChanged);
    EXPECT_EQ(followUp.state.swapInterval, 2);
    EXPECT_FALSE(followUp.vote.emitted());
}

TEST(ClassicPacingImplTest, SteadyStatePreservesDurations) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 8ms);

    const PacingInputs inputs{
            .refreshPeriod = k60Hz,
            .state = PacingState{.pipelineMode = PipelineMode::Off},
            .votableRefreshPeriods = kSetFrameRateVotable,
    };
    const PacingResult result = pacing.updateSwapInterval(inputs);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 1);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::Off);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 9'000'000.f, 0.05f);

    // Samples remain populated: rearming the window vote still produces a decision.
    pacing.onWindowChanged();
    const PacingResult followUp = pacing.updateSwapInterval(inputs);
    ASSERT_TRUE(followUp.vote.frameRateHz.has_value());
    EXPECT_NEAR(*followUp.vote.frameRateHz, 1e9f / 9'000'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, MissedFramesWithinBudgetRestoresPipeliningAndRestartsMissWindow) {
    ClassicPacingImplementation pacing;
    // 22ms + 1ms FRAME_MARGIN <= 2 * 16.67ms upper bound: swapSlower restores
    // PipelineMode::On without changing autoSwapInterval or setting configChanged.
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms, 0ns, /*miss=*/true);

    const PacingResult result = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .state = PacingState{.swapInterval = 2, .pipelineMode = PipelineMode::Off},
            .votableRefreshPeriods = kSetFrameRateVotable,
    });

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);

    // Misses counted against the unpipelined deadline do not apply to the
    // pipelined one: the cooldown restarts and the misses go, while the cost stays.
    pacing.onWindowChanged();
    const PacingResult followUp = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .state = result.state,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_FALSE(followUp.vote.emitted());

    // Frame cost (22ms + 1ms FRAME_MARGIN = 23ms) was retained across the reset.
    const PacingResult timingUpdate = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k120Hz,
                    .state = result.state,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{});
    EXPECT_EQ(timingUpdate.state.swapInterval, 3);
    ASSERT_TRUE(timingUpdate.vote.frameRateHz.has_value());
    EXPECT_NEAR(*timingUpdate.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, RestoringPipeliningDoesNotStepSlowerOnFollowingFrames) {
    ClassicPacingImplementation pacing;
    // 6ms CPU then 12ms GPU misses 60Hz back to back, while pipelined
    // max(6ms, 12ms) + 1ms FRAME_MARGIN = 13ms fits it.
    TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 6ms, 12ms, /*miss=*/true);

    const PacingResult restored = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .state = PacingState{.swapInterval = 1, .pipelineMode = PipelineMode::Off},
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    ASSERT_FALSE(restored.configChanged);
    ASSERT_EQ(restored.state.swapInterval, 1);
    ASSERT_EQ(restored.state.pipelineMode, PipelineMode::On);

    // Pipelined frames are on time. The earlier misses must not step the
    // interval slower on the next frame, nor once decisions resume after the
    // cooldown.
    for (int frame = 0; frame < kFramesToFillWindow; ++frame) {
        pacing.onFrameCompleted(FrameSample{
                .timestamp = now,
                .cpuTime = 6ms,
                .gpuTime = 12ms,
                .pipelineMode = PipelineMode::On,
                .frameMissed = false,
        });
        now += k60Hz;
        const PacingResult result = pacing.updateSwapInterval(PacingInputs{
                .refreshPeriod = k60Hz,
                .swapDuration = k60Hz,
                .state = PacingState{.swapInterval = 1, .pipelineMode = PipelineMode::On},
                .votableRefreshPeriods = kSetFrameRateVotable,
        });
        ASSERT_EQ(result.state.swapInterval, 1) << "frame " << frame;
        ASSERT_FALSE(result.configChanged) << "frame " << frame;
        ASSERT_EQ(result.state.pipelineMode, PipelineMode::On) << "frame " << frame;
    }

    // Confirm the miss window refilled and decisions resumed cleanly.
    pacing.onWindowChanged();
    const PacingResult afterCooldown = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .state = PacingState{.swapInterval = 1, .pipelineMode = PipelineMode::On},
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_TRUE(afterCooldown.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeUsesMeasuredPipelineFrameTimeAndInitialVote) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms);

    const PacingResult result = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k120Hz,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{});

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 3);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);

    // Samples remain populated after a passive timing change.
    pacing.onWindowChanged();
    const PacingResult followUp = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k120Hz,
            .swapDuration = k120Hz,
            .state = result.state,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    ASSERT_TRUE(followUp.vote.frameRateHz.has_value());
    EXPECT_NEAR(*followUp.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, DisplayTimingChangeFallsBackWhenNoSamples) {
    ClassicPacingImplementation pacing;

    const PacingResult result = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = 33333334ns,
                    .state = PacingState{.pipelineMode = PipelineMode::Off},
            },
            TimingChange{});

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::On);
    EXPECT_FALSE(result.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeClampsLongStallToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 75ms, 75ms, 0ns, /*miss=*/true);

    const PacingResult timingResult = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k120Hz,
                    .autoSwapIntervalThreshold = 50ms,
                    .state = PacingState{.swapInterval = 6},
            },
            TimingChange{});

    // 76ms pipelined implies interval 5 on 60Hz (83.3ms), clamped to 3 (50.0ms).
    EXPECT_EQ(timingResult.state.swapInterval, 3);
    EXPECT_EQ(timingResult.state.pipelineMode, PipelineMode::On);

    // Samples were retained (not cleared by passive display timing change).
    const PacingResult followUp = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k120Hz,
            .autoSwapIntervalThreshold = 50ms,
            .state = timingResult.state,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_TRUE(followUp.vote.emitted());
}

TEST(ClassicPacingImplTest, ThresholdOnlyChangeReportsReclampAsConfigChange) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 75ms, 75ms, 0ns, /*miss=*/true);

    // Tightening the ceiling to 60fps re-clamps interval 4 to 2 on 120Hz.
    const PacingInputs tightenedInputs{
            .refreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .autoSwapIntervalThreshold = k60Hz,
            .state = PacingState{.swapInterval = 4},
    };
    const TimingChange tightened{
            .oldRefreshPeriod = k120Hz,
            .autoSwapIntervalThresholdChanged = true,
    };
    const PacingResult reclamped = pacing.onDisplayTimingsChanged(tightenedInputs, tightened);
    EXPECT_EQ(reclamped.state.swapInterval, 2);
    EXPECT_TRUE(reclamped.configChanged);

    // Already within the new ceiling: nothing to report.
    PacingInputs unchangedInputs = tightenedInputs;
    unchangedInputs.state.swapInterval = 2;
    const PacingResult unchanged = pacing.onDisplayTimingsChanged(unchangedInputs, tightened);
    EXPECT_EQ(unchanged.state.swapInterval, 2);
    EXPECT_FALSE(unchanged.configChanged);

    // A same-frame app floor change owns the update, so it is not reported.
    TimingChange withFloorChange = tightened;
    withFloorChange.swapDurationChanged = true;
    const PacingResult floorChanged =
            pacing.onDisplayTimingsChanged(tightenedInputs, withFloorChange);
    EXPECT_EQ(floorChanged.state.swapInterval, 2);
    EXPECT_FALSE(floorChanged.configChanged);
}

TEST(ClassicPacingImplTest, UpdateSwapIntervalClampsRefreshRateVoteToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 75ms, 75ms, 0ns, /*miss=*/true);

    const PacingResult downshiftResult = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k120Hz,
            .swapDuration = k120Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });

    EXPECT_TRUE(downshiftResult.configChanged);
    EXPECT_EQ(downshiftResult.state.swapInterval, 6);
    ASSERT_TRUE(downshiftResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*downshiftResult.vote.frameRateHz, 40.0f, 0.05f);
}

TEST(ClassicPacingImplTest, UnpacedAutoSwapThresholdVotesRequestedFloorInsteadOfStallDuration) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 40ms, 40ms, 0ns, /*miss=*/true);

    const PacingResult unpacedResult = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .autoSwapIntervalThreshold = 0ns,
            .state = PacingState{.swapInterval = 2},
            .votableRefreshPeriods = kSetFrameRateVotable,
    });

    EXPECT_FALSE(unpacedResult.configChanged);
    EXPECT_EQ(unpacedResult.state.swapInterval, 2);
    ASSERT_TRUE(unpacedResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*unpacedResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, SlowRefreshPeriodWithoutAppFloorVotesUpToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 50ms, 45ms, 0ns, /*miss=*/true);

    const PacingResult recoveryResult = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = 50ms,
            .autoSwapIntervalThreshold = 33'333'333ns,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });

    EXPECT_FALSE(recoveryResult.configChanged);
    EXPECT_EQ(recoveryResult.state.swapInterval, 1);
    ASSERT_TRUE(recoveryResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*recoveryResult.vote.frameRateHz, 30.0f, 0.05f);
}

TEST(ClassicPacingImplTest, UnpacedAutoSwapThresholdWithoutAppFloorEmitsNoVote) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 40ms, 40ms, 0ns, /*miss=*/true);

    const PacingResult unpacedResult = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k120Hz,
            .autoSwapIntervalThreshold = 0ns,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });

    EXPECT_FALSE(unpacedResult.configChanged);
    EXPECT_EQ(unpacedResult.state.swapInterval, 1);
    EXPECT_FALSE(unpacedResult.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeWithoutAppFloorVotesUpToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;

    // Initial timing setup (!hasVoted()): votes immediately to 30 Hz limit.
    const PacingResult startupResult = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = 50ms,
                    .autoSwapIntervalThreshold = 33'333'333ns,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = 50ms});
    EXPECT_EQ(startupResult.state.swapInterval, 1);
    ASSERT_TRUE(startupResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*startupResult.vote.frameRateHz, 30.0f, 0.05f);

    // Seed a 60 Hz vote so hasVoted() is true, then drop passively to 20 Hz
    // (50 ms): autoSwapInterval (1) > ceiling (0) triggers immediate 30 Hz
    // recovery without waiting for a full sample window.
    ASSERT_TRUE(pacing.voteRefreshPeriod(k60Hz, 0ns, kSetFrameRateVotable).emitted());
    const PacingResult passiveDropResult = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = 50ms,
                    .autoSwapIntervalThreshold = 33'333'333ns,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(passiveDropResult.state.swapInterval, 1);
    ASSERT_TRUE(passiveDropResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*passiveDropResult.vote.frameRateHz, 30.0f, 0.05f);

    // Explicit unpaced opt-out (threshold == 0ns) with unset floor emits no vote.
    const PacingResult unpacedDropResult = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = 50ms,
                    .autoSwapIntervalThreshold = 0ns,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_FALSE(unpacedDropResult.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeSelectsLegacyDisplayModeAndWindowChangeRearmsVote) {
    ClassicPacingImplementation pacing;
    const RefreshPeriodMap periods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods legacyVotable{.periods = &periods, .usesSetFrameRate = false};

    const PacingResult modeResult = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
                    .votableRefreshPeriods = legacyVotable,
            },
            TimingChange{.swapDurationChanged = true});
    EXPECT_EQ(modeResult.state.swapInterval, 2);
    ASSERT_TRUE(modeResult.vote.displayModeId.has_value());
    EXPECT_EQ(*modeResult.vote.displayModeId, 2);

    const RefreshRateVote firstArrVote =
            pacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable);
    ASSERT_TRUE(firstArrVote.frameRateHz.has_value());
    EXPECT_EQ(firstArrVote.traceValue, 60);
    EXPECT_FALSE(pacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    pacing.onWindowChanged();
    EXPECT_TRUE(pacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());
}

TEST(ClassicPacingImplTest, PolymorphicInvocationThroughPacingImplementation) {
    std::unique_ptr<PacingImplementation> impl = std::make_unique<ClassicPacingImplementation>();

    // Verify polymorphic onFrameCompleted() and updateSwapInterval()
    feed(*impl, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms, 0ns, /*miss=*/true);

    const PacingResult result = impl->updateSwapInterval(PacingInputs{.refreshPeriod = k60Hz});
    EXPECT_TRUE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);

    // Verify polymorphic onWindowChanged(), onAutoSwapIntervalChanged(),
    // voteRefreshPeriod(), onFramePacingReset(), and onDisplayTimingsChanged()
    impl->onWindowChanged();
    // Refill the window that the step above cleared, so the check observes the hook.
    feed(*impl, TimePoint{} + 3s, kFramesToFillWindow, k60Hz, 22ms);
    impl->onAutoSwapIntervalChanged();
    EXPECT_FALSE(impl->updateSwapInterval(PacingInputs{
                                                  .refreshPeriod = k60Hz,
                                                  .state = PacingState{.swapInterval = 2},
                                                  .votableRefreshPeriods = kSetFrameRateVotable,
                                          })
                         .vote.emitted());
    EXPECT_TRUE(impl->voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    const PacingResult resetResult = impl->onFramePacingReset(PacingInputs{
            .refreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_TRUE(resetResult.configChanged);
    EXPECT_EQ(resetResult.state.swapInterval, 2);

    const PacingResult timingResult = impl->onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = 33333334ns,
            },
            TimingChange{});
    EXPECT_EQ(timingResult.state.swapInterval, 2);
    EXPECT_EQ(timingResult.state.pipelineMode, PipelineMode::On);
}

TEST(ClassicPacingImplTest, DisplayTimingChangeTreatsSubMicrosecond120HzMultipleAsValidFloor) {
    ClassicPacingImplementation pacing;
    // Seed a prior vote (40 Hz) so hasVoted() is true and only !swapIntervalValid
    // would emit a recovery vote to swapDuration (60 Hz).
    ASSERT_TRUE(pacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());

    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 15ms);

    // 2 * 8,333,333ns = 16,666,666ns, 1ns shy of k60Hz (16,666,667ns) due to
    // integer nanosecond truncation; DURATION_ROUNDING_MARGIN absorbs the 1ns gap.
    const PacingInputs to120HzInputs{
            .refreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    };
    const TimingChange changeTo120Hz{.oldRefreshPeriod = k60Hz};
    const PacingResult validResult = pacing.onDisplayTimingsChanged(to120HzInputs, changeTo120Hz);
    EXPECT_EQ(validResult.state.swapInterval, 2);
    EXPECT_FALSE(validResult.vote.emitted());

    // A genuine undercut (6ms -> interval 1 = 8.33ms < 16.67ms) still clamps to
    // floorInterval (2) and votes back to the 60 Hz floor.
    ClassicPacingImplementation fastPacing;
    ASSERT_TRUE(fastPacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());
    feed(fastPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 6ms);

    const PacingResult undercutResult =
            fastPacing.onDisplayTimingsChanged(to120HzInputs, changeTo120Hz);
    EXPECT_EQ(undercutResult.state.swapInterval, 2);
    ASSERT_TRUE(undercutResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*undercutResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, FramePacingResetClearsSamplesRestoresPipelineAndVotesFastestWhenUnset) {
    ClassicPacingImplementation pacing;
    const RefreshPeriodMap periods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods votable{.periods = &periods, .usesSetFrameRate = true};

    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 8ms);

    const PacingInputs inputs{
            .refreshPeriod = k60Hz,
            .votableRefreshPeriods = votable,
    };
    const PacingResult resetResult = pacing.onFramePacingReset(inputs);

    EXPECT_TRUE(resetResult.configChanged);
    EXPECT_EQ(resetResult.state.swapInterval, 1);
    EXPECT_EQ(resetResult.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 120.0f, 0.05f);

    // Samples were cleared, so an immediate ladder call produces no decision.
    pacing.onWindowChanged();
    EXPECT_FALSE(pacing.updateSwapInterval(inputs).vote.emitted());
}

TEST(ClassicPacingImplTest, FramePacingResetVotesMinSwapDurationFloorWhenCapped) {
    ClassicPacingImplementation pacing;

    const PacingResult resetResult = pacing.onFramePacingReset(PacingInputs{
            .refreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });

    EXPECT_TRUE(resetResult.configChanged);
    EXPECT_EQ(resetResult.state.swapInterval, 2);
    EXPECT_EQ(resetResult.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, FramePacingResetWithoutFloorVotesFastestWithinTwoPercentOfLastVote) {
    ClassicPacingImplementation pacing;
    const RefreshPeriodMap periods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods votable{.periods = &periods, .usesSetFrameRate = true};
    // A measured 118 Hz vote under a 120 Hz floor, before frame pacing is disabled.
    ASSERT_TRUE(pacing.voteRefreshPeriod(8'474'576ns, k120Hz, votable).frameRateHz.has_value());

    const PacingResult resetResult = pacing.onFramePacingReset(PacingInputs{
            .refreshPeriod = k120Hz,
            .votableRefreshPeriods = votable,
    });

    // The 120 Hz reset target is exact, so the 2% measured-frame-time margin of the
    // 118 Hz vote must not absorb it.
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 120.0f, 0.05f);
}

TEST(ClassicPacingImplTest,
     FramePacingResetWithoutFloorOrSupportedPeriodsVotesActiveRefreshPeriod) {
    ClassicPacingImplementation pacing;

    // No app floor and no reported refresh periods: vote the active 60 Hz period.
    const PacingResult resetResult = pacing.onFramePacingReset(PacingInputs{
            .refreshPeriod = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });

    EXPECT_TRUE(resetResult.configChanged);
    EXPECT_EQ(resetResult.state.swapInterval, 1);
    EXPECT_EQ(resetResult.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeRetainsSamplesAndClearsMissesFittingLoosenedBudget) {
    ClassicPacingImplementation pacing;
    TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 20, k60Hz, 20ms);
    feed(pacing, now, 20, k60Hz, 20ms, 0ns, /*miss=*/true);

    const PacingResult passiveResult = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k40Hz,
                    .swapDuration = k60Hz,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(passiveResult.state.swapInterval, 1);

    // Samples remain populated (emitting a vote for the 21 ms hint) and the
    // resolved 20 ms misses were cleared, so the ladder holds interval 1.
    const PacingResult nextDecision = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k40Hz,
            .swapDuration = k60Hz,
            .pipelineModeAutoMode = false,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_FALSE(nextDecision.configChanged);
    EXPECT_EQ(nextDecision.state.swapInterval, 1);
    ASSERT_TRUE(nextDecision.vote.frameRateHz.has_value());
    EXPECT_NEAR(*nextDecision.vote.frameRateHz, 1e9f / 21'000'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, ExplicitSwapDurationChangeClearsSamples) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k40Hz, 20ms);

    (void)pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k40Hz,
                    .swapDuration = k30Hz,
                    .state = PacingState{.swapInterval = 2},
            },
            TimingChange{
                    .oldRefreshPeriod = k40Hz,
                    .swapDurationChanged = true,
            });

    // Samples were cleared, so updateSwapInterval() makes no decision yet.
    const PacingResult followUp = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k40Hz,
            .swapDuration = k30Hz,
            .state = PacingState{.swapInterval = 2},
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_FALSE(followUp.configChanged);
    EXPECT_FALSE(followUp.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangePreservesActiveDownshiftWhenSamplesCleared) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);

    const PacingResult downshift = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 3);

    // Immediately after updateSwapInterval() steps 1 -> 3 (39ms pipelined frame
    // cost) and restarts the miss window, SurfaceFlinger switches 60Hz -> 120Hz:
    // adopt interval 5 (41.67ms on 120Hz) without voting back to 60Hz.
    const PacingResult preservedResult = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
                    .state = downshift.state,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(preservedResult.state.swapInterval, 5);
    EXPECT_FALSE(preservedResult.vote.emitted());

    // Rebinding an ANativeWindow rearms the per-window vote without dropping the
    // frame cost (matching live FrameDurations across window swaps) and re-votes
    // the active downshifted target rather than snapping back to 60 Hz.
    pacing.onWindowChanged();
    const PacingResult windowResult = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
                    .state = PacingState{.swapInterval = 3},
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(windowResult.state.swapInterval, 3);
    ASSERT_TRUE(windowResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*windowResult.vote.frameRateHz, 2e9f / 39'000'000.f, 0.05f);

    // Startup from a slow 30Hz mode with no prior config change adopts the 60Hz
    // floor (interval 1) instead of carrying 33.3ms onto the 60Hz panel.
    ClassicPacingImplementation freshPacing;
    const PacingResult bootResult = freshPacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k30Hz});
    EXPECT_EQ(bootResult.state.swapInterval, 1);
}

TEST(ClassicPacingImplTest, FramePacingResetAndSwapDurationChangeForgetFrameCost) {
    const TimingChange switchTo120Hz{.oldRefreshPeriod = k60Hz};

    // A 1 -> 3 downshift keeps a 39ms pipelined frame cost, which a later
    // 60 -> 120Hz switch would turn into interval 5 (41.67ms).
    ClassicPacingImplementation resetPacing;
    feed(resetPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult resetDownshift = resetPacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    ASSERT_TRUE(resetDownshift.configChanged);

    // A frame-pacing reset forgets it, so the switch adopts the 60Hz floor
    // (interval 2) instead.
    const PacingResult resetResult = resetPacing.onFramePacingReset(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    const PacingResult afterReset = resetPacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
                    .state = resetResult.state,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            switchTo120Hz);
    EXPECT_EQ(afterReset.state.swapInterval, 2);

    // So does an app swap-duration change, which clears the frame cost without
    // returning early.
    ClassicPacingImplementation floorPacing;
    feed(floorPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult floorDownshift = floorPacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    ASSERT_TRUE(floorDownshift.configChanged);

    TimingChange floorChange = switchTo120Hz;
    floorChange.swapDurationChanged = true;
    const PacingResult afterFloorChange = floorPacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
                    .state = floorDownshift.state,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            floorChange);
    EXPECT_EQ(afterFloorChange.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, AutoSwapDisabledTimingChangeForgetsFrameCost) {
    // A 1 -> 3 downshift keeps a 39ms pipelined frame cost. A timing update
    // while auto swap interval is disabled forgets it, so once auto mode is back
    // a 60 -> 120Hz switch during the refill adopts the 60Hz floor (interval 2),
    // not interval 5 (41.67ms).
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    ASSERT_TRUE(downshift.configChanged);

    const PacingResult manual = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
                    .autoSwapIntervalEnabled = false,
                    .state = downshift.state,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    ASSERT_EQ(manual.state.swapInterval, 1);

    const PacingResult afterReenable = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
                    .state = manual.state,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(afterReenable.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, AutoSwapThresholdChangePreservesFrameTimeAcrossImmediateTimingSwitch) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);

    const PacingResult loosened = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
                    .autoSwapIntervalThreshold = 50ms,
                    .state = PacingState{.swapInterval = 2},
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{
                    .oldRefreshPeriod = k60Hz,
                    .autoSwapIntervalThresholdChanged = true,
            });
    ASSERT_EQ(loosened.state.swapInterval, 3);

    // The threshold change restarts the miss window while keeping the 39 ms
    // rolling cost: a follow-up update with headroom above interval 3 makes no
    // step during cooldown, and the immediate 60 -> 120 Hz switch sizes 5.
    const PacingResult duringCooldown = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .autoSwapIntervalThreshold = 100ms,
            .state = loosened.state,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_FALSE(duringCooldown.configChanged);
    EXPECT_EQ(duringCooldown.state.swapInterval, 3);
    const PacingResult afterSwitch = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
                    .autoSwapIntervalThreshold = 50ms,
                    .state = loosened.state,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(afterSwitch.state.swapInterval, 5);
    EXPECT_FALSE(afterSwitch.vote.emitted());
}

TEST(ClassicPacingImplTest, SteadyStateFrameMarginDoesNotVoteDisplaySlowerThanActivePacedPeriod) {
    ClassicPacingImplementation pacing;
    ASSERT_TRUE(pacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    // 16.2ms + 1ms FRAME_MARGIN = 17.2ms (~58.14Hz), outside the 2% vote margin
    // below 60Hz, yet 0% of frames missed: must not vote slower than k60Hz.
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 16200us);

    const PacingResult tightFitResult = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_FALSE(tightFitResult.configChanged);
    EXPECT_EQ(tightFitResult.state.swapInterval, 1);
    EXPECT_FALSE(tightFitResult.vote.emitted());

    // When an ARR panel previously downshifted to 40Hz (interval 1 = 25ms) and
    // pipelined frames recover to 12ms CPU / 12ms GPU (13ms < 25ms, while 25ms
    // non-pipelined keeps pipelining on), LadderAction::None still votes back
    // up to the 60Hz floor.
    ClassicPacingImplementation recoveredPacing;
    ASSERT_TRUE(recoveredPacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());
    feed(recoveredPacing, TimePoint{}, kFramesToFillWindow, k40Hz, 12ms, 12ms);

    const PacingResult recoveryResult = recoveredPacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k40Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_FALSE(recoveryResult.configChanged);
    EXPECT_EQ(recoveryResult.state.swapInterval, 1);
    ASSERT_TRUE(recoveryResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*recoveryResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, LateFramesWithinDropThresholdDoNotVoteSlowerThanPacedPeriod) {
    // 17ms of CPU work (18ms hint, ~55.6Hz) at 60Hz misses 2% of deadlines,
    // under FRAME_DROP_THRESHOLD, so the ladder holds interval 1. The vote stays
    // at the paced 60Hz: only a step slower moves the panel down.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 3, k60Hz, 17ms);
    feed(pacing, now, 3, k60Hz, 17ms, 0ns, /*miss=*/true);

    const PacingResult result = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .pipelineModeAutoMode = false,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 1);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, StepSlowerHeldAtCeilingStillVotesMeasuredFrameTime) {
    // 16.2ms of work (17.2ms hint) misses 15% of 120Hz x 2 deadlines, so the
    // ladder steps slower, but the 20ms threshold holds interval 2 (16.67ms).
    // The step slower keeps the measured 58.1Hz vote rather than the paced 60Hz.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 20, 2 * k120Hz, 16'200us);
    feed(pacing, now, 20, 2 * k120Hz, 16'200us, 0ns, /*miss=*/true);

    const PacingResult result = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .autoSwapIntervalThreshold = 20ms,
            .pipelineModeAutoMode = false,
            .state = PacingState{.swapInterval = 2},
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 17'200'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeSizesIntervalFromFrameWorkWithoutFrameMargin) {
    // 24.3 ms frames fit a 40 Hz (25 ms) period. Their pipelined time adds the
    // 1 ms FRAME_MARGIN (25.3 ms), which used to size interval 2 (50 ms).
    for (const auto& [oldRefreshPeriod, oldSwapInterval] :
         {std::pair{k60Hz, 2}, std::pair{k30Hz, 1}}) {
        SCOPED_TRACE(oldRefreshPeriod.count());
        ClassicPacingImplementation pacing;
        feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 24'300us);

        const PacingResult result = pacing.onDisplayTimingsChanged(
                PacingInputs{
                        .refreshPeriod = k40Hz,
                        .swapDuration = k60Hz,
                        .state = PacingState{.swapInterval = oldSwapInterval},
                },
                TimingChange{.oldRefreshPeriod = oldRefreshPeriod});
        EXPECT_EQ(result.state.swapInterval, 1);
    }
}

TEST(ClassicPacingImplTest, PassiveTimingChangeKeepsHealthyPacedPeriodDespiteHitchInflatedMean) {
    // Five 60 ms hitches lift the 2 s mean to ~17.2 ms while 96% of frames meet
    // the 60 FPS cadence. A passive switch between 60 Hz and 120 Hz keeps
    // 16.67 ms instead of re-deriving 25 ms or 33.3 ms from the mean.
    const auto feedHitchedWindow = [](ClassicPacingImplementation& impl) {
        const TimePoint now = feed(impl, TimePoint{}, kFramesToFillWindow - 5, k60Hz, 15'500us);
        feed(impl, now, 5, k60Hz, 60ms, 0ns, /*miss=*/true);
    };

    ClassicPacingImplementation to120Hz;
    feedHitchedWindow(to120Hz);
    const PacingResult upResult = to120Hz.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(upResult.state.swapInterval, 2);

    ClassicPacingImplementation to60Hz;
    feedHitchedWindow(to60Hz);
    const PacingResult downResult = to60Hz.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
                    .state = PacingState{.swapInterval = 2},
            },
            TimingChange{.oldRefreshPeriod = k120Hz});
    EXPECT_EQ(downResult.state.swapInterval, 1);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeSizesIntervalFromFrameWorkWhenCadenceMisses) {
    // With 15% of frames missing the 60 FPS cadence, the measured work, not the
    // old paced period, sizes the interval on the new panel.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 20, k60Hz, 15'500us);
    feed(pacing, now, 20, k60Hz, 60ms, 0ns, /*miss=*/true);

    const PacingResult result = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    // (110 * 15.5 ms + 20 * 60 ms) / 130 = 22.3 ms of work needs 3 periods (25 ms).
    EXPECT_EQ(result.state.swapInterval, 3);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeKeepsPacedPeriodMeasuredJustAboveRefreshMultiple) {
    // A 60 Hz period measured 0.7 us long (16,667,367 ns) still paces
    // 2 * 8,333,333 ns within DURATION_ROUNDING_MARGIN, so a switch to 120 Hz
    // keeps 16.67 ms despite a hitch-inflated 17.2 ms mean.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 5, k60Hz, 15'500us);
    feed(pacing, now, 5, k60Hz, 60ms, 0ns, /*miss=*/true);

    const PacingResult result = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
            },
            TimingChange{.oldRefreshPeriod = 16'667'367ns});
    EXPECT_EQ(result.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, TimingChangeKeepsFrameMarginForCadencesFasterThanOldPacedPeriod) {
    // 16.5 ms frames (17.5 ms hint) paced at 33.3 ms after a step slower meet
    // every deadline there. A timing change must not size the faster cadence
    // they were stepped off from the margin-free 16.5 ms: 120 Hz sizes 3
    // (25 ms) rather than 2, and re-applying 60 Hz keeps 2 rather than 1.
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k30Hz, 16'500us);

    const PacingResult to120Hz = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
                    .state = PacingState{.swapInterval = 2},
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(to120Hz.state.swapInterval, 3);

    const PacingResult reapply = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
                    .state = PacingState{.swapInterval = 2},
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(reapply.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, TimingChangeKeepsFrameMarginWhileFramesMiss) {
    // 33 ms of work misses 15% of 33.3 ms deadlines. Re-applying 60 Hz sizes
    // 34 ms with FRAME_MARGIN (interval 3) instead of keeping the 33.3 ms
    // cadence the frames miss until the ladder steps.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 20, 2 * k60Hz, 33ms);
    feed(pacing, now, 20, 2 * k60Hz, 33ms, 0ns, /*miss=*/true);

    const PacingResult result = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
                    .state = PacingState{.swapInterval = 2},
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(result.state.swapInterval, 3);
}

TEST(ClassicPacingImplTest, TimingReapplyKeepsIntervalForFramesWithinFrameMarginOfVsync) {
    // 16.2 ms frames meet a 60 Hz cadence, but their 17.2 ms pipelined time
    // used to re-derive interval 2 (30 FPS) whenever timings were re-applied at
    // the same refresh period: on a window rebind or a max auto-swap change.
    ClassicPacingImplementation windowPacing;
    feed(windowPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 16'200us);
    const PacingResult windowResult = windowPacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(windowResult.state.swapInterval, 1);

    ClassicPacingImplementation thresholdPacing;
    feed(thresholdPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 16'200us);
    const PacingResult thresholdResult = thresholdPacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
                    .autoSwapIntervalThreshold = k30Hz,
            },
            TimingChange{
                    .oldRefreshPeriod = k60Hz,
                    .autoSwapIntervalThresholdChanged = true,
            });
    EXPECT_EQ(thresholdResult.state.swapInterval, 1);
    EXPECT_FALSE(thresholdResult.configChanged);
}

TEST(ClassicPacingImplTest, TimingChangeDuringLadderCooldownKeepsFrameMargin) {
    // 16.5 ms frames (17.5 ms pipelined hint) miss 15% of 60 FPS deadlines, so
    // the ladder steps 60 Hz from interval 1 to 2 and restarts the miss window.
    // Its vote moves the panel to 120 Hz before the window refills. Sizing from
    // the frame cost keeps the 1 ms margin the ladder stepped on: interval 3
    // (25 ms), not interval 2 (16.67 ms), which just missed.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 20, k60Hz, 16'500us);
    feed(pacing, now, 20, k60Hz, 16'500us, 0ns, /*miss=*/true);

    const PacingResult downshift = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 2);

    const PacingResult result = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
                    .state = downshift.state,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(result.state.swapInterval, 3);
}

TEST(ClassicPacingImplTest, WindowRebindWhileDownshiftedRevotesActiveTargetInsteadOfAppFloor) {
    // Live samples downshifted at 40 Hz (24 ms work -> 25 ms hint): rebinding
    // a window holds 40 Hz instead of voting the 60 Hz app floor.
    ClassicPacingImplementation downshiftedPacing;
    feed(downshiftedPacing, TimePoint{}, kFramesToFillWindow, k40Hz, 24ms);
    ASSERT_TRUE(downshiftedPacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());

    downshiftedPacing.onWindowChanged();
    const PacingResult downshiftedRebind = downshiftedPacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k40Hz,
                    .swapDuration = k60Hz,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k40Hz});
    EXPECT_EQ(downshiftedRebind.state.swapInterval, 1);
    ASSERT_TRUE(downshiftedRebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*downshiftedRebind.vote.frameRateHz, 40.0f, 0.05f);

    // Live samples meeting healthy 60 FPS on 60 Hz (16.2 ms work -> 17.2 ms hint):
    // capping at the active paced period keeps the rebind vote at 60 Hz.
    ClassicPacingImplementation steadyPacing;
    feed(steadyPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 16'200us);
    ASSERT_TRUE(steadyPacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    steadyPacing.onWindowChanged();
    const PacingResult steadyRebind = steadyPacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(steadyRebind.state.swapInterval, 1);
    ASSERT_TRUE(steadyRebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*steadyRebind.vote.frameRateHz, 60.0f, 0.05f);

    // Frame cost kept through the 2 s cooldown after a downshift on discrete
    // {60, 120} Hz: rebinding keeps the 120 Hz harmonic vote (5 * 8.33 ms = 41.67 ms)
    // instead of voting back to 60 Hz.
    const RefreshPeriodMap discretePeriods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods discreteVotable{
            .periods = &discretePeriods,
            .usesSetFrameRate = true,
    };
    ClassicPacingImplementation refillPacing;
    feed(refillPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift = refillPacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = discreteVotable,
    });
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 3);

    refillPacing.onWindowChanged();
    const PacingResult refillRebind = refillPacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k60Hz,
                    .swapDuration = k60Hz,
                    .state = downshift.state,
                    .votableRefreshPeriods = discreteVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(refillRebind.state.swapInterval, 3);
    ASSERT_TRUE(refillRebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*refillRebind.vote.frameRateHz, 120.0f, 0.05f);
}

TEST(ClassicPacingImplTest, WindowRebindWithSwapDurationChangeStillVotesNewAppFloor) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k40Hz, 22ms);
    ASSERT_TRUE(pacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());

    pacing.onWindowChanged();
    const PacingInputs rebindInputs{
            .refreshPeriod = k40Hz,
            .swapDuration = k30Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    };
    const PacingResult rebind = pacing.onDisplayTimingsChanged(rebindInputs,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k40Hz,
                                                                       .swapDurationChanged = true,
                                                               });
    ASSERT_TRUE(rebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*rebind.vote.frameRateHz, 30.0f, 0.05f);

    // Samples were cleared by the explicit swap-duration change.
    pacing.onWindowChanged();
    EXPECT_FALSE(pacing.updateSwapInterval(rebindInputs).vote.emitted());
}

TEST(ClassicPacingImplTest, WindowRebindWithFloorUndercutStillVotesAppFloor) {
    // 5 ms of work under a 60 FPS floor on 90 Hz sizes interval 1 (11.1 ms),
    // which undercuts the floor, so the rebind votes the 60 Hz floor rather than
    // the 22.2 ms paced target (45 Hz).
    constexpr nanoseconds k90Hz = 11'111'111ns;
    RefreshPeriodMap periods;
    insertRefreshPeriod(periods, k90Hz, 1);
    insertRefreshPeriod(periods, k60Hz, 2);
    const VotableRefreshPeriods votable{.periods = &periods, .usesSetFrameRate = true};
    ClassicPacingImplementation pacing;
    const TimePoint next = feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 5ms);
    feed(pacing, next, 5, k60Hz, 5ms, 0ns, /*miss=*/true);

    pacing.onWindowChanged();
    const PacingResult rebind = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .refreshPeriod = k90Hz,
                    .swapDuration = k60Hz,
                    .state = PacingState{.swapInterval = 2},
                    .votableRefreshPeriods = votable,
            },
            TimingChange{.oldRefreshPeriod = k90Hz});
    EXPECT_EQ(rebind.state.swapInterval, 2);
    ASSERT_TRUE(rebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*rebind.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, AutoSwapIntervalChangeForgetsSamplesAndCost) {
    // Toggling auto swap interval clears live samples and preserved frame cost,
    // so a subsequent timing change adopts the app floor.
    ClassicPacingImplementation pacing;
    const TimePoint afterDownshift =
            feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift = pacing.updateSwapInterval(PacingInputs{
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 3);

    // Toggling during the post-step cooldown discards the preserved cost.
    pacing.onAutoSwapIntervalChanged();
    const PacingInputs switchInputs{
            .refreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .state = downshift.state,
            .votableRefreshPeriods = kSetFrameRateVotable,
    };
    const TimingChange switchFrom60Hz{.oldRefreshPeriod = k60Hz};
    const PacingResult afterCooldownToggle =
            pacing.onDisplayTimingsChanged(switchInputs, switchFrom60Hz);
    EXPECT_EQ(afterCooldownToggle.state.swapInterval, 2);

    // Toggling with a full live window clears samples and cost alike.
    feed(pacing, afterDownshift, kFramesToFillWindow, k60Hz, 22ms);
    pacing.onAutoSwapIntervalChanged();
    EXPECT_FALSE(pacing.updateSwapInterval(PacingInputs{
                                                   .refreshPeriod = k60Hz,
                                                   .swapDuration = k60Hz,
                                                   .state = PacingState{.swapInterval = 3},
                                                   .votableRefreshPeriods = kSetFrameRateVotable,
                                           })
                         .vote.emitted());

    const PacingResult afterSwitch = pacing.onDisplayTimingsChanged(switchInputs, switchFrom60Hz);
    EXPECT_EQ(afterSwitch.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, OnFrameCompletedAttachesPipelinedGpuDurationAndMissToPreviousFrame) {
    ClassicPacingImplementation pacing;
    TimePoint now{};

    // Pipelined GPU-bound frames: CPU is fast (4 ms, on time) while each next
    // frame reports the previous frame's 22 ms GPU overrun + miss.
    for (int i = 0; i < kFramesToFillWindow; ++i) {
        pacing.onFrameCompleted(FrameSample{
                .timestamp = now,
                .cpuTime = 4ms,
                .gpuTime = i == 0 ? -1ns : 22ms,
                .pipelineMode = PipelineMode::On,
                .frameMissed = false,
                .previousFrameMissed = i > 0,
        });
        now += k60Hz;
    }

    const PacingResult result = pacing.updateSwapInterval(PacingInputs{
            .now = now,
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_TRUE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, RollingCostUpdatesDuringLadderCooldownWithoutPrematureStep) {
    // After a downshift, the 2 s cooldown suppresses ladder decisions while the
    // rolling cost estimator keeps incorporating new frames.
    ClassicPacingImplementation pacing;
    TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift = pacing.updateSwapInterval(PacingInputs{
            .now = now,
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 3);

    // Feed 1.5 s of lighter 10 ms frames during the 2 s cooldown.
    now = feed(pacing, now, 30, 50ms, 10ms);
    const PacingResult duringCooldown = pacing.updateSwapInterval(PacingInputs{
            .now = now,
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .state = PacingState{.swapInterval = 3},
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    EXPECT_FALSE(duringCooldown.configChanged);
    EXPECT_EQ(duringCooldown.state.swapInterval, 3);
    EXPECT_FALSE(duringCooldown.vote.emitted());

    // The rolling cost window retains 33 frames of 38 ms and 30 frames of 10 ms
    // (mean CPU = 24,666,666 ns, pipelined = 25,666,666 ns -> interval 4 on
    // 120 Hz), instead of a frozen pre-step scalar (39 ms -> interval 5).
    const PacingResult timingSwitch = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .now = now,
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
                    .state = PacingState{.swapInterval = 3},
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(timingSwitch.state.swapInterval, 4);
}

TEST(ClassicPacingImplTest, LongPauseDuringCooldownDropsPreservedCostForTimingSwitch) {
    ClassicPacingImplementation pacing;
    const TimePoint now =
            feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift = pacing.updateSwapInterval(PacingInputs{
            .now = now,
            .refreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .votableRefreshPeriods = kSetFrameRateVotable,
    });
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 3);

    // Resuming after a > 2 s pause discards the pre-pause cost, so a subsequent
    // display switch adopts the 60 Hz app floor (interval 2 on 120 Hz).
    pacing.onFrameCompleted(FrameSample{
            .timestamp = now + 10s,
            .cpuTime = 4ms,
            .gpuTime = 4ms,
            .pipelineMode = PipelineMode::Off,
            .frameMissed = false,
    });
    const PacingResult afterPause = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .now = now + 10s,
                    .refreshPeriod = k120Hz,
                    .swapDuration = k60Hz,
                    .state = PacingState{.swapInterval = 3},
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(afterPause.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, DisplayTimingChangeKeeps60FpsAcrossNtscSwitchWithHitchInflatedMean) {
    // 112 healthy 10 ms frames + 10 hitches (100 ms): raw mean is 17.38 ms (> 16.68 ms)
    // while miss rate is 8% (<= 10%), so a 60.00 Hz -> 59.94 Hz NTSC switch must keep
    // interval 1 rather than falling back to frame-work sizing and downshifting to 30 FPS.
    ClassicPacingImplementation pacing;
    const TimePoint afterHealthy = feed(pacing, TimePoint{}, 112, k60Hz, 10ms, 10ms);
    const TimePoint now = feed(pacing, afterHealthy, 10, k60Hz, 100ms, 10ms, /*miss=*/true);

    const PacingResult result = pacing.onDisplayTimingsChanged(
            PacingInputs{
                    .now = now,
                    .refreshPeriod = 16'683'350ns,
                    .swapDuration = k60Hz,
                    .votableRefreshPeriods = kSetFrameRateVotable,
            },
            TimingChange{.oldRefreshPeriod = k60Hz});
    EXPECT_EQ(result.state.swapInterval, 1);
}
