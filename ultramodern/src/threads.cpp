#include <cstdio>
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
#include "ultramodern/ultra_trace.hpp"  // ring dump at the NoRunnable throw
#endif

// Native APIs only used to set thread names for easier debugging
#ifdef _WIN32
#include <Windows.h>
#endif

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
static int g_thr_created = 0;   // osCreateThread calls
static int g_thr_started = 0;   // osStartThread calls
static int g_thr_exited = 0;    // guest bodies that returned/terminated
static int g_no_runnable_count = 0;  // how many times the queue was found empty
// Defined in mesgqueue.cpp: threads parked inside a blocking osRecvMesg right now.
extern "C" int psr_guest_blocked_on_recv(void);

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
    thread_context->running.wait();
    ultramodern::scheduler_trace_mark(PASS_RDRAM 121, NULLPTR, ultramodern::this_thread());
    // Once woken, the running OSThread may no longer own the context we blocked on: a
    // replacement or a destroy can swap it out while we sleep. In that case re-enter the
    // destroy path from our own context so the cleanup actually runs.
    if (TO_PTR(OSThread, ultramodern::this_thread())->context != thread_context) {
        osDestroyThread(PASS_RDRAM NULLPTR);
    }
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
    t->context->running.signal();
}

void run_next_thread(RDRAM_ARG1) {
    ultramodern::scheduler_trace_mark(PASS_RDRAM 123, ultramodern::running_queue, NULLPTR);
    if (ultramodern::thread_queue_empty(PASS_RDRAM ultramodern::running_queue)) {
        ultramodern::scheduler_trace_mark(PASS_RDRAM 124, ultramodern::running_queue, NULLPTR);
#if defined(__ORBIS__)
        {
            OSThread* blocked = TO_PTR(OSThread, ultramodern::this_thread());
            const int occurrence = __atomic_add_fetch(&g_no_runnable_count, 1, __ATOMIC_RELAXED);
            psr_trace_now("[thr] THROW NoRunnable #%d blocked_thread=%d pri=%d state=%d "
                          "queue=%08x queued=0 created=%d started=%d exited=%d parked_recv=%d",
                          occurrence,
                          blocked ? blocked->id : -1,
                          blocked ? (int)blocked->priority : -1,
                          blocked ? (int)blocked->state : -1,
                          blocked ? (uint32_t)blocked->queue : 0u,
                          g_thr_created, g_thr_started, g_thr_exited,
                          psr_guest_blocked_on_recv());
            dump_ultra_trace_tail(32);
        }
#endif
        throw std::runtime_error("No runnable threads remain!\n");
    }

    PTR(OSThread) to_run_ = ultramodern::thread_queue_pop(PASS_RDRAM ultramodern::running_queue);
    OSThread* to_run = TO_PTR(OSThread, to_run_);
    ultramodern::scheduler_trace_mark(PASS_RDRAM 125, ultramodern::running_queue, to_run_);
#if defined(__ORBIS__)
    psr_trace("[thr] next=%d", to_run->id);
#endif
    debug_printf("[Scheduling] Handing control to thread %d\n", to_run->id);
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
    psr_trace("[thr] host created id=%d pri=%d", self->id, self->priority);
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
        debug_printf("[Thread] Thread started: %d\n", self->id);
        try {
            // Hand off to the recompiled entrypoint with the supplied argument.
            run_thread_function(PASS_RDRAM entrypoint, self->sp, arg);
        } catch (ultramodern::thread_terminated&) {
        }
    }
    else {
        debug_printf("[Thread] Thread destroyed before being started: %d\n", self->id);
    }

    // If the body returned (or terminated) without the context having been swapped out
    // from under us, this thread ended on its own: drop our context and let the scheduler
    // advance to the next runnable thread.
    if (self->context == ctx) {
        self->context = nullptr;
        run_next_thread(PASS_RDRAM1);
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
    psr_trace("[thr] start id=%d in_game=%d", t->id, thread_self != NULLPTR ? 1 : 0);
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
    psr_trace("[thr] create id=%d pri=%d", id, pri);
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
    ctx->initialized.wait();
    debug_printf("[os] Thread %d is ready to be started\n", t->id);
}

extern "C" void osStopThread(RDRAM_ARG PTR(OSThread) t_) {
    if (t_ == NULLPTR) {
        t_ = thread_self;
    }
    // The only supported case is a thread stopping itself (arg null or thread_self).
    if (t_ == thread_self) {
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
