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
#include <stdint.h>
#include <unistd.h>

#include <mutex>

#include "game_activity_host_hooks.h"

namespace {

using game_activity_host::FaultMode;

struct FaultConfig {
    FaultMode mode = FaultMode::kNone;
    int err_no = 0;
    int target_fd = -1;
    int target_cmd = -1;
    uint32_t skip = 0;
    int triggers = 0;
};

struct FaultInjectorState {
    std::mutex mutex;
    FaultConfig write_fault;
    FaultConfig read_fault;
};

FaultInjectorState& GetFaultState() {
    static auto* const state = new FaultInjectorState();
    return *state;
}

bool TryConsumeFault(FaultConfig FaultInjectorState::* slot, int fd, int cmd, int* out_errno) {
    auto& state = GetFaultState();
    std::lock_guard<std::mutex> lock(state.mutex);
    FaultConfig& config = state.*slot;
    if (config.mode == FaultMode::kNone) {
        return false;
    }
    if (config.target_fd >= 0 && fd != config.target_fd) {
        return false;
    }
    if (config.target_cmd >= 0 && cmd != config.target_cmd) {
        return false;
    }
    if (config.skip > 0) {
        config.skip--;
        return false;
    }
    if (out_errno != nullptr) {
        *out_errno = config.err_no;
    }
    config.triggers++;
    if (config.mode == FaultMode::kOneShot) {
        config.mode = FaultMode::kNone;
    }
    return true;
}

// Preserves triggers; only ResetAllFaults zeroes trigger counts.
void SetFault(FaultConfig FaultInjectorState::* slot, FaultMode mode, int err_no,
              int target_fd = -1, int target_cmd = -1, uint32_t skip = 0) {
    auto& state = GetFaultState();
    std::lock_guard<std::mutex> lock(state.mutex);
    FaultConfig& config = state.*slot;
    config.mode = mode;
    config.err_no = err_no;
    config.target_fd = target_fd;
    config.target_cmd = target_cmd;
    config.skip = skip;
}

void ClearFault(FaultConfig FaultInjectorState::* slot) {
    SetFault(slot, FaultMode::kNone, 0);
}

int GetTriggers(FaultConfig FaultInjectorState::* slot) {
    auto& state = GetFaultState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return (state.*slot).triggers;
}

} // namespace

extern "C" {

ssize_t game_activity_host_write(int fd, const void* buf, size_t count) {
    int injected_errno = 0;
    if (TryConsumeFault(&FaultInjectorState::write_fault, fd, -1, &injected_errno)) {
        errno = injected_errno;
        return -1;
    }
    return write(fd, buf, count);
}

ssize_t game_activity_host_read(int fd, void* buf, size_t count) {
    int injected_errno = 0;
    if (TryConsumeFault(&FaultInjectorState::read_fault, fd, -1, &injected_errno)) {
        errno = injected_errno;
        return -1;
    }
    return read(fd, buf, count);
}

} // extern "C"

namespace game_activity_host {

void InjectWriteFault(FaultMode mode, int err_no, int target_fd) {
    SetFault(&FaultInjectorState::write_fault, mode, err_no, target_fd);
}

void ClearWriteFault() {
    ClearFault(&FaultInjectorState::write_fault);
}

int GetWriteFaultTriggers() {
    return GetTriggers(&FaultInjectorState::write_fault);
}

void InjectReadFault(FaultMode mode, int err_no, int target_fd, uint32_t skip_calls) {
    SetFault(&FaultInjectorState::read_fault, mode, err_no, target_fd, -1, skip_calls);
}

int GetReadFaultTriggers() {
    return GetTriggers(&FaultInjectorState::read_fault);
}

void ResetAllFaults() {
    auto& state = GetFaultState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.write_fault = FaultConfig{};
    state.read_fault = FaultConfig{};
}

} // namespace game_activity_host
