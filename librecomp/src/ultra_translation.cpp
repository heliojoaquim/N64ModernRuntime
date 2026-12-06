// N64ModernRuntime — modifications in this file by Matthew Stanley
// (mstan fork). Per GPL-3.0 §5(a), changes are noted below; original
// file copyright remains with the original authors. See COPYING.
//
// Modified 2026 by Matthew Stanley:
//   - Framework-level libultra-call ring instrumentation
//     (LIBRECOMP_ULTRA_TRACE) at libultra translation entry points
//     for runner-side boot sequencing diagnostics.
//
// Copyright (c) 2026 Matthew Stanley
//
// ---------------------------------------------------------------------

#include <atomic>
#include <memory>
#include <ultramodern/ultra64.h>
#include <ultramodern/ultramodern.hpp>
#include <ultramodern/scheduler_tick.hpp>
#include <ultramodern/ps4_trace.hpp>
#include "recomp.h"
#include "librecomp/ultra_trace.hpp"

using ultramodern::now_ms;

extern "C" void osInitialize_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osInitialize();
}

extern "C" void __osInitialize_common_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osInitialize();
}

extern "C" void osCreateThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osCreateThread(rdram, (int32_t)ctx->r4, (OSId)ctx->r5, (int32_t)ctx->r6, (int32_t)ctx->r7,
        (int32_t)MEM_W(0x10, ctx->r29), (OSPri)MEM_W(0x14, ctx->r29));
}

extern "C" void osStartThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osStartThread(rdram, (int32_t)ctx->r4);
}

extern "C" void osStopThread_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osStopThread(rdram, (int32_t)ctx->r4);
}

extern "C" void osDestroyThread_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osDestroyThread(rdram, (int32_t)ctx->r4);
}

extern "C" void osYieldThread_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    assert(false);
    // osYieldThread(rdram);
}

extern "C" void osSetThreadPri_recomp(uint8_t* rdram, recomp_context* ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osSetThreadPri(rdram, (int32_t)ctx->r4, (OSPri)ctx->r5);
}

extern "C" void osGetThreadPri_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ctx->r2 = osGetThreadPri(rdram, (int32_t)ctx->r4);
}

extern "C" void osGetThreadId_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ctx->r2 = osGetThreadId(rdram, (int32_t)ctx->r4);
}

extern "C" void osCreateMesgQueue_recomp(uint8_t* rdram, recomp_context* ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osCreateMesgQueue(rdram, (int32_t)ctx->r4, (int32_t)ctx->r5, (s32)ctx->r6);
}

// The three queue ops also record on RETURN ("~os*.done") — see the event-class
// doc in ultramodern/ultra_trace.hpp. This makes a wake from a blocking call
// directly visible in the ring: a thread whose osRecvMesg entry has no matching
// `.done` is still blocked; one with a `.done` but no subsequent os call has run
// off into call-free guest code (spin loop). pc=caller ra, a0=mq, a1=result,
// a2=flags.
extern "C" void recomp_publish_ai_len(uint8_t* rdram);

extern "C" void osRecvMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    uint32_t ra = (uint32_t)ctx->r31, mq = (uint32_t)ctx->r4, flags = (uint32_t)ctx->r6;
    // ── Freeze diagnosis: measure how long this osRecvMesg blocks ──────────
    // The Pokemon faint freeze (~1-2 s) happens when a guest thread blocks on
    // a message that never arrives. Measuring the block duration HERE (at the
    // HLE wrapper) captures every long block, regardless of which guest
    // function issued the call.
    // Logging policy (faint-freeze Phase 2):
    //   - blocks > 500 ms: ALWAYS logged with full context (mq, flags, result,
    //     guest thread id, ra, monotonic start time) — never rate-limited;
    //   - blocks 100-500 ms: rate-limited (first 8, then 1/16).
    const uint64_t recv_start_ms = ultramodern::now_ms();
    ctx->r2 = osRecvMesg(rdram, (int32_t)ctx->r4, (int32_t)ctx->r5, (s32)ctx->r6);
    const uint64_t recv_block_ms = ultramodern::now_ms() - recv_start_ms;
    if (recv_block_ms > 100) {
        static std::atomic<uint32_t> recv_slow_log_n{0};
        if (recv_block_ms > 500) {
            // ALWAYS logged: a >500 ms block is a freeze candidate. Full
            // context so the queue and caller are identified in one line.
            uint32_t thread_id = 0;
            PTR(OSThread) self = ultramodern::this_thread();
            if (self != NULLPTR) {
                thread_id = TO_PTR(OSThread, self)->id;
            }
            psr_trace_now("[recv-slow] FREEZE-CANDIDATE block=%llums "
                          "mq=0x%08X flags=%u result=0x%08X ra=0x%08X "
                          "thread=%u start_ms=%llums",
                          (unsigned long long)recv_block_ms,
                          (unsigned)mq, (unsigned)flags,
                          (unsigned)(uint32_t)ctx->r2,
                          (unsigned)ra, (unsigned)thread_id,
                          (unsigned long long)recv_start_ms);
        } else {
            const uint32_t n = recv_slow_log_n.fetch_add(1, std::memory_order_relaxed);
            if (n < 8 || (n & 15) == 0) {
                psr_trace_now("[recv-slow] block=%llums mq=0x%08X flags=%u ra=0x%08X (count=%u)",
                              (unsigned long long)recv_block_ms,
                              (unsigned)mq, (unsigned)flags, (unsigned)ra,
                              (unsigned)(n + 1));
            }
        }
    }
    // Keep the raw AI_LEN register hardware-fresh for audio threads that
    // read it right after waking (see recomp_publish_ai_len in ai.cpp).
    recomp_publish_ai_len(rdram);
    recomp_ultra_trace_record("~osRecvMesg.done", ra, mq, (uint32_t)ctx->r2, flags, 0);
}

extern "C" void osSendMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    uint32_t ra = (uint32_t)ctx->r31, mq = (uint32_t)ctx->r4, flags = (uint32_t)ctx->r6;
    ctx->r2 = osSendMesg(rdram, (int32_t)ctx->r4, (OSMesg)ctx->r5, (s32)ctx->r6);
    recomp_ultra_trace_record("~osSendMesg.done", ra, mq, (uint32_t)ctx->r2, flags, 0);
}

extern "C" void osJamMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    uint32_t ra = (uint32_t)ctx->r31, mq = (uint32_t)ctx->r4, flags = (uint32_t)ctx->r6;
    ctx->r2 = osJamMesg(rdram, (int32_t)ctx->r4, (OSMesg)ctx->r5, (s32)ctx->r6);
    recomp_ultra_trace_record("~osJamMesg.done", ra, mq, (uint32_t)ctx->r2, flags, 0);
}

extern "C" void osSetEventMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osSetEventMesg(rdram, (OSEvent)ctx->r4, (int32_t)ctx->r5, (OSMesg)ctx->r6);
}

extern "C" void osViSetEvent_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osViSetEvent(rdram, (int32_t)ctx->r4, (OSMesg)ctx->r5, (u32)ctx->r6);
}

extern "C" void osGetCount_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ctx->r2 = osGetCount();
}

extern "C" void osSetCount_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    osSetCount(ctx->r4);
}

extern "C" void osGetTime_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    uint64_t total_count = osGetTime();
    ctx->r2 = (int32_t)(total_count >> 32);
    ctx->r3 = (int32_t)(total_count >> 0);
}

extern "C" void osSetTime_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    uint64_t t = ((uint64_t)(ctx->r4) << 32) | ((ctx->r5) & 0xFFFFFFFFu);
    osSetTime(t);
}

extern "C" void osSetTimer_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    uint64_t countdown = ((uint64_t)(ctx->r6) << 32) | ((ctx->r7) & 0xFFFFFFFFu);
    uint64_t interval = load_doubleword(rdram, ctx->r29, 0x10);
    ctx->r2 = osSetTimer(rdram, (int32_t)ctx->r4, countdown, interval, (int32_t)MEM_W(0x18, ctx->r29), (OSMesg)MEM_W(0x1C, ctx->r29));
}

extern "C" void osStopTimer_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ctx->r2 = osStopTimer(rdram, (int32_t)ctx->r4);
}

extern "C" void osVirtualToPhysical_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ctx->r2 = osVirtualToPhysical((int32_t)ctx->r4);
}

extern "C" void osInvalDCache_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ;
}

extern "C" void osInvalICache_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ;
}

extern "C" void osWritebackDCache_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ;
}

extern "C" void osWritebackDCacheAll_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ;
}

extern "C" void osSetIntMask_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ;
}

extern "C" void __osDisableInt_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ;
}

extern "C" void __osRestoreInt_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ;
}

extern "C" void __osSetFpcCsr_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ctx->r2 = 0;
}

// For the Mario Party games (not working)
//extern "C" void longjmp_recomp(uint8_t * rdram, recomp_context * ctx) {
//    RecompJmpBuf* buf = TO_PTR(RecompJmpBuf, ctx->r4);
//
//    // Check if this is a buffer that was set up with setjmp
//    if (buf->magic == SETJMP_MAGIC) {
//        // If so, longjmp to it
//        // Setjmp/longjmp does not work across threads, so verify that this buffer was made by this thread
//        assert(buf->owner == ultramodern::this_thread());
//        longjmp(buf->storage->buffer, ctx->r5);
//    } else {
//        // Otherwise, check if it was one built manually by the game with $ra pointing to a function
//        gpr sp = MEM_W(0, ctx->r4);
//        gpr ra = MEM_W(4, ctx->r4);
//        ctx->r29 = sp;
//        recomp_func_t* target = LOOKUP_FUNC(ra);
//        if (target == nullptr) {
//            fprintf(stderr, "Failed to find function for manual longjmp\n");
//            std::quick_exit(EXIT_FAILURE);
//        }
//        target(rdram, ctx);
//
//        // TODO kill this thread if the target function returns
//        assert(false);
//    }
//}
//
//#undef setjmp_recomp
//extern "C" void setjmp_recomp(uint8_t * rdram, recomp_context * ctx) {
//    fprintf(stderr, "Program called setjmp_recomp\n");
//    std::quick_exit(EXIT_FAILURE);
//}
//
//extern "C" int32_t osGetThreadEx(void) {
//    return ultramodern::this_thread();
//}
