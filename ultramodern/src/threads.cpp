#include <atomic>
#include <cstdio>
#include <cstdint>
#include <thread>
#include <cassert>
#include <string>

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include "blockingconcurrentqueue.h"

#include "ultramodern/threads.hpp"
#include "ultramodern/scheduler_tick.hpp"
#include "ultramodern/ps4_trace.hpp"
#if defined(__ORBIS__)
#include <chrono>   // idle-wait watchdog (P-06)
#endif
#if defined(__ORBIS__)
#include "ultramodern/ultra_trace.hpp"  // ring dump at the NoRunnable throw
#include <cerrno>
#include <cstdlib>   // std::abort at the handoff limit
#include <sched.h>
#endif

// Native APIs only used to set thread names for easier debugging
#ifdef _WIN32
#include <Windows.h>
#endif

using ultramodern::now_ms;

static ultramodern::threads::callbacks_t threads_callbacks;

void ultramodern::threads::set_callbacks(const callbacks_t& callbacks) {
    threads_callbacks = callbacks;
}

std::string ultramodern::threads::get_game_thread_name(const OSThread* t) {
    if (threads_callbacks.get_game_thread_name == nullptr) {
        return "Game Thread " + std::to_string(t->id);
    }
    return threads_callbacks.get_game_thread_name(t);
}

extern "C" void bootproc();

#if defined(__ORBIS__)
// Guest-thread census for the "No runnable threads remain!" throw. Constant-
// initialized on purpose (a function-local static with a dynamic initializer
// needs a guard, and this libc++abi's guard aborts on first acquire from a
// fresh pthread — see ps4_trace.hpp).
//
// QA-6L-03: the identity "started - exited - 1 == parked" has KNOWN exceptions,
// so the throw line prints RAW counters and does not evaluate it:
//   * a thread destroyed before osStartThread increments `exited` without
//     `started` — counted separately in `destroyed_before_start`;
//   * a thread parked inside osStopThread is alive and outside parked_recv —
//     counted separately in `stop_self`;
//   * osStartThread can be called again for a stopped thread, so `started` can
//     exceed `created`.
// Anything left over after those three are accounted for is the real gap.
static int g_thr_created = 0;                 // cumulative osCreateThread calls
static int g_thr_started = 0;                 // cumulative osStartThread calls
static int g_thr_exited = 0;                  // cumulative host threads that reached the end
static int g_thr_destroyed_before_start = 0;  // cumulative subset of exited: body never ran
static int g_thr_stop_self = 0;               // cumulative osStopThread(self) parks
static int g_no_runnable_count = 0;           // times the running queue was empty
// ── Empty-queue park (lote 6.M, simplified) ─────────────────────────────────
// When every guest thread is parked, run_next_thread RELEASES the baton and
// returns; the caller (run_next_thread_and_wait) then parks in
// wait_for_resumed() on its own condvar. The scheduler monitor pump (50 ms tick,
// ultramodern_monitor_pump) is the PRIMARY delivery mechanism: it claims the
// now-free baton, drains the host external queue (do_send -> schedule_running_thread
// queues the parked receiver) and signals that thread's context; it wakes,
// reclaims the baton and runs. There is no active wait here, so no stall
// watchdog applies — see the documented idle fallback in run_next_thread().
// Announced once per park entry.
static int g_empty_wait_announced = 0;        // constant-init
static int g_switch_count = 0;  // context switches, for the progress marker (P-05c)
// Defined in mesgqueue.cpp: threads parked inside a blocking osRecvMesg right now.
extern "C" int psr_guest_blocked_on_recv(void);
// ...and whether the CALLING thread is one of them (it is, at the throw site: it
// incremented before handing off, so the raw count includes the thrower).
extern "C" int psr_guest_self_parked_on_recv(void);

// ── Baton (execution exclusivity) ────────────────────────────────────────────
// The cooperative scheduler is only correct while exactly ONE guest thread runs
// at a time. The owner is released at every handoff (before the target is
// signalled) and claimed when a thread resumes or enters its body; a claim that
// finds the baton held by a DIFFERENT thread means two guest threads are running
// and is logged as a VIOLATION.
//
// Why this exists: LightweightSemaphore::wait() returns bool and both handoff
// sites ignored it (QA C6). A false means the underlying sem_wait failed — the
// vendored POSIX wrapper already retries EINTR, so it is a persistent failure,
// not a signal — and the caller went on to run guest code WITHOUT the baton.
//
// QA-6L-05: the token is the guest OSThread POINTER, not OSThread->id. An OSId
// is assigned by the game and can be reused by another live thread (silently
// accepted as a re-claim), and id 0xFFFFFFFF would have skipped the claim
// entirely. 0 is NULLPTR, i.e. "free".
//
// QA-6L-09 (documented limitation): this detects two threads CLAIMING at once.
// Between a release and the target's claim the owner is free by construction, so
// a releaser that keeps running guest code is not visible here.
static int32_t g_baton_owner = 0;   // guest OSThread pointer allowed to execute, 0 = free
static int g_baton_violations = 0;
static int g_handoff_false = 0;     // wait() returned false (any site)

// ── Baton event buffer (read-only diagnostics) ─────────────────────────
// Ring of baton acquire/release events with monotonic timestamps. Write-only,
// lock-free, constant-initialized: no mutex, no sleep, no allocation on the hot
// path. Used by the freeze detector to correlate baton holder with thread PCs.
#define kBatonEventRing 256
struct BatonEvent {
    uint64_t ms;          // monotonic ms when event occurred
    int32_t  owner;       // new owner after event (0 = free)
    int32_t  prev_owner;  // previous owner (0 = free)
    const char* site;     // claim site string ("release" for releases)
    uint64_t duration_ms; // how long prev_owner held it (0 for acquire)
};
static BatonEvent g_baton_events[kBatonEventRing];
static std::atomic<uint32_t> g_baton_event_idx{0};
static std::atomic<uint32_t> g_baton_event_log_n{0}; // rate-limited log counter

// Monotonic ms when the current owner acquired the baton. Set in baton_claim
// on successful acquire; cleared to 0 on release.
static std::atomic<uint64_t> g_baton_acquired_ms{0};

// Freeze diagnosis: derive the guest thread id of a baton owner pointer.
// Returns the OSThread->id for a live guest thread pointer; sentinel values
// for the two non-guest owners; 0 = unknown (free, or rdram unavailable).
// rdram comes from recomp_runtime_get_rdram() (ultra_trace.hpp) because the
// TO_PTR mapping requires it and the baton helpers run without RDRAM_ARG.
static uint32_t baton_ptr_guest_id(int32_t owner) {
    if (owner == 0) {
        return 0;  // free — no owner, no id
    }
    if (owner == (int32_t)0xB0B0B0B0) {
        return 0xB0B0B0B0;  // monitor pump sentinel (kMonitorBatonToken)
    }
    uint8_t* rdram = recomp_runtime_get_rdram();
    if (rdram == nullptr) {
        return 0;  // runtime not initialized yet — cannot resolve
    }
    return (uint32_t)TO_PTR(OSThread, (PTR(OSThread))owner)->id;
}

// Record a baton event into the ring. Rate-limited to first 8, then every 64th.
static void baton_event_record(int32_t prev_owner, int32_t new_owner,
                               const char* site, uint64_t duration_ms) {
    BatonEvent ev{};
    ev.ms = now_ms();
    ev.owner = new_owner;
    ev.prev_owner = prev_owner;
    ev.site = site;
    ev.duration_ms = duration_ms;
    uint32_t idx = g_baton_event_idx.fetch_add(1, std::memory_order_relaxed) & (kBatonEventRing - 1);
    g_baton_events[idx] = ev;

    const uint32_t n = g_baton_event_log_n.fetch_add(1, std::memory_order_relaxed);
    if (n < 8 || (n & 63) == 0) {
        const uint32_t owner_tid = baton_ptr_guest_id(new_owner);
        const uint32_t prev_tid = baton_ptr_guest_id(prev_owner);
        const PTR(OSThread) caller_ptr = ultramodern::this_thread();
        uint32_t caller_tid = 0;  // 0 = host caller without guest context
        if (caller_ptr != NULLPTR) {
            uint8_t* rdram = recomp_runtime_get_rdram();
            if (rdram != nullptr) {
                caller_tid = (uint32_t)TO_PTR(OSThread, caller_ptr)->id;
            }
        }
        psr_trace_now("[baton] ev owner=0x%08X(owner_tid=%u) prev=0x%08X(prev_tid=%u) "
                      "site=%s dur=%llums caller_tid=%u",
                      (unsigned)new_owner, (unsigned)owner_tid,
                      (unsigned)prev_owner, (unsigned)prev_tid, site,
                      (unsigned long long)duration_ms, (unsigned)caller_tid);
    }
}

static int32_t baton_self() {
    // this_thread() is the thread_local guest pointer; no rdram needed.
    return (int32_t)ultramodern::this_thread();
}

// QA HIGH (lote 6.M): release by CAS, never a blind store. There are now THREE
// releasers (guest handoff, monitor pump, the waiting thrower) and a store would
// erase an owner that claimed in between.
static void baton_release_owned_by(int32_t owner) {
    if (owner == 0) {
        return;
    }
    int32_t expected = owner;
    (void)__atomic_compare_exchange_n(&g_baton_owner, &expected, 0, false,
                                      __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    const uint64_t now = now_ms();
    const uint64_t acquired = g_baton_acquired_ms.load(std::memory_order_relaxed);
    const uint64_t dur = (acquired != 0 && now >= acquired) ? (now - acquired) : 0;
    g_baton_acquired_ms.store(0, std::memory_order_relaxed);
    baton_event_record(owner, 0, "release", dur);
}

// Guest handoff: give up MY claim (the thread that is handing the CPU over).
static void baton_release() {
    baton_release_owned_by(baton_self());
}

// A2 (lote 6.M): the claim RETRIES instead of stealing. The handoff protocol
// releases the baton BEFORE signalling, so a healthy wait lasts microseconds; the
// old code took the baton by force on the first failure ("take it anyway"), which
// desynchronised the owner permanently: after ONE breach every later handoff saw a
// foreign owner and logged again — the 17k VIOLATIONs of run #13, all cascading
// from that design.
//
// Now:
//   * CAS 0 -> me wins immediately (the normal case);
//   * a foreign owner means "wait for it" — sched_yield and retry. This is NOT a
//     violation and is reported separately ("[baton] wait"), rate-limited;
//   * only a stale/leaked owner survives kBatonMaxClaimSpins; THAT is the real
//     breach, so it is what the VIOLATION line and counter record, and the claim
//     takes the baton so the guest can move (documented escape hatch).
constexpr int kBatonMaxClaimSpins = 20000;  // ~tens of ms of sched_yield
static int g_baton_waits = 0;               // constant-init; slow claims seen

static void baton_claim(const char* site) {
    const int32_t me = baton_self();
    if (me == 0) {
        return;  // primordial/host thread: not part of the guest baton
    }
    for (int spins = 0; ; ++spins) {
        int32_t expected = 0;
        if (__atomic_compare_exchange_n(&g_baton_owner, &expected, me, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            const uint64_t now = now_ms();
            baton_event_record(expected, me, site,
                               (g_baton_acquired_ms.load(std::memory_order_relaxed) != 0 &&
                                now >= g_baton_acquired_ms.load(std::memory_order_relaxed))
                                   ? (now - g_baton_acquired_ms.load(std::memory_order_relaxed))
                                   : 0);
            g_baton_acquired_ms.store(now, std::memory_order_relaxed);
            return;  // acquired
        }
        if (expected == me) {
            return;  // same thread re-claiming (wait_for_resumed then body entry)
        }
        if (spins >= kBatonMaxClaimSpins) {
            const int n = __atomic_add_fetch(&g_baton_violations, 1, __ATOMIC_RELAXED);
            if (n <= 32 || (n & 255) == 0) {
                psr_trace_now("[baton] VIOLATION owner=%08x new=%08x site=%s spins=%d "
                              "count=%d (owner never released)",
                              (unsigned)expected, (unsigned)me, site, spins, n);
            }
            __atomic_store_n(&g_baton_owner, me, __ATOMIC_RELEASE);
            return;
        }
        if (spins == 4096) {
            const int w = __atomic_add_fetch(&g_baton_waits, 1, __ATOMIC_RELAXED);
            if (w <= 16 || (w & 255) == 0) {
                psr_trace_now("[baton] wait owner=%08x new=%08x site=%s spins=%d count=%d",
                              (unsigned)expected, (unsigned)me, site, spins, w);
            }
        }
        sched_yield();
    }
}

// ── Monitor pump (lote 6.M) — PRIMARY delivery when all guests park ──────────
// The delivery model is push-only on the producer side (host threads enqueue into
// external_messages) and pull-only on the guest side (os*Mesg / the tick drain
// it). When the last guest thread parks, the puller disappears and the message
// that would wake it sits in the host queue forever. The scheduler monitor is
// the one host thread that keeps running, so it IS the pump: the run_next_thread
// waiter-bomb was removed, so every parked thread now parks on its own condvar
// and this monitor tick is what delivers the next runnable thread — the mechanism,
// not a backstop.
//
// It uses the SAME baton as the guest threads — claim by CAS from 0, never by
// stealing — so it can never step on a live owner: if a guest holds the baton
// the claim fails and the tick is skipped. The token is a fixed sentinel
// (0xB0B0B0B0) because guest OSThread pointers live in 0x8xxxxxxx; the log can
// therefore read "monitor" unambiguously.
//
// Residual window, documented: the guest releases the baton *before* signalling
// the target and the target claims *after* it resumes, so owner==0 for a few
// microseconds during a handoff. If the monitor claims inside that window the
// resuming thread's claim reports a baton VIOLATION (the counter catches it) and
// the monitor's release CAS fails safely instead of clearing a live owner.
constexpr int32_t kMonitorBatonToken = (int32_t)0xB0B0B0B0;

void resume_thread(RDRAM_ARG OSThread* t);  // defined below (releases the baton + signals)

extern "C" uint32_t ultramodern_baton_owner_value(void) {
    return (uint32_t)__atomic_load_n(&g_baton_owner, __ATOMIC_RELAXED);
}

// 3F-A (freeze forensics): current baton hold duration in ms, 0 = free.
// Read-only diagnostic accessor for the holder-side self-dump hooks (the
// lookup-miss trampoline and the interpreter loop). The holder reads this to
// decide whether IT is the long-hold owner and should snapshot its own guest
// registers — self-inspection, no cross-thread ctx access anywhere.
extern "C" uint64_t ultramodern_baton_current_hold_ms(void) {
    if (__atomic_load_n(&g_baton_owner, __ATOMIC_RELAXED) == 0) {
        return 0;
    }
    const uint64_t acquired = g_baton_acquired_ms.load(std::memory_order_relaxed);
    if (acquired == 0) {
        return 0;
    }
    const uint64_t now = now_ms();
    return (now > acquired) ? (now - acquired) : 0;
}

// T1: cumulative context switches, for the 5 s [perf] line (scheduler_tick).
extern "C" uint64_t ultramodern_switch_count(void) {
    return (uint64_t)__atomic_load_n(&g_switch_count, __ATOMIC_RELAXED);
}

// 0 = baton busy (nothing done), 1 = delivered and woke a thread, 2 = drained
// but nothing was runnable.
extern "C" int ultramodern_monitor_pump(RDRAM_ARG1) {
    int32_t expected = 0;
    if (!__atomic_compare_exchange_n(&g_baton_owner, &expected, kMonitorBatonToken, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    // Owning the baton: turn one queued host message into do_send(), which pops
    // the parked receiver off mq->blocked_on_recv and queues it to run.
    ultramodern::wait_for_external_message_timed(rdram, 0);

    // QA MEDIUM: thread_queue_pop can return NULLPTR; TO_PTR(NULLPTR) would
    // dereference rdram[0x80000000]. Check before converting.
    OSThread* target = nullptr;
    while (!ultramodern::thread_queue_empty(PASS_RDRAM ultramodern::running_queue)) {
        PTR(OSThread) next = ultramodern::thread_queue_pop(PASS_RDRAM ultramodern::running_queue);
        if (next == NULLPTR) {
            break;
        }
        OSThread* t = TO_PTR(OSThread, next);
        if (t->context != nullptr) {
            target = t;
            break;
        }
        // Destroyed while queued: drop it and look at the next one.
    }
    // Release BEFORE signalling — same order as every guest handoff (the woken
    // thread claims on resume, and its claim must find the baton free). The
    // monitor releases ITS OWN token, not whatever happens to be there.
    baton_release_owned_by(kMonitorBatonToken);
    if (target != nullptr) {
        ultramodern::scheduler_trace_mark(PASS_RDRAM 122, NULLPTR, NULLPTR);
        target->context->running.signal();
        return 1;
    }
    return 2;
}

// wait() until the baton is actually taken.
// QA-6L-01: the retry is BOUNDED. Retrying is safe (a failed wait restores the
// semaphore count, so no token is consumed), but an unbounded retry turns a
// broken semaphore into a silent HANG — no ring dump, no crash handler — which
// is worse than the concurrent execution it was meant to replace. On exhaustion
// the line below runs first and then abort() fires our SIGABRT handler, which
// dumps the ring tail and the stack, so the trace names the site that stalled.
//
// ⚠ ON ORBIS THIS WHOLE FAILURE BRANCH COMPILES AWAY, by design of the patch
// below: the __ORBIS__ Semaphore::wait() is a mutex+condvar wait that cannot
// return false, so the compiler proves the retry loop unreachable and drops it
// (verified: the "[thrw] handoff ABORT" string is absent from the Orbis binary,
// present on desktop builds). That is correct — the failure it guarded against
// was sem_t returning EINVAL, and sem_t is no longer used. The remaining failure
// mode on this platform is a HANG inside the mutex/condvar (lost wakeup or
// deadlock), which no retry limit can observe; it would need a watchdog thread.
//
// ⚠ Also NOT covered (non-Orbis only): details::Semaphore::signal() spins as
// `while (sem_post(&m_sema) == -1);` (lightweightsemaphore.h) with no log and no
// bound on the sem_t platforms. The Orbis shim's signal() is mutex-based and
// does not spin at all.
constexpr int kHandoffMaxAttempts = 5000;
static void handoff_wait(moodycamel::LightweightSemaphore& sem, const char* site) {
    for (int attempt = 0; ; ++attempt) {
        if (sem.wait()) {
            return;
        }
        const int err = errno;
        const int n = __atomic_add_fetch(&g_handoff_false, 1, __ATOMIC_RELAXED);
        if (n <= 32 || (n & 1023) == 0) {
            psr_trace_now("[thrw] handoff wait false: site=%s attempt=%d errno=%d count=%d "
                          "(baton NOT taken - retrying)", site, attempt, err, n);
        }
        if (attempt + 1 >= kHandoffMaxAttempts) {
            psr_trace_now("[thrw] handoff ABORT: site=%s attempts=%d errno=%d count=%d "
                          "- the baton was never taken; aborting so the crash handler "
                          "dumps ring+stack", site, attempt + 1, err, n);
            std::abort();
        }
        sched_yield();
    }
}

// Last N libultra/OS events from the always-on ring (ultra_trace.hpp). Recorded
// continuously from process start, so at the throw this answers "what did the
// parked threads last do?" without arming anything.
static void dump_ultra_trace_tail(int max_events) {
    const uint64_t widx = recomp_ultra_trace_write_idx();
    const uint64_t first = widx > (uint64_t)max_events ? widx - (uint64_t)max_events : 0;
    psr_trace_now("[ring] ultra_trace: %llu events total, dumping %llu..%llu",
                  (unsigned long long)widx, (unsigned long long)first, (unsigned long long)widx);
    for (uint64_t i = first; i < widx; ++i) {
        recomp_ultra_trace_event ev{};
        const int fresh = recomp_ultra_trace_get(i, &ev);
        psr_trace_now("[ring] #%llu %llums t%u %s pc=%08x a0=%08x a1=%08x%s",
                      (unsigned long long)ev.seq, (unsigned long long)ev.ms,
                      (unsigned)ev.thread_id, ev.name,
                      (unsigned)ev.pc, (unsigned)ev.a0, (unsigned)ev.a1,
                      fresh ? "" : " (stale)");
    }
}
#endif

// One throw site for "no runnable threads", used by the desktop path (fail-closed)
// and by the Orbis fallbacks (structural failure while waiting). Under __ORBIS__ it
// stores the full census + ring tail first, because this is the only place that
// knows the queue is empty.
[[noreturn]] static void no_runnable_throw(RDRAM_ARG1);
[[noreturn]] static void no_runnable_throw(RDRAM_ARG1) {
#if defined(__ORBIS__)
    {
        OSThread* blocked = (ultramodern::this_thread() != NULLPTR)
                                ? TO_PTR(OSThread, ultramodern::this_thread())
                                : nullptr;
        const int occurrence = __atomic_add_fetch(&g_no_runnable_count, 1, __ATOMIC_RELAXED);
        // RAW counters only (QA-6L-03): no derived identity is evaluated here,
        // because it has known exceptions (destroyed_before_start, stop_self,
        // a thread started twice). See the census comment at the top.
        psr_trace_now("[thr] THROW NoRunnable #%d blocked_thread=%d pri=%d state=%d "
                      "queue=%08x queued=0 created=%d started=%d exited=%d "
                      "destroyed_before_start=%d stop_self=%d "
                      "parked_recv=%d self_parked=%d "
                      "baton_owner=%08x baton_violations=%d handoff_false=%d",
                      occurrence,
                      blocked ? blocked->id : -1,
                      blocked ? (int)blocked->priority : -1,
                      blocked ? (int)blocked->state : -1,
                      blocked ? (uint32_t)blocked->queue : 0u,
                      g_thr_created, g_thr_started, g_thr_exited,
                      g_thr_destroyed_before_start, g_thr_stop_self,
                      psr_guest_blocked_on_recv(), psr_guest_self_parked_on_recv(),
                      (unsigned)__atomic_load_n(&g_baton_owner, __ATOMIC_RELAXED),
                      __atomic_load_n(&g_baton_violations, __ATOMIC_RELAXED),
                      __atomic_load_n(&g_handoff_false, __ATOMIC_RELAXED));
        dump_ultra_trace_tail(32);
    }
#endif
    throw std::runtime_error("No runnable threads remain!\n");
}

thread_local bool is_main_thread = false;
// True for threads that belong to the emulated game: the initial start thread and any created via osCreateThread.
thread_local bool is_game_thread = false;
thread_local PTR(OSThread) thread_self = NULLPTR;

void ultramodern::set_main_thread() {
    ::is_game_thread = true;
    is_main_thread = true;
}

bool ultramodern::is_game_thread() {
    return ::is_game_thread;
}

#if 0
int main(int argc, char** argv) {
    ultramodern::set_main_thread();

    bootproc();
}
#endif

#if 1
void run_thread_function(uint8_t* rdram, uint64_t addr, uint64_t sp, uint64_t arg);
#else
#define run_thread_function(func, sp, arg) func(arg)
#endif

#if defined(_WIN32)
void ultramodern::set_native_thread_name(const std::string& name) {
    // Win32 expects a wide string for the debugger-visible thread description.
    std::wstring wide_name(name.begin(), name.end());
    SetThreadDescription(GetCurrentThread(), wide_name.c_str());
}

void ultramodern::set_native_thread_priority(ThreadPriority pri) {
    // Translate the engine's priority enum into a Win32 thread-priority level. The
    // actual SetThreadPriority call is intentionally left disabled below; the mapping
    // is retained so it can be re-enabled without rework.
    int win32_priority;
    switch (pri) {
        case ThreadPriority::Low:      win32_priority = THREAD_PRIORITY_BELOW_NORMAL;  break;
        case ThreadPriority::Normal:   win32_priority = THREAD_PRIORITY_NORMAL;        break;
        case ThreadPriority::High:     win32_priority = THREAD_PRIORITY_ABOVE_NORMAL;  break;
        case ThreadPriority::VeryHigh: win32_priority = THREAD_PRIORITY_HIGHEST;       break;
        case ThreadPriority::Critical: win32_priority = THREAD_PRIORITY_TIME_CRITICAL; break;
        default:
            throw std::runtime_error("Invalid thread priority!");
    }
    (void)win32_priority;
    // SetThreadPriority(GetCurrentThread(), win32_priority);
}
#elif defined(__linux__)
#include <sys/prctl.h>

void ultramodern::set_native_thread_name(const std::string& name) {
    if (name.length() > 15) {
        // Linux only accepts up to 16 characters including the null terminator for a thread name.
        debug_printf("[Thread] The thread name '%s' will be truncated to 15 characters", name.c_str());
    }

    prctl(PR_SET_NAME, name.c_str());
}

void ultramodern::set_native_thread_priority(ThreadPriority pri) {
    // TODO linux thread priority
}
#elif defined(PSR_PLATFORM_PS4)
#include <pthread.h>
#include <orbis/libkernel.h>

void ultramodern::set_native_thread_name(const std::string& name) {
    const int result = pthread_set_name_np(pthread_self(), name.c_str());
    if (result != 0) {
        debug_printf("[Thread] pthread_set_name_np failed: %d\n", result);
    }
}

// The Orbis kernel schedules by priority: 256 (highest) .. 767 (lowest), and a
// new thread starts at 700. Before this, the PS4 port was a no-op here, so the
// VI thread that asks for Critical ran at the default and lost the race with
// everything else — one of the ways every guest thread ends up parked
// ("No runnable threads remain!"). Mapping taken from the Conker-PS4 port
// (same N64Recomp+RT64+RADV stack), measured on hardware:
//   Low=720, Normal=700, High=660, VeryHigh=640, Critical=620.
// scePthreadSetprio is declared by the bundle's orbis/libkernel.h (line 683) and
// exists in the import library this link uses (libkernel.so:0xf238, checked with
// llvm-nm-18) — no hand-written prototype, no invented NID.
void ultramodern::set_native_thread_priority(ThreadPriority pri) {
    int native = 700;  // ThreadPriority::Normal, and the kernel's own default
    switch (pri) {
        case ThreadPriority::Low:      native = 720; break;
        case ThreadPriority::Normal:   native = 700; break;
        case ThreadPriority::High:     native = 660; break;
        case ThreadPriority::VeryHigh: native = 640; break;
        case ThreadPriority::Critical: native = 620; break;
    }

    // constant-init on purpose: a function-local static with a dynamic
    // initializer needs a guard, and this libc++abi's guard aborts when first
    // acquired from a freshly created pthread (see ps4_trace.hpp).
    static int traced = 0;
    const bool first = __atomic_exchange_n(&traced, 1, __ATOMIC_RELAXED) == 0;

    const int rc = scePthreadSetprio(pthread_self(), native);
    if (first) {
        psr_trace("[thr] prio map first call: pri=%d -> %d rc=%d", (int)pri, native, rc);
    }
    else if (rc != 0) {
        debug_printf("[Thread] scePthreadSetprio(%d) failed: %d\n", native, rc);
    }
}
#elif defined(__APPLE__)
void ultramodern::set_native_thread_name(const std::string& name) {
    if (name.length() > 15) {
        // Macs seem to only accept up to 16 characters including the null terminator for a thread name.
        debug_printf("[Thread] The thread name '%s' will be truncated to 15 characters", name.c_str());
    }

    pthread_setname_np(name.c_str());
}

void ultramodern::set_native_thread_priority(ThreadPriority pri) {}
#endif

void wait_for_resumed(RDRAM_ARG UltraThreadContext* thread_context) {
    ultramodern::scheduler_trace_mark(PASS_RDRAM 120, NULLPTR, ultramodern::this_thread());
#ifdef N64_COSIM
    ultramodern_cosim_scheduler_handoff_end();
#endif
    // QA C6: never continue without the baton. wait() returning false used to be
    // ignored, which let this thread run guest code while the one it was supposed
    // to wait for also ran.
#if defined(__ORBIS__)
    handoff_wait(thread_context->running, "resume");
#else
    thread_context->running.wait();
#endif
    ultramodern::scheduler_trace_mark(PASS_RDRAM 121, NULLPTR, ultramodern::this_thread());
    // Once woken, the running OSThread may no longer own the context we blocked on: a
    // replacement or a destroy can swap it out while we sleep. In that case re-enter the
    // destroy path from our own context so the cleanup actually runs.
    if (TO_PTR(OSThread, ultramodern::this_thread())->context != thread_context) {
        osDestroyThread(PASS_RDRAM NULLPTR);
    }
#if defined(__ORBIS__)
    // Claimed after the destroy check: a thread woken only to die must not take
    // the baton on its way out.
    baton_claim("resume");
#endif
    {
#ifdef N64_COSIM
        ultramodern::CosimSchedulerMutation cosim_mutation;
#endif
        TO_PTR(OSThread, ultramodern::this_thread())->state = OSThreadState::RUNNING;
    }
    // Stamp the "last context switch into a game thread" timestamp.
    // The scheduler_tick monitor compares now() against this to decide
    // whether the currently-running game thread is hogging the CPU.
    ultramodern::record_context_switch();
}

void resume_thread(RDRAM_ARG OSThread* t) {
    debug_printf("[Thread] Waking thread %d\n", t->id);
    ultramodern::scheduler_trace_mark(PASS_RDRAM 122, NULLPTR, NULLPTR);
#if defined(__ORBIS__)
    // Release BEFORE signalling: the target can be executing guest code before
    // this thread reaches wait_for_resumed(), so a later release would be too
    // late and the detector would (correctly) report two owners.
    baton_release();
#endif
    t->context->running.signal();
}

void run_next_thread(RDRAM_ARG1) {
    ultramodern::scheduler_trace_mark(PASS_RDRAM 123, ultramodern::running_queue, NULLPTR);
#if defined(__ORBIS__)
    // ── All guests parked: hand delivery to the monitor pump (lote 6.M) ───────
    // run_next_thread is called SYNCHRONOUSLY by the last thread that parks, so
    // the throw below used to fire before any 50 ms monitor tick could run.
    //
    // The OLD fix held the baton here and slept in a 100 ms
    // wait_for_external_message_timed() loop (the "waiter-bomb"): while it slept,
    // every thread woken to resume spun up to 20000 sched_yields against the held
    // baton (the VIOLATIONs "owner never released", each costing tens of ms) and
    // then took it by force — that was the real slow-down, not the interpreter,
    // and the baton was never actually free for the pump.
    //
    // Now: give the baton back and RETURN; the caller falls into
    // wait_for_resumed() and the thread is STATIONARILY parked (no active wait,
    // no spin, no watchdog). The scheduler monitor pump (50 ms tick,
    // ultramodern_monitor_pump) is the PRIMARY delivery mechanism: it claims the
    // free baton, drains the host external queue (do_send -> schedule_running_thread
    // queues the parked receiver) and signals that thread's context; it wakes,
    // reclaims the baton and runs. VI coalescing absorbs the <=50 ms latency.
    //
    // Fallback (documented): if the pump never delivers (no host post ever), every
    // guest stays parked forever — the "game waiting for an event that never
    // comes" state. Idle, not a crash: no CE-34878-0; the user closes the game.
    if (ultramodern::thread_queue_empty(PASS_RDRAM ultramodern::running_queue)) {
        ultramodern::scheduler_trace_mark(PASS_RDRAM 124, ultramodern::running_queue, NULLPTR);
        OSThread* self = (ultramodern::this_thread() != NULLPTR)
                             ? TO_PTR(OSThread, ultramodern::this_thread())
                             : nullptr;
        // Structural failure: without an identity there is nothing to wait on.
        if (self == nullptr) {
            no_runnable_throw(PASS_RDRAM1);
        }
        // P-01/N-01 (QA HIGH): a thread that has ALREADY cleared its own context
        // is ending its body (run_game_thread tail). That is not a destroy, and
        // re-entering osDestroyThread(NULLPTR) here threw thread_terminated with
        // no handler above it (the tail call is outside the body's try) =>
        // std::terminate.
        //
        // N-01: this thread still OWNS THE BATON. Returning without releasing it
        // froze the whole process silently: cleanup_thread/exit do not touch the
        // baton, and the monitor pump only acts when owner == 0. Release our own
        // claim first (the owner IS this thread — the release is a CAS on that
        // pointer), then return so the caller runs its normal end-of-body path.
        // With the baton free again, the monitor pump delivers whoever is still
        // parked (that was only claimed, not true, before).
        if (self->context == nullptr) {
            baton_release();
            return;
        }
        if (__atomic_exchange_n(&g_empty_wait_announced, 1, __ATOMIC_RELAXED) == 0) {
            psr_trace_now("[sched] all guests parked - the monitor pump owns delivery "
                          "now (thread=%d parked_recv=%u)",
                          self->id, (unsigned)psr_guest_blocked_on_recv());
        }
        // Free the baton for the monitor pump, then return: run_next_thread_and_wait
        // falls into wait_for_resumed() and this thread parks on its own condvar.
        // The pump drains host posts and signals the parked receiver (see the
        // monitor pump above); no active wait / watchdog here.
        baton_release();
        return;
    }
#else
    if (ultramodern::thread_queue_empty(PASS_RDRAM ultramodern::running_queue)) {
        ultramodern::scheduler_trace_mark(PASS_RDRAM 124, ultramodern::running_queue, NULLPTR);
        no_runnable_throw(PASS_RDRAM1);
    }
#endif

    PTR(OSThread) to_run_ = ultramodern::thread_queue_pop(PASS_RDRAM ultramodern::running_queue);
    OSThread* to_run = TO_PTR(OSThread, to_run_);
    ultramodern::scheduler_trace_mark(PASS_RDRAM 125, ultramodern::running_queue, to_run_);
#if defined(__ORBIS__)
    psr_trace("[thr] next=%d", to_run->id);
    // P-05c: a progress marker independent of the delivery path, so a run shows the
    // game still advancing (context switches) even between [vi] deliveries.
    const int switches = __atomic_add_fetch(&g_switch_count, 1, __ATOMIC_RELAXED);
    if ((switches & 255) == 0) {
        psr_trace_now("[sched] progress: switches=%d (last thread=%d)", switches, to_run->id);
    }
#endif
    debug_printf("[Scheduling] Handing control to thread %d\n", to_run->id);
#if defined(__ORBIS__)
    baton_release();  // released before the target can run (see resume_thread)
#endif
    to_run->context->running.signal();
}

void ultramodern::run_next_thread_and_wait(RDRAM_ARG1) {
    UltraThreadContext* caller_ctx = TO_PTR(OSThread, thread_self)->context;
    ultramodern::scheduler_trace_mark(PASS_RDRAM 126, ultramodern::running_queue, ultramodern::this_thread());
    run_next_thread(PASS_RDRAM1);
    wait_for_resumed(PASS_RDRAM caller_ctx);
    ultramodern::scheduler_trace_mark(PASS_RDRAM 127, ultramodern::running_queue, ultramodern::this_thread());
}

void ultramodern::resume_thread_and_wait(RDRAM_ARG OSThread *t) {
    UltraThreadContext* caller_ctx = TO_PTR(OSThread, thread_self)->context;
    ultramodern::scheduler_trace_mark(PASS_RDRAM 112, ultramodern::running_queue, ultramodern::this_thread());
    resume_thread(PASS_RDRAM t);
    wait_for_resumed(PASS_RDRAM caller_ctx);
    ultramodern::scheduler_trace_mark(PASS_RDRAM 113, ultramodern::running_queue, ultramodern::this_thread());
}

static void run_game_thread(RDRAM_ARG PTR(OSThread) self_, PTR(thread_func_t) entrypoint, PTR(void) arg, UltraThreadContext* ctx) {
    OSThread* self = TO_PTR(OSThread, self_);
    debug_printf("[Thread] Thread created: %d\n", self->id);
#if defined(__ORBIS__)
    psr_trace_now("[thr] host created id=%d pri=%d", self->id, self->priority);
#endif

    // Publish our identity into thread-local state before anything the scheduler can observe.
    thread_self = self_;
    is_game_thread = true;

    // Set the thread name
    ultramodern::set_native_thread_name(ultramodern::threads::get_game_thread_name(self));
    ultramodern::set_native_thread_priority(ultramodern::ThreadPriority::High);

    // Report that setup is done so osCreateThread can return to its caller.
    ctx->initialized.signal();

    debug_printf("[Thread] Thread waiting to be started: %d\n", self->id);

    // Park here until this context is signalled (by osStartThread, or by a destroy).
    try {
        wait_for_resumed(PASS_RDRAM ctx);
    } catch (ultramodern::thread_terminated&) {
    }

    // Only run the body if we're still the live context for this OSThread; a destroy that
    // arrived while we were parked clears it.
    if (self->context == ctx) {
#if defined(__ORBIS__)
        psr_trace_now("[thr] body enter id=%d", self->id);
        baton_claim("entry");
#else
        debug_printf("[Thread] Thread started: %d\n", self->id);
#endif
        try {
            // Hand off to the recompiled entrypoint with the supplied argument.
            run_thread_function(PASS_RDRAM entrypoint, self->sp, arg);
        } catch (ultramodern::thread_terminated&) {
        }
    }
    else {
        debug_printf("[Thread] Thread destroyed before being started: %d\n", self->id);
#if defined(__ORBIS__)
        // QA-6L-02: this path must NOT touch the baton. The destroy check in
        // wait_for_resumed throws thread_terminated BEFORE the claim, so this
        // thread never owned it; releasing here would wipe the owner of the
        // destroyer, which is still executing (osDestroyThread does not hand the
        // baton over). The previous release here was a false negative generator.
        // If the thread *had* been running when it was destroyed, the owner stays
        // pointing at it and the next claim reports the anomaly instead of
        // hiding it.
        __atomic_add_fetch(&g_thr_destroyed_before_start, 1, __ATOMIC_RELAXED);
#endif
    }

    // If the body returned (or terminated) without the context having been swapped out
    // from under us, this thread ended on its own: drop our context and let the scheduler
    // advance to the next runnable thread.
    if (self->context == ctx) {
        self->context = nullptr;
#if defined(__ORBIS__)
        // P-01 (QA HIGH): this call is OUTSIDE the body's try/catch, so anything
        // it throws used to escape run_game_thread with no handler above it and
        // hit std::terminate. The waiter now returns instead of throwing when it
        // sees a cleared context, but keep the catch as a hard stop: a thread that
        // is ending must always reach cleanup_thread() below.
        try {
            run_next_thread(PASS_RDRAM1);
        }
        catch (ultramodern::thread_terminated&) {
            // End of body: nothing to hand off to.
        }
        catch (const std::runtime_error& err) {
            // Fail-closed path (no runnable threads / idle watchdog): the census and
            // ring tail are already in the trace; terminate is the documented dest.
            psr_trace_now("[thr] end-of-body NoRunnable: %s (thread=%d)", err.what(), self->id);
            throw;
        }
#else
        run_next_thread(PASS_RDRAM1);
#endif
    }

#if defined(__ORBIS__)
    __atomic_add_fetch(&g_thr_exited, 1, __ATOMIC_RELAXED);
#endif
    // Hand the context to the cleaner thread for join + delete.
    ultramodern::cleanup_thread(ctx);
}

extern "C" void osStartThread(RDRAM_ARG PTR(OSThread) t_) {
    OSThread* t = TO_PTR(OSThread, t_);
    debug_printf("[os] Start Thread %d\n", t->id);
#if defined(__ORBIS__)
    __atomic_add_fetch(&g_thr_started, 1, __ATOMIC_RELAXED);
    psr_trace_now("[thr] start id=%d in_game=%d", t->id, thread_self != NULLPTR ? 1 : 0);
#endif

    if (thread_self) {
        // Invoked from inside a game thread: enqueue and let the scheduler decide.
        ultramodern::schedule_running_thread(PASS_RDRAM t_);
        ultramodern::check_running_queue(PASS_RDRAM1);
    }
    else {
        // Invoked from outside the game (the initial start): wake the thread directly.
        {
#ifdef N64_COSIM
            ultramodern::CosimSchedulerMutation cosim_mutation;
#endif
            t->state = OSThreadState::QUEUED;
        }
        resume_thread(PASS_RDRAM t);
        //throw ultramodern::thread_terminated{};
    }
}

extern "C" void osCreateThread(RDRAM_ARG PTR(OSThread) t_, OSId id, PTR(thread_func_t) entrypoint, PTR(void) arg, PTR(void) sp, OSPri pri) {
    debug_printf("[os] Create Thread %d\n", id);
#if defined(__ORBIS__)
    __atomic_add_fetch(&g_thr_created, 1, __ATOMIC_RELAXED);
    // QA-6L-06: these four lines are the evidence that the handoff invariant
    // holds (or not), so they must not disappear when the psr_trace budget is
    // spent. They are bounded by the number of threads, so uncapped is safe;
    // "[thr] next=" stays budgeted because it is per context switch.
    psr_trace_now("[thr] create id=%d pri=%d", id, pri);
#endif
    OSThread *t = TO_PTR(OSThread, t_);

    {
#ifdef N64_COSIM
        ultramodern::CosimSchedulerMutation cosim_mutation;
#endif
        t->next = NULLPTR;
        t->queue = NULLPTR;
        t->priority = pri;
        t->id = id;
        t->state = OSThreadState::STOPPED;
        t->sp = sp - 0x10; // Set up the first stack frame
    }

    // Launch the host thread; it parks itself immediately (see run_game_thread) and waits
    // to be started. The context is passed in as an argument so a later clear of t->context
    // can't race the thread reading its own context.
    UltraThreadContext* ctx = new UltraThreadContext{};
    t->context = ctx;
    ctx->host_thread = std::thread{run_game_thread, PASS_RDRAM t_, entrypoint, arg, t->context};

    // Block until the host thread reports it has initialized.
    // QA C6: same rule as every other handoff — a false from wait() must not let
    // the creator proceed as if the child were ready.
#if defined(__ORBIS__)
    handoff_wait(ctx->initialized, "init");
#else
    ctx->initialized.wait();
#endif
    debug_printf("[os] Thread %d is ready to be started\n", t->id);
}

extern "C" void osStopThread(RDRAM_ARG PTR(OSThread) t_) {
    if (t_ == NULLPTR) {
        t_ = thread_self;
    }
    // The only supported case is a thread stopping itself (arg null or thread_self).
    if (t_ == thread_self) {
#if defined(__ORBIS__)
        // QA-6L-03: this park is alive but NOT in parked_recv (it never enters
        // do_recv), so the census counts it separately.
        __atomic_add_fetch(&g_thr_stop_self, 1, __ATOMIC_RELAXED);
#endif
        ultramodern::run_next_thread_and_wait(PASS_RDRAM1);
    }
    else {
        assert(false);
    }
}

extern "C" void osDestroyThread(RDRAM_ARG PTR(OSThread) t_) {
    if (t_ == NULLPTR) {
        t_ = thread_self;
    }
    OSThread* t = TO_PTR(OSThread, t_);
    // A thread destroying itself (arg null or thread_self) unwinds via the termination exception.
    if (t_ == thread_self) {
        throw ultramodern::thread_terminated{};
    }
    // Destroying another thread: detach it from whatever queue currently holds it.
    if (t->state != OSThreadState::STOPPED) {
        ultramodern::thread_queue_remove(PASS_RDRAM t->queue, t_);
    }
    // Clear the context (guarding against a double destroy) then wake the thread; it will
    // see the cleared context on resume and terminate itself instead of running.
    UltraThreadContext* target_ctx = t->context;
    if (target_ctx != nullptr) {
        t->context = nullptr;
        target_ctx->running.signal();
    }
}

extern "C" void osSetThreadPri(RDRAM_ARG PTR(OSThread) t_, OSPri pri) {
    if (t_ == NULLPTR) {
        t_ = thread_self;
    }
    OSThread* t = TO_PTR(OSThread, t_);

    if (t->priority != pri) {
        {
#ifdef N64_COSIM
            ultramodern::CosimSchedulerMutation cosim_mutation;
#endif
            t->priority = pri;

            // A thread that is queued somewhere must be re-inserted so the queue order tracks
            // its new priority. The running thread isn't in a queue, so it's skipped.
            if (t_ != ultramodern::this_thread() && t->state != OSThreadState::STOPPED) {
                ultramodern::thread_queue_remove(PASS_RDRAM t->queue, t_);
                ultramodern::thread_queue_insert(PASS_RDRAM t->queue, t_);
            }
        }

        ultramodern::check_running_queue(PASS_RDRAM1);
    }
}

extern "C" OSPri osGetThreadPri(RDRAM_ARG PTR(OSThread) t) {
    if (t == NULLPTR) {
        t = thread_self;
    }
    return TO_PTR(OSThread, t)->priority;
}

extern "C" OSId osGetThreadId(RDRAM_ARG PTR(OSThread) t) {
    if (t == NULLPTR) {
        t = thread_self;
    }
    return TO_PTR(OSThread, t)->id;
}

PTR(OSThread) ultramodern::this_thread() {
    return thread_self;
}

static std::thread thread_cleaner_thread;
static moodycamel::BlockingConcurrentQueue<UltraThreadContext*> deleted_threads{};
extern std::atomic_bool exited;

void thread_cleaner_func() {
    using namespace std::chrono_literals;
    // A thread can't join itself, so completed contexts are funnelled here to be joined and
    // freed from a separate thread.
    while (!exited) {
        UltraThreadContext* to_delete;
        if (deleted_threads.wait_dequeue_timed(to_delete, 10ms)) {
            debug_printf("[Cleanup] Deleting thread context %p\n", to_delete);

            to_delete->host_thread.join();
            delete to_delete;
        }
    }
}

void ultramodern::init_thread_cleanup() {
    thread_cleaner_thread = std::thread{thread_cleaner_func};
}

void ultramodern::cleanup_thread(UltraThreadContext *cur_context) {
    deleted_threads.enqueue(cur_context);
}

void ultramodern::join_thread_cleaner_thread() {
    thread_cleaner_thread.join();
}
