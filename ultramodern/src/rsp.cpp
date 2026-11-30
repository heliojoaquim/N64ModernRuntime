#include <cassert>
#include <cstring>

#include "ultramodern/rsp.hpp"
#include "ultramodern/ps4_trace.hpp"  // psr_trace_now: no-op off-target

static ultramodern::rsp::callbacks_t rsp_callbacks {};

void ultramodern::rsp::set_callbacks(const callbacks_t& callbacks) {
    rsp_callbacks = callbacks;
}

void ultramodern::rsp::init() {
    if (rsp_callbacks.init != nullptr) {
        rsp_callbacks.init();
    }
}

bool ultramodern::rsp::run_task(RDRAM_ARG const OSTask* task) {
    assert(rsp_callbacks.run_task != nullptr);

#if defined(__ORBIS__)
    // Task-cycle audit: the SP task thread's run_task entry. Rate-limited
    // (first 8, then 1/64). A task that never reaches here was never routed to
    // the task thread (or the game stopped submitting).
    static int s_run_n = 0;
    const int rn = __atomic_add_fetch(&s_run_n, 1, __ATOMIC_RELAXED);
    if (rn <= 8 || (rn & 63) == 0) {
        psr_trace_now("[sptask] run type=%u flags=0x%X dl=0x%08X",
                      task ? (unsigned)task->t.type : 0u,
                      task ? (unsigned)task->t.flags : 0u,
                      task ? (unsigned)(uint32_t)(uintptr_t)task->t.data_ptr : 0u);
    }
#endif

    const bool ok = rsp_callbacks.run_task(PASS_RDRAM task);

#if defined(__ORBIS__)
    if (!ok) {
        psr_trace_now("[sptask] run FAILED type=%u (no host microcode / ULTRAMODERN_QUICK_EXIT) — "
                      "sp_complete is still posted by the caller",
                      task ? (unsigned)task->t.type : 0u);
    }
#endif
    return ok;
}
