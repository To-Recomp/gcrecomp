#pragma once
// SPDX-License-Identifier: MIT
// =============================================================================
// Guest threads: a cooperative scheduler with one host thread per guest thread.
//
// Every guest thread (OSCreateThread) owns a host thread and its own PPCContext, but only one of them
// runs at any time: the one that holds the baton (`current`). The baton moves only at the switch points
// below, so guest memory needs no locking. Priority scheduling follows the Dolphin SDK: lower number is
// higher priority, a thread that becomes ready preempts a lower-priority running thread at once, equal
// priorities run in FIFO order, and a preempted thread keeps its place ahead of its peers.
//
// Switch points: the blocking calls (OSSleepThread, OSSuspendThread, OSJoinThread, OSLockMutex,
// OSReceiveMessage, ...), the calls that make another thread ready (OSResumeThread, OSWakeupThread,
// OSSetThreadPriority, OSUnlockMutex, OSSendMessage, ...), OSYieldThread and OSExitThread. There is no time
// slicing (the real OS has none either): a running thread keeps the baton until it reaches one of them.
//
// Interrupts: two timer sources interrupt the running thread when they come due, provided it has interrupts
// enabled: the alarms (OSSetAlarm, ..., the decrementer) and the VI retrace, a 59.94 Hz wall-clock source that
// raises the enabled display interrupts and runs the handler the game registered for OS interrupt 24 (see vi.h).
// They are taken at poll() points (the calls a spinning loop makes, and every 256K memory operations), at the
// scheduler's switch points, and while every thread is blocked (the idle thread of the real OS). A handler runs
// without thread switches; the threads it makes ready run when the interrupted thread reschedules.
//
// The thread, mutex, condition and message-queue structures stay in guest memory in the SDK's layout
// (see hw/os_defs.h); the recompiled SDK code that is not replaced can read and link them.
// =============================================================================

#include <cstdint>

#include "gcrecomp/runtime.h"

namespace gcrecomp::sched {

// Timebase ticks as OSGetTime reports them (40.5 MHz since the runtime started).
uint64_t timebase_now();

// OSDisableInterrupts / OSEnableInterrupts / OSRestoreInterrupts. The interrupt state belongs to the
// guest thread. Sets the state and returns the previous one.
bool interrupts_exchange(bool enabled);

// Whether the running guest thread takes interrupts now: it has them enabled and is not inside a scheduler call.
// (The poll every 256K memory operations can fire in the middle of reschedule(), which holds the scheduler lock; a
// handler run there would take that lock again.)
bool interrupts_enabled();

// The register context of the guest thread the calling host thread runs, or null on a host thread that runs no guest code
// (before the first scheduler call: the main thread's own context).
PPCContext* current_context();

// Starts delivering the VI retrace interrupt: called when the guest registers its handler for OS interrupt 24
// (__OSSetInterruptHandler). The field clock starts here, unless a read of the beam position started it.
void retrace_arm();
// A queued asynchronous disc read (dvd_funcs.cpp) is due `delay_ns` from now: the scheduler runs the queued DVD callbacks as an interrupt at
// that time instead of waiting for the next VI retrace, which is up to a whole field away. Also wakes the scheduler when every guest thread is
// blocked (a game that waits for the callback would otherwise sit idle until the retrace).
void dvd_notify(int64_t delay_ns);

// A device (the Wii's IPC) has an interrupt for the guest: it runs `device_irq` (set_device_irq) as an interrupt at the next
// point where the guest takes interrupts, on whichever guest thread runs, or on the idle path when every thread is
// blocked waiting for it. `device_irq` returns true while the device still has an interrupt the guest has not taken (the
// guest masked it, or its handler is not registered yet): it is tried again shortly.
using DeviceIrqFn = bool (*)(PPCContext*, Memory*);
void set_device_irq(DeviceIrqFn fn);
void device_notify();
// The audio interface (AI DMA) has blocks to start: `ai_timer` (set_ai_timer) runs as an interrupt, like the AI's own
// 3 ms block interrupt, at the next point where the guest takes interrupts or on the idle path. It returns the delay in
// nanoseconds to its next run, or a negative value when the DMA is off (ai_notify arms it again). Without it the DMA
// is only advanced from the guest's polling points, a whole video field apart when the guest is busy.
using AiTimerFn = int64_t (*)(PPCContext*, Memory*);
void set_ai_timer(AiTimerFn fn);
void ai_notify(int64_t delay_ns);
// The retrace clock changed its field period (the guest programmed another video mode): recompute the next deadline.
void retrace_period_changed();

// Retraces taken so far (the clock ticks; whether a handler ran depends on the guest's interrupt masks).
uint64_t retrace_count();

// Nanoseconds every guest thread spent blocked, waiting for an alarm or the retrace (the idle loop): the share of time
// the game is throttled by the VI clock rather than running flat out. For GCRECOMP_BENCH (gcrecomp/bench.h).
uint64_t idle_ns();

// A safe point: takes the interrupts that have come due (runs the alarm handlers and the retrace handler, then
// lets a higher-priority thread they made ready run). Cheap when nothing is due: one clock read. Does nothing
// while the calling thread has interrupts disabled, or inside a scheduler call or interrupt handler.
// `ctx` is the caller's context; null uses the running guest thread's own (for Memory::translate, which has none).
void poll(PPCContext* ctx, Memory* mem);

// Forget every guest thread, mutex waiter and alarm (cancelling the host threads). The calling host
// thread becomes the main guest thread again, found through OS_CURRENT_THREAD at the next call. For
// tests; not meant to be called while guest threads are running.
void reset();

// Number of guest threads currently known to the scheduler (the main thread included).
size_t thread_count();
// Prints every guest thread (state and, for sleepers, where they sleep) to stderr, for a watchdog report.
void dump_threads();

// ---- Replacements for the SDK functions (arguments in registers, as for any RecompiledFunc) ----------
// Threads
void os_create_thread(PPCContext*, Memory*);
void os_exit_thread(PPCContext*, Memory*);
void os_cancel_thread(PPCContext*, Memory*);
void os_detach_thread(PPCContext*, Memory*);
void os_join_thread(PPCContext*, Memory*);
void os_resume_thread(PPCContext*, Memory*);
void os_suspend_thread(PPCContext*, Memory*);
void os_sleep_thread(PPCContext*, Memory*);
void os_wakeup_thread(PPCContext*, Memory*);
void os_yield_thread(PPCContext*, Memory*);
void os_set_thread_priority(PPCContext*, Memory*);
void os_get_thread_priority(PPCContext*, Memory*);
void os_get_current_thread(PPCContext*, Memory*);
void os_is_thread_suspended(PPCContext*, Memory*);
void os_is_thread_terminated(PPCContext*, Memory*);
void os_disable_scheduler(PPCContext*, Memory*);
void os_enable_scheduler(PPCContext*, Memory*);
void os_init_thread_queue(PPCContext*, Memory*);
// Mutexes and condition variables
void os_init_mutex(PPCContext*, Memory*);
void os_lock_mutex(PPCContext*, Memory*);
void os_try_lock_mutex(PPCContext*, Memory*);
void os_unlock_mutex(PPCContext*, Memory*);
void os_init_cond(PPCContext*, Memory*);
void os_wait_cond(PPCContext*, Memory*);
void os_signal_cond(PPCContext*, Memory*);
// Message queues
void os_init_message_queue(PPCContext*, Memory*);
void os_send_message(PPCContext*, Memory*);
void os_jam_message(PPCContext*, Memory*);
void os_receive_message(PPCContext*, Memory*);
// Alarms
void os_create_alarm(PPCContext*, Memory*);
void os_set_alarm(PPCContext*, Memory*);
void os_set_periodic_alarm(PPCContext*, Memory*);
void os_cancel_alarm(PPCContext*, Memory*);

}  // namespace gcrecomp::sched
