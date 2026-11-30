#ifndef ULTRAMODERN_PS4_TRACE_HPP
#define ULTRAMODERN_PS4_TRACE_HPP

// Boot/scheduler trace for the PS4 port, written through the ONLY logging
// primitive proven to deliver on-device: a dedicated file opened with O_APPEND
// and filled with raw write(2). stdio (fprintf/fputs to stdout/stderr)
// silently drops bytes on this libc even when redirected via freopen/dup2 -
// measured on hardware (gate_log.txt via open+write fills; /data/psr_stderr.log
// via freopen AND dup2 stays 0 bytes).
//
// Cap: boot runs a few hundred scheduler events before the crash; after the
// cap only explicit psr_trace_now() lines (throw paths) get through, so a live
// game cannot flood /data.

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

static inline void emit(const char* buf, size_t n) {
    static int f = ::open("/data/psr_boot_trace.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (f < 0) {
        return;
    }
    (void)::write(f, buf, n);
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
static inline void psr_trace_now(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static inline void psr_trace_now(const char* fmt, ...) {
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

#else  // !__ORBIS__

// Desktop: no-op (the diagnostics there go through the desktop tooling).
static inline void psr_trace(const char*, ...) {}
static inline void psr_trace_now(const char*, ...) {}

#endif  // __ORBIS__

#endif  // ULTRAMODERN_PS4_TRACE_HPP
