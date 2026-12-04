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
#include "ultramodern/ultra_trace.hpp"
#include "ultramodern/ps4_trace.hpp"

extern "C" uint32_t recomp_rsp_consume_preempt_skip_budget(void);
// 3F-A (freeze forensics): total interpreted instructions (mips_interp.cpp).
// The interpreter runs under the held baton with zero scheduler checkpoints —
// its instruction delta in a [perf] window quantifies uncheckpointed work.
extern "C" uint64_t recomp_interp_insn_total(void);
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
using ultramodern::now_ms;
using ultramodern::now_ns;

// ── Freeze diagnosis: Yay0_Decompress back-edge metrics ───────────────────
// The t7 guest thread runs Yay0_Decompress (back-edge 0x8000B870) during the
// faint freeze. Count crossings, measure inter-crossing intervals (ns), and
// attribute by guest thread id. NO logging per crossing: counters only,
// dumped when Yay0_Decompress exits or at a safe diagnostic point.
static std::atomic<uint64_t> g_yay0_b870_crossings{0};
static std::atomic<uint64_t> g_yay0_b870_by_tid[32] = {};
// Log2 histogram of inter-crossing intervals in nanoseconds:
// bin[i] = count of deltas in [2^i, 2^(i+1)) ns. 40 bins covers 1ns..1s+.
static std::atomic<uint64_t> g_yay0_interval_bins[40] = {};
static std::atomic<uint64_t> g_yay0_interval_min_ns{UINT64_MAX};
static std::atomic<uint64_t> g_yay0_interval_max_ns{0};
static std::atomic<uint64_t> g_yay0_interval_sum_ns{0};
static std::atomic<uint64_t> g_yay0_interval_count{0};
// Checkpoint cost measurement: ns spent inside record_loop_checkpoint when
// the Yay0 PC gate matches (measures the instrumentation overhead itself).
static std::atomic<uint64_t> g_yay0_ckpt_self_ns{0};
static std::atomic<uint64_t> g_yay0_ckpt_self_count{0};
// Markers set at Yay0_Decompress entry (funcs_53.c calls psr_yay0_entry):
static std::atomic<uint64_t> g_yay0_entry_wall_ms{0};   // monitor clock at entry
static std::atomic<uint32_t> g_yay0_active_tid{0};      // guest thread id at entry
static std::atomic<int> g_yay0_active{0};               // 1 while Yay0_Decompress runs

// Read-mostly flag set by host monitor when no game-thread context
// switch has happened in kStuckThresholdMs. Cleared by the game thread
// when it services the yield. Hot path is one relaxed atomic load per
// recompiled function entry.
std::atomic<uint8_t> g_should_yield{0};

// ── 3F-A (freeze forensics): last dispatch miss DURING a baton hold ────────
// Written by the lookup-miss trampoline (librecomp/src/overlays.cpp) at miss
// entry when the calling thread's hold already exceeds 200 ms. A tier-chain
// run (self-heal/interp) started under a held baton crosses ZERO scheduler
// checkpoints — the freeze trigger candidate. Atomic stores only on the
// holder side (no I/O there); the monitor's >600 ms hold dump reports them.
std::atomic<uint32_t> g_hold_miss_addr{0};
std::atomic<uint32_t> g_hold_miss_ra{0};
std::atomic<uint32_t> g_hold_miss_tid{0};
std::atomic<uint64_t> g_hold_miss_ms{0};

extern "C" void ultramodern_note_hold_miss(uint32_t addr, uint32_t ra,
                                           uint32_t tid, uint64_t hold_ms) {
    g_hold_miss_addr.store(addr, std::memory_order_relaxed);
    g_hold_miss_ra.store(ra, std::memory_order_relaxed);
    g_hold_miss_tid.store(tid, std::memory_order_relaxed);
    g_hold_miss_ms.store(hold_ms, std::memory_order_relaxed);
}

// Wallclock (steady_clock) milliseconds of the most recent context
// switch into a game thread. Stamped at wait_for_resumed return.
// Read by the host monitor.
std::atomic<uint64_t> g_last_switch_ms{0};

// Monitor thread control.
std::atomic<bool> g_monitor_exit{false};
std::atomic<bool> g_monitor_started{false};
std::thread g_monitor_thread;

// ── Heartbeat thread (freeze diagnosis) ───────────────────────────────────
// A high-priority host thread with NO I/O that sleeps 10 ms in a loop and
// stamps monotonic timestamps into a RAM ring. Distinguishes:
//   - heartbeat ALSO gaps ~2 s  → the whole process was suspended
//     (kernel/GPU driver) — monitor and log cannot be blamed;
//   - heartbeat stays continuous while the monitor/log gap → the monitor
//     itself was starved, or the log write() blocked (filesystem).
// The ring dump happens from the monitor (not the heartbeat) only after
// progress resumes, so the dump's own I/O can never extend a freeze.
std::atomic<bool> g_heartbeat_exit{false};
std::atomic<bool> g_heartbeat_started{false};
std::thread g_heartbeat_thread;
constexpr uint32_t kHeartbeatRingSize = 512;  // power of two
static std::atomic<uint64_t> g_heartbeat_stamps[kHeartbeatRingSize] = {};
static std::atomic<uint64_t> g_heartbeat_last_ms{0};   // newest stamp (0 = none)
static std::atomic<uint64_t> g_heartbeat_gap_ms{0};    // last detected gap (0 = none)
static std::atomic<uint64_t> g_heartbeat_gap_at{0};    // monitor now_ms when gap seen

void heartbeat_func() {
    uint32_t idx = 0;
    uint64_t last = ultramodern::now_ms();
    while (!g_heartbeat_exit.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const uint64_t now = ultramodern::now_ms();
        const uint64_t target = last + 10;
        const int64_t oversleep = static_cast<int64_t>(now) -
                                  static_cast<int64_t>(target);
        g_heartbeat_stamps[idx & (kHeartbeatRingSize - 1)]
            .store(now, std::memory_order_relaxed);
        idx++;
        if (oversleep > 1000) {
            // A >1 s oversleep in a 10 ms loop on a high-priority host thread
            // means the process (or this core) stopped running. Record the gap
            // size; the monitor dumps the ring later (no I/O here).
            g_heartbeat_gap_ms.store(static_cast<uint64_t>(oversleep),
                                     std::memory_order_relaxed);
            g_heartbeat_gap_at.store(now, std::memory_order_relaxed);
        }
        last = now;
        g_heartbeat_last_ms.store(now, std::memory_order_relaxed);
    }
}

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
static uint64_t g_perf_prev_interp_insn = 0; // 3F-A: interp counter snapshot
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
    uint64_t last_tick_ms = now_ms();
    while (!g_monitor_exit.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(milliseconds(kMonitorIntervalMs));
        const uint64_t woke_ms = now_ms();
        const uint64_t sleep_actual = woke_ms - last_tick_ms;
        last_tick_ms = woke_ms;

        // ── Monitor sleep watchdog: did sleep_for(50 ms) oversleep? ────────
        // If the monitor's own sleep takes > 100 ms, this host thread was
        // starved by the scheduler (competição de CPU) — log it rate-limited.
        if (sleep_actual > 100) {
            static std::atomic<uint32_t> sleep_log_n{0};
            const uint32_t sn = sleep_log_n.fetch_add(1, std::memory_order_relaxed);
            if (sn < 8 || (sn & 63) == 0) {
                psr_trace_now("[monitor-sleep] took %llums (target %dms) count=%u",
                              (unsigned long long)sleep_actual,
                              (int)kMonitorIntervalMs, (unsigned)(sn + 1));
            }
        }

        // ── Heartbeat gap check: did the high-priority heartbeat also gap? ──
        // If the heartbeat (no I/O, 10 ms loop) overslept > 1 s, the WHOLE
        // process stopped (kernel/GPU suspension). If only the monitor's log
        // gap, the heartbeat stays continuous. Dump the ring once per gap.
        const uint64_t hb_gap = g_heartbeat_gap_ms.exchange(0,
                                                            std::memory_order_relaxed);
        if (hb_gap > 0) {
            const uint64_t hb_at = g_heartbeat_gap_at.load(std::memory_order_relaxed);
            psr_trace_now("[heartbeat] OVERSLEEP %llums (at=%llums) - ring dump:",
                          (unsigned long long)hb_gap,
                          (unsigned long long)hb_at);
            // Find the newest stamp position (scan the ring for the max).
            uint32_t newest_idx = 0;
            uint64_t newest_val = 0;
            for (uint32_t k = 0; k < kHeartbeatRingSize; ++k) {
                const uint64_t v =
                    g_heartbeat_stamps[k].load(std::memory_order_relaxed);
                if (v > newest_val) {
                    newest_val = v;
                    newest_idx = k;
                }
            }
            // Dump the 16 stamps that bracket the gap (oldest→newest).
            for (uint32_t k = 16; k-- > 0;) {
                const uint32_t at = (newest_idx + kHeartbeatRingSize - k) &
                                    (kHeartbeatRingSize - 1);
                psr_trace_now("[heartbeat] ring[%u] = %llums", (unsigned)at,
                              (unsigned long long)g_heartbeat_stamps[at].load(
                                  std::memory_order_relaxed));
            }
            // Distinguish: heartbeat ring gap size vs monitor gap size.
            if (newest_val > 0 && hb_at > newest_val) {
                psr_trace_now("[heartbeat] verdict: process-level suspension "
                              "(heartbeat gap %llums ≈ monitor gap)",
                              (unsigned long long)(hb_at - newest_val));
            }
        }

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

        // ── Baton hold-time detector (>200 ms) ──────────────────────────────
        // Runs on EVERY monitor tick (50 ms). Detects when a guest thread holds
        // the baton without releasing for >200 ms, which serialises all other
        // guest threads and appears as a freeze. Logs ONCE per episode: owner,
        // hold duration, and the last known PC of every tracked thread (marked
        // as checkpoint age — may be stale if the thread is stuck in a loop with
        // no back-edge).
        {
            static uint64_t g_baton_hold_since = 0;   // constant-init
            static int32_t g_baton_hold_owner = 0;    // constant-init
            static int g_baton_hold_logged = 0;       // constant-init
            static int g_baton_hold_deep_logged = 0;  // 3F-A: >600 ms dump flag
            const uint64_t now = now_ms();
            const int32_t owner = (int32_t)ultramodern_baton_owner_value();
            if (owner != 0 && owner != g_baton_hold_owner) {
                g_baton_hold_since = now;
                g_baton_hold_owner = owner;
                g_baton_hold_logged = 0;
                g_baton_hold_deep_logged = 0;
            }
            else if (owner == 0) {
                g_baton_hold_since = 0;
                g_baton_hold_owner = 0;
                g_baton_hold_logged = 0;
                g_baton_hold_deep_logged = 0;
            }
            if (owner != 0 &&
                (now - g_baton_hold_since) > 200 &&
                g_baton_hold_logged == 0) {
                g_baton_hold_logged = 1;
                const uint64_t hold_ms = now - g_baton_hold_since;
                // Freeze diagnosis: resolve the guest thread id of the owner.
                // 0xB0B0B0B0 = monitor pump sentinel; 0 = unresolvable (host
                // caller without rdram, or a pointer that is not a live guest
                // OSThread).
                uint32_t owner_tid = 0;
                if (owner == (int32_t)0xB0B0B0B0) {
                    owner_tid = 0xB0B0B0B0;
                } else if (g_rdram != nullptr) {
                    PTR(OSThread) owner_ptr = (PTR(OSThread))owner;
                    if (owner_ptr != NULLPTR) {
                        uint8_t* rdram = g_rdram;  // TO_PTR macro expects 'rdram' in scope
                        owner_tid = static_cast<uint32_t>(
                            TO_PTR(OSThread, owner_ptr)->id);
                    }
                }
                psr_trace_now("[baton-hold] owner=0x%08X (owner_tid=%u) held=%llums - no progress",
                              (unsigned)owner, (unsigned)owner_tid,
                              (unsigned long long)hold_ms);
                // Correlate owner with thread checkpoints/PCs.
                char pc_line[512];
                int sn = std::snprintf(pc_line, sizeof(pc_line),
                                       "[baton-hold] threads:");
                for (uint32_t id = 1; id <= kPcSampleMaxThread && sn > 0 &&
                                      sn < (int)sizeof(pc_line); ++id) {
                    ultramodern_loop_checkpoint_event cp{};
                    if (!ultramodern_loop_checkpoint_get(id, &cp) || cp.pc == 0) {
                        continue;
                    }
                    const uint64_t age = (now >= cp.ms) ? (now - cp.ms) : 0;
                    sn += std::snprintf(pc_line + sn, sizeof(pc_line) - (size_t)sn,
                                        " t%u=0x%08X ckpt_age=%llums%s",
                                        id, cp.pc,
                                        (unsigned long long)age,
                                        (cp.pc == owner) ? " <- BATON OWNER" : "");
                }
                psr_trace_now("%s", pc_line);
            }

            // ── 3F-A: deep dump once per episode at >600 ms ─────────────────
            // The reference faint freeze held the baton for ~1831 ms with ZERO
            // back-edge crossings — the >200 ms log alone cannot distinguish
            // "watchdog unserviced" from "holder ran uncheckpointed code".
            // Everything read here is monitor-safe: baton atomics, checkpoint
            // slots (atomics), OSThread fields that are written only at thread
            // creation / priority changes (benign diagnostic read, atomic
            // loads), and the external-message count the monitor already reads
            // for the pump. The holder's live recomp_context is NOT readable
            // from here (host-stack local in run_thread_function, unpublished,
            // written by the live thread) — mid-hold register capture happens
            // in the holder's own self-inspection hooks ([hold-miss] /
            // [hold-interp]), whose last sighting is reported below.
            if (owner != 0 &&
                (now - g_baton_hold_since) > 600 &&
                g_baton_hold_deep_logged == 0) {
                g_baton_hold_deep_logged = 1;
                const uint64_t hold_ms = now - g_baton_hold_since;
                uint32_t deep_tid = 0;
                int32_t deep_pri = -1;
                uint32_t deep_state = 0xFFFF;
                if (owner != (int32_t)0xB0B0B0B0 && g_rdram != nullptr) {
                    PTR(OSThread) owner_ptr = (PTR(OSThread))owner;
                    if (owner_ptr != NULLPTR) {
                        uint8_t* rdram = g_rdram;  // TO_PTR macro expects 'rdram' in scope
                        OSThread* t = TO_PTR(OSThread, owner_ptr);
                        deep_tid = static_cast<uint32_t>(t->id);
                        deep_pri = static_cast<int32_t>(
                            __atomic_load_n(&t->priority, __ATOMIC_RELAXED));
                        deep_state = static_cast<uint32_t>(
                            __atomic_load_n(&t->state, __ATOMIC_RELAXED));
                    }
                }
                ultramodern_loop_checkpoint_event ocp{};
                uint32_t ocp_pc = 0;
                uint64_t ocp_age = 0;
                if (deep_tid != 0 &&
                    ultramodern_loop_checkpoint_get(deep_tid, &ocp)) {
                    ocp_pc = ocp.pc;
                    ocp_age = (now >= ocp.ms) ? (now - ocp.ms) : 0;
                }
                const int ext_pending = ultramodern::external_message_pending();
                const uint32_t hm_addr =
                    g_hold_miss_addr.load(std::memory_order_relaxed);
                const uint32_t hm_ra =
                    g_hold_miss_ra.load(std::memory_order_relaxed);
                const uint32_t hm_tid =
                    g_hold_miss_tid.load(std::memory_order_relaxed);
                const uint64_t hm_ms =
                    g_hold_miss_ms.load(std::memory_order_relaxed);
                psr_trace_now("[hold-deep] owner_tid=%u held=%llums pri=%d "
                              "state=%u ckpt=%08x(age %llums) ext_pending=%d",
                              (unsigned)deep_tid,
                              (unsigned long long)hold_ms,
                              (int)deep_pri, (unsigned)deep_state,
                              (unsigned)ocp_pc,
                              (unsigned long long)ocp_age,
                              (int)ext_pending);
                psr_trace_now("[hold-deep] last hold-miss: addr=%08x ra=%08x "
                              "t%u at %llums into hold "
                              "(empty addr=0: no miss during holds)",
                              (unsigned)hm_addr, (unsigned)hm_ra,
                              (unsigned)hm_tid,
                              (unsigned long long)hm_ms);

                // ── 3F-A: libultra-call ring probe ──────────────────────────
                // The ring (ultra_trace.cpp, 2048 slots on Orbis) records every
                // os* wrapper entry + blocking returns with thread id and ring
                // ms. Walk the hold window: (a) total ring events (liveness),
                // (b) the holder's OWN events — an entry with no matching
                // ".done", or a ".done" followed by total silence, is the
                // host-side path the holder is sitting in (the reference
                // freeze's holder made zero ticks of any kind for ~1.8 s).
                // Ring ms is its own relative base; deltas vs. the newest
                // event keep everything in one comparable frame.
                {
                    const uint64_t widx =
                        recomp_ultra_trace_write_idx();
                    uint64_t newest_ms = 0;
                    for (uint64_t i = widx; i > 0; --i) {
                        recomp_ultra_trace_event ev{};
                        if (!recomp_ultra_trace_get(i - 1, &ev)) continue;
                        newest_ms = ev.ms;
                        break;
                    }
                    if (newest_ms != 0) {
                        const uint64_t window_lo =
                            (newest_ms > hold_ms + 200)
                                ? (newest_ms - hold_ms - 200) : 0;
                        uint32_t in_window = 0;
                        uint32_t holder_in_window = 0;
                        recomp_ultra_trace_event holder_evs[8];
                        uint32_t holder_kept = 0;
                        for (uint64_t i = widx; i > 0; --i) {
                            recomp_ultra_trace_event ev{};
                            if (!recomp_ultra_trace_get(i - 1, &ev)) continue;
                            if (ev.ms < window_lo) break;
                            in_window++;
                            if (deep_tid != 0 &&
                                ev.thread_id ==
                                    (uint16_t)(deep_tid & 0xFFFFu)) {
                                holder_in_window++;
                                if (holder_kept < 8) {
                                    holder_evs[holder_kept++] = ev;
                                }
                            }
                        }
                        psr_trace_now("[hold-deep] ring: in-window=%u "
                                      "holder=%u newest_ring_ms=%llu "
                                      "(window starts ~-%llums)",
                                      (unsigned)in_window,
                                      (unsigned)holder_in_window,
                                      (unsigned long long)newest_ms,
                                      (unsigned long long)(hold_ms + 200));
                        // Holder's events, oldest -> newest, with delta to
                        // the deep-dump moment (0 = now, in ring ms).
                        const uint64_t dump_at = newest_ms;
                        for (uint32_t k = holder_kept; k-- > 0;) {
                            const recomp_ultra_trace_event& e =
                                holder_evs[k];
                            const uint64_t ago =
                                (dump_at >= e.ms) ? (dump_at - e.ms) : 0;
                            psr_trace_now(
                                "[hold-deep] ring t%u -%llums %s pc=%08x "
                                "a0=%08x a1=%08x",
                                (unsigned)e.thread_id,
                                (unsigned long long)ago, e.name,
                                (unsigned)e.pc, (unsigned)e.a0,
                                (unsigned)e.a1);
                        }
                    } else {
                        psr_trace_now("[hold-deep] ring: empty");
                    }
                }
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
                // 3F-A: interpreted-instruction delta. A spike during a freeze
                // window quantifies the interpreted workload directly (the
                // interpreter runs under the held baton with zero checkpoints).
                const uint64_t interp_now = recomp_interp_insn_total();
                const uint64_t d_interp = interp_now - g_perf_prev_interp_insn;
                g_perf_prev_interp_insn = interp_now;
                char tick_line[512];
                int tn = std::snprintf(tick_line, sizeof(tick_line),
                    "[perf] ticks: calls=%llu (+%llu) drain=%llu yield=%llu "
                    "interp=%llu (+%llu) | per-thread:",
                    (unsigned long long)tick_calls, (unsigned long long)d_calls,
                    (unsigned long long)d_drain, (unsigned long long)d_yield,
                    (unsigned long long)interp_now,
                    (unsigned long long)d_interp);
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
    // ── Freeze diagnosis: Yay0 back-edge tracking (BEFORE the 1-in-64 gate) ──
    // The Yay0_Decompress back-reference loop (0x8000B870) is the suspected
    // cause of the ~1.8 s faint freeze: the t7 guest thread holds the baton
    // while this loop runs byte-by-byte. Count EVERY crossing of this PC,
    // measure the inter-crossing interval in ns (thread-local last), and
    // attribute by guest thread id. Cost: ~100 ns per 0x8000B870 crossing
    // (now_ns + thread id + 3 relaxed atomics); other back-edges pay only
    // the pc comparison (~1 ns).
    if (__builtin_expect(pc == 0x8000B870u, 0)) {
        const uint64_t ns = now_ns();
        g_yay0_b870_crossings.fetch_add(1, std::memory_order_relaxed);
        PTR(OSThread) self = ultramodern::this_thread();
        uint32_t tid = 0;
        if (self != NULLPTR && g_rdram != nullptr) {
            uint8_t* rdram = g_rdram;  // TO_PTR macro expects 'rdram' in scope
            tid = static_cast<uint32_t>(TO_PTR(OSThread, self)->id);
            if (tid < 32) {
                g_yay0_b870_by_tid[tid].fetch_add(1, std::memory_order_relaxed);
            }
        }
        // Inter-crossing interval (thread_local: correct per host thread).
        static _Thread_local uint64_t s_last_ns = 0;
        if (s_last_ns > 0 && ns > s_last_ns) {
            const uint64_t delta = ns - s_last_ns;
            // Bin by log2 (approximate distribution; percentils derivable).
            uint32_t bin = 0;
            while ((1ULL << bin) < delta && bin < 39) bin++;
            g_yay0_interval_bins[bin].fetch_add(1, std::memory_order_relaxed);
            const uint64_t cur_min =
                g_yay0_interval_min_ns.load(std::memory_order_relaxed);
            if (delta < cur_min) {
                g_yay0_interval_min_ns.store(delta, std::memory_order_relaxed);
            }
            const uint64_t cur_max =
                g_yay0_interval_max_ns.load(std::memory_order_relaxed);
            if (delta > cur_max) {
                g_yay0_interval_max_ns.store(delta, std::memory_order_relaxed);
            }
            g_yay0_interval_sum_ns.fetch_add(delta, std::memory_order_relaxed);
            g_yay0_interval_count.fetch_add(1, std::memory_order_relaxed);
        }
        s_last_ns = ns;
    }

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
#if defined(__ORBIS__)
    // Freeze diagnosis: the no-I/O heartbeat runs for the whole session.
    if (g_heartbeat_started.exchange(true, std::memory_order_relaxed)) return;
    g_heartbeat_exit.store(false, std::memory_order_relaxed);
    g_heartbeat_thread = std::thread{heartbeat_func};
    psr_trace_now("[heartbeat] started (10ms loop, no I/O)");
#endif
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
#if defined(__ORBIS__)
    if (g_heartbeat_started.load(std::memory_order_relaxed)) {
        g_heartbeat_exit.store(true, std::memory_order_relaxed);
        if (g_heartbeat_thread.joinable()) {
            g_heartbeat_thread.join();
        }
        g_heartbeat_started.store(false, std::memory_order_relaxed);
        psr_trace_now("[heartbeat] stopped");
    }
#endif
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

// ── Freeze diagnosis: Yay0_Decompress entry/exit/dump (extern "C") ────────
// Called from the recompiled Yay0_Decompress (generated/funcs_53.c) around the
// whole decompression. entry stamps the wall clock and the guest thread id;
// exit dumps the accumulated back-edge metrics (crossings, interval histogram)
// and the wall-clock duration. Dump happens AFTER the call returns, so the
// logging I/O can never extend a freeze.
extern "C" void psr_yay0_entry(void) {
    uint8_t* rdram = g_rdram;  // TO_PTR macro expects rdram in scope
    PTR(OSThread) self = ultramodern::this_thread();
    uint32_t tid = 0;
    if (self != NULLPTR && g_rdram != nullptr) {
        tid = static_cast<uint32_t>(TO_PTR(OSThread, self)->id);
    }
    g_yay0_entry_wall_ms.store(now_ms(), std::memory_order_relaxed);
    g_yay0_active_tid.store(tid, std::memory_order_relaxed);
    g_yay0_active.store(1, std::memory_order_relaxed);
    psr_trace_now("[yay0] entry thread=%u wall_ms=%llu crossings_so_far=%llu",
                  (unsigned)tid,
                  (unsigned long long)g_yay0_entry_wall_ms.load(
                      std::memory_order_relaxed),
                  (unsigned long long)g_yay0_b870_crossings.load(
                      std::memory_order_relaxed));
}

extern "C" void psr_yay0_exit(void) {
    uint8_t* rdram = g_rdram;  // TO_PTR macro expects rdram in scope
    PTR(OSThread) self = ultramodern::this_thread();
    uint32_t tid = 0;
    if (self != NULLPTR && g_rdram != nullptr) {
        tid = static_cast<uint32_t>(TO_PTR(OSThread, self)->id);
    }
    const uint64_t wall_ms = now_ms();
    const uint64_t entry_ms =
        g_yay0_entry_wall_ms.load(std::memory_order_relaxed);
    const uint64_t duration_ms = (wall_ms > entry_ms) ? (wall_ms - entry_ms) : 0;
    g_yay0_active.store(0, std::memory_order_relaxed);

    // Snapshot the metrics atomically (relaxed — diagnostics only).
    const uint64_t crossings =
        g_yay0_b870_crossings.load(std::memory_order_relaxed);
    const uint64_t min_ns = g_yay0_interval_min_ns.load(std::memory_order_relaxed);
    const uint64_t max_ns = g_yay0_interval_max_ns.load(std::memory_order_relaxed);
    const uint64_t sum_ns = g_yay0_interval_sum_ns.load(std::memory_order_relaxed);
    const uint64_t cnt = g_yay0_interval_count.load(std::memory_order_relaxed);
    const uint64_t self_ns =
        g_yay0_ckpt_self_ns.load(std::memory_order_relaxed);

    psr_trace_now("[yay0] exit thread=%u duration_ms=%llu",
                  (unsigned)tid, (unsigned long long)duration_ms);

    // Interval summary: min / avg / max (ns) + total crossings.
    if (cnt > 0) {
        psr_trace_now("[yay0] b870 crossings=%llu min=%llu ns avg=%llu ns "
                      "max=%llu ns self_ckpt_ns=%llu ckpt_count=%llu",
                      (unsigned long long)crossings,
                      (unsigned long long)min_ns,
                      (unsigned long long)(sum_ns / cnt),
                      (unsigned long long)max_ns,
                      (unsigned long long)self_ns,
                      (unsigned long long)g_yay0_ckpt_self_count.load(
                          std::memory_order_relaxed));
    } else {
        psr_trace_now("[yay0] b870 crossings=%llu (no intervals measured)",
                      (unsigned long long)crossings);
    }

    // Histogram: log2 bins — compact single line (non-zero bins only).
    char hist_buf[512];
    int hn = std::snprintf(hist_buf, sizeof(hist_buf), "[yay0] hist:");
    for (uint32_t b = 0; b < 40 && hn > 0 &&
                          hn < (int)sizeof(hist_buf) - 24; ++b) {
        const uint64_t v =
            g_yay0_interval_bins[b].load(std::memory_order_relaxed);
        if (v != 0) {
            hn += std::snprintf(hist_buf + hn, sizeof(hist_buf) - (size_t)hn,
                                " [%u]=%llu", (unsigned)b,
                                (unsigned long long)v);
        }
    }
    psr_trace_now("%s", hist_buf);

    psr_trace_now("[yay0] exit done (duration_ms=%llu wall=%llu)",
                  (unsigned long long)duration_ms, (unsigned long long)wall_ms);
}
