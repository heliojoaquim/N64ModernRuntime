#ifndef ULTRAMODERN_PS4_TRACE_HPP
#define ULTRAMODERN_PS4_TRACE_HPP

// Boot/scheduler trace for the PS4 port, written through the ONLY logging
// primitive proven to deliver on-device: a dedicated file opened with O_APPEND
// and filled with raw write(2). stdio (fprintf/fputs to stdout/stderr)
// silently drops bytes on this libc even when redirected via freopen/dup2 -
// measured on hardware (gate_log.txt via open+write fills; /data/psr_stderr.log
// via freopen AND dup2 stays 0 bytes).
//
// Each line is its own open+write+close so that (a) no descriptor state nor
// static guard is needed and (b) the directory entry is published on every
// write (a descriptor left open serves as 0 bytes over FTP).
//
// Cap: boot runs a few hundred scheduler events before the crash; after the
// cap only explicit psr_trace_now() lines (throw paths) get through, so a live
// game cannot flood /data.
//
// ⚠ psr_trace_now is no longer throw-only: the lote-6.M diagnostics use it
// continuously — the 1 Hz "[sched] pc:" line (per-thread guest PC sample, see
// scheduler_tick.cpp) and the [vi]/[baton]/[sched] failure lines, which are
// rate-limited but uncapped by the budget. At ~200 B/line and 1 Hz that is
// ~0.7 MB/h on /data for a game left running, which is deliberate: those lines
// must survive the budget being drained by the high-frequency "[thr] next="
// traffic. psr_trace (budgeted) still carries the per-context-switch lines.

#if defined(__ORBIS__)

#include <fcntl.h>
#include <unistd.h>
#include <cstdio>
#include <stdarg.h>
#include <atomic>

namespace ps4trace {

static inline std::atomic<int>& budget() {
    static std::atomic<int> b{8000};
    return b;
}

// No state at all between lines: each line is one open+write+close.
//
// 1) A function-local `static int f = open(...)` needs a guard variable
//    (__cxa_guard_acquire). On this libc++abi the guard aborts via
//    abort_message when it is first acquired from a freshly created
//    pthread. Measured path (boot test #6): init_events -> std::thread
//    ctor -> pthread_create -> threadTrampoline -> psr_trace_now ->
//    emit -> __cxa_guard_acquire -> InitByteGlobalMutex ->
//    __libcpp_mutex_lock -> syscall -> abort_message -> abort.
// 2) A descriptor that stays open (never closed/fsynced) leaves the
//    directory entry at a stale size: the FTP server then serves the
//    file as 0 bytes even though the data reached the disk. Closing per
//    line publishes the final size on every write.
static inline void emit(const char* buf, size_t n) {
    const int f = ::open("/data/psr_boot_trace.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (f < 0) {
        return;
    }
    (void)::write(f, buf, n);
    (void)::close(f);
}

}  // namespace ps4trace

// Cheap, budget-capped trace: passes through while the budget lasts.
static inline void psr_trace(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static inline void psr_trace(const char* fmt, ...) {
    if (ps4trace::budget().load(std::memory_order_relaxed) <= 0) {
        return;
    }
    ps4trace::budget().fetch_sub(1, std::memory_order_relaxed);
    char buf[240];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if ((size_t)n >= sizeof(buf) - 1) {
        n = (int)sizeof(buf) - 2;
    }
    buf[n] = '\n';
    ps4trace::emit(buf, (size_t)n + 1);
}

// Uncapped variant for failure paths that must always be recorded.
// 512 bytes so failure text (e.g. init_saving's exception message) keeps the
// room the old per-call-site [boot] buffers had.
static inline void psr_trace_now(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static inline void psr_trace_now(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if ((size_t)n >= sizeof(buf) - 1) {
        n = (int)sizeof(buf) - 2;
    }
    buf[n] = '\n';
    ps4trace::emit(buf, (size_t)n + 1);
}

#else  // !__ORBIS__

// Desktop: no-op (the diagnostics there go through the desktop tooling).
static inline void psr_trace(const char*, ...) {}
static inline void psr_trace_now(const char*, ...) {}

#endif  // __ORBIS__

#endif  // ULTRAMODERN_PS4_TRACE_HPP
