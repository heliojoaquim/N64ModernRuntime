#include <thread>
#include <variant>
#include <set>
#include <atomic>
#include "blockingconcurrentqueue.h"

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/ultra_trace.hpp"
#include "ultramodern/ps4_trace.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include "Windows.h"
#endif

// Reference point captured at load; every reported time is measured relative to it.
static ultramodern::timer_clock_t::time_point start_time = ultramodern::timer_clock_t::now();
// Bias applied to osGetTime so that osSetTime can move the apparent clock.
static int64_t ostime_offset = 0;
// Game speed multiplier (1 means no speedup)
constexpr uint32_t speed_multiplier = 1;
// N64 CPU counter ticks per millisecond
constexpr uint32_t counter_per_ms = 46'875 * speed_multiplier;
#ifdef N64_COSIM
constexpr uint64_t counter_per_vi = (uint64_t)counter_per_ms * 1000u / 60u;
constexpr uint64_t kCosimTimeReadCost = 64;
extern uint64_t total_vis;
static std::atomic<uint64_t> cosim_time_ticks{0};
static std::atomic<uint64_t> cosim_cpu_retired{0};
static std::atomic<uint64_t> cosim_cpu_model_events{0};
#endif

struct OSTimer {
    PTR(OSTimer) unused1;
    PTR(OSTimer) unused2;
    OSTime interval;
    OSTime timestamp;
    PTR(OSMesgQueue) mq;
    OSMesg msg;
};

// Commands handed to the timer thread to mutate its active set.
struct TimerInsert {
    PTR(OSTimer) timer;
};

struct TimerCancel {
    PTR(OSTimer) timer;
};

using TimerCommand = std::variant<TimerInsert, TimerCancel>;

struct {
    std::thread thread;
    moodycamel::BlockingConcurrentQueue<TimerCommand> command_queue{};
} g_timer;

#if defined(__ORBIS__)
// ── osGetTime / osGetCount audit counters (PS4-only) ────────────────────────
// Constant-initialised (no guard) atomics: the [perf] block in scheduler_tick.cpp
// samples them every 5 s to prove on-console that OSTime (46,875 ticks/ms) really
// advances at the wall-clock rate and that the guest is reading it.
static std::atomic<uint64_t> g_ostime_calls{0};
static std::atomic<uint64_t> g_ostime_last{0};
static std::atomic<uint64_t> g_osgetcount_calls{0};
static std::atomic<uint64_t> g_ossettime_calls{0};
static std::atomic<int64_t> g_ossettime_last{0};
static std::atomic<uint64_t> g_ossettimer_calls{0};
#endif

#if defined(__ORBIS__)
// Constant-initialized boot markers (no guard: see ps4_trace.hpp).
static int g_timer_first_fire_logged = 0;
static int g_timer_idle_logged = 0;
#endif

// Convert a wall-clock duration into N64 counter ticks. Integer math keeps full
// precision; at 46,875 ticks/ms the running product does not overflow a 64-bit
// value until well over a decade of uptime.
uint64_t duration_to_ticks(ultramodern::timer_clock_t::duration duration) {
    uint64_t micros = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    // (micros * ticks/ms) / (micros/ms) = ticks
    return (micros * counter_per_ms) / 1000;
}

std::chrono::microseconds ticks_to_duration(uint64_t ticks) {
    using namespace std::chrono_literals;
    return ticks * 1000us / counter_per_ms;
}

ultramodern::timer_clock_t::time_point ticks_to_timepoint(uint64_t ticks) {
    return start_time + ticks_to_duration(ticks);
}

uint64_t time_now() {
#ifdef N64_COSIM
    return ultramodern_cosim_get_time_ticks();
#else
    return duration_to_ticks(ultramodern::timer_clock_t::now() - start_time);
#endif
}

#ifdef N64_COSIM
static uint64_t cosim_sync_time_floor() {
    const uint64_t vi_floor = total_vis * counter_per_vi;
    uint64_t cur = cosim_time_ticks.load(std::memory_order_relaxed);
    while (cur < vi_floor &&
           !cosim_time_ticks.compare_exchange_weak(
               cur, vi_floor, std::memory_order_relaxed)) {
    }
    return cur < vi_floor ? vi_floor : cur;
}

extern "C" void ultramodern_cosim_reset_time(void) {
    cosim_time_ticks.store(0, std::memory_order_relaxed);
    cosim_cpu_retired.store(0, std::memory_order_relaxed);
    cosim_cpu_model_events.store(0, std::memory_order_relaxed);
    ostime_offset = 0;
}

extern "C" uint64_t ultramodern_cosim_get_time_ticks(void) {
    return cosim_sync_time_floor();
}

extern "C" void ultramodern_cosim_advance_time_ticks(uint64_t ticks) {
    if (ticks == 0) {
        return;
    }
    cosim_sync_time_floor();
    cosim_time_ticks.fetch_add(ticks, std::memory_order_relaxed);
}

extern "C" void ultramodern_cosim_advance_cpu_cycles(uint64_t retired, uint64_t cycles) {
    if (retired != 0) {
        cosim_cpu_retired.fetch_add(retired, std::memory_order_relaxed);
    }
    if (retired != 0 || cycles != 0) {
        cosim_cpu_model_events.fetch_add(1, std::memory_order_relaxed);
    }
    ultramodern_cosim_advance_time_ticks(cycles);
}

extern "C" uint64_t ultramodern_cosim_get_cpu_retired(void) {
    return cosim_cpu_retired.load(std::memory_order_relaxed);
}

extern "C" uint64_t ultramodern_cosim_get_cpu_model_events(void) {
    return cosim_cpu_model_events.load(std::memory_order_relaxed);
}
#endif

void timer_thread(RDRAM_ARG1) {
    ultramodern::set_native_thread_name("Timer Thread");
    ultramodern::set_native_thread_priority(ultramodern::ThreadPriority::VeryHigh);
#if defined(__ORBIS__)
    // Boot marker (T4b): the timer thread is the ONLY source of osSetTimer
    // deliveries. If it never enters, every guest timer wait is a permanent park
    // and the queue can drain with the game still "waiting for a timeout".
    psr_trace_now("[timer] thread entered (VeryHigh)");
#endif

    // Keep the active timers sorted so the soonest deadline is always at begin().
    // Ties on timestamp are broken by guest address to give the set a total order.
    auto by_deadline = [PASS_RDRAM1](PTR(OSTimer) lhs_, PTR(OSTimer) rhs_) {
        OSTimer* lhs = TO_PTR(OSTimer, lhs_);
        OSTimer* rhs = TO_PTR(OSTimer, rhs_);

        if (lhs->timestamp != rhs->timestamp) {
            return lhs->timestamp < rhs->timestamp;
        }
        return lhs < rhs;
    };

    std::set<PTR(OSTimer), decltype(by_deadline)> pending{by_deadline};

    // Apply one queued command to the active set.
    auto apply_command = [&](const TimerCommand& command) {
        if (const auto* insert = std::get_if<TimerInsert>(&command)) {
            pending.insert(insert->timer);
        } else if (const auto* cancel = std::get_if<TimerCancel>(&command)) {
            pending.erase(cancel->timer);
        }
    };

    TimerCommand command;
    while (true) {
        // Drain whatever commands are already waiting without blocking.
        while (g_timer.command_queue.try_dequeue(command)) {
            apply_command(command);
        }

        // With nothing scheduled, block until a command gives us a timer to track.
        while (pending.empty()) {
#if defined(__ORBIS__)
            if (__atomic_exchange_n(&g_timer_idle_logged, 1, __ATOMIC_RELAXED) == 0) {
                psr_trace_now("[timer] idle: no pending timers, sleeping on the command queue");
            }
#endif
            g_timer.command_queue.wait_dequeue(command);
            apply_command(command);
        }

        // Pull out the timer with the nearest deadline. It is removed up front and
        // re-inserted below if the wait gets interrupted before it elapses.
        PTR(OSTimer) next_ = *pending.begin();
        OSTimer* next = TO_PTR(OSTimer, next_);
        pending.erase(next_);

        // How long until this timer's deadline relative to right now.
        auto remaining = ticks_to_timepoint(next->timestamp) - ultramodern::timer_clock_t::now();

        // Sleep until the deadline, but wake early if a command arrives first. A
        // non-positive remaining means the deadline already passed, so skip the
        // wait and fire immediately.
        if (remaining.count() >= 0 && g_timer.command_queue.wait_dequeue_timed(command, remaining)) {
            // A command preempted the wait. Re-add this timer (first, so a cancel
            // command targeting it still takes effect) then apply the command.
            pending.insert(next_);
            apply_command(command);
        }
        else {
            // The deadline elapsed: deliver the timer's message to its queue.
            s32 sent = osSendMesg(PASS_RDRAM next->mq, next->msg, OS_MESG_NOBLOCK);
            // Always-on ring: runtime→guest timer delivery (see ultra_trace.hpp).
            recomp_ultra_trace_record("~timer_fire", 0,
                (uint32_t)next->mq, (uint32_t)next->msg, (uint32_t)sent, (uint32_t)next_);
#if defined(__ORBIS__)
            if (__atomic_exchange_n(&g_timer_first_fire_logged, 1, __ATOMIC_RELAXED) == 0) {
                psr_trace_now("[timer] first fire: mq=%08x msg=%08x send=%d (deadline was %lldms away)",
                              (unsigned)next->mq, (unsigned)next->msg, (int)sent,
                              (long long)std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count());
            }
#endif
            // Periodic timers (non-zero interval) re-arm from the current time.
            if (next->interval != 0) {
                next->timestamp = next->interval + time_now();
                pending.insert(next_);
            }
        }
    }
}

void ultramodern::init_timers(RDRAM_ARG1) {
    g_timer.thread = std::thread{ timer_thread, PASS_RDRAM1 };
    g_timer.thread.detach();
}

uint32_t ultramodern::get_speed_multiplier() {
    return speed_multiplier;
}

ultramodern::timer_clock_t::time_point ultramodern::get_start() {
    return start_time;
}

ultramodern::timer_clock_t::duration ultramodern::time_since_start() {
    return ultramodern::timer_clock_t::now() - start_time;
}

extern "C" u32 osGetCount() {
#ifdef N64_COSIM
    ultramodern_cosim_advance_time_ticks(kCosimTimeReadCost);
#endif
#if defined(__ORBIS__)
    g_osgetcount_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    // osGetCount is allowed to wrap, so truncating the 64-bit tick count is fine.
    return (uint32_t)time_now();
}

extern "C" void osSetCount(u32 count) {
    assert(false);
}

extern "C" OSTime osGetTime() {
#ifdef N64_COSIM
    ultramodern_cosim_advance_time_ticks(kCosimTimeReadCost);
#endif
#if defined(__ORBIS__)
    // Audit counters: let the [perf] log prove the ticks/5 s rate on-console
    // (see ultramodern_psr_ostime_* below and scheduler_tick.cpp).
    const uint64_t v = time_now() - ostime_offset;
    g_ostime_last.store(v, std::memory_order_relaxed);
    g_ostime_calls.fetch_add(1, std::memory_order_relaxed);
    return v;
#else
    return time_now() - ostime_offset;
#endif
}

extern "C" void osSetTime(OSTime t) {
#if defined(__ORBIS__)
    g_ossettime_calls.fetch_add(1, std::memory_order_relaxed);
    g_ossettime_last.store((int64_t)t, std::memory_order_relaxed);
#endif
    ostime_offset = time_now() - t;
}

extern "C" int osSetTimer(RDRAM_ARG PTR(OSTimer) t_, OSTime countdown, OSTime interval, PTR(OSMesgQueue) mq, OSMesg msg) {
    OSTimer* t = TO_PTR(OSTimer, t_);
#if defined(__ORBIS__)
    g_ossettimer_calls.fetch_add(1, std::memory_order_relaxed);
#endif

    // A zero countdown means the first fire is one interval away; otherwise it is
    // the countdown away.
    t->timestamp = (countdown == 0 ? interval : countdown) + time_now();
    t->interval = interval;
    t->mq = mq;
    t->msg = msg;

    g_timer.command_queue.enqueue(TimerInsert{ t_ });

    return 0;
}

extern "C" int osStopTimer(RDRAM_ARG PTR(OSTimer) t_) {
    g_timer.command_queue.enqueue(TimerCancel{ t_ });

    // TODO don't blindly return 0 here; requires some response from the timer thread to know what the returned value was
    return 0;
}

#if defined(__ORBIS__)
// Read-only probes consumed by the 5 s [perf] block (scheduler_tick.cpp).
// time_now() is the same monotonic tick source osGetTime() is built on, so a
// 5 s window must advance by 5 s * 46,875 ticks/ms = 234,375,000 ticks.
extern "C" uint64_t ultramodern_psr_time_now_ticks(void) {
    return time_now();
}
extern "C" uint64_t ultramodern_psr_ostime_calls(void) {
    return g_ostime_calls.load(std::memory_order_relaxed);
}
extern "C" uint64_t ultramodern_psr_ostime_last(void) {
    return g_ostime_last.load(std::memory_order_relaxed);
}
extern "C" uint64_t ultramodern_psr_osgetcount_calls(void) {
    return g_osgetcount_calls.load(std::memory_order_relaxed);
}
extern "C" uint64_t ultramodern_psr_ossettime_calls(void) {
    return g_ossettime_calls.load(std::memory_order_relaxed);
}
extern "C" int64_t ultramodern_psr_ossettime_last(void) {
    return g_ossettime_last.load(std::memory_order_relaxed);
}
extern "C" uint64_t ultramodern_psr_ossettimer_calls(void) {
    return g_ossettimer_calls.load(std::memory_order_relaxed);
}
#endif

#ifdef _WIN32

// Older Microsoft STL builds let a backwards system-clock change disrupt
// std::chrono sleep_until/sleep_for. That was fixed in Visual Studio 2022 17.9,
// but ultramodern calls the Win32 Sleep API directly to stay safe regardless.
void ultramodern::sleep_milliseconds(uint32_t millis) {
    Sleep(millis);
}

void ultramodern::sleep_until(const ultramodern::timer_clock_t::time_point& time_point) {
    auto now = ultramodern::timer_clock_t::now();
    if (time_point > now) {
        long long delta_ms = std::chrono::ceil<std::chrono::milliseconds>(time_point - now).count();
        Sleep(delta_ms);
    }
}

#else

void ultramodern::sleep_milliseconds(uint32_t millis) {
    std::this_thread::sleep_for(std::chrono::milliseconds{millis});
}

void ultramodern::sleep_until(const ultramodern::timer_clock_t::time_point& time_point) {
    std::this_thread::sleep_until(time_point);
}

#endif
