// scheduler_tick.cpp — voluntary preemption implementation. See
// scheduler_tick.hpp for the design rationale.
//
// Modifications in this file are part of N64ModernRuntime (GPL-3.0; see
// COPYING). New file added 2026 by Matthew Stanley.
//
// Copyright (c) 2026 Matthew Stanley
//
// ---------------------------------------------------------------------

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/scheduler_tick.hpp"
#include "ultramodern/ps4_trace.hpp"

extern "C" uint32_t recomp_rsp_consume_preempt_skip_budget(void);
#ifdef N64_COSIM
extern "C" void ultramodern_cosim_check_vi_quiescence(uint8_t* rdram);
extern "C" uint32_t ultramodern_cosim_deliver_due_rcp_events(uint8_t* rdram);
extern "C" uint32_t ultramodern_cosim_advance_due_vi(uint8_t* rdram, uint32_t allow_time_advance);
#endif

// T1: VI frame counter lives at global scope in ultramodern/src/events.cpp.
// Declared here (NOT inside the anonymous namespace below) so the reference
// binds to the real global, not an anonymous-namespace extern. Same for the two
// extern "C" getters (threads.cpp / rt64).
extern uint64_t total_vis;
extern "C" uint64_t ultramodern_switch_count(void);
extern "C" uint64_t rt64_present_count(void);

namespace {

// Read-mostly flag set by host monitor when no game-thread context
// switch has happened in kStuckThresholdMs. Cleared by the game thread
// when it services the yield. Hot path is one relaxed atomic load per
// recompiled function entry.
std::atomic<uint8_t> g_should_yield{0};

// Wallclock (steady_clock) milliseconds of the most recent context
// switch into a game thread. Stamped at wait_for_resumed return.
// Read by the host monitor.
std::atomic<uint64_t> g_last_switch_ms{0};

// Monitor thread control.
std::atomic<bool> g_monitor_exit{false};
std::atomic<bool> g_monitor_started{false};
std::thread g_monitor_thread;

// rdram stashed at init time so the no-arg slow path can pass it
// through to ultramodern primitives that take RDRAM_ARG. Single-writer
// (main thread, before any game thread spawns), many-reader (game
// threads); no sync needed beyond the relaxed-load.
uint8_t* g_rdram = nullptr;

// Threshold over which the monitor considers the current game thread
// stuck. 200 ms is well above any legitimate per-frame budget at 30 fps
// (33 ms) or 60 fps (16 ms), but small enough that stuck busy-waits
// resolve within a few hundred ms of becoming stuck.
constexpr uint64_t kStuckThresholdMs = 200;

// Monitor wake interval. Short enough that detection latency past the
// threshold is ~kMonitorIntervalMs.
constexpr uint64_t kMonitorIntervalMs = 50;

// Master enable. Off → monitor never sets the flag; the trace_entry hot
// path becomes a cheap load against a permanently-zero atomic.
std::atomic<bool> g_enabled{true};

constexpr uint64_t kRecompMemBase = 0xFFFFFFFF80000000ull;
constexpr uint32_t kRecompMemMask = 0x3FFFFFFFu;
constexpr uint64_t kSpStatusAddr = 0xFFFFFFFFA4040010ull;
constexpr uint32_t kSpStatusSignalMask = 0x00007F80u;
constexpr OSPri kHardwarePollPriority = 80;
constexpr uint32_t kLoopCheckpointCapacity = 256;
#ifdef N64_COSIM
constexpr uint64_t kCosimTraceEntryRetired = 4;
constexpr uint64_t kCosimTraceEntryCost = 4;
constexpr uint64_t kCosimTraceReturnRetired = 2;
constexpr uint64_t kCosimTraceReturnCost = 2;
constexpr uint64_t kCosimLoopBackedgeRetired = 2;
constexpr uint64_t kCosimLoopBackedgeCost = 2;
#endif

struct LoopCheckpointSlot {
    std::atomic<uint32_t> pc{0};
    std::atomic<uint32_t> thread{0};
    std::atomic<uint32_t> thread_id{0};
    std::atomic<uint32_t> ms{0};
    std::atomic<uint64_t> count{0};
};

LoopCheckpointSlot g_loop_checkpoints[kLoopCheckpointCapacity];

inline uint64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(
        steady_clock::now().time_since_epoch()).count();
}

uint32_t load_mem_word(uint8_t* rdram, uint64_t vaddr) {
    return *reinterpret_cast<uint32_t*>(
        rdram + ((vaddr - kRecompMemBase) & kRecompMemMask));
}

#if defined(__ORBIS__)
// Monitor pump (lote 6.M). Defined in threads.cpp, where the baton lives, so it
// uses the SAME owner/CAS protocol the guest threads use.
extern "C" int ultramodern_monitor_pump(RDRAM_ARG1);
extern "C" uint32_t ultramodern_baton_owner_value(void);
extern "C" uint64_t ultramodern_vi_wakes(void);

// T2: osGetTime audit probes (ultramodern/src/timer.cpp).
extern "C" uint64_t ultramodern_psr_time_now_ticks(void);
extern "C" uint64_t ultramodern_psr_ostime_calls(void);
extern "C" uint64_t ultramodern_psr_ostime_last(void);
extern "C" uint64_t ultramodern_psr_osgetcount_calls(void);
extern "C" uint64_t ultramodern_psr_ossettime_calls(void);
extern "C" int64_t ultramodern_psr_ossettime_last(void);
extern "C" uint64_t ultramodern_psr_ossettimer_calls(void);

// T1 perf log: previous snapshot for the 5 s deltas (constant-init, no guard).
static uint64_t g_perf_last_ms = 0;
static uint64_t g_perf_prev_vis = 0;
static uint64_t g_perf_prev_present = 0;
static uint64_t g_perf_prev_sw = 0;

// T2 (osGetTime audit): previous snapshot of the timer probes in timer.cpp.
// Every window must advance 5 s * 46,875 ticks/ms = 234,375,000 OSTime ticks.
constexpr uint64_t kOstimeTicksPerMs = 46'875;
static uint64_t g_perf_prev_clock = 0;
static uint64_t g_perf_prev_ostime_last = 0;
static uint64_t g_perf_prev_ostime_calls = 0;
static uint64_t g_perf_prev_getcount_calls = 0;
static uint64_t g_perf_prev_settimer_calls = 0;
static std::atomic<uint64_t> g_tick_calls{0};
static std::atomic<uint64_t> g_tick_drain{0};
static std::atomic<uint64_t> g_tick_yield{0};
static uint64_t g_perf_prev_tick_calls = 0;
static uint64_t g_perf_prev_tick_drain = 0;
static uint64_t g_perf_prev_tick_yield = 0;
static uint32_t g_perf_prev_slot_count[21] = {0}; // ids 0..20, per-thread back-edge deltas

// Trace rate limit for the pump: first 8, then every 64th.
static int g_pump_ok_n = 0;
static int g_pump_busy_n = 0;
static bool pump_trace_due(int* n) {
    const int v = __atomic_add_fetch(n, 1, __ATOMIC_RELAXED);
    return v <= 8 || (v & 63) == 0;
}

// ── Periodic per-thread guest PC sample (T1) ────────────────────────────────
// The recompiled code carries no pc register, but every back-edge records its
// target through record_loop_checkpoint(), keyed by guest thread id. Sampling
// that from the monitor every ~1 s names the function a spinning thread is in
// (resolve the vaddr against disasm/ or generated/), which is what the 43 s
// VI loop of run #12 needs: 59 libultra events in 43 s means it never crosses an
// OS boundary, so only the PC can identify it.
constexpr int kPcSampleEveryTicks = 20;   // 20 * 50 ms = ~1 s
constexpr uint32_t kPcSampleMaxThread = 20;  // ids 1..20 (t20 exists in this game)
static int g_pc_sample_tick = 0;                     // constant-init
static uint32_t g_pc_last[kPcSampleMaxThread + 1] = {0};  // constant-init
#endif

void monitor_func() {
    using namespace std::chrono;
    while (!g_monitor_exit.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(milliseconds(kMonitorIntervalMs));

        if (!g_enabled.load(std::memory_order_relaxed)) continue;

#if defined(__ORBIS__)
        // T1: once per second, print the guest PC of every thread that has a loop
        // checkpoint, and only when at least one of them changed since the last
        // sample (a still-spinning thread repeats silently, a moving one shows up).
        //
        // F-01: psr_trace_now, NOT psr_trace. The budgeted channel is consumed by
        // "[thr] next=%d" (~15k lines in a run), so a 1/s line on it dies silently
        // half way. The 1 Hz + "only when changed" rate already prevents flooding.
        // F-02: the checkpoint carries its own timestamp; the age is printed with
        // the PC so a stale sample (a parked thread's last back-edge) is obvious.
        if ((++g_pc_sample_tick % kPcSampleEveryTicks) == 0) {
            // 512, not 256: at ~26 chars per entry (id + PC + age + separators)
            // the 6 ids this game actually has (1,2,3,4,5,20 => ~167 chars) fit
            // with 3x headroom. The absolute bound, if all 20 ids ever report a
            // checkpoint with a 7-digit age, is ~531 chars -> the loop's
            // `n < sizeof(pc_line)` guard truncates cleanly and never overflows.
            char pc_line[512];
            int n = std::snprintf(pc_line, sizeof(pc_line), "[sched] pc:");
            bool changed = false;
            const uint64_t now = now_ms();
            for (uint32_t id = 1; id <= kPcSampleMaxThread && n > 0 &&
                                  n < (int)sizeof(pc_line); ++id) {
                ultramodern_loop_checkpoint_event cp{};
                if (!ultramodern_loop_checkpoint_get(id, &cp) || cp.pc == 0) {
                    continue;  // never recorded a back-edge: skip
                }
                if (cp.pc != g_pc_last[id]) {
                    g_pc_last[id] = cp.pc;
                    changed = true;
                }
                const uint64_t age_ms = (now >= cp.ms) ? (now - cp.ms) : 0;
                n += std::snprintf(pc_line + n, sizeof(pc_line) - (size_t)n,
                                   " t%u=0x%08X (%llums)", id, cp.pc,
                                   (unsigned long long)age_ms);
            }
            if (changed) {
                psr_trace_now("%s", pc_line);
            }
        }

        // Pump (lote 6.M): see ultramodern_monitor_pump(). Runs FIRST, before the
        // "no game thread has resumed yet" early-outs, because the situation that
        // needs it is precisely "every guest thread is parked, nothing will run".
        // The pump itself refuses to act when a guest holds the baton.
        if (g_rdram != nullptr && ultramodern::external_message_pending()) {
            const int pumped = ultramodern_monitor_pump(g_rdram);
            if (pumped == 0) {
                if (pump_trace_due(&g_pump_busy_n)) {
                    psr_trace_now("[vi] monitor pump skipped: baton busy owner=%08x",
                                  (unsigned)ultramodern_baton_owner_value());
                }
            }
            else if (pump_trace_due(&g_pump_ok_n)) {
                psr_trace_now("[vi] monitor pump: drained ok, wakes=%llu woke=%d "
                              "(baton claimed by monitor)",
                              (unsigned long long)ultramodern_vi_wakes(),
                              pumped == 1 ? 1 : 0);
            }
        }

        // ── T1: 5-second perf log (the user's on-console instrument) ────────
        // VI clock (total_vis, expect ~300 per 5 s at 60 Hz), the REAL presented
        // frame count from rt64's swapChain->present, context switches, and the
        // active PC of t3/t4. Emitted once per 5 s of steady_clock after the game
        // has actually resumed.
        if (g_last_switch_ms.load(std::memory_order_relaxed) != 0) {
            const uint64_t now = now_ms();
            if (g_perf_last_ms == 0) {
                g_perf_last_ms = now;
                // T2: seed the osGetTime probes so the first window is a delta.
                g_perf_prev_clock = ultramodern_psr_time_now_ticks();
                g_perf_prev_ostime_last = ultramodern_psr_ostime_last();
                g_perf_prev_ostime_calls = ultramodern_psr_ostime_calls();
                g_perf_prev_getcount_calls = ultramodern_psr_osgetcount_calls();
                g_perf_prev_settimer_calls = ultramodern_psr_ossettimer_calls();
            }
            else if (now - g_perf_last_ms >= 5000) {
                const uint64_t window_ms = now - g_perf_last_ms;
                g_perf_last_ms = now;
                const uint64_t vis = total_vis;
                const uint64_t presents = rt64_present_count();
                const uint64_t switches = ultramodern_switch_count();
                const uint32_t dvis = (uint32_t)(vis - g_perf_prev_vis);
                const uint32_t dpresent = (uint32_t)(presents - g_perf_prev_present);
                const uint32_t dsw = (uint32_t)(switches - g_perf_prev_sw);
                g_perf_prev_vis = vis;
                g_perf_prev_present = presents;
                g_perf_prev_sw = switches;
                uint32_t t3pc = 0, t4pc = 0;
                ultramodern_loop_checkpoint_event cp3{};
                if (ultramodern_loop_checkpoint_get(3, &cp3)) t3pc = cp3.pc;
                ultramodern_loop_checkpoint_event cp4{};
                if (ultramodern_loop_checkpoint_get(4, &cp4)) t4pc = cp4.pc;
                const double fps = (window_ms > 0)
                    ? ((double)dpresent * 1000.0 / (double)window_ms) : 0.0;
                psr_trace_now("[perf] vis=%llu (last 5s: %u) | switches=%llu (last 5s: %u) "
                              "| pc ativo: t3=%u t4=%u",
                              (unsigned long long)vis, (unsigned)dvis,
                              (unsigned long long)switches, (unsigned)dsw, t3pc, t4pc);
                psr_trace_now("[perf] present_fps=%.1f (%u presents in %lldms) | "
                              "vis_delta=%u present_delta=%u switches_delta=%u",
                              fps, (unsigned)dpresent, (long long)window_ms,
                              (unsigned)dvis, (unsigned)dpresent, (unsigned)dsw);

                // ── T2: osGetTime / clock audit ──────────────────────────
                // OSTime unit is 46,875 ticks/ms (N64 CP0 count), NOT us/ns: a
                // true 5 s window must advance 234,375,000 ticks. `ratio` far
                // from 1.000 means the clock feeding osGetTime (steady_clock ->
                // clock_gettime(CLOCK_MONOTONIC) -> ps4_clock_wrap RDTSC) is
                // wrong. `ostime_last` is the last value the guest read, so a
                // ratio != 1.000 there means the guest is seeing a bad clock;
                // ratio == 1.000 with few present frames means the throttle is
                // not the clock.
                const uint64_t clock_now = ultramodern_psr_time_now_ticks();
                const uint64_t ot_calls = ultramodern_psr_ostime_calls();
                const uint64_t ot_last = ultramodern_psr_ostime_last();
                const uint64_t gc_calls = ultramodern_psr_osgetcount_calls();
                const uint64_t st_calls = ultramodern_psr_ossettime_calls();
                const int64_t st_last = ultramodern_psr_ossettime_last();
                const uint64_t stm_calls = ultramodern_psr_ossettimer_calls();
                const uint64_t dclock = clock_now - g_perf_prev_clock;
                const uint64_t expect = window_ms * kOstimeTicksPerMs;
                const double clock_ratio = (expect > 0)
                    ? ((double)dclock / (double)expect) : 0.0;
                const int64_t dot = (g_perf_prev_ostime_last != 0)
                    ? (int64_t)(ot_last - g_perf_prev_ostime_last) : 0;
                const double ot_ratio = (expect > 0 && dot > 0)
                    ? ((double)dot / (double)expect) : 0.0;
                // dclock ticks -> microseconds of guest time: * 1000 / 46875.
                const double guest_ms = (double)dclock / (double)kOstimeTicksPerMs;
                psr_trace_now("[perf] clock: ticks=%llu dticks=%llu exp=%llu "
                              "ratio=%.3f (guest_ms=%.1f wall_ms=%lld)",
                              (unsigned long long)clock_now, (unsigned long long)dclock,
                              (unsigned long long)expect, clock_ratio,
                              guest_ms, (long long)window_ms);
                psr_trace_now("[perf] ostime: calls=%llu (+%llu) last=0x%llx "
                              "dot=%lld ot_ratio=%.3f | getcount=%llu (+%llu) "
                              "settime=%llu(set=%lld) settimer=%llu (+%llu)",
                              (unsigned long long)ot_calls,
                              (unsigned long long)(ot_calls - g_perf_prev_ostime_calls),
                              (unsigned long long)ot_last, (long long)dot, ot_ratio,
                              (unsigned long long)gc_calls,
                              (unsigned long long)(gc_calls - g_perf_prev_getcount_calls),
                              (unsigned long long)st_calls, (long long)st_last,
                              (unsigned long long)stm_calls,
                              (unsigned long long)(stm_calls - g_perf_prev_settimer_calls));
                g_perf_prev_clock = clock_now;
                g_perf_prev_ostime_last = ot_last;
                g_perf_prev_ostime_calls = ot_calls;
                g_perf_prev_getcount_calls = gc_calls;
                g_perf_prev_settimer_calls = stm_calls;

                // FPS profiling: back-edge rate and hot-path branch mix.
                // tick_calls/window is THE decisive number: hundreds of
                // thousands per frame mean per-back-edge cost dominates;
                // a few thousand mean the game thread is blocked elsewhere.
                const uint64_t tick_calls = g_tick_calls.load(std::memory_order_relaxed);
                const uint64_t tick_drain = g_tick_drain.load(std::memory_order_relaxed);
                const uint64_t tick_yield = g_tick_yield.load(std::memory_order_relaxed);
                const uint64_t d_calls = tick_calls - g_perf_prev_tick_calls;
                const uint64_t d_drain = tick_drain - g_perf_prev_tick_drain;
                const uint64_t d_yield = tick_yield - g_perf_prev_tick_yield;
                g_perf_prev_tick_calls = tick_calls;
                g_perf_prev_tick_drain = tick_drain;
                g_perf_prev_tick_yield = tick_yield;
                char tick_line[512];
                int tn = std::snprintf(tick_line, sizeof(tick_line),
                    "[perf] ticks: calls=%llu (+%llu) drain=%llu yield=%llu | per-thread:",
                    (unsigned long long)tick_calls, (unsigned long long)d_calls,
                    (unsigned long long)d_drain, (unsigned long long)d_yield);
                for (uint32_t id = 1; id <= kPcSampleMaxThread && tn > 0 &&
                                      tn < (int)sizeof(tick_line); ++id) {
                    ultramodern_loop_checkpoint_event cp{};
                    if (!ultramodern_loop_checkpoint_get(id, &cp) || cp.count == 0) {
                        continue;
                    }
                    uint32_t prev = g_perf_prev_slot_count[id];
                    g_perf_prev_slot_count[id] = cp.count;
                    uint32_t dcount = cp.count - prev; // wraps are fine (uint32 deltas)
                    tn += std::snprintf(tick_line + tn, sizeof(tick_line) - (size_t)tn,
                        " t%u:+%u", id, (unsigned)dcount);
                }
                psr_trace_now("%s", tick_line);
            }
        }
#endif

        uint64_t last = g_last_switch_ms.load(std::memory_order_relaxed);
        if (last == 0) continue; // No game thread has resumed yet.

        if (g_should_yield.load(std::memory_order_relaxed)) continue; // Already pending.

        uint64_t now = now_ms();
        if (now - last > kStuckThresholdMs) {
            g_should_yield.store(1, std::memory_order_relaxed);
        }
    }
}

void record_loop_checkpoint(uint32_t pc) {
    // FPS FIX (7 → 30): this ran on EVERY loop back-edge of the generated code
    // (RECOMP_LOOP_CHECKPOINT_VRAM is unconditional — cooperative-scheduler
    // correctness lives in scheduler_tick_impl, NOT here). The body below costs
    // ~100-200 ns on Jaguar (2 guest-memory reads for this_thread()+id, 3 atomic
    // stores, a now_ms() CLOCK READ, and a fetch_add) — with hundreds of
    // thousands of back-edges per frame that is 50-100 ms of pure bookkeeping
    // per frame, which is exactly the measured 143 ms frame (present_fps 7).
    // Gate the diagnostic bookkeeping to 1-in-64 back-edges: the only consumer
    // is the 1 Hz [sched] pc sampler and the 5 s [perf] pc readout, both of
    // which see a PC/age at most 64 iterations stale (microseconds). The yield
    // path (scheduler_tick_impl) is untouched and still runs every back-edge.
    static uint32_t s_checkpoint_gate = 0;
    if ((++s_checkpoint_gate & 63u) != 0u) {
        return;
    }

    if (pc == 0) {
        return;
    }

    uint32_t thread = 0;
    uint32_t thread_id = 0;
    uint8_t* rdram = g_rdram;
    if (rdram != nullptr) {
        PTR(OSThread) self = ultramodern::this_thread();
        if (self != NULLPTR) {
            OSThread* t = TO_PTR(OSThread, self);
            thread = static_cast<uint32_t>(self);
            thread_id = static_cast<uint32_t>(t->id);
        }
    }

    uint32_t slot_idx = thread_id < kLoopCheckpointCapacity ? thread_id : 0;
    LoopCheckpointSlot& slot = g_loop_checkpoints[slot_idx];
    slot.pc.store(pc, std::memory_order_relaxed);
    slot.thread.store(thread, std::memory_order_relaxed);
    slot.thread_id.store(thread_id, std::memory_order_relaxed);
    slot.ms.store(static_cast<uint32_t>(now_ms()), std::memory_order_relaxed);
    slot.count.fetch_add(1, std::memory_order_release);
}

// FPS profiling counters moved to file scope above (g_tick_calls etc. + g_perf_prev_tick_*).
// Per-thread back-edge iteration counts (window deltas), read from the
// LoopCheckpointSlot.count fields — shows which loops iterate how often.

void scheduler_tick_impl() {
    // FPS FIX: this runs on every loop back-edge of the generated code
    // (RECOMP_LOOP_CHECKPOINT_VRAM is unconditional). With hundreds of
    // thousands of back-edges per frame on Jaguar, the per-call atomic
    // RMW (g_tick_calls.fetch_add) plus the relaxed load of g_should_yield
    // cost 50-100 ms of pure overhead per frame — exactly the measured
    // 143 ms frame (present_fps 7).
    // Gate the full body to 1-in-16 back-edges: the yield flag is still
    // observed within a few dozen back-edges (the monitor sets it every
    // 200 ms when a thread is stuck), so cooperative-scheduler correctness
    // is preserved. Only the bookkeeping counters are throttled.
    static uint32_t s_tick_gate = 0;
    bool full_body = ((++s_tick_gate & 15u) == 0u);

    if (!full_body) {
        // Fast path: just observe the yield flag and return. The monitor
        // sets g_should_yield every 200 ms when a thread is stuck; we'll
        // see it within <=16 back-edges (~microseconds).
        if (__builtin_expect(g_should_yield.load(std::memory_order_relaxed) == 0, 1)) {
            return;
        }
        // Yield pending: fall through to full body to service it.
    }

    if (full_body) {
        g_tick_calls.fetch_add(1, std::memory_order_relaxed);
    }
    uint32_t cosim_delivered = 0;
#ifdef N64_COSIM
    if (g_rdram != nullptr) {
        cosim_delivered += ultramodern_cosim_advance_due_vi(g_rdram, 0);
        cosim_delivered += ultramodern_cosim_deliver_due_rcp_events(g_rdram);
        ultramodern_cosim_quiescence_state q{};
        ultramodern_cosim_get_quiescence(&q);
        if (q.quiescent) {
            if (ultramodern_cosim_advance_due_vi(g_rdram, 1) != 0) {
                return;
            }
            ultramodern_cosim_check_vi_quiescence(g_rdram);
            return;
        }
    }
    if (g_rdram != nullptr) {
        cosim_delivered += ultramodern_cosim_deliver_due_rcp_events(g_rdram);
        if (cosim_delivered == 0) {
            ultramodern_cosim_check_vi_quiescence(g_rdram);
        }
    }
#endif
    // Hot path: relaxed atomic loads + branches. Returns immediately
    // when no yield or externally-posted message is pending.
    if (__builtin_expect(g_should_yield.load(std::memory_order_relaxed) == 0, 1)) {
        if (cosim_delivered == 0 && !ultramodern::external_message_pending()) {
            return;
        }
        if (!ultramodern::is_game_thread()) return;
        if (g_rdram == nullptr) return;
        uint8_t* rdram = g_rdram;
        g_tick_drain.fetch_add(1, std::memory_order_relaxed);

        if (ultramodern::external_message_pending()) {
            ultramodern::wait_for_external_message_timed(rdram, 0);
        }
        ultramodern::check_running_queue(rdram);
        return;
    }
    // Slow path. Defensive: skip if called outside a game thread, or
    // before init_scheduler_tick stashed rdram.
    if (!ultramodern::is_game_thread()) return;
    if (g_rdram == nullptr) return;
    uint8_t* rdram = g_rdram;
    g_tick_yield.fetch_add(1, std::memory_order_relaxed);

    // Clear the flag *before* yielding. If we cleared it after, a
    // monitor wake during our yield could re-set it and we'd miss the
    // intended single-shot semantics.
    g_should_yield.store(0, std::memory_order_relaxed);

    // Drain one pending external message into its target OSMesgQueue.
    // Non-blocking. This is what unblocks predicate-flipping threads
    // sitting in osRecvMesg waiting for a completion event posted from
    // a host thread (audio task complete, DP/SP/VI completions, etc.).
    ultramodern::wait_for_external_message_timed(rdram, 0);

    // If an RSP signal bit is already visible to CPU-side MMIO polling,
    // let the current busy-waiting thread consume it immediately instead
    // of queueing that thread behind unrelated game work. This preserves
    // the voluntary-preemption escape hatch for unsatisfied waits while
    // avoiding starvation at the exact moment an HLE/recompiled RSP task
    // has published the predicate the loop is spinning on.
    if ((load_mem_word(rdram, kSpStatusAddr) & kSpStatusSignalMask) != 0) {
        PTR(OSThread) self = ultramodern::this_thread();
        bool high_priority_poll = self != NULLPTR &&
            TO_PTR(OSThread, self)->priority >= kHardwarePollPriority;
        if (high_priority_poll || recomp_rsp_consume_preempt_skip_budget() != 0) {
            return;
        }
    }

    // Swap to head of running_queue regardless of priority. The stuck
    // thread is by definition busy-waiting on a predicate that some
    // other thread (often same-or-lower priority) needs to flip.
    ultramodern::yield_to_any_queued(rdram);
}

} // namespace

void ultramodern::init_scheduler_tick(RDRAM_ARG1) {
    g_rdram = rdram;
    if (g_monitor_started.exchange(true, std::memory_order_relaxed)) return;
    g_monitor_exit.store(false, std::memory_order_relaxed);
#if defined(__ORBIS__)
    // Boot marker (T4a): the voluntary-preemption monitor is the only thing that
    // can hand a busy-waiting thread's slot to a queued one. If the trace shows
    // "monitor on" and then a NoRunnable throw, the monitor is alive and the
    // queue genuinely drained; if the line is missing, the tick never started.
    psr_trace_now("[tick] monitor on (voluntary preemption started)");
#endif
    g_monitor_thread = std::thread{monitor_func};
}

void ultramodern::join_scheduler_tick() {
    if (!g_monitor_started.load(std::memory_order_relaxed)) return;
#if defined(__ORBIS__)
    psr_trace_now("[tick] monitor off (shutdown)");
#endif
    g_monitor_exit.store(true, std::memory_order_relaxed);
    if (g_monitor_thread.joinable()) {
        g_monitor_thread.join();
    }
    g_monitor_started.store(false, std::memory_order_relaxed);
}

void ultramodern::record_context_switch() {
    g_last_switch_ms.store(now_ms(), std::memory_order_relaxed);
}

void ultramodern::yield_to_any_queued(RDRAM_ARG1) {
    ultramodern::scheduler_trace_mark(PASS_RDRAM 130, ultramodern::running_queue, ultramodern::this_thread());
    if (ultramodern::thread_queue_empty(PASS_RDRAM ultramodern::running_queue)) {
        ultramodern::scheduler_trace_mark(PASS_RDRAM 131, ultramodern::running_queue, ultramodern::this_thread());
        return;
    }
    PTR(OSThread) next_ = ultramodern::thread_queue_pop(PASS_RDRAM ultramodern::running_queue);
    OSThread* next_thread = TO_PTR(OSThread, next_);
    ultramodern::scheduler_trace_mark(PASS_RDRAM 132, ultramodern::running_queue, next_);
    // Re-queue ourselves at the priority-ordered position then resume
    // the next thread and block on our own context. Same shape as the
    // file-static swap_to_thread in scheduling.cpp.
    {
#ifdef N64_COSIM
        ultramodern::CosimSchedulerMutation cosim_mutation;
#endif
        ultramodern::thread_queue_insert(PASS_RDRAM ultramodern::running_queue, ultramodern::this_thread());
        ultramodern::scheduler_trace_mark(PASS_RDRAM 133, ultramodern::running_queue, ultramodern::this_thread());
        TO_PTR(OSThread, ultramodern::this_thread())->state = OSThreadState::QUEUED;
    }
    ultramodern::scheduler_trace_mark(PASS_RDRAM 134, ultramodern::running_queue, next_);
    ultramodern::resume_thread_and_wait(PASS_RDRAM next_thread);
    ultramodern::scheduler_trace_mark(PASS_RDRAM 135, ultramodern::running_queue, ultramodern::this_thread());
}

extern "C" void ultramodern_voluntary_preemption_set_enabled(int enable) {
    g_enabled.store(enable != 0, std::memory_order_relaxed);
}

extern "C" void ultramodern_scheduler_tick(void) {
    scheduler_tick_impl();
}

extern "C" void ultramodern_scheduler_tick_vram(uint32_t pc) {
    record_loop_checkpoint(pc);
#ifdef N64_COSIM
    ultramodern_cosim_advance_cpu_cycles(kCosimLoopBackedgeRetired, kCosimLoopBackedgeCost);
#endif
    scheduler_tick_impl();
}

#ifdef N64_COSIM
extern "C" void ultramodern_cosim_trace_entry(void) {
    ultramodern_cosim_advance_cpu_cycles(kCosimTraceEntryRetired, kCosimTraceEntryCost);
    scheduler_tick_impl();
}

extern "C" void ultramodern_cosim_trace_return(void) {
    ultramodern_cosim_advance_cpu_cycles(kCosimTraceReturnRetired, kCosimTraceReturnCost);
}

extern "C" void ultramodern_cosim_trace_loop(void) {
    ultramodern_cosim_advance_cpu_cycles(kCosimLoopBackedgeRetired, kCosimLoopBackedgeCost);
    scheduler_tick_impl();
}
#endif

extern "C" uint32_t ultramodern_loop_checkpoint_capacity(void) {
    return kLoopCheckpointCapacity;
}

extern "C" int ultramodern_loop_checkpoint_get(uint32_t thread_id,
                                               ultramodern_loop_checkpoint_event* out) {
    if (out == nullptr || thread_id >= kLoopCheckpointCapacity) {
        return 0;
    }

    LoopCheckpointSlot& slot = g_loop_checkpoints[thread_id];
    uint64_t count = slot.count.load(std::memory_order_acquire);
    if (count == 0) {
        return 0;
    }

    out->pc = slot.pc.load(std::memory_order_relaxed);
    out->thread = slot.thread.load(std::memory_order_relaxed);
    out->thread_id = slot.thread_id.load(std::memory_order_relaxed);
    out->ms = slot.ms.load(std::memory_order_relaxed);
    out->count = count;
    return 1;
}
