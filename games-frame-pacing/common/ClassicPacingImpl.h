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

#pragma once

#if defined(__ANDROID__)
#ifndef LOG_TAG
#define LOG_TAG "SwappyCommon"
#endif
#include "SwappyLog.h"
#else
#ifndef SWAPPY_LOGV
#define SWAPPY_LOGV(...)
#endif
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

#include "DisplayRateController.h"
#include "FrameDurations.h"
#include "PacingImplementation.h"
#include "SwapIntervalLadder.h"
#include "SwappyTrace.h"

namespace swappy {

class ClassicPacingImplementation final : public PacingImplementation {
public:
    void onFrameCompleted(const FrameSample& sample) override {
        mDurations.recordFrame(sample);
    }

    void onWindowChanged() override {
        mDisplayRateController.onWindowChanged();
    }

    void onAutoSwapIntervalChanged() override {
        mDurations.clear();
    }

    RefreshRateVote voteRefreshPeriod(
            std::chrono::nanoseconds targetPeriod, std::chrono::nanoseconds minSwapDuration,
            const VotableRefreshPeriods& votableRefreshPeriods = {}) override {
        if (votableRefreshPeriods.usesSetFrameRate) {
            const auto votedHz =
                    mDisplayRateController.voteFrameRateHz(targetPeriod, minSwapDuration,
                                                           votableRefreshPeriods.periods);
            const int64_t traceHz = (mDisplayRateController.lastVotedMillihertz() + 500) / 1000;
            return RefreshRateVote{
                    .frameRateHz = votedHz,
                    .traceValue = traceHz,
            };
        }
        if (votableRefreshPeriods.periods == nullptr) {
            return RefreshRateVote{};
        }
        const auto selection =
                mDisplayRateController.selectDisplayMode(votableRefreshPeriods.periods,
                                                         targetPeriod, minSwapDuration);
        return RefreshRateVote{
                .displayModeId =
                        selection.changed ? std::optional<int>(selection.modeId) : std::nullopt,
                .traceValue = selection.refreshPeriod.count(),
        };
    }

    PacingResult onFramePacingReset(const PacingInputs& inputs) override {
        using namespace std::chrono_literals;
        mDurations.clear();
        std::chrono::nanoseconds resetTarget = inputs.swapDuration;
        if (resetTarget <= 0ns) {
            resetTarget = inputs.refreshPeriod;
            if (inputs.votableRefreshPeriods.periods != nullptr) {
                const auto fastestIt = inputs.votableRefreshPeriods.periods->upper_bound(0ns);
                if (fastestIt != inputs.votableRefreshPeriods.periods->end()) {
                    resetTarget = fastestIt->first;
                }
            }
        }
        // The reset target is exact even without an app floor, so it is passed as its
        // own floor to keep the 0.1 Hz vote margin rather than the measured 2%.
        return PacingResult{
                .state =
                        PacingState{
                                .swapInterval = calculateSwapInterval(inputs.swapDuration,
                                                                      inputs.refreshPeriod),
                                .pipelineMode = PipelineMode::On,
                        },
                .configChanged = true,
                .vote = voteRefreshPeriod(resetTarget, resetTarget, inputs.votableRefreshPeriods),
        };
    }

    PacingResult updateSwapInterval(const PacingInputs& inputs) override {
        using namespace std::chrono_literals;

        const auto input =
                makeLadderInput(mDurations, inputs.refreshPeriod, inputs.swapDuration,
                                inputs.autoSwapIntervalThreshold, inputs.pipelineModeAutoMode);
        if (!input) {
            return PacingResult{
                    .state = inputs.state,
                    .configChanged = false,
            };
        }

        SWAPPY_TRACE_LADDER_WINDOW(input->missedFramesPercent);

        const LadderState current = {inputs.state.swapInterval, inputs.state.pipelineMode};
        const LadderDecision decision = decideSwapInterval(current, *input);

        SWAPPY_LOGV("mPipelineMode = %d", static_cast<int>(inputs.state.pipelineMode));
        SWAPPY_LOGV("Average cpu frame time = %.2f",
                    (input->averageFrameTime.getCpuTime().count()) / 1e6f);
        SWAPPY_LOGV("Average gpu frame time = %.2f",
                    (input->averageFrameTime.getGpuTime().count()) / 1e6f);
        SWAPPY_LOGV("upperBound = %.2f", decision.upperBound.count() / 1e6f);
        SWAPPY_LOGV("lowerBound = %.2f", decision.lowerBound.count() / 1e6f);
        SWAPPY_LOGV("frame missed = %d%%", input->missedFramesPercent);
        SWAPPY_LOGV("pipelineFrameTime = %.2f", decision.preferredRefreshPeriodHint.count() / 1e6f);

        switch (decision.action) {
            case LadderAction::SwapSlower:
                SWAPPY_LOGV("Rendering takes too much time for the given config");
                break;
            case LadderAction::SwapFaster:
                SWAPPY_LOGV("Rendering is much shorter for the given config");
                break;
            case LadderAction::PipelineOff:
                SWAPPY_LOGV("Rendering time fits the current swap interval without pipelining");
                break;
            case LadderAction::None:
                break;
        }

        if (decision.next.autoSwapInterval != inputs.state.swapInterval) {
            SWAPPY_LOGV("Changing Swap interval to %d from %d", decision.next.autoSwapInterval,
                        inputs.state.swapInterval);
        }
        if (decision.next.pipelineMode != inputs.state.pipelineMode) {
            SWAPPY_LOGV("Turning %s pipelining",
                        decision.next.pipelineMode == PipelineMode::On ? "on" : "off");
        }

        const AutoSwapBounds bounds = autoSwapBounds(inputs.refreshPeriod, inputs.swapDuration,
                                                     inputs.autoSwapIntervalThreshold);
        // Vote no slower than the paced period unless the ladder steps slower.
        // The hint carries FRAME_MARGIN, so on-time frames within 1 ms of VSYNC
        // read longer than the paced period. Late frames that miss no more than
        // FRAME_DROP_THRESHOLD percent of deadlines are held too: a slower vote
        // can drop clocks with the panel rate and lock pacing in there, so only
        // the ladder's miss check moves the panel slower. A step slower keeps the
        // measured hint, since the ladder already found that the frames miss.
        const auto pacedPeriod = inputs.refreshPeriod * decision.next.autoSwapInterval;
        const auto targetRefreshPeriod =
                (decision.action == LadderAction::SwapSlower || pacedPeriod <= 0ns)
                ? decision.preferredRefreshPeriodHint
                : std::min(decision.preferredRefreshPeriodHint, pacedPeriod);
        const RefreshRateVote vote = voteClampedRefreshPeriod(decision.next.autoSwapInterval,
                                                              bounds, targetRefreshPeriod, inputs);

        if (decision.configChanged) {
            mDurations.resetForNewDeadline();
        } else if (inputs.state.pipelineMode == PipelineMode::Off &&
                   decision.next.pipelineMode == PipelineMode::On) {
            // swapSlower() restored pipelining without moving the interval. The
            // misses behind it were counted against CPU and GPU work sharing one
            // paced period, which is not the pipelined deadline. Left in the
            // window, they stepped the interval slower on the next frame.
            mDurations.resetForNewDeadline();
        }

        return PacingResult{
                .state =
                        PacingState{
                                .swapInterval = decision.next.autoSwapInterval,
                                .pipelineMode = decision.next.pipelineMode,
                        },
                .configChanged = decision.configChanged,
                .vote = vote,
        };
    }

    PacingResult onDisplayTimingsChanged(const PacingInputs& inputs,
                                         const TimingChange& change) override {
        using namespace std::chrono_literals;
        if (!inputs.autoSwapIntervalEnabled) {
            mDurations.clear();
            const int32_t autoSwapInterval =
                    calculateSwapInterval(inputs.swapDuration, inputs.refreshPeriod);
            return PacingResult{
                    .state =
                            PacingState{
                                    .swapInterval = autoSwapInterval,
                                    .pipelineMode = PipelineMode::On,
                            },
                    .configChanged = false,
                    .vote = voteRefreshPeriod(inputs.swapDuration, inputs.swapDuration,
                                              inputs.votableRefreshPeriods),
            };
        }

        if (change.swapDurationChanged) {
            mDurations.clear();
        }

        const auto oldPacedPeriod = change.oldRefreshPeriod * inputs.state.swapInterval;
        const auto pipelineFrameTime = mDurations.getAverageFrameTime().getTime(PipelineMode::On);
        const auto targetDuration =
                pipelineFrameTime != 0ns ? pipelineFrameTime : inputs.swapDuration;
        // Size from the frame time with FRAME_MARGIN, as the ladder does.
        int32_t autoSwapInterval = calculateSwapInterval(targetDuration, inputs.refreshPeriod);
        // The 2 s mean includes hitches of up to 100 ms, so trust the miss rate,
        // as the ladder does, once the miss window has refilled after a ladder
        // step or threshold change. Until then the frame time keeps FRAME_MARGIN,
        // so an immediate refresh switch does not undo the step.
        const auto settledMissPercent = mDurations.getMissedFramePercent();
        if (pipelineFrameTime != 0ns && settledMissPercent.has_value() &&
            *settledMissPercent <= FRAME_DROP_THRESHOLD) {
            const auto keptInterval =
                    swapIntervalForPacedPeriod(oldPacedPeriod, inputs.refreshPeriod);
            if (keptInterval.has_value()) {
                // Keep a cadence that meets its deadlines rather than stepping
                // slower. A faster cadence keeps FRAME_MARGIN, as the ladder's
                // SwapFaster does, so a timing change cannot undo a step slower.
                autoSwapInterval = std::min(autoSwapInterval, *keptInterval);
            } else {
                // The new refresh period cannot pace the old one, as when the
                // platform serves a 39.5 Hz vote at 40 Hz. That vote already
                // added FRAME_MARGIN, and adding it again would step one interval
                // past the served rate, so size from the frame work alone.
                autoSwapInterval = calculateSwapInterval(pipelineFrameTime - FRAME_MARGIN,
                                                         inputs.refreshPeriod);
            }
        }

        const auto floorTolerance =
                std::max(DURATION_ROUNDING_MARGIN, swapIntervalRoundingMargin(inputs.swapDuration));
        const bool swapIntervalValid =
                inputs.refreshPeriod * autoSwapInterval + floorTolerance >= inputs.swapDuration;
        const AutoSwapBounds bounds = autoSwapBounds(inputs.refreshPeriod, inputs.swapDuration,
                                                     inputs.autoSwapIntervalThreshold);
        autoSwapInterval = bounds.clamp(swapIntervalValid ? autoSwapInterval : bounds.floor);

        RefreshRateVote vote;
        bool configChanged = false;
        if (change.autoSwapIntervalThresholdChanged && !change.swapDurationChanged) {
            mDurations.resetForNewDeadline();
            // Report the re-clamp so the caller notifies swapIntervalChanged
            // listeners.
            configChanged = autoSwapInterval != inputs.state.swapInterval;
            vote = voteClampedRefreshPeriod(autoSwapInterval, bounds, targetDuration, inputs);
        } else {
            const auto newPacedPeriod = inputs.refreshPeriod * autoSwapInterval;
            const bool budgetLoosened =
                    newPacedPeriod > oldPacedPeriod + DURATION_ROUNDING_MARGIN ||
                    inputs.state.pipelineMode == PipelineMode::Off;
            if (budgetLoosened) {
                mDurations.clearMissesFittingBudget(newPacedPeriod, PipelineMode::On);
            }
            const bool floorOrRecoveryVote = change.swapDurationChanged || !swapIntervalValid ||
                    autoSwapInterval > bounds.ceiling;
            if (floorOrRecoveryVote || !mDisplayRateController.hasVoted()) {
                std::chrono::nanoseconds voteTarget = inputs.swapDuration;
                // On a window re-bind without a floor or recovery trigger, re-vote
                // the active pacing target rather than kicking a downshifted panel
                // back to the app floor.
                if (!floorOrRecoveryVote && pipelineFrameTime != 0ns) {
                    voteTarget = newPacedPeriod > 0ns ? std::min(pipelineFrameTime, newPacedPeriod)
                                                      : pipelineFrameTime;
                }
                vote = voteClampedRefreshPeriod(autoSwapInterval, bounds, voteTarget, inputs);
            }
        }

        return PacingResult{
                .state =
                        PacingState{
                                .swapInterval = autoSwapInterval,
                                .pipelineMode = PipelineMode::On,
                        },
                .configChanged = configChanged,
                .vote = vote,
        };
    }

private:
    // Returns the swap interval that paces pacedPeriod on refreshPeriod within
    // the swap-interval rounding tolerance, or nullopt when no multiple of
    // refreshPeriod does (for example, 33.3 ms on a 25 ms panel).
    [[nodiscard]] static std::optional<int32_t> swapIntervalForPacedPeriod(
            std::chrono::nanoseconds pacedPeriod, std::chrono::nanoseconds refreshPeriod) {
        using namespace std::chrono_literals;
        if (pacedPeriod <= 0ns || refreshPeriod <= 0ns) {
            return std::nullopt;
        }
        // Round to the nearest multiple using the same tolerance as the ladder
        // so NTSC pulldown switches (e.g. 60.00 Hz <-> 59.94 Hz) keep the
        // active paced cadence instead of falling through to frame-work sizing.
        const int64_t interval = (pacedPeriod + refreshPeriod / 2) / refreshPeriod;
        const auto tolerance =
                std::max(DURATION_ROUNDING_MARGIN, swapIntervalRoundingMargin(pacedPeriod));
        if (interval < 1 || interval > INT32_MAX ||
            std::chrono::abs(refreshPeriod * interval - pacedPeriod) > tolerance) {
            return std::nullopt;
        }
        return static_cast<int32_t>(interval);
    }

    RefreshRateVote voteClampedRefreshPeriod(int32_t swapInterval, const AutoSwapBounds& bounds,
                                             std::chrono::nanoseconds targetPeriod,
                                             const PacingInputs& inputs) {
        using namespace std::chrono_literals;
        if (swapInterval > bounds.ceiling) {
            const auto recoveryPeriod = inputs.swapDuration > 0ns
                    ? inputs.swapDuration
                    : inputs.autoSwapIntervalThreshold;
            return recoveryPeriod > 0ns ? voteRefreshPeriod(recoveryPeriod, inputs.swapDuration,
                                                            inputs.votableRefreshPeriods)
                                        : RefreshRateVote{};
        }
        if (targetPeriod <= 0ns) {
            return inputs.votableRefreshPeriods.usesSetFrameRate
                    ? RefreshRateVote{}
                    : voteRefreshPeriod(0ns, inputs.swapDuration, inputs.votableRefreshPeriods);
        }
        const auto maxPreferredPeriod =
                std::max(inputs.swapDuration, inputs.autoSwapIntervalThreshold);
        return voteRefreshPeriod(std::min(targetPeriod, maxPreferredPeriod), inputs.swapDuration,
                                 inputs.votableRefreshPeriods);
    }

    FrameDurations mDurations;
    DisplayRateController mDisplayRateController;
};

} // namespace swappy
