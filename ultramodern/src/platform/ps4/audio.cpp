#include "ultramodern/platform/ps4.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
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
// ── PS4 AudioOut rate: 48000 ONLY ───────────────────────────────────────────
// The MAIN port (ORBIS_AUDIO_OUT_PORT_TYPE_MAIN) accepts exactly one sample
// rate, 48000 Hz. Any other rate makes sceAudioOutOpen fail with
// SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ (0x80260008) — measured in run #16:
// the game first asks for 48000 (works) then switches the N64 AI to 32000, the
// old code closed the port and reopened at 32000, and the open failed, leaving
// the audio worker in failed state and every later queue_samples dropped
// ("nothing on the TV"). Ref: shadPS4/RetroArch/vitasdk all hard-code 48000.
//
// Fix: open the port ONCE at 48000 and resample the guest's rate to it in
// software. A rate change only updates the resampler; the port is never
// reopened.
constexpr uint32_t kOutputRate = 48000;
constexpr size_t kOutputFramesPerBlock = 256;
constexpr size_t kOutputSamplesPerBlock = kOutputFramesPerBlock * 2;
constexpr size_t kMaxQueuedBlocks = 16;
using AudioBlock = std::array<int16_t, kOutputSamplesPerBlock>;

struct StereoFrame {
    int16_t l;
    int16_t r;
};

// Audio-path instrumentation (constant-init latches, no guards).
int aud_trace_open_calls = 0;
int aud_trace_freq_logged = 0;
int aud_trace_first_fill = 0;
int aud_trace_first_out = 0;
uint64_t aud_trace_fills = 0;
uint64_t aud_trace_outs = 0;
uint64_t aud_trace_empty_submits = 0;

struct AudioState {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<AudioBlock> queue;            // finished 48 kHz output blocks
    AudioBlock partial{};                     // block being filled (48 kHz)
    size_t partial_frames = 0;               // frames in partial
    // Linear resampler: guest frames in, 48 kHz frames out.
    std::deque<StereoFrame> resample_in;      // guest frames not yet consumed
    double resample_pos = 0.0;               // fractional read position
    std::thread worker;
    int32_t handle = -1;
    uint32_t input_rate = 0;                 // guest AI rate (e.g. 32000)
    std::chrono::steady_clock::time_point playing_since{};
    bool playing = false;
    bool running = false;
    bool stopping = false;
    bool failed = false;
};

AudioState audio_state;
std::mutex audio_setup_mutex;

// Always opens at kOutputRate (the only rate MAIN accepts). `guest_rate` is only
// for the trace line.
int32_t open_audio(uint32_t guest_rate) {
    int32_t result = ultramodern::platform::ps4::detail::initialize_user_service();
    const int32_t user_rc = result;
    if (result != 0) {
        psr_trace_now("[aud] user service init failed: 0x%08X", (unsigned)result);
        return -1;
    }

    result = sceAudioOutInit();
    const int32_t init_rc = result;
    if (result != 0 && result != ORBIS_AUDIO_OUT_ERROR_ALREADY_INIT) {
        psr_trace_now("[aud] sceAudioOutInit failed: 0x%08X", (unsigned)result);
        return -1;
    }

    const int32_t handle = sceAudioOutOpen(
        ORBIS_USER_SERVICE_USER_ID_SYSTEM,
        ORBIS_AUDIO_OUT_PORT_TYPE_MAIN,
        0,
        static_cast<uint32_t>(kOutputFramesPerBlock),
        kOutputRate,
        ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
    if (__atomic_add_fetch(&aud_trace_open_calls, 1, __ATOMIC_RELAXED) <= 8) {
        psr_trace_now("[aud] open guest_rate=%u out_rate=%u user_rc=0x%08X "
                      "outinit_rc=0x%08X open_rc=0x%08X",
                      (unsigned)guest_rate, (unsigned)kOutputRate, (unsigned)user_rc,
                      (unsigned)init_rc, (unsigned)handle);
    }
    if (handle <= 0) {
        psr_trace_now("[aud] sceAudioOutOpen(48000) failed: 0x%08X "
                      "(INVALID_SAMPLE_FREQ=0x80260008)", (unsigned)handle);
        return -1;
    }
    return handle;
}

void audio_worker() {
    while (true) {
        AudioBlock block{};
        int32_t handle = -1;

        {
            std::unique_lock lock{audio_state.mutex};
            audio_state.changed.wait(lock, [] {
                return audio_state.stopping || audio_state.failed ||
                       !audio_state.queue.empty();
            });

            if (audio_state.stopping || audio_state.failed) {
                handle = audio_state.handle;
                const bool should_drain = audio_state.playing;
                lock.unlock();
                if (handle > 0 && should_drain) {
                    (void)sceAudioOutOutput(handle, nullptr);
                }
                return;
            }

            handle = audio_state.handle;
            block = std::move(audio_state.queue.front());
            audio_state.queue.pop_front();
            audio_state.changed.notify_all();
        }

        // Wait for the previous output block to finish (null output = completion
        // wait) so the port is never asked to output while busy.
        bool wait_for_previous = false;
        {
            std::lock_guard lock{audio_state.mutex};
            wait_for_previous = audio_state.playing;
        }
        if (wait_for_previous) {
            const int32_t result = sceAudioOutOutput(handle, nullptr);
            if (result < 0) {
                psr_trace_now("[aud] completion-wait failed: 0x%08X", (unsigned)result);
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
            if (audio_state.stopping || audio_state.failed) {
                audio_state.playing = false;
                continue;
            }
            audio_state.playing = true;
            audio_state.playing_since = std::chrono::steady_clock::now();
        }

        const int32_t result = sceAudioOutOutput(handle, block.data());
        if (!__atomic_exchange_n(&aud_trace_first_out, 1, __ATOMIC_RELAXED)) {
            psr_trace_now("[aud] first sceAudioOutOutput rc=%d (handle=%d rate=%u)",
                          (int)result, (int)handle, (unsigned)kOutputRate);
        }
        const uint64_t outs = __atomic_add_fetch(&aud_trace_outs, 1, __ATOMIC_RELAXED);
        if ((outs & 63) == 0) {
            size_t qsize = 0;
            uint32_t in_rate = 0;
            {
                std::lock_guard lock{audio_state.mutex};
                qsize = audio_state.queue.size();
                in_rate = audio_state.input_rate;
            }
            if (qsize == 0) {
                __atomic_add_fetch(&aud_trace_empty_submits, 1, __ATOMIC_RELAXED);
            }
            psr_trace_now("[aud] out rc=%d q=%u outs=%llu in_rate=%u empty_submits=%llu",
                          (int)result, (unsigned)qsize, (unsigned long long)outs,
                          (unsigned)in_rate,
                          (unsigned long long)__atomic_load_n(&aud_trace_empty_submits,
                                                              __ATOMIC_RELAXED));
        }
        if (result < 0) {
            psr_trace_now("[aud] sceAudioOutOutput failed: 0x%08X", (unsigned)result);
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
        return;
    }

    std::lock_guard setup_lock{audio_setup_mutex};
    std::unique_lock lock{audio_state.mutex};
    if (audio_state.stopping) {
        return;
    }

    if (audio_state.running) {
        // Rate change: only the resampler changes; the 48 kHz port is untouched,
        // so a guest switch 48000 -> 32000 can never fail (run #16: it did).
        if (sample_rate != audio_state.input_rate) {
            audio_state.input_rate = sample_rate;
            audio_state.resample_in.clear();
            audio_state.resample_pos = 0.0;
            audio_state.queue.clear();
            audio_state.partial_frames = 0;
            audio_state.changed.notify_all();
        }
        return;
    }
    if (audio_state.failed) {
        return;
    }

    lock.unlock();
    const int32_t handle = open_audio(sample_rate);   // always opens at 48000
    lock.lock();
    if (handle <= 0) {
        audio_state.failed = true;
        audio_state.changed.notify_all();
        return;
    }

    audio_state.handle = handle;
    audio_state.input_rate = sample_rate;
    audio_state.resample_pos = 0.0;
    audio_state.resample_in.clear();
    audio_state.running = true;
    if (!__atomic_exchange_n(&aud_trace_freq_logged, 1, __ATOMIC_RELAXED)) {
        psr_trace_now("[aud] set_frequency guest_rate=%u -> handle=%d out_rate=%u "
                      "worker starting", (unsigned)sample_rate, (int)handle,
                      (unsigned)kOutputRate);
    }
    try {
        audio_state.worker = std::thread{audio_worker};
    } catch (const std::system_error& error) {
        audio_state.running = false;
        audio_state.failed = true;
        const int32_t close_result = sceAudioOutClose(handle);
        audio_state.handle = -1;
        psr_trace_now("[aud] worker thread create failed: %s", error.what());
        if (close_result != 0) {
            psr_trace_now("[aud] sceAudioOutClose failed: 0x%08X",
                          (unsigned)close_result);
        }
    }
}

void queue_samples(int16_t* samples, size_t sample_count) {
    if (samples == nullptr && sample_count != 0) {
        return;
    }
    if ((sample_count & 1u) != 0) {
        return;
    }

    std::unique_lock lock{audio_state.mutex};
    if (!audio_state.running || audio_state.failed || audio_state.stopping) {
        if (!__atomic_exchange_n(&aud_trace_first_fill, 2, __ATOMIC_RELAXED)) {
            psr_trace_now("[aud] queue_samples DROPPED (running=%d failed=%d "
                          "stopping=%d handle=%d)", (int)audio_state.running,
                          (int)audio_state.failed, (int)audio_state.stopping,
                          (int)audio_state.handle);
        }
        return;
    }
    if (__atomic_exchange_n(&aud_trace_first_fill, 1, __ATOMIC_RELAXED) == 0) {
        psr_trace_now("[aud] first queue_samples count=%u in_rate=%u handle=%d "
                      "(the guest AI is feeding us)", (unsigned)sample_count,
                      (unsigned)audio_state.input_rate, (int)audio_state.handle);
    }
    __atomic_add_fetch(&aud_trace_fills, 1, __ATOMIC_RELAXED);

    // Incoming frames are guest-rate. Convert to our L/R order and queue them.
    for (size_t s = 0; s < sample_count; s += 2) {
        int16_t tmp[2];
        ultramodern::platform::ps4::reorder_n64_stereo_frame(samples + s, tmp);
        audio_state.resample_in.push_back({tmp[0], tmp[1]});
    }

    const uint32_t in_rate = audio_state.input_rate != 0 ? audio_state.input_rate
                                                         : kOutputRate;
    const double ratio = static_cast<double>(in_rate) /
                         static_cast<double>(kOutputRate);

    // Resample guest frames -> 48 kHz output frames (linear interpolation),
    // emitting into `partial` and flushing full 256-frame blocks.
    while (audio_state.resample_in.size() >= 2 &&
           static_cast<size_t>(audio_state.resample_pos) + 1 <
               audio_state.resample_in.size()) {
        if (audio_state.partial_frames == kOutputFramesPerBlock) {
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

        const size_t i = static_cast<size_t>(audio_state.resample_pos);
        const double t = audio_state.resample_pos - static_cast<double>(i);
        const StereoFrame a = audio_state.resample_in[i];
        const StereoFrame b = audio_state.resample_in[i + 1];
        audio_state.partial[audio_state.partial_frames * 2 + 0] =
            static_cast<int16_t>(std::lround(a.l * (1.0 - t) + b.l * t));
        audio_state.partial[audio_state.partial_frames * 2 + 1] =
            static_cast<int16_t>(std::lround(a.r * (1.0 - t) + b.r * t));
        ++audio_state.partial_frames;

        audio_state.resample_pos += ratio;
        while (audio_state.resample_pos >= 1.0 &&
               audio_state.resample_in.size() > 1) {
            audio_state.resample_in.pop_front();
            audio_state.resample_pos -= 1.0;
        }
    }

    if (audio_state.partial_frames == kOutputFramesPerBlock) {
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
    const size_t out_frames = audio_state.queue.size() * kOutputFramesPerBlock +
                              audio_state.partial_frames;

    // Frames still playing from the current block, at the 48 kHz output rate.
    double out_playing = 0.0;
    if (audio_state.playing) {
        const auto elapsed = std::chrono::steady_clock::now() -
                             audio_state.playing_since;
        const double consumed = std::chrono::duration<double>(elapsed).count() *
                                static_cast<double>(kOutputRate);
        out_playing = consumed >= static_cast<double>(kOutputFramesPerBlock)
            ? 0.0
            : static_cast<double>(kOutputFramesPerBlock) - consumed;
    }

    // Convert output (48 kHz) frames back to the guest's rate: the AI buffer the
    // guest sizes is in guest-rate frames.
    const uint32_t in_rate = audio_state.input_rate != 0 ? audio_state.input_rate
                                                         : kOutputRate;
    const double out_total = static_cast<double>(out_frames) + out_playing;
    const double guest_frames =
        out_total * static_cast<double>(in_rate) / static_cast<double>(kOutputRate) +
        static_cast<double>(audio_state.resample_in.size());
    return static_cast<size_t>(guest_frames);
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
            psr_trace_now("[aud] sceAudioOutClose failed: 0x%08X", (unsigned)result);
        }
    }
    audio_state.handle = -1;
    audio_state.running = false;
    audio_state.playing = false;
    audio_state.queue.clear();
    audio_state.partial_frames = 0;
    audio_state.resample_in.clear();
    audio_state.resample_pos = 0.0;
}
}  // namespace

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
