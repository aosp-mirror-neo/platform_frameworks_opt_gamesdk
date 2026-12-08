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

#include <android/looper.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

#include "game_activity_host_hooks.h"
#include "game_activity_host_internal.h"

namespace {

using game_activity_host::internal::CurrentTestEpoch;
using game_activity_host::internal::kNsPerMs;
using game_activity_host::internal::OnLooperCreated;
using game_activity_host::internal::OnLooperDestroyed;
using game_activity_host::internal::RealMonotonicNowNs;
using game_activity_host::internal::ThreadEpochSlot;

struct LooperFdEntry {
    int fd;
    int ident;
    int events;
    void* data;
};

struct LooperTlsManager {
    pthread_key_t key{};
    pthread_once_t once = PTHREAD_ONCE_INIT;
};

LooperTlsManager& GetLooperTlsManager() {
    static LooperTlsManager manager;
    return manager;
}

short ToPollEvents(int alooper_events) {
    return (alooper_events & ALOOPER_EVENT_INPUT) != 0 ? POLLIN : 0;
}

int FromPollRevents(short revents) {
    int events = 0;
    if ((revents & POLLIN) != 0) {
        events |= ALOOPER_EVENT_INPUT;
    }
    if ((revents & POLLERR) != 0) {
        events |= ALOOPER_EVENT_ERROR;
    }
    if ((revents & POLLHUP) != 0) {
        events |= ALOOPER_EVENT_HANGUP;
    }
    if ((revents & POLLNVAL) != 0) {
        events |= ALOOPER_EVENT_INVALID;
    }
    return events;
}

} // namespace

struct ALooper {
    std::mutex mutex;
    std::condition_variable poll_state_cv;
    std::atomic<int> ref_count{1};
    std::atomic<int> wake_count{0};
    bool blocking_in_poll = false;
    int wake_fd = -1;
    uint64_t epoch = 0;
    std::vector<LooperFdEntry> fd_entries;

    ALooper() {
        wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wake_fd < 0) {
            perror("eventfd");
            abort();
        }
    }

    ~ALooper() {
        if (wake_fd >= 0) {
            close(wake_fd);
            wake_fd = -1;
        }
    }
};

namespace {

void ReleaseLooperInternal(ALooper* looper) {
    if (looper == nullptr) {
        return;
    }
    const int previous = looper->ref_count.fetch_sub(1, std::memory_order_acq_rel);
    if (previous == 1) {
        const uint64_t epoch = looper->epoch;
        delete looper;
        OnLooperDestroyed(epoch);
    }
}

void LooperTlsDestructor(void* ptr) {
    ThreadEpochSlot() = 0;
    ReleaseLooperInternal(static_cast<ALooper*>(ptr));
}

void InitLooperTlsKey() {
    pthread_key_create(&GetLooperTlsManager().key, LooperTlsDestructor);
}

pthread_key_t GetLooperTlsKey() {
    auto& manager = GetLooperTlsManager();
    pthread_once(&manager.once, InitLooperTlsKey);
    return manager.key;
}

} // namespace

extern "C" {

ALooper* ALooper_forThread(void) {
    return static_cast<ALooper*>(pthread_getspecific(GetLooperTlsKey()));
}

ALooper* ALooper_prepare(int opts) {
    (void)opts;
    pthread_key_t key = GetLooperTlsKey();
    auto* existing = static_cast<ALooper*>(pthread_getspecific(key));
    if (existing != nullptr) {
        return existing;
    }
    auto* looper = new ALooper();
    looper->epoch = CurrentTestEpoch();
    if (ThreadEpochSlot() == 0) {
        ThreadEpochSlot() = looper->epoch;
    }
    OnLooperCreated(looper->epoch);
    pthread_setspecific(key, looper);
    return looper;
}

void ALooper_acquire(ALooper* looper) {
    if (looper != nullptr) {
        looper->ref_count.fetch_add(1, std::memory_order_acq_rel);
    }
}

void ALooper_release(ALooper* looper) {
    ReleaseLooperInternal(looper);
}

int ALooper_addFd(ALooper* looper, int fd, int ident, int events, ALooper_callbackFunc callback,
                  void* data) {
    if (callback != nullptr || (events & ~ALOOPER_EVENT_INPUT) != 0) {
        abort();
    }
    if (looper == nullptr || fd < 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(looper->mutex);
    for (auto& entry : looper->fd_entries) {
        if (entry.fd == fd) {
            entry.ident = ident;
            entry.events = events;
            entry.data = data;
            return 1;
        }
    }
    looper->fd_entries.push_back({fd, ident, events, data});
    return 1;
}

void ALooper_wake(ALooper* looper) {
    if (looper == nullptr) {
        return;
    }
    looper->wake_count.fetch_add(1, std::memory_order_acq_rel);
    const uint64_t inc = 1;
    ssize_t written = 0;
    do {
        written = write(looper->wake_fd, &inc, sizeof(inc));
    } while (written < 0 && errno == EINTR);
}

int ALooper_pollOnce(int timeoutMillis, int* outFd, int* outEvents, void** outData) {
    ALooper* looper = ALooper_forThread();
    if (looper == nullptr) {
        return ALOOPER_POLL_ERROR;
    }

    const uint64_t deadline_ns = (timeoutMillis > 0)
            ? (RealMonotonicNowNs() + static_cast<uint64_t>(timeoutMillis) * kNsPerMs)
            : 0;

    for (;;) {
        std::vector<LooperFdEntry> entries;
        int wake_fd = -1;
        {
            std::lock_guard<std::mutex> lock(looper->mutex);
            entries = looper->fd_entries;
            wake_fd = looper->wake_fd;
            if (timeoutMillis != 0) {
                looper->blocking_in_poll = true;
                looper->poll_state_cv.notify_all();
            }
        }

        std::vector<struct pollfd> pfds;
        pfds.reserve(entries.size() + 1);
        pfds.push_back({wake_fd, POLLIN, 0});
        for (const auto& entry : entries) {
            pfds.push_back({entry.fd, ToPollEvents(entry.events), 0});
        }

        int wait_ms = timeoutMillis;
        if (timeoutMillis > 0) {
            const uint64_t now_ns = RealMonotonicNowNs();
            if (now_ns >= deadline_ns) {
                wait_ms = 0;
            } else {
                wait_ms = static_cast<int>((deadline_ns - now_ns + kNsPerMs - 1) / kNsPerMs);
            }
        }

        const int rc = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), wait_ms);

        {
            std::lock_guard<std::mutex> lock(looper->mutex);
            looper->blocking_in_poll = false;
        }

        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return ALOOPER_POLL_ERROR;
        }
        if (rc == 0) {
            return ALOOPER_POLL_TIMEOUT;
        }

        bool woke = false;
        if ((pfds[0].revents & POLLIN) != 0) {
            uint64_t value = 0;
            ssize_t read_rc = 0;
            do {
                read_rc = read(wake_fd, &value, sizeof(value));
            } while (read_rc < 0 && errno == EINTR);
            woke = true;
        }

        for (size_t i = 0; i < entries.size(); ++i) {
            const short revents = pfds[i + 1].revents;
            if (revents == 0) {
                continue;
            }
            if (outFd != nullptr) {
                *outFd = entries[i].fd;
            }
            if (outEvents != nullptr) {
                *outEvents = FromPollRevents(revents);
            }
            if (outData != nullptr) {
                *outData = entries[i].data;
            }
            return entries[i].ident;
        }

        if (woke) {
            return ALOOPER_POLL_WAKE;
        }
        return ALOOPER_POLL_TIMEOUT;
    }
}

} // extern "C"

namespace game_activity_host {

int GetLooperWakeCount(ALooper* looper) {
    if (looper == nullptr) {
        return 0;
    }
    return looper->wake_count.load(std::memory_order_acquire);
}

bool WaitForLooperBlockingInPoll(ALooper* looper, int timeout_real_ms) {
    if (looper == nullptr) {
        return false;
    }
    std::unique_lock<std::mutex> lock(looper->mutex);
    return looper->poll_state_cv.wait_for(lock, std::chrono::milliseconds(timeout_real_ms),
                                          [looper]() { return looper->blocking_in_poll; });
}

} // namespace game_activity_host
