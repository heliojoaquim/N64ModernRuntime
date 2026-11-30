#include "ultramodern/platform/ps4.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>

#include <orbis/AudioOut.h>
#include <orbis/UserService.h>

#include "ultramodern/platform/ps4_pcm.hpp"
#include "system.hpp"
#include "ultramodern/ps4_trace.hpp"   // psr_trace_now: no-op off-target

namespace {
constexpr size_t kFramesPerBlock = 256;
constexpr size_t kSamplesPerBlock = kFramesPerBlock * 2;
constexpr size_t kMaxQueuedBlocks = 16;
using AudioBlock = std::array<int16_t, kSamplesPerBlock>;

// Audio-path instrumentation (run #17: the guest mixes — t4 runs n_alAuxBusPull —
// but nothing reaches the TV, and every failure here only went to stderr, which
// is a dead channel on the console). Constant-init latches, no guards.
int aud_trace_open_calls = 0;
int aud_trace_freq_logged = 0;
int aud_trace_open_logged = 0;
int aud_trace_first_fill = 0;
int aud_trace_first_out = 0;
int aud_trace_out_samples = 0;
uint64_t aud_trace_fills = 0;
uint64_t aud_trace_outs = 0;
uint64_t aud_trace_empty_submits = 0;

struct AudioState {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<AudioBlock> queue;
    AudioBlock partial{};
    size_t partial_frames = 0;
    std::thread worker;
    int32_t handle = -1;
    uint32_t active_rate = 0;
    uint32_t requested_rate = 0;
    uint32_t playing_rate = 0;
    std::chrono::steady_clock::time_point playing_since{};
    bool playing = false;
    bool running = false;
    bool stopping = false;
    bool failed = false;
};

AudioState audio_state;
std::mutex audio_setup_mutex;

int32_t open_audio(uint32_t sample_rate) {
    int32_t result = ultramodern::platform::ps4::detail::initialize_user_service();
    const int32_t user_rc = result;
    if (result != 0) {
        std::fprintf(stderr, "[PS4] sceUserServiceInitialize failed: 0x%08x\n",
                     static_cast<uint32_t>(result));
        return -1;
    }

    result = sceAudioOutInit();
    const int32_t init_rc = result;
    if (result != 0 && result != ORBIS_AUDIO_OUT_ERROR_ALREADY_INIT) {
        std::fprintf(stderr, "[PS4] sceAudioOutInit failed: 0x%08x\n",
                     static_cast<uint32_t>(result));
        return -1;
    }

    const int32_t handle = sceAudioOutOpen(
        ORBIS_USER_SERVICE_USER_ID_SYSTEM,
        ORBIS_AUDIO_OUT_PORT_TYPE_MAIN,
        0,
        static_cast<uint32_t>(kFramesPerBlock),
        sample_rate,
        ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
    if (__atomic_add_fetch(&aud_trace_open_calls, 1, __ATOMIC_RELAXED) <= 8 ||
        (aud_trace_open_calls & 63) == 0) {
        psr_trace_now("[aud] open rate=%u user_rc=0x%08X outinit_rc=0x%08X open_rc=0x%08X",
                      (unsigned)sample_rate, (unsigned)user_rc, (unsigned)init_rc,
                      (unsigned)handle);
    }
    if (handle <= 0) {
        std::fprintf(stderr, "[PS4] sceAudioOutOpen failed: 0x%08x\n",
                     static_cast<uint32_t>(handle));
        return -1;
    }
    return handle;
}

void audio_worker() {
    while (true) {
        AudioBlock block{};
        int32_t handle = -1;
        uint32_t requested_rate = 0;
        bool reconfigure = false;

        {
            std::unique_lock lock{audio_state.mutex};
            audio_state.changed.wait(lock, [] {
                return audio_state.stopping || audio_state.failed ||
                       audio_state.requested_rate != audio_state.active_rate ||
                       !audio_state.queue.empty();
            });

            if (audio_state.stopping || audio_state.failed) {
                handle = audio_state.handle;
                const bool should_drain = audio_state.playing;
                lock.unlock();
                if (handle > 0 && should_drain) {
                    const int32_t result = sceAudioOutOutput(handle, nullptr);
                    if (result < 0) {
                        std::fprintf(stderr, "[PS4] AudioOut drain failed: 0x%08x\n",
                                     static_cast<uint32_t>(result));
                    }
                }
                return;
            }

            handle = audio_state.handle;
            requested_rate = audio_state.requested_rate;
            reconfigure = requested_rate != audio_state.active_rate;
            if (!reconfigure) {
                block = std::move(audio_state.queue.front());
                audio_state.queue.pop_front();
                audio_state.changed.notify_all();
            }
        }

        if (reconfigure) {
            if (handle > 0) {
                const int32_t drain_result = sceAudioOutOutput(handle, nullptr);
                if (drain_result < 0) {
                    std::fprintf(stderr, "[PS4] AudioOut drain before rate change failed: 0x%08x\n",
                                 static_cast<uint32_t>(drain_result));
                }
                const int32_t close_result = sceAudioOutClose(handle);
                if (close_result != 0) {
                    std::fprintf(stderr, "[PS4] sceAudioOutClose failed: 0x%08x\n",
                                 static_cast<uint32_t>(close_result));
                }
            }

            const int32_t new_handle = open_audio(requested_rate);
            {
                std::lock_guard lock{audio_state.mutex};
                audio_state.handle = new_handle;
                audio_state.active_rate = requested_rate;
                audio_state.playing = false;
                if (new_handle <= 0) {
                    audio_state.failed = true;
                    audio_state.running = false;
                }
                audio_state.changed.notify_all();
            }
            continue;
        }

        bool wait_for_previous = false;
        {
            std::lock_guard lock{audio_state.mutex};
            wait_for_previous = audio_state.playing;
        }
        if (wait_for_previous) {
            const int32_t result = sceAudioOutOutput(handle, nullptr);
            if (result < 0) {
                std::fprintf(stderr, "[PS4] AudioOut completion wait failed: 0x%08x\n",
                             static_cast<uint32_t>(result));
                std::lock_guard lock{audio_state.mutex};
                audio_state.failed = true;
                audio_state.running = false;
                audio_state.playing = false;
                audio_state.changed.notify_all();
                continue;
            }
        }

        {
            std::lock_guard lock{audio_state.mutex};
            if (audio_state.stopping || audio_state.failed ||
                audio_state.requested_rate != audio_state.active_rate) {
                audio_state.playing = false;
                continue;
            }
            audio_state.playing = true;
            audio_state.playing_rate = audio_state.active_rate;
            audio_state.playing_since = std::chrono::steady_clock::now();
        }

        const int32_t result = sceAudioOutOutput(handle, block.data());
        if (!__atomic_exchange_n(&aud_trace_first_out, 1, __ATOMIC_RELAXED)) {
            psr_trace_now("[aud] first sceAudioOutOutput rc=%d (handle=%d rate=%u)",
                          (int)result, (int)handle, (unsigned)audio_state.active_rate);
        }
        const uint64_t outs = __atomic_add_fetch(&aud_trace_outs, 1, __ATOMIC_RELAXED);
        if ((outs & 63) == 0) {
            size_t qsize = 0;
            {
                std::lock_guard lock{audio_state.mutex};
                qsize = audio_state.queue.size();
            }
            if (qsize == 0) {
                __atomic_add_fetch(&aud_trace_empty_submits, 1, __ATOMIC_RELAXED);
            }
            psr_trace_now("[aud] out rc=%d q=%u outs=%llu empty_submits=%llu",
                          (int)result, (unsigned)qsize, (unsigned long long)outs,
                          (unsigned long long)__atomic_load_n(&aud_trace_empty_submits,
                                                              __ATOMIC_RELAXED));
        }
        if (result < 0) {
            std::fprintf(stderr, "[PS4] sceAudioOutOutput failed: 0x%08x\n",
                         static_cast<uint32_t>(result));
            std::lock_guard lock{audio_state.mutex};
            audio_state.failed = true;
            audio_state.running = false;
            audio_state.playing = false;
            audio_state.changed.notify_all();
        }
    }
}

void set_frequency(uint32_t sample_rate) {
    if (sample_rate == 0) {
        std::fprintf(stderr, "[PS4] refusing zero AudioOut sample rate\n");
        return;
    }

    std::lock_guard setup_lock{audio_setup_mutex};
    std::unique_lock lock{audio_state.mutex};
    if (audio_state.stopping) {
        std::fprintf(stderr, "[PS4] AudioOut frequency changed after shutdown\n");
        return;
    }

    if (audio_state.running) {
        if (sample_rate == audio_state.requested_rate) {
            return;
        }
        audio_state.requested_rate = sample_rate;
        audio_state.queue.clear();
        audio_state.partial_frames = 0;
        audio_state.changed.notify_all();
        return;
    }
    if (audio_state.failed) {
        std::fprintf(stderr, "[PS4] AudioOut is unavailable; cannot set sample rate %u\n",
                     sample_rate);
        return;
    }

    lock.unlock();
    const int32_t handle = open_audio(sample_rate);
    lock.lock();
    if (handle <= 0) {
        audio_state.failed = true;
        audio_state.changed.notify_all();
        return;
    }

    audio_state.handle = handle;
    audio_state.active_rate = sample_rate;
    audio_state.requested_rate = sample_rate;
    audio_state.running = true;
    if (!__atomic_exchange_n(&aud_trace_freq_logged, 1, __ATOMIC_RELAXED)) {
        psr_trace_now("[aud] set_frequency rate=%u -> handle=%d worker starting",
                      (unsigned)sample_rate, (int)handle);
    }
    try {
        audio_state.worker = std::thread{audio_worker};
    } catch (const std::system_error& error) {
        audio_state.running = false;
        audio_state.failed = true;
        const int32_t close_result = sceAudioOutClose(handle);
        audio_state.handle = -1;
        std::fprintf(stderr, "[PS4] could not start AudioOut worker: %s\n", error.what());
        if (close_result != 0) {
            std::fprintf(stderr, "[PS4] sceAudioOutClose failed: 0x%08x\n",
                         static_cast<uint32_t>(close_result));
        }
    }
}

void queue_samples(int16_t* samples, size_t sample_count) {
    if (samples == nullptr && sample_count != 0) {
        std::fprintf(stderr, "[PS4] AudioOut received a null sample buffer\n");
        return;
    }
    if ((sample_count & 1u) != 0) {
        std::fprintf(stderr, "[PS4] AudioOut received an odd stereo sample count\n");
        return;
    }

    std::unique_lock lock{audio_state.mutex};
    if (!audio_state.running || audio_state.failed || audio_state.stopping) {
        if (!__atomic_exchange_n(&aud_trace_first_fill, 2, __ATOMIC_RELAXED)) {
            psr_trace_now("[aud] queue_samples DROPPED (running=%d failed=%d stopping=%d handle=%d)",
                          (int)audio_state.running, (int)audio_state.failed,
                          (int)audio_state.stopping, (int)audio_state.handle);
        }
        return;
    }
    if (__atomic_exchange_n(&aud_trace_first_fill, 1, __ATOMIC_RELAXED) == 0) {
        psr_trace_now("[aud] first queue_samples count=%u handle=%d rate=%u (the guest AI is feeding us)",
                      (unsigned)sample_count, (int)audio_state.handle,
                      (unsigned)audio_state.active_rate);
    }
    __atomic_add_fetch(&aud_trace_fills, 1, __ATOMIC_RELAXED);

    for (size_t sample = 0; sample < sample_count; sample += 2) {
        if (audio_state.partial_frames == kFramesPerBlock) {
            audio_state.changed.wait(lock, [] {
                return audio_state.queue.size() < kMaxQueuedBlocks ||
                       audio_state.failed || audio_state.stopping;
            });
            if (audio_state.failed || audio_state.stopping) {
                return;
            }
            audio_state.queue.push_back(audio_state.partial);
            audio_state.partial_frames = 0;
            audio_state.changed.notify_all();
        }

        const size_t output_sample = audio_state.partial_frames * 2;
        ultramodern::platform::ps4::reorder_n64_stereo_frame(
            samples + sample, audio_state.partial.data() + output_sample);
        ++audio_state.partial_frames;
    }

    if (audio_state.partial_frames == kFramesPerBlock) {
        audio_state.changed.wait(lock, [] {
            return audio_state.queue.size() < kMaxQueuedBlocks ||
                   audio_state.failed || audio_state.stopping;
        });
        if (audio_state.failed || audio_state.stopping) {
            return;
        }
        audio_state.queue.push_back(audio_state.partial);
        audio_state.partial_frames = 0;
        audio_state.changed.notify_all();
    }
}

size_t get_frames_remaining() {
    std::lock_guard lock{audio_state.mutex};
    size_t frames = audio_state.queue.size() * kFramesPerBlock + audio_state.partial_frames;
    if (!audio_state.playing || audio_state.playing_rate == 0) {
        return frames;
    }

    const auto elapsed = std::chrono::steady_clock::now() - audio_state.playing_since;
    const double consumed = std::chrono::duration<double>(elapsed).count() *
                           static_cast<double>(audio_state.playing_rate);
    const size_t playing_frames = consumed >= static_cast<double>(kFramesPerBlock)
        ? 0
        : kFramesPerBlock - static_cast<size_t>(consumed);
    return frames + playing_frames;
}

void shutdown_audio() {
    std::lock_guard setup_lock{audio_setup_mutex};
    {
        std::lock_guard lock{audio_state.mutex};
        if (!audio_state.running && !audio_state.worker.joinable()) {
            return;
        }
        audio_state.stopping = true;
        audio_state.changed.notify_all();
    }

    if (audio_state.worker.joinable()) {
        audio_state.worker.join();
    }

    std::lock_guard lock{audio_state.mutex};
    if (audio_state.handle > 0) {
        const int32_t result = sceAudioOutClose(audio_state.handle);
        if (result != 0) {
            std::fprintf(stderr, "[PS4] sceAudioOutClose failed: 0x%08x\n",
                         static_cast<uint32_t>(result));
        }
    }
    audio_state.handle = -1;
    audio_state.running = false;
    audio_state.playing = false;
    audio_state.queue.clear();
    audio_state.partial_frames = 0;
}
}

ultramodern::audio_callbacks_t ultramodern::platform::ps4::audio_callbacks() {
    return {
        .queue_samples = queue_samples,
        .get_frames_remaining = get_frames_remaining,
        .set_frequency = set_frequency,
    };
}

namespace ultramodern::platform::ps4 {
void detail::shutdown_audio_service() {
    shutdown_audio();
}
}
