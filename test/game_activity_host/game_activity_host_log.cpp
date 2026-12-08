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
#include <stdarg.h>
#include <stdio.h>

#include <mutex>
#include <string>
#include <vector>

#include "game_activity_host_hooks.h"
#include "game_activity_host_internal.h"

namespace {

struct LogSinkState {
    std::mutex mutex;
    std::vector<game_activity_host::LogEntry> entries;
};

LogSinkState& GetLogSinkState() {
    static auto* const state = new LogSinkState();
    return *state;
}

} // namespace

extern "C" int __android_log_print(int prio, const char* tag, const char* fmt, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, fmt);
    const int written = vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);

    const uint64_t log_epoch = game_activity_host::internal::CurrentThreadEpoch();
    auto& sink = GetLogSinkState();
    std::lock_guard<std::mutex> lock(sink.mutex);
    if (log_epoch == game_activity_host::internal::CurrentTestEpoch()) {
        sink.entries.push_back(
                {prio, tag != nullptr ? std::string(tag) : std::string(), std::string(buffer)});
    }
    return written;
}

namespace game_activity_host {

std::vector<LogEntry> GetCapturedLogs() {
    auto& sink = GetLogSinkState();
    std::lock_guard<std::mutex> lock(sink.mutex);
    return sink.entries;
}

size_t CountCapturedLogs(int priority, const std::string& substring) {
    auto& sink = GetLogSinkState();
    std::lock_guard<std::mutex> lock(sink.mutex);
    size_t count = 0;
    for (const auto& entry : sink.entries) {
        if (entry.priority == priority && entry.message.find(substring) != std::string::npos) {
            count++;
        }
    }
    return count;
}

void ClearCapturedLogs() {
    auto& sink = GetLogSinkState();
    std::lock_guard<std::mutex> lock(sink.mutex);
    sink.entries.clear();
}

} // namespace game_activity_host
