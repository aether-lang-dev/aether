// Partitioned State Machine Scheduler - Zero-Sharing Multi-core
// Strategy: Static actor-to-core assignment, no atomics, perfect cache locality

// Platform defines must come first
#ifdef __linux__
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include "../utils/aether_fatal.h"   /* aether_fatal_flush (#3435) */
#include <stdlib.h>
#include <string.h>
#include <limits.h>           // LONG_MAX (least-loaded placement scan)
#include "../utils/aether_thread.h"
#ifndef _WIN32
#include <sched.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <fcntl.h>
#include <sys/syscall.h>      // __NR_membarrier (#3718)
#endif
#include <errno.h>
#include <time.h>
#include "multicore_scheduler.h"
#include "../utils/aether_trace.h"
#include "../utils/aether_cpu_detect.h"
#include "../utils/aether_compiler.h"
#include "../config/aether_optimization_config.h"
#include "../aether_numa.h"
#include "../actors/aether_send_buffer.h"
#include "../actors/aether_panic.h"
#include "../actors/aether_actor_inbox.h"
#include "../actors/aether_step_barrier.h"
#include "../aether_resource_caps.h"


// Forward declaration to avoid header cycle with aether_send_message.h
extern void aether_send_message(void* actor_ptr, void* message_data, size_t message_size);

// Forward declaration: I/O polling used in scheduler thread loop
static int scheduler_io_poll(Scheduler* sched, int timeout_ms);
// Forward declaration: a pending send batch goes before a send around it
// and before a wait (#3117), defined with the batch below.
static inline void batch_flush_pending(void);
static void batch_send_out(void);

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/thread_policy.h>
#endif

// Branch prediction hints — provided by aether_compiler.h (included via
// multicore_scheduler.h), no local redefinition needed.

// Architecture-specific spin-wait hint — use AETHER_CPU_PAUSE() from
// aether_compiler.h which handles GCC, Clang, and MSVC correctly.
#ifndef AETHER_PAUSE
#  define AETHER_PAUSE() AETHER_CPU_PAUSE()
#endif

// MWAIT intrinsics for x86 (auto-detected at runtime)
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#elif (defined(_M_X64) || defined(_M_IX86)) && defined(_MSC_VER)
#include <intrin.h>
#define HAS_X86_INTRINSICS 1
#else
#define HAS_X86_INTRINSICS 0
#endif

#ifdef _WIN32
#include <windows.h>
// Portable wrappers for POSIX sleep/yield (not available on MINGW)
static inline void aether_usleep(unsigned int us) { Sleep(us < 1000 ? 1 : us / 1000); }
static inline void aether_sched_yield(void) { SwitchToThread(); }
#else
static inline void aether_usleep(unsigned int us) { usleep(us); }
static inline void aether_sched_yield(void) { sched_yield(); }
#endif

// Forward reference: defined below (line ~195). Needed in aether_step_safe
// for per-core death-drain accounting.
extern AETHER_TLS int current_core_id;

// Dropped-message cleanup dependencies, needed from aether_step_safe's
// death drain onward: the payload drop lives in aether_send_message.c,
// the slot decref with the ask/reply machinery below.
static void reply_slot_decref(ActorReplySlot* slot);
static void reply_slot_fail(ActorReplySlot* slot, int why);
static void release_undelivered(ActorBase* actor, Message* msg);
static void release_undelivered_at_end(ActorBase* actor, Message* msg);
/* An ended actor's death, on its own thread while it steps nothing
 * (#2974): defined with the lifecycle below. */
static void actor_finalize(ActorBase* actor);
/* The reply slot of the ask the stepping actor holds (defined with the
 * ask/reply machinery below), for a death that leaves it unanswered. */
extern AETHER_TLS void* g_current_reply_slot;
/* The ready list (#3540), defined with the scheduler loop below: an actor
 * that has work is pushed there for its core's loop to look at, and what a
 * step leaves (a message, an armed receive timeout) is read after it. */
static void ready_push(ActorBase* actor);
static void ready_push_fresh(ActorBase* actor, int core, int slot);
static void ready_after_step(ActorBase* actor);

// --------------------------------------------------------------------------
// The overflow of an actor a core runs (#3241)
//
// A relief (a core waiting in an ask, below) that finds an actor's mailbox
// full with more of its messages queued takes them, in order, into an
// overflow that belongs to the actor: its `inbox`, the unbounded FIFO an
// actor with a thread of its own takes every message in (#2598). There, as
// in the mailbox, a message is the actor's and is no longer counted in
// flight, so the actor can be moved, mailbox and overflow together, to a
// core that runs it.
//
// The overflow then holds the actor's newest messages, behind its mailbox:
// every delivery to the actor while its overflow holds anything goes behind
// it, and every step refills the mailbox from it, so each sender's messages
// keep their order on whichever core runs the actor. Like the mailbox, the
// overflow is touched only by the thread that delivers to the actor and steps
// it (its core's), and a move hands both over at once. Only a relief starts
// one; a mailbox found full elsewhere is made room in or queued, as before.
//
// The cost on the paths that do not use it: one load of `inbox` (NULL for an
// actor that never overflowed) per delivery and per step.
// --------------------------------------------------------------------------

/* The actor's overflow while it holds a message, else NULL. */
static inline ActorInbox* actor_overflow_pending(ActorBase* actor) {
    ActorInbox* ib = atomic_load_explicit(&actor->inbox, memory_order_acquire);
    if (likely(ib == NULL) || atomic_load_explicit(&ib->count, memory_order_relaxed) == 0) return NULL;
    return ib;
}

/* `msg` behind what the overflow holds. Out of memory for a list node the
 * message has no place that keeps its order, and the process stops, as an
 * out-of-memory deferred send does (overflow_append). */
static void actor_overflow_push(ActorBase* actor, ActorInbox* ib, Message msg) {
    if (likely(actor_inbox_push(ib, msg))) return;
    aether_fatal_flush();   /* the program's lines first (#3435, aether_fatal.h) */
    fprintf(stderr, "aether: out of memory queueing a message for actor %d behind its "
                    "overflow\n", actor->id);
    abort();
}

/* `msg` for `actor`, delivered by the thread that runs it: behind what its
 * overflow holds, else into its mailbox. 0 when the mailbox is full and the
 * overflow empty, which the caller handles as a full mailbox. */
static inline int deliver_owned(ActorBase* actor, Message msg) {
    ActorInbox* ib = actor_overflow_pending(actor);
    if (unlikely(ib != NULL)) {
        actor_overflow_push(actor, ib, msg);
        return 1;
    }
    return mailbox_send(&actor->mailbox, msg);
}

/* After a step: what the overflow holds moves into the mailbox, oldest
 * first, once the mailbox is down to half, so its lock is taken once per
 * several steps. While the overflow holds anything the mailbox therefore
 * never runs empty (the overflow starts behind a full mailbox), and every
 * loop that steps an actor while its mailbox has messages steps it until
 * both are drained. After the step rather than before: a step that took
 * several messages leaves no gap either. */
static void actor_overflow_refill(ActorBase* actor, ActorInbox* ib) {
    int have = atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed);
    if (have > MAILBOX_SIZE / 2 || atomic_load_explicit(&ib->count, memory_order_relaxed) == 0)
        return;
    Message moved[MAILBOX_SIZE];
    int n = actor_inbox_take(ib, moved, MAILBOX_SIZE - have);
    mailbox_send_batch(&actor->mailbox, moved, n);
}

/* Everything the overflow holds, released undelivered (the actor died);
 * returns how many, for the caller's processed credit. */
static int actor_overflow_drain(ActorBase* actor) {
    ActorInbox* ib = atomic_load_explicit(&actor->inbox, memory_order_acquire);
    if (!ib) return 0;
    int drained = 0;
    Message spill[AETHER_INBOX_RING];
    int got;
    while ((got = actor_inbox_take(ib, spill, AETHER_INBOX_RING)) > 0) {
        for (int k = 0; k < got; k++) release_undelivered_at_end(actor, &spill[k]);
        drained += got;
    }
    return drained;
}

// --------------------------------------------------------------------------
// aether_step_safe: one step of `actor` inside the panic barrier, the one
// both schedulers share (runtime/actors/aether_step_barrier.h, #2974), with
// this scheduler's parts: its death finalize, its reply slot's failure, and
// after a step the mailbox's refill from the overflow (#3241).
//
// If the handler calls aether_panic() or takes a caught signal, the barrier
// unwinds: the actor ends, its death is finalized, the death hook fires, and
// the scheduler loop keeps running; other actors are unaffected. Dead actors
// are skipped on entry: a second attempt to step a crashed actor is a no-op.
//
// The step lock is NOT released by the barrier (#2163): all its call sites
// take it before calling and clear it after, and four of them step in a
// loop under one acquisition. Cleared on the panic path, as it once was, it
// was handed away while the caller still believed it held it, the caller
// cleared it again on its way out, and two threads were soon stepping one
// actor (heap corruption, `free(): invalid pointer` in the #2083 test).
// --------------------------------------------------------------------------
static void step_fail_slot(void* slot, int why) {
    reply_slot_fail((ActorReplySlot*)slot, why);
}

static void step_after(ActorBase* actor) {
    /* The mailbox refilled from the overflow (#3241). An actor with a
     * thread of its own takes every message through its inbox, which its
     * thread empties. Then what the step left for the core to come back to
     * (#3540): a message still waiting, a receive timeout armed. */
    if (likely(!actor->auto_process)) {
        ActorInbox* behind = atomic_load_explicit(&actor->inbox, memory_order_acquire);
        if (unlikely(behind != NULL)) {
            actor_overflow_refill(actor, behind);
            // What came from the overflow is looked at again (#3540). A
            // message delivered to the mailbox brought the core already: its
            // delivery pushed it, and every look that leaves one pushes it.
            if (atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) > 0)
                ready_push(actor);
        }
        if (unlikely(actor->timeout_ns != 0)) ready_after_step(actor);
    }
}

/* 1 when the step took a message, which its caller counts handled; 0 when it
 * took none: a dead actor is not stepped (its finalize credits what waits),
 * and a step of an empty mailbox fires a timeout's arm or nothing. Every
 * caller holds the step lock, so no other step takes a message meanwhile,
 * and a step of a mailbox with one takes it. Counted by the step call, a
 * call that took nothing (an actor killed mid-drain, one stolen between a
 * caller's look and its lock) credited a message never handled, and the
 * handled count passed the sent count for good, hiding as many pending
 * messages from wait_for_idle() (#3464). */
static inline int aether_step_safe(ActorBase* actor) {
    if (!actor || !actor->step) return 0;
    if (atomic_load_explicit(&actor->dead, memory_order_acquire)) return 0;
    int took = atomic_load_explicit(&actor->mailbox.count, memory_order_acquire) > 0;
    aether_step_barrier(actor, actor_finalize, step_fail_slot, step_after);
    return took;
}

int scheduler_step_actor(ActorBase* actor) {
    return aether_step_safe(actor);
}

/* Layout assertions to catch struct padding/size mismatches between
 * translation units. A derived actor is cast to ActorBase*, and both mirror
 * AETHER_ACTOR_BASE_FIELDS, so any disagreement about Mailbox's layout
 * silently shifts every field after it.
 *
 * Both sizes are pointer-width dependent (Message carries an intptr_t and
 * three pointers), so each width states its own expectation. The previous
 * `sizeof(Mailbox) % 8 == 0` spelling could not: on LP64 it was vacuously
 * TRUE (Mailbox contains pointers, so its size is necessarily a multiple of
 * 8) and on ILP32 vacuously FALSE (1036 % 8 == 4) — which is why every
 * 32-bit target failed to compile this TU rather than being checked by it
 * (#1652). It asserted a property no conforming ABI can violate, and the
 * only thing it ever detected was the pointer width.
 *
 * The Mailbox check below is the one the comment always claimed: the ring
 * buffer plus its three counters, with no interior padding and only natural
 * tail padding.
 *
 * It is deliberately a size check rather than a field inventory, because size
 * is exactly what the derived-actor cast depends on: the fields after
 * `mailbox` shift if and only if sizeof(Mailbox) shifts. A field small enough
 * to land in existing tail padding therefore does NOT trip it — correctly, as
 * it moves nothing. That is width-dependent: on LP64 there are 4 bytes of tail
 * padding to absorb an int, on ILP32 there are none, so the same edit fires
 * there and not here.
 *
 * AETHER_DEBUG_MAILBOX adds _send_guard and is therefore excluded. Note that
 * flag is itself the hazard this block guards against: on ILP32 it changes
 * sizeof(Mailbox) (1036 -> 1040), while on LP64 it disappears into existing
 * tail padding. Defining it for some translation units but not all corrupts
 * derived-actor layout on 32-bit targets and silently gets away with it on
 * 64-bit ones. */
#define AETHER_ROUND_UP(n, a) (((n) + (a) - 1) / (a) * (a))
#if INTPTR_MAX == INT64_MAX
_Static_assert(sizeof(Message) == 48, "Message size changed, update tests");
#elif INTPTR_MAX == INT32_MAX
_Static_assert(sizeof(Message) == 32, "Message size changed, update tests");
#endif
#ifndef AETHER_DEBUG_MAILBOX
_Static_assert(sizeof(Mailbox) == AETHER_ROUND_UP(sizeof(Message) * MAILBOX_SIZE
                                                  + 3 * sizeof(int),
                                                  _Alignof(Mailbox)),
               "Mailbox layout changed (unexpected padding or a new field)");
#endif

Scheduler schedulers[MAX_CORES];
int num_cores = 0;
atomic_int next_actor_id = 1;

// Per-core message tracking for wait_for_idle() - no atomic contention!
// Messages sent from main thread (non-scheduler threads) use this atomic counter
// This is rare (just initial messages), so the atomic overhead is negligible
static atomic_uint_fast64_t main_thread_sent = 0;

// Guard: scheduler_wait() joins threads exactly once even if called multiple times.
// Without this, calling wait_for_idle() followed by the shutdown sequence would
// pthread_join already-joined threads — undefined behaviour (crash on Linux glibc).
static atomic_int g_threads_joined = 0;

// Whether scheduler_start() has created the threads this lifecycle.
static atomic_int g_threads_started = 0;

// Barrier: scheduler_start() sleeps on this word until every thread has
// finished its setup (pin_to_core, send_buffer_init) and entered its main
// loop (#3969).  This ensures that by the time scheduler_start() returns, all
// scheduler threads are actively polling from_queues, which removes the
// "thread created but not yet scheduled" race that causes tests to time out
// before any messages are processed.
static atomic_int g_threads_ready = 0;

// Scheduler lifecycle: 0 = not initialized, 1 = scheduler_init() running,
// 2 = initialized. A program's main() is not the only caller any more: a
// library loaded into a program that has no actors of its own initializes the
// scheduler on its first spawn (#2297). A second scheduler_init() while one is
// live must not wipe the actor tables of the actors already running, so it is
// a no-op; scheduler_shutdown() and scheduler_cleanup() end the lifecycle.
static atomic_int g_sched_state = 0;
/* #2912: sends from threads the scheduler does not own that are between
 * their check of g_sched_state and their last touch of a core. */
static atomic_int g_foreign_senders = 0;

AETHER_TLS int current_core_id = -1;
AETHER_TLS void* g_current_step_actor = NULL;
/* The core whose scheduler thread this is, -1 on every other thread
 * (#3540). current_core_id is not that: a test sets it on the main thread
 * to spawn as a core would, and a core's ready list and timer heap are its
 * thread's alone. */
static AETHER_TLS int t_core = -1;

/* The sent and handled counts scheduler_wait() compares (#3541). A core's
 * pair is written by its own thread alone, so it adds with a load and a
 * release store, not an atomic add (a lock-prefixed instruction on x86 at
 * every send and every inline step); every other thread (main, a host's, an
 * actor's own thread) adds atomically to the shared counts, which many
 * write. Only the sums are read: a message counted on one core and handled
 * on another, or handled off any core, counts the same. Release, as the
 * atomic adds were: count_pending_messages reads them with seq_cst. */
static _Atomic uint64_t g_foreign_processed = 0;

static inline void counter_add_own(_Atomic uint64_t* c, uint64_t n) {
    atomic_store_explicit(c, atomic_load_explicit(c, memory_order_relaxed) + n,
                          memory_order_release);
}

/* `n` messages sent from this thread, counted before they can be taken. */
static inline void count_sent(uint64_t n) {
    int me = t_core;
    if (likely(me >= 0)) counter_add_own(&schedulers[me].messages_sent, n);
    else atomic_fetch_add_explicit(&main_thread_sent, n, memory_order_relaxed);
}

/* Tells a wait_for_idle() asleep that the program may have gone quiet
 * (#3966), after the caller's counts: defined with the wait below. */
static void quiet_poke(void);
extern AETHER_TLS int aether_in_actor_thread;

/* `n` messages handled or dropped on this thread, after it is done with them.
 * A thread that is no core's, nor an actor's own (which tells the wait as it
 * runs out of work, aether_actor_thread), tells a sleeping wait_for_idle()
 * at once: it has no loop that goes idle (#3966). */
static inline void count_processed(uint64_t n) {
    int me = t_core;
    if (likely(me >= 0)) {
        counter_add_own(&schedulers[me].messages_processed, n);
    } else {
        atomic_fetch_add_explicit(&g_foreign_processed, n, memory_order_release);
        if (!aether_in_actor_thread) quiet_poke();
    }
}

void scheduler_count_processed(int n) {
    if (n > 0) count_processed((uint64_t)n);
}

// ── Deferred sends (back-pressure relief) ─────────────────────────────────
// When a scheduler thread's cross-core enqueue fails after a bounded retry,
// the (actor, msg) pair is stored here instead of spin-waiting.  This lets
// the thread return to the scheduler loop, drain its own from_queues, and
// then retry the deferred sends on the next iteration — breaking the
// circular-wait that causes the queue back-pressure deadlock.
//
// One buffer per target core (indexed 0..MAX_CORES), allocated on first use.
// Per-target-core FIFO ordering is maintained: if any messages are already
// pending for target T, new sends to T are also deferred (not bypassed).

typedef struct {
    ActorBase** actors;   // heap-allocated parallel array
    Message*    msgs;     // parallel array, Message stored by value
    int         head;     // index of first valid entry (entries before head are dead)
    int         count;    // number of valid entries [head .. head+count)
    int         capacity;
} OverflowBuf;

static AETHER_TLS OverflowBuf tls_overflow[MAX_CORES + 1]; // +1 for main-thread slot
static AETHER_TLS int tls_overflow_any = 0; // fast gate: any pending at all?

// The entries in every thread's overflow buffers, for count_pending_messages
// (called from main thread) to see messages still queued in them. A core's
// scheduler thread counts its own on its Scheduler (overflow_held), through
// t_overflow_held, with a plain load and store: it is that counter's one
// writer, as its buffers are its own. Any other thread (main, a C thread
// sending in a batch) counts on the shared g_overflow_total with an atomic
// add. One global locked add on every append and every flush was 10% of a
// fan-in's producer time, every producer core on one line (#3876). Not
// keyed by current_core_id: aether_core_id_set gives any thread a core id,
// and two threads counting on one core's word with plain stores would lose
// counts.
static atomic_int g_overflow_total = 0;
static AETHER_TLS atomic_int* t_overflow_held = NULL;

static inline void overflow_count(int n) {
    atomic_int* held = t_overflow_held;
    if (likely(held != NULL))
        atomic_store_explicit(held, atomic_load_explicit(held, memory_order_relaxed) + n,
                              memory_order_relaxed);
    else
        atomic_fetch_add_explicit(&g_overflow_total, n, memory_order_relaxed);
}

// Idle park bounds (#1517). A core given work directly is signalled and does
// not wait for these; the ceiling only bounds how long a core that could STEAL
// from a busy neighbour stays asleep, and it pays that once before finding
// work and staying awake. Measured at 32ms: 0.28% of one core while idle,
// against 1.4% at 4ms, with no difference in fork-join throughput either way.
#define PARK_MS_MIN 1
#define PARK_MS_MAX 32

// How long a core with nothing to do spins before it parks (#3540): long
// enough that a message that comes a moment later (the next ask of a round
// trip, a reply on its way) finds it awake, short enough that an idle
// program parks its cores at once (#1517). About what the 10,000 passes it
// replaces took with a few actors per core on an x86 desktop (1.3 to 3 ms
// measured); a pass that read every actor took longer.
#ifndef AETHER_IDLE_SPIN_NS
#define AETHER_IDLE_SPIN_NS 2000000ULL
#endif
// The passes of a spin that read no clock (#3540): AETHER_IDLE_SPIN_NS is
// counted from the last of them.
#ifndef AETHER_IDLE_SPIN_PASSES
#define AETHER_IDLE_SPIN_PASSES 1024
#endif
// The spin yields the processor once every this many passes, from its first
// (#3931). A power of two.
#ifndef AETHER_IDLE_YIELD_PASSES
#define AETHER_IDLE_YIELD_PASSES 16
#endif
// The most actors a busy core hands an idle one per ask (#3967): half of
// what its pass has left, up to this.
#ifndef AETHER_STEAL_MAX
#define AETHER_STEAL_MAX 128
#endif
// A core that handled messages tells a sleeping wait_for_idle() once it has
// found nothing to do on this many passes in a row (#3966). Fewer than
// AETHER_IDLE_SPIN_PASSES, so it does before any park.
#ifndef AETHER_QUIET_POKE_PASSES
#define AETHER_QUIET_POKE_PASSES 16
#endif
// A thread that no core owns (the main thread, a foreign C thread) waiting
// for room in a core's full channel yields the processor once every this
// many looks (#3931). The core that makes the room may be waiting for this
// very CPU: where threads outnumber CPUs the main thread shares one with a
// core, and a channel fills exactly when its core is not running. It
// yielded every 1000 looks, about 30 us of PAUSE, so the core it shared a
// CPU with got it back about once per channel's worth of messages.
#ifndef AETHER_FULL_YIELD_LOOKS
#define AETHER_FULL_YIELD_LOOKS 16
#endif

// A core's park waits this long instead, when a test sets it (0: the
// PARK_MS_MIN..PARK_MS_MAX steps above). Set to a minute, a wake that never
// came shows as a stall of a minute rather than as a delay of up to 32 ms,
// which no bound on wall time tells apart from a slow machine (#3087).
static atomic_int g_core_park_ms = 0;

void scheduler_set_core_park_ms(int ms) {
    atomic_store_explicit(&g_core_park_ms, ms > 0 ? ms : 0, memory_order_relaxed);
}

static inline void aether_park_deadline(struct timespec* ts, int ms) {
#if defined(CLOCK_REALTIME)
    clock_gettime(CLOCK_REALTIME, ts);
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    ts->tv_sec = tv.tv_sec;
    ts->tv_nsec = tv.tv_usec * 1000L;
#endif
    // In 64 bits: `long` is 32 on Windows (and on 32-bit targets), where
    // ms * 1000000 overflowed past 2147 ms and set the deadline in the past,
    // or, with a negative tv_nsec, weeks ahead. A test's minute-long park
    // returned at once, or did not return (#3095).
    long long nsec = (long long)ts->tv_nsec + (long long)ms * 1000000LL;
    ts->tv_sec += (time_t)(nsec / 1000000000LL);
    ts->tv_nsec = (long)(nsec % 1000000000LL);
}

// ---------------------------------------------------------------------------
// Sleeping on a word (#3968)
//
// A thread with nothing to do sleeps until another thread changes a 32-bit
// word it names, by the platform's own call for that: futex on Linux,
// WaitOnAddress on Windows, __ulock_wait on macOS (what libc++'s
// atomic::wait uses there); elsewhere one condition variable stands in for
// all of them. word_wait() returns at once when the word no longer holds
// `seen`, the value its caller read, so a change made between the caller's
// last look and its call is never slept through. It may also return early
// for no reason, and every caller looks again when it does. It is timed, as
// every park in this file is: a wake that never came costs latency, never a
// hang.
//
// The waker changes the word and then calls word_wake(), a single call that
// reaches the kernel only when a thread sleeps on the word (Windows looks in
// user space first). The condition variable the cores parked on cost the
// thread that woke one a lock, the signal and an unlock, while the woken
// thread went straight to sleep again on the lock the signaller still held
// (#3968): on 4 CPUs of an i7-13700K under Windows, 7.7 us a wake on
// average and 20.8 us at the 90th percentile, against 4.5 and 9.1 us now; a
// lone wake costs about 2 us either way, the kernel's own.
//
// Three words sleep this way: a core's `parked` (the park below), the count
// of cores that have started (scheduler_start, #3969), and the quiet word
// wait_for_idle() sleeps on (#3966).
// ---------------------------------------------------------------------------

#if defined(__linux__) && defined(SYS_futex)
// The commands of <linux/futex.h>, by value: FUTEX_WAIT and FUTEX_WAKE with
// FUTEX_PRIVATE_FLAG, as the words are this process's own.
#define AETHER_FUTEX_WAIT_PRIVATE 128
#define AETHER_FUTEX_WAKE_PRIVATE 129

// FUTEX_WAIT's timeout is relative, and in the layout of the call, which is
// not always the C library's struct timespec. On a 32-bit target whose
// time_t is 64 bits (musl 1.2 and later, glibc with -D_TIME_BITS=64)
// struct timespec is 16 bytes while SYS_futex is the old call and reads two
// 32-bit longs: given the struct, it read a park of 1 to 32 ms as 0 s and
// 0 ns, so every park returned at once and every idle core spun. There the
// 64-bit call, SYS_futex_time64 (Linux 5.1), takes two 64-bit values, and
// an older kernel that does not have it answers ENOSYS and gets the old
// call with two longs. So does a seccomp filter that refuses the call it
// does not know with EPERM (Docker before 20.10, libseccomp before 2.4.2):
// FUTEX_WAIT itself never fails with EPERM, and taken for a finished wait
// it would return every park at once. A 64-bit target's call reads two
// 64-bit values; so does x32's, whose long is 32 bits.
#if defined(__x86_64__) && defined(__ILP32__)
typedef long long aether_futex_time;   // x32: the 64-bit call
#else
typedef long aether_futex_time;        // the kernel's long: the call's own layout
#endif

static void word_wait(atomic_int* word, int seen, int ms) {
#if defined(SYS_futex_time64) && !defined(__LP64__) && !(defined(__x86_64__) && defined(__ILP32__))
    long long rel64[2] = { ms / 1000, (long long)(ms % 1000) * 1000000LL };
    if (syscall(SYS_futex_time64, (int*)word, AETHER_FUTEX_WAIT_PRIVATE, seen, rel64, NULL, 0) == 0 ||
        (errno != ENOSYS && errno != EPERM))
        return;
#endif
    aether_futex_time rel[2] = { ms / 1000, (aether_futex_time)(ms % 1000) * 1000000L };
    syscall(SYS_futex, (int*)word, AETHER_FUTEX_WAIT_PRIVATE, seen, rel, NULL, 0);
}

static void word_wake(atomic_int* word, int all) {
    syscall(SYS_futex, (int*)word, AETHER_FUTEX_WAKE_PRIVATE, all ? INT_MAX : 1, NULL, NULL, 0);
}

static void word_wait_init(void) {}

#elif defined(_WIN32)
// Looked up once, by scheduler_init before any thread that sleeps exists,
// from KernelBase, where Windows 8 and later have them: linked by name, they
// would put Synchronization.lib on every program's link line. Without them
// (Windows 7) a wait is a 1 ms sleep and a wake does nothing, which keeps
// every caller correct, as each looks again.
typedef BOOL (WINAPI *aether_wait_on_address_fn)(volatile VOID*, PVOID, SIZE_T, DWORD);
typedef VOID (WINAPI *aether_wake_by_address_fn)(PVOID);
static aether_wait_on_address_fn g_wait_on_address = NULL;
static aether_wake_by_address_fn g_wake_by_address_single = NULL;
static aether_wake_by_address_fn g_wake_by_address_all = NULL;

static void word_wait_init(void) {
    if (g_wait_on_address) return;
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    if (!kb) return;
    FARPROC wait = GetProcAddress(kb, "WaitOnAddress");
    FARPROC one = GetProcAddress(kb, "WakeByAddressSingle");
    FARPROC all = GetProcAddress(kb, "WakeByAddressAll");
    if (!wait || !one || !all) return;
    g_wake_by_address_single = (aether_wake_by_address_fn)(void*)one;
    g_wake_by_address_all = (aether_wake_by_address_fn)(void*)all;
    g_wait_on_address = (aether_wait_on_address_fn)(void*)wait;
}

static void word_wait(atomic_int* word, int seen, int ms) {
    if (g_wait_on_address) g_wait_on_address((volatile VOID*)word, &seen, sizeof(int), (DWORD)ms);
    else Sleep(1);
}

static void word_wake(atomic_int* word, int all) {
    if (!g_wait_on_address) return;
    if (all) g_wake_by_address_all((PVOID)word);
    else g_wake_by_address_single((PVOID)word);
}

#elif defined(__APPLE__)
// <sys/ulock.h>'s calls and flags, which libc++ declares the same way.
extern int __ulock_wait(uint32_t operation, void* addr, uint64_t value, uint32_t timeout_us);
extern int __ulock_wake(uint32_t operation, void* addr, uint64_t wake_value);
#define AETHER_UL_COMPARE_AND_WAIT 1
#define AETHER_ULF_WAKE_ALL        0x00000100
#define AETHER_ULF_NO_ERRNO        0x01000000

static void word_wait(atomic_int* word, int seen, int ms) {
    if (ms <= 0) return;   // a timeout of 0 is no timeout to __ulock_wait
    __ulock_wait(AETHER_UL_COMPARE_AND_WAIT | AETHER_ULF_NO_ERRNO, (void*)word,
                 (uint64_t)(uint32_t)seen, (uint32_t)ms * 1000u);
}

static void word_wake(atomic_int* word, int all) {
    __ulock_wake(AETHER_UL_COMPARE_AND_WAIT | AETHER_ULF_NO_ERRNO | (all ? AETHER_ULF_WAKE_ALL : 0),
                 (void*)word, 0);
}

static void word_wait_init(void) {}

#else
// A lock and a condition per slot, the slot picked by the word's address,
// as libc++'s atomic wait does: a wake reaches the sleepers of its own word
// and of any other word that hashes to the same slot, not every parked
// core (with one condition for every word, each wake of one core woke them
// all for a pass). A sleeper looks at its own word again when woken. The
// word is read under the slot's lock, and a waker that changed it takes
// that lock before it broadcasts, so a sleeper either reads the new value
// or is in its wait when the broadcast comes.
typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
} AetherWordSlot;
#define AETHER_WORD_SLOT { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER }
#define AETHER_WORD_SLOTS4 AETHER_WORD_SLOT, AETHER_WORD_SLOT, AETHER_WORD_SLOT, AETHER_WORD_SLOT
#define AETHER_WORD_SLOT_BITS 5
static AetherWordSlot g_word_slots[1 << AETHER_WORD_SLOT_BITS] = {
    AETHER_WORD_SLOTS4, AETHER_WORD_SLOTS4, AETHER_WORD_SLOTS4, AETHER_WORD_SLOTS4,
    AETHER_WORD_SLOTS4, AETHER_WORD_SLOTS4, AETHER_WORD_SLOTS4, AETHER_WORD_SLOTS4,
};

static AetherWordSlot* word_slot(atomic_int* word) {
    // Fibonacci hashing of the address: the cores' words lie a Scheduler
    // apart, a stride a plain modulo could fold onto a few slots.
    uint32_t h = (uint32_t)((uintptr_t)word >> 2) * 2654435769u;
    return &g_word_slots[h >> (32 - AETHER_WORD_SLOT_BITS)];
}

static void word_wait(atomic_int* word, int seen, int ms) {
    AetherWordSlot* slot = word_slot(word);
    pthread_mutex_lock(&slot->mutex);
    if (atomic_load_explicit(word, memory_order_relaxed) == seen) {
        struct timespec deadline;
        aether_park_deadline(&deadline, ms);
        pthread_cond_timedwait(&slot->cond, &slot->mutex, &deadline);
    }
    pthread_mutex_unlock(&slot->mutex);
}

static void word_wake(atomic_int* word, int all) {
    (void)all;   // a slot may hold sleepers of other words: wake them all
    AetherWordSlot* slot = word_slot(word);
    pthread_mutex_lock(&slot->mutex);
    pthread_cond_broadcast(&slot->cond);
    pthread_mutex_unlock(&slot->mutex);
}

static void word_wait_init(void) {}
#endif

// ---------------------------------------------------------------------------
// The wait for quiet, asleep (#3966)
//
// wait_for_idle() polled while messages were pending: 200 PAUSEs, a yield,
// a count of every core's counters, and again, for as long as the actors
// worked. A yield with nothing else to run returns at once, so the waiting
// thread held a CPU throughout: 984 ms of CPU in a 1 s wait on a ring of
// actors (test_wait_asleep), and on the benchmark suite's thread ring, 1M
// messages on 4 CPUs of an i7-13700K, 37 ms of the process's 73. With the
// cores bound to their CPUs, as on Linux, and main on the other hardware
// thread of the ring's physical core, that spin slowed the ring itself:
// 21.6 M msg/s against 27.1 to 27.9 with main on any other CPU.
//
// It now sleeps on g_quiet_seq while anything is pending
// (scheduler_wait_quiet), and is woken when the program may have gone quiet: by a core that
// handled messages, once it has found nothing to do on
// AETHER_QUIET_POKE_PASSES passes of its loop in a row; by an actor's own
// thread as it runs out of work; by any other thread as it counts a message
// handled. Woken, it counts again: it sleeps again while anything is
// pending, and otherwise confirms quiescence as it always did.
//
// Little is paid for the wake while nobody waits: a core pays a fence and
// one relaxed load once per idle stretch, after its last message, and a
// send between actors pays nothing. A thread that is no core's pays them
// each time it counts a message: one it handled, or a send it dropped (to
// a dead actor, or for want of memory), which are rare. While the wait sleeps, the first poke takes g_quiet_armed
// back to 0 and wakes it; every later one reads 0. One wake per sleep.
//
// Ordering. The wait reads g_quiet_seq, stores g_quiet_armed = 1, fences
// (seq_cst), counts every core, and sleeps on g_quiet_seq only while it
// still holds what it read. A poker has made its counts (count_processed's
// stores, a queue's head, the overflow counts, control_pending), then fences
// (seq_cst) and loads g_quiet_armed. Each side stores, fences and loads
// what the other stored, so by the fences' total order either the wait's
// count sees the poker's counts, or the poker's load sees the arm, or a 0
// that another poker's exchange left after taking the same arm, whose wake
// is the wait's. The poker that takes the arm bumps g_quiet_seq after its
// exchange and then wakes every sleeper: each read g_quiet_seq before its
// arm, so the bump changes the word under its sleep, which ends, or never
// starts. A wait that arms again after a wake counts after the fence of the
// poker that took its previous arm (that poker's exchange read the arm
// before the new one), so it sees that poker's counts too.
// ---------------------------------------------------------------------------
static atomic_int g_quiet_seq = 0;     // the word the wait sleeps on
static atomic_int g_quiet_armed = 0;   // 1: a wait may sleep, wake it

static void quiet_poke(void) {
    atomic_thread_fence(memory_order_seq_cst);
    if (likely(!atomic_load_explicit(&g_quiet_armed, memory_order_relaxed))) return;
    if (!atomic_exchange_explicit(&g_quiet_armed, 0, memory_order_relaxed)) return;
    atomic_fetch_add_explicit(&g_quiet_seq, 1, memory_order_release);
    word_wake(&g_quiet_seq, 1);
}

void scheduler_quiet_poke(void) {
    quiet_poke();
}

// Tell `target` it has work (#1517); every enqueue onto another core's queues
// calls it, and so does scheduler_stop().
//
// The sleeper stores `parked` and then looks at its queues; the caller has
// stored its message and then loads `parked`. Each is a store followed by a
// load of the other side's location, which a CPU may reorder (x86 does, from
// its store buffer): with only release and acquire, both sides could read the
// old value, the caller skip the wake and the core sleep on the message until
// its timed wait ran out (#3087), up to PARK_MS_MAX, and on Windows, whose
// timed waits end on its 15.6 ms timer tick, at least that. With a
// sequentially consistent fence on each side, here and in the park, at least
// one sees the other's store, as the actor-thread park below does with
// thread_parked.
//
// The caller that finds the core parked takes `parked` back to 0 and wakes
// it (#3968); the core sleeps on that word only while it still holds 1, so a
// wake that comes before the core's call to sleep ends the sleep before it
// starts. Every other sender of a burst then reads 0 and wakes no one: the
// burst pays one wake, whoever sends it.
static inline void sched_wake(Scheduler* target) {
    atomic_thread_fence(memory_order_seq_cst);
    // The hint the target's stepping loops read to yield to its queues
    // (#3541), after the fence: the target clears it and then fences before
    // it drains, so either this load sees the clear and sets it again, or
    // the drain sees the message. A store only when it reads 0, so a busy
    // target's line is not written on every send.
    if (!atomic_load_explicit(&target->inbound, memory_order_relaxed))
        atomic_store_explicit(&target->inbound, 1, memory_order_relaxed);
    if (atomic_load_explicit(&target->parked, memory_order_relaxed) &&
        atomic_exchange_explicit(&target->parked, 0, memory_order_relaxed))
        word_wake(&target->parked, 0);
}

// Spawned work reaches idle cores (#3967). A core whose actors make more
// work for it than one pass steps (a tree spawned by its actors, a fan-out
// among them) kept all of it: its sends are local, so no other core was
// woken, and an idle core looked for an actor to take only after 5000 idle
// passes, past the spin that parks it, so never in a burst. skynet's 1,111
// actors all ran on the root's core. As Go's scheduler wakes an idle P when
// new work is made and none is spinning (wakep), a core whose pass holds two
// actors or more wakes one parked core when no core is spinning; that core,
// and any spinning one, asks the core with the most for some (ready_share).
// At most one wake per spin: the woken core spins, so the next pass of the
// busy one wakes no other. The busy core is not one of them: a core whose
// spin just found work is still counted until its pass ends, and counting
// it woke no core for the work it found (Go's spinning M leaves the count,
// resetspinning, before its wakep).
static atomic_int g_spinning = 0;   // cores in their idle spin

static void wake_one_idle(Scheduler* me) {
    // After the store of `runnable` that made the work visible, before the
    // reads of who spins or parks: pairs with the fence of a core going to
    // park, which publishes `parked` and then reads `runnable`
    // (other_core_has_work). Either this sees it parked and wakes it, or it
    // sees the work and does not sleep: a core whose spin ended between the
    // two was counted by neither and slept through the work.
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&g_spinning, memory_order_relaxed) - me->spin_counted > 0) return;
    for (int k = 1; k < num_cores; k++) {
        int c = me->core_id + k;
        if (c >= num_cores) c -= num_cores;
        Scheduler* other = &schedulers[c];
        if (atomic_load_explicit(&other->parked, memory_order_relaxed)) {
            sched_wake(other);
            return;
        }
    }
}

// Another core publishes work for an idle one to take, and no idle core has
// asked it for some yet (#3967): the last look of a core going to park,
// which spins again to ask. Once asked, the busy core answers between two
// of its steps, and wakes the core it hands actors to (ready_share); a core
// in a long step would otherwise keep the idle ones spinning to its end.
static int other_core_has_work(const Scheduler* me) {
    for (int k = 0; k < num_cores; k++)
        if (k != me->core_id && atomic_load_explicit(&schedulers[k].runnable, memory_order_relaxed) >= 2 &&
            atomic_load_explicit(&schedulers[k].steal_ask, memory_order_relaxed) == 0)
            return 1;
    return 0;
}

// ---------------------------------------------------------------------------
// Messages in flight, and moving an actor between cores (#3090, #3093)
//
// A message one actor sends another goes either straight into the target's
// mailbox, by the target's own core (a local send), or through a core's
// queues: a from_queue, or a sender's overflow buffer on its way to one.
// Moving the target to another core while a message of the second kind was
// on its way left that message behind: the old core forwarded it, while the
// sender's next message went to the new core directly and could be stepped
// first (#3093, 31k of 3.2M messages out of order in a test).
//
// So every message routed through the queues is counted in the target's
// `inflight` before the sender reads assigned_core (inflight_enter), and
// uncounted when it reaches the mailbox, or the overflow behind it (#3241),
// either of which moves with the actor (inflight_leave). An actor moves
// only by its own core, at a point of that core's loop where it is stepping
// nothing (so no local send to it is under way), or from the relief of that
// core waiting in an ask (#3197), where the step under way is blocked in the
// ask with no send under way either, and only after
// move_begin() has turned `inflight` from 0 to AETHER_INFLIGHT_MOVING: no
// message for it is anywhere but its mailbox, which moves with it. A sender
// that counts its message during the move waits for move_end() before it
// reads assigned_core, and then reads the new core.
// ---------------------------------------------------------------------------

static inline int move_begin(ActorBase* actor) {
    int none = 0;
    return atomic_compare_exchange_strong_explicit(&actor->inflight, &none,
                                                   AETHER_INFLIGHT_MOVING,
                                                   memory_order_acq_rel,
                                                   memory_order_relaxed);
}

static inline void move_end(ActorBase* actor) {
    atomic_fetch_and_explicit(&actor->inflight, ~AETHER_INFLIGHT_MOVING, memory_order_release);
}

// ---------------------------------------------------------------------------
// Idle park of actor threads (#2592)
//
// An auto_process actor's thread (aether_actor_thread) that has spun a while
// with nothing to do sleeps on its core's condition below. A message wakes
// it (every send to it goes through scheduler_actor_thread_deliver), and so
// do its release, the scheduler's stop and its teardown. One condition
// serves every such thread of a core and is broadcast, since a wake is for
// one actor; the others look at their inboxes and sleep again. The wait is
// timed as well, so a wake that is missed costs latency, never a hang.
//
// The conditions are made once per process and never again, unlike what
// lives for one lifecycle (made by scheduler_init(), destroyed with the core
// tables once its thread was joined): an actor thread is not joined by the
// scheduler and may still be leaving the park when the next
// scheduler_init() runs.
// ---------------------------------------------------------------------------

static pthread_mutex_t g_actor_park_mutex[MAX_CORES];
static pthread_cond_t  g_actor_park_cond[MAX_CORES];
static atomic_int g_actor_park_state = 0;   // 0 not made, 1 making, 2 ready
static atomic_int g_actor_park_ms = PARK_MS_MAX;

void scheduler_set_actor_park_ms(int ms) {
    atomic_store_explicit(&g_actor_park_ms, ms > 0 ? ms : PARK_MS_MAX, memory_order_relaxed);
}

static void actor_park_init_once(void) {
    int expected = 0;
    if (atomic_compare_exchange_strong(&g_actor_park_state, &expected, 1)) {
        for (int i = 0; i < MAX_CORES; i++) {
            pthread_mutex_init(&g_actor_park_mutex[i], NULL);
            pthread_cond_init(&g_actor_park_cond[i], NULL);
        }
        atomic_store_explicit(&g_actor_park_state, 2, memory_order_release);
    } else {
        while (atomic_load_explicit(&g_actor_park_state, memory_order_acquire) != 2) {
            AETHER_PAUSE();
        }
    }
}

// The core an actor thread parks on, or -1. Such an actor stays on the core
// it was registered on: no core steps it, so neither migration nor work
// stealing moves it.
static inline int actor_park_core(ActorBase* actor) {
    int core = atomic_load_explicit(&actor->assigned_core, memory_order_relaxed);
    return (core >= 0 && core < MAX_CORES) ? core : -1;
}

// Wakes every actor thread parked on `core`. Takes the mutex, so a thread
// that has not reached its wait yet is past its last look first, and that
// look sees whatever the caller set before calling.
static void actor_park_broadcast(int core) {
    if (core < 0 ||
        atomic_load_explicit(&g_actor_park_state, memory_order_acquire) != 2) {
        return;
    }
    pthread_mutex_lock(&g_actor_park_mutex[core]);
    pthread_cond_broadcast(&g_actor_park_cond[core]);
    pthread_mutex_unlock(&g_actor_park_mutex[core]);
}

static void actor_thread_wake(ActorBase* actor) {
    // Pairs with the fence in scheduler_actor_thread_park. The message the
    // caller has just put in the inbox is seen by the thread's last look at
    // it, or this load sees the thread parked, or both: without the two
    // fences each side could miss the other's store, and the thread would
    // sleep on a message for a whole timed wait.
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&actor->thread_parked, memory_order_relaxed)) {
        actor_park_broadcast(actor_park_core(actor));
    }
}

int scheduler_actor_thread_park(ActorBase* actor) {
    int core = actor_park_core(actor);
    if (core < 0 ||
        atomic_load_explicit(&g_actor_park_state, memory_order_acquire) != 2) {
        return 0;
    }
    // Asleep, the thread holds no actor and reads no table, so it stops
    // being a reader: otherwise the epoch it last published would hold every
    // release back for as long as it sleeps.
    scheduler_reader_offline();
    pthread_mutex_lock(&g_actor_park_mutex[core]);
    atomic_store_explicit(&actor->thread_parked, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    // The last look, after `thread_parked` is published. A release or a stop
    // sets its mark and then broadcasts under this mutex, so the mark is seen
    // here or the broadcast ends the wait below.
    ActorInbox* ib = atomic_load_explicit(&actor->inbox, memory_order_acquire);
    if (!atomic_load_explicit(&actor->dead, memory_order_acquire) &&
        atomic_load_explicit(&schedulers[core].running, memory_order_acquire) &&
        atomic_load_explicit(&actor->mailbox.count, memory_order_acquire) == 0 &&
        (!ib || atomic_load_explicit(&ib->count, memory_order_acquire) == 0)) {
        struct timespec deadline;
        aether_park_deadline(&deadline,
                             atomic_load_explicit(&g_actor_park_ms, memory_order_relaxed));
        pthread_cond_timedwait(&g_actor_park_cond[core], &g_actor_park_mutex[core],
                               &deadline);
    }
    atomic_store_explicit(&actor->thread_parked, 0, memory_order_relaxed);
    pthread_mutex_unlock(&g_actor_park_mutex[core]);
    scheduler_reader_online();
    return 1;
}

// The actor's inbox, made by the first send. Two first sends at once each
// make one; the loser frees its own.
static ActorInbox* actor_inbox_of(ActorBase* actor) {
    ActorInbox* ib = atomic_load_explicit(&actor->inbox, memory_order_acquire);
    if (likely(ib != NULL)) return ib;
    ActorInbox* fresh = actor_inbox_new();
    if (!fresh) return NULL;
    ActorInbox* expected = NULL;
    if (atomic_compare_exchange_strong_explicit(&actor->inbox, &expected, fresh,
                                                memory_order_acq_rel,
                                                memory_order_acquire)) {
        return fresh;
    }
    free(fresh);
    return expected;
}

void scheduler_actor_thread_deliver(ActorBase* actor, Message msg) {
    AETHER_TRACE_EVENT(AE_TRACE_SPSC_ENQUEUE, actor->id, msg.type, msg.sender_id);
    ActorInbox* ib = actor_inbox_of(actor);
    if (unlikely(!ib || !actor_inbox_push(ib, msg))) {
        // Out of memory: the message cannot be kept. It was counted as
        // sent, so it is released and credited as processed, or
        // scheduler_wait() would wait for it forever.
        fprintf(stderr, "aether: out of memory queueing a message for actor %d; "
                        "it is dropped\n", actor->id);
        release_undelivered(actor, &msg);
        count_processed(1);
        return;
    }
    atomic_store_explicit(&actor->active, 1, memory_order_relaxed);
    actor_thread_wake(actor);   // its seq_cst fence orders the push before the load below
    /* The actor ended (#3298): its thread drains its inbox as it finalizes
     * the death (actor_finalize, which fences after the death bit), and a
     * message pushed after that drain would wait there uncredited, holding
     * scheduler_wait up. One of the two sees the other: this sender drops
     * what is left. A released actor's inbox goes with its block. */
    int ended = atomic_load_explicit(&actor->dead, memory_order_acquire);
    if (unlikely(ended & AETHER_ACTOR_ENDED) && !(ended & AETHER_ACTOR_RELEASED) &&
        (atomic_load_explicit(&actor->exit_flags, memory_order_acquire) & AETHER_EXIT_FINALIZED)) {
        int dropped = actor_overflow_drain(actor);
        if (dropped > 0) {
            count_processed((uint64_t)dropped);
            scheduler_count_dead_sends(dropped);
        }
    }
}

// ---------------------------------------------------------------------------
// The end of an actor (#2974)
//
// An actor ends once, by the first of its death bits (aether_actor_claim_end):
// a panic in its step, a kill or a linked actor's death (KILLED), its own
// stop() (STOPPED), or a release. The death is finalized on the thread that
// owns the actor's mailbox, while the actor steps nothing: what waits for it
// is dropped and credited, and its watchers are told (aether_watch_notify),
// so no Down is sent while its handler still runs and each sender's last
// messages before it arrive first. A panic is finalized in the step barrier,
// a stop() and an end that came during a step after the step, an actor
// thread's death at the end of its thread's loop, and an end from elsewhere
// to an actor not stepping by its core, through the core's control requests.
// A release is its own path: its watchers are told at the release and its
// messages dropped when its block is reclaimed.
// ---------------------------------------------------------------------------

static _Atomic uint64_t g_dead_sends = 0;

uint64_t scheduler_dead_sends(void) {
    return atomic_load_explicit(&g_dead_sends, memory_order_relaxed);
}

void scheduler_count_dead_sends(int n) {
    if (n > 0) atomic_fetch_add_explicit(&g_dead_sends, (uint64_t)n, memory_order_relaxed);
}

static void actor_finalize(ActorBase* actor) {
    if (atomic_fetch_or_explicit(&actor->exit_flags, AETHER_EXIT_FINALIZED, memory_order_acq_rel) &
        AETHER_EXIT_FINALIZED)
        return;
    // Pairs with a sender's fence after its push into an actor thread's
    // inbox (scheduler_actor_thread_deliver, #3298).
    atomic_thread_fence(memory_order_seq_cst);
    int drained = 0;
    Message discard;
    while (mailbox_receive(&actor->mailbox, &discard)) {
        release_undelivered_at_end(actor, &discard);
        drained++;
    }
    // Its overflow (#3241), or an actor thread's inbox (#3298).
    drained += actor_overflow_drain(actor);
    if (drained > 0) {
        count_processed((uint64_t)drained);
        scheduler_count_dead_sends(drained);
    }
    const char* reason = aether_actor_death_reason(actor);
    aether_watch_notify(actor, reason ? reason : "normal");
}

void scheduler_actor_thread_finalize(ActorBase* actor) {
    int d = atomic_load_explicit(&actor->dead, memory_order_acquire);
    if ((d & AETHER_ACTOR_ENDED) && !(d & AETHER_ACTOR_RELEASED)) actor_finalize(actor);
}

/* A finalize request for `actor`, to core `core`'s loop. 0 when that loop
 * takes no more (its thread has left it): the caller finalizes the death
 * itself, as nothing steps the actor any more. */
static int control_post(int core, ActorBase* actor) {
    Scheduler* s = &schedulers[core];
    while (atomic_flag_test_and_set_explicit(&s->control_lock, memory_order_acquire)) AETHER_PAUSE();
    if (s->control_closed) {
        atomic_flag_clear_explicit(&s->control_lock, memory_order_release);
        return 0;
    }
    if (s->control_count == s->control_cap) {
        int cap = s->control_cap ? s->control_cap * 2 : 8;
        ActorBase** grown = (ActorBase**)realloc(s->control, (size_t)cap * sizeof(ActorBase*));
        if (!grown) {
            atomic_flag_clear_explicit(&s->control_lock, memory_order_release);
            fprintf(stderr, "aether: out of memory ending actor %d; it ends at its next step\n",
                    actor->id);
            return 1;
        }
        s->control = grown;
        s->control_cap = cap;
    }
    s->control[s->control_count++] = actor;
    // Counted until the request is done, for scheduler_wait: the Downs
    // its finalize sends are not sent yet.
    atomic_fetch_add_explicit(&s->control_pending, 1, memory_order_release);
    atomic_flag_clear_explicit(&s->control_lock, memory_order_release);
    sched_wake(s);
    return 1;
}

/* The core's finalize requests, on its thread where it steps nothing, or
 * from its relief: an actor stepping lower on this thread is finalized by
 * its own step's end instead. One that moved is passed to its core. How
 * many it took: each changes what wait_for_idle() counts (#3966). */
static int control_run(Scheduler* sched) {
    if (likely(!atomic_load_explicit(&sched->control_pending, memory_order_acquire))) return 0;
    while (atomic_flag_test_and_set_explicit(&sched->control_lock, memory_order_acquire)) AETHER_PAUSE();
    ActorBase** list = sched->control;
    int n = sched->control_count;
    sched->control = NULL;
    sched->control_count = 0;
    sched->control_cap = 0;
    atomic_flag_clear_explicit(&sched->control_lock, memory_order_release);
    for (int i = 0; i < n; i++) {
        ActorBase* actor = list[i];
        int d = atomic_load_explicit(&actor->dead, memory_order_acquire);
        int core = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
        if (!(d & AETHER_ACTOR_ENDED) || (d & AETHER_ACTOR_RELEASED) ||
            (atomic_load_explicit(&actor->exit_flags, memory_order_acquire) & AETHER_EXIT_FINALIZED)) {
            // Nothing to do.
        } else if (core != sched->core_id && core >= 0 && core < num_cores &&
                   control_post(core, actor)) {
            // Its core's now. One that takes no more requests has left its
            // loop and steps nothing: finalized here, below.
        } else if (!atomic_flag_test_and_set_explicit(&actor->step_lock, memory_order_acquire)) {
            // Read again under the lock: a restart in place may have
            // brought it alive meanwhile (#2974).
            d = atomic_load_explicit(&actor->dead, memory_order_acquire);
            if ((d & AETHER_ACTOR_ENDED) && !(d & AETHER_ACTOR_RELEASED)) actor_finalize(actor);
            atomic_flag_clear_explicit(&actor->step_lock, memory_order_release);
        }
        // else stepping lower on this thread: its step's end finalizes it.
        atomic_fetch_sub_explicit(&sched->control_pending, 1, memory_order_release);
    }
    free(list);
    return n;
}

/* An ask the ended actor is waiting in, as its core's innermost ask, ends at
 * once (its wait checks the bit when woken). Read under the core's lock,
 * under which the asker puts the slot back before it lets it go. */
static void wake_ended_asker(ActorBase* actor) {
    int core = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
    if (core < 0 || core >= num_cores) return;
    Scheduler* s = &schedulers[core];
    while (atomic_flag_test_and_set_explicit(&s->actor_lock.lock, memory_order_acquire)) AETHER_PAUSE();
    if (atomic_load_explicit(&s->asking, memory_order_acquire) > 0 &&
        atomic_load_explicit(&s->ask_asker, memory_order_acquire) == actor) {
        ActorReplySlot* slot = atomic_load_explicit(&s->ask_slot, memory_order_acquire);
        if (slot) {
            pthread_mutex_lock(&slot->mutex);
            pthread_cond_signal(&slot->cond);
            pthread_mutex_unlock(&slot->mutex);
        }
    }
    atomic_flag_clear_explicit(&s->actor_lock.lock, memory_order_release);
}

/* A reborn actor is alive (#2974): its core is told through its ready list
 * (#3540), and puts a receive timeout of the new incarnation in its heap. */
void scheduler_actor_revived(ActorBase* actor) {
    int core = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
    if (core >= 0 && core < num_cores) ready_push(actor);
}

int scheduler_actor_end(ActorBase* actor, const char* reason, int bit) {
    if (!actor || !aether_actor_claim_end(actor, reason, bit)) return 0;
    if (actor->auto_process) {
        // Its thread leaves its loop at the bit and finalizes the death
        // there; asleep in its park, it is woken. Gone already, nothing else
        // takes its mailbox or inbox, and the death is finalized here.
        if (atomic_load_explicit(&actor->dead, memory_order_acquire) & AETHER_ACTOR_THREAD_GONE)
            actor_finalize(actor);
        else
            actor_park_broadcast(actor_park_core(actor));
        return 1;
    }
    wake_ended_asker(actor);
    int core = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
    /* #3399: posted only where a core thread will take the request, once
     * the scheduler is initialized and its threads started. Initialized
     * is not running: scheduler_init sets the state before
     * scheduler_start makes the threads, and a request posted between the
     * two waited for a start that a C host may never make, so the death
     * was never finalized, no Down went out and no link took it. */
    /* And while the cores are stopping (scheduler_shutdown has left the
     * running state, but a core thread may still be in a step of the actor,
     * a receive timeout's arm say, which the shutdown does not wait for):
     * finalized here, it was drained and its watchers told while its
     * handler ran on its core. Posted, the core finalizes it when the step
     * returns, or on its way out of its loop; a core that has left its loop
     * refuses the request, and nothing steps the actor any more. */
    if (core >= 0 && core < num_cores &&
        atomic_load_explicit(&g_threads_started, memory_order_acquire) &&
        control_post(core, actor)) {
        return 1;
    }
    // No core runs it (the scheduler is not running, its threads are not
    // started, or its core has left its loop): nothing steps it or delivers
    // to it, so it is finalized here.
    actor_finalize(actor);
    return 1;
}

AETHER_COLD static void overflow_append(int target, ActorBase* actor, Message msg) {
    if (unlikely(target < 0 || target > MAX_CORES)) {
        fprintf(stderr, "aether: overflow_append: target %d out of range [0, %d]\n",
                target, MAX_CORES);
        return;
    }
    OverflowBuf* b = &tls_overflow[target];
    int tail = b->head + b->count;
    if (unlikely(tail >= b->capacity)) {
        // Compact: move valid entries to front before growing
        if (b->head > 0) {
            memmove(b->actors, b->actors + b->head, (size_t)b->count * sizeof(ActorBase*));
            memmove(b->msgs,   b->msgs   + b->head, (size_t)b->count * sizeof(Message));
            b->head = 0;
            tail = b->count;
        }
        if (tail >= b->capacity) {
            int nc = b->capacity ? b->capacity * 2 : 64;
            while (nc <= tail) nc *= 2;
            ActorBase** new_actors = realloc(b->actors, (size_t)nc * sizeof(ActorBase*));
            if (unlikely(!new_actors)) {
                aether_fatal_flush();   /* the program's lines first (#3435, aether_fatal.h) */
                fprintf(stderr, "aether: OOM in overflow_append (target=%d count=%d cap=%d)\n",
                        target, b->count, b->capacity);
                abort();
            }
            b->actors = new_actors;
            Message* new_msgs = realloc(b->msgs, (size_t)nc * sizeof(Message));
            if (unlikely(!new_msgs)) {
                aether_fatal_flush();   /* the program's lines first (#3435, aether_fatal.h) */
                fprintf(stderr, "aether: OOM in overflow_append (target=%d count=%d cap=%d)\n",
                        target, b->count, b->capacity);
                abort();
            }
            b->msgs = new_msgs;
            b->capacity = nc;
        }
    }
    b->actors[tail] = actor;
    b->msgs[tail]   = msg;
    b->count++;
    tls_overflow_any = 1;
    overflow_count(1);
}

// The overflow buffers are this thread's own (thread-local), and they keep
// what they grew to, so a burst is not paid for again. A scheduler thread
// gives them back when it leaves its loop: nothing else can reach them once
// the thread is gone, and a pair of actors trading messages at full speed
// grew them to 15 to 28 MB per core, all of it lost at every scheduler
// shutdown. An entry still in one when the thread leaves (its final flush
// found the target's queue full, with the cores stopping) is dropped and
// uncounted, as a message for a released actor is.
static void scheduler_drop_dead_message(Scheduler* sched, ActorBase* actor, Message* msg);

static void overflow_release(Scheduler* sched) {
    int dropped = 0;
    for (int t = 0; t <= MAX_CORES; t++) {
        OverflowBuf* b = &tls_overflow[t];
        for (int i = b->head; i < b->head + b->count; i++) {
            ActorBase* actor = b->actors[i];
            int counted = actor && !actor->auto_process;
            // Not a death's drop: the cores are stopping.
            release_undelivered(actor, &b->msgs[i]);
            if (counted) inflight_leave(actor, 1);
            count_processed(1);
            dropped++;
        }
        free(b->actors);
        free(b->msgs);
        b->actors = NULL;
        b->msgs = NULL;
        b->head = 0;
        b->count = 0;
        b->capacity = 0;
    }
    if (dropped > 0) overflow_count(-dropped);
    tls_overflow_any = 0;
}

// The actor stepping on this thread sent into a core's queues (its own
// included) or this thread's overflow (#3967): it leaves this core only once
// the core has seen all of those empty since (actor_outbound_idle, #3240).
// A message sent outside a step (a forward, a delivery's) is no actor's.
static inline void out_mark_sender(void) {
    ActorBase* a = (ActorBase*)g_current_step_actor;
    if (a && t_core >= 0) {
        unsigned m = schedulers[t_core].out_idle_gen + 1;
        a->out_gen = m ? m : 1;
    }
}

// Queue a counted message for one of this core's own actors on this core's
// own queue, behind whatever this core's own overflow buffer holds: an entry
// there overflowed when the queue was full, so it is older, and a message
// put in the queue past it was stepped first (#3093). send_through_core
// keeps the same order for another core's queue.
static void requeue_own(int core, ActorBase* actor, Message msg) {
    out_mark_sender();
    if (tls_overflow[core].count > 0 ||
        !queue_enqueue(&schedulers[core].from_queues[core], actor, msg)) {
        overflow_append(core, actor, msg);
    }
    // The loop yields to its own queue as to the others (#3541). This
    // thread's own core: a plain store.
    atomic_store_explicit(&schedulers[core].inbound, 1, memory_order_relaxed);
}

/* Whether a message came into this core's queues since it last drained them
 * (#3541): what its stepping loops yield to. One load of a word on the line
 * `parked` is on, where has_pending_cross_core loads the head and tail of
 * every queue of the core. */
static inline int inbound_pending(Scheduler* sched) {
    return atomic_load_explicit(&sched->inbound, memory_order_relaxed) != 0;
}

/* Up to `max` steps of an alive actor with more than `above` messages, as
 * that many aether_step_safe calls make them, the context put aside once for
 * the run where the barrier allows it (#3858). The barrier checks the count
 * and the death before each later step; `more`, when given, is the calling
 * loop's condition beyond those. Returns how many ran; each took a message.
 * 0 for an actor not to step. */
static inline int aether_step_safe_run(ActorBase* actor, int above,
                                       int (*more)(ActorBase*, void*), void* ctx, int max) {
    if (!actor || !actor->step) return 0;
    if (atomic_load_explicit(&actor->dead, memory_order_acquire)) return 0;
    if (atomic_load_explicit(&actor->mailbox.count, memory_order_acquire) <= above) return 0;
    return aether_step_barrier_run(actor, actor_finalize, step_fail_slot, step_after,
                                   above, more, ctx, max);
}

/* The drain loop's condition (scheduler_thread) beyond a message waiting and
 * the actor alive: still this core's, and no inbound to yield to. */
static int drain_steps_again(ActorBase* actor, void* ctx) {
    Scheduler* sched = (Scheduler*)ctx;
    return !inbound_pending(sched) &&
           atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == sched->core_id;
}

// Try to flush deferred sends into their target from_queues.
// Called at the top of each scheduler_thread iteration.
//
// Two modes for own-core overflow:
// - SMALL (≤4096): Direct mailbox delivery + step() — fast path for normal
//   workloads (ping-pong, thread-ring) where overflow is transient.
// - LARGE (>4096): Queue-based drain (same as cross-core) — prevents the
//   20:1 amplification cascade in tree-spawning workloads (skynet) where
//   each step() generates many new cross-core sends.
//
// Cross-core: Always uses head-pointer advancement instead of memmove.
// This makes the cost O(drained) instead of O(total), eliminating the
// multi-MB memmoves that caused phase-2 stalls with large overflow.
//
// `own` 0 is a relief's (#3197): a step is under way on this thread and the
// relief steps nothing, so this core's own buffer goes through its own
// queue, as a large one does, never through the path that steps what it
// delivers.
// Set while a flush runs on this thread. Its own-core path steps actors
// before it takes their entries off the buffer, and a step that flushes in
// turn (an inline send, a relief) would deliver those entries again and
// leave the outer loop counting from a buffer it changed (#3247): the inner
// call leaves the flush to the one under way.
//
// Returns how many entries left the buffers, delivered, queued or dropped,
// and how many messages it stepped: each changes what wait_for_idle()
// counts (#3966).
static AETHER_TLS int tls_overflow_flushing = 0;

static int overflow_flush_ex(int from_core, int own) {
    if (!tls_overflow_any || tls_overflow_flushing) return 0;
    tls_overflow_flushing = 1;
    int from_idx = (from_core >= 0 && from_core < MAX_CORES) ? from_core : MAX_CORES;
    int any = 0;
    int flushed = 0;
    int direct_processed = 0;
    for (int t = 0; t < num_cores; t++) {
        OverflowBuf* b = &tls_overflow[t];
        if (b->count == 0) continue;

        // ── OWN-CORE (small overflow): direct mailbox + step() ─────────
        // Bypass the from_queue entirely for low-contention fast path.
        // When overflow is large (tree-spawn cascade), fall through to the
        // uniform queue-based path below to avoid amplification. Not while
        // this core's own queue holds messages: an entry overflowed because
        // that queue was full, so the queue's are older, and delivered past
        // them it was stepped first (#3093: 511 of a sender's messages
        // overtaken by its next 128).
        if (own && t == from_core && from_core >= 0 && b->count <= 4096 &&
            queue_size(&schedulers[from_core].from_queues[from_core]) == 0) {
            int start = b->head;
            int orig_count = b->count;
            int limit = orig_count < 128 ? orig_count : 128;
            int rem = 0;  // compacted "keep" entries [start..start+rem)
            for (int i = 0; i < limit; i++) {
                ActorBase* actor = b->actors[start + i];
                Message msg = b->msgs[start + i];
                // Acquire, as in send_local_admitted: the mailbox is written below
                // when this core has the actor, after another core may have had it.
                int ac = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
                if (unlikely(atomic_load_explicit(&actor->dead, memory_order_acquire))) {
                    // Released since it was sent: dropped and credited, as the
                    // core loop drops one (#1301), and uncounted (#3090). Put in
                    // the mailbox of a released actor, it was never processed,
                    // and scheduler_wait() waited for it.
                    int counted = !actor->auto_process;
                    scheduler_drop_dead_message(&schedulers[from_core], actor, &msg);
                    if (counted) inflight_leave(actor, 1);   // after the drop, which reads it
                    flushed++;
                } else if (ac == from_core && !actor->auto_process) {
                    if (deliver_owned(actor, msg)) {
                        inflight_leave(actor, 1);
                        atomic_store_explicit(&actor->active, 1, memory_order_relaxed);
                        flushed++;
                        // Immediately process if step_lock available
                        if (actor->step &&
                            !atomic_flag_test_and_set_explicit(&actor->step_lock, memory_order_acquire)) {
                            int p = 0, took = 0;
                            while (atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) > 0 &&
                                   p < 16 &&
                                   atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == from_core) {
                                took += aether_step_safe(actor);
                                p++;
                            }
                            atomic_flag_clear_explicit(&actor->step_lock, memory_order_release);
                            direct_processed += took;
                        }
                        // Left with messages: the loop's ready list (#3540).
                        if (atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) > 0)
                            ready_push(actor);
                    } else {
                        // Mailbox full — keep in overflow
                        b->actors[start + rem] = actor;
                        b->msgs[start + rem]   = msg;
                        rem++;
                    }
                } else if (ac >= 0 && ac < num_cores) {
                    // Actor migrated away — try to forward
                    if (queue_enqueue(&schedulers[ac].from_queues[from_idx], actor, msg)) {
                        sched_wake(&schedulers[ac]);
                        flushed++;
                    } else {
                        b->actors[start + rem] = actor;
                        b->msgs[start + rem]   = msg;
                        rem++;
                    }
                } else {
                    b->actors[start + rem] = actor;
                    b->msgs[start + rem]   = msg;
                    rem++;
                }
            }
            // Tail: entries beyond 'limit' that we didn't examine, PLUS any
            // new entries appended by step() during the loop (b->count may
            // now exceed orig_count).  Use memmove — regions may overlap
            // when rem < limit.
            int tail_count = b->count - limit;  // includes unexamined + newly added
            if (tail_count > 0 && rem < limit) {
                memmove(b->actors + start + rem, b->actors + start + limit, (size_t)tail_count * sizeof(ActorBase*));
                memmove(b->msgs   + start + rem, b->msgs   + start + limit, (size_t)tail_count * sizeof(Message));
            }
            b->count = rem + tail_count;
            // head stays at 'start' (kept entries are at [start..start+rem))
            if (b->count) any = 1;
            continue;
        }

        // ── QUEUE-BASED DRAIN (cross-core + own-core large overflow) ───
        // Enqueue entries into the target core's from_queue.  For own-core,
        // use the self-channel (from_queues[from_idx]).  Advance head pointer
        // instead of memmove — O(drained) not O(total).
        {
            LockFreeQueue* q = &schedulers[t].from_queues[from_idx];
            int start = b->head;
            int end = start + b->count;
            int i = start;
            for (; i < end; i++) {
                if (!queue_enqueue(q, b->actors[i], b->msgs[i])) {
                    break;  // Queue full — stop trying
                }
                flushed++;
            }
            int drained = i - start;
            b->head += drained;
            b->count -= drained;
            if (b->count > 0) any = 1;
            // Another core is told, as every other enqueue tells it
            // (#3087): asleep, it would sleep on these until a timeout.
            if (drained > 0 && t != from_core) sched_wake(&schedulers[t]);
            else if (drained > 0) atomic_store_explicit(&schedulers[t].inbound, 1, memory_order_relaxed);
        }
    }
    if (flushed > 0) overflow_count(-flushed);
    if (direct_processed > 0 && from_core >= 0) {
        count_processed((uint64_t)direct_processed);
    }
    /* From the buffers, not from `any`: a step in the own-core path may have
     * appended to a buffer the loop had already passed, and a flag cleared
     * over it hid the entry from every later flush (#3247). */
    int left = any;
    for (int t = 0; t < num_cores && !left; t++) left = tls_overflow[t].count > 0;
    tls_overflow_any = left;
    tls_overflow_flushing = 0;
    return flushed + direct_processed;
}

static int overflow_flush(int from_core) {
    return overflow_flush_ex(from_core, 1);
}

// The CPUs this process may run on, in ascending order, read by the thread
// that starts the scheduler before any scheduler thread places itself
// (#3106). Scheduler thread i goes to the (i mod n)-th of them. It went to
// CPU i, a number from 0: under `taskset -c 4-7` a thread bound itself to
// CPU 0, outside the CPUs the program was started on (setting a thread's
// own affinity needs no privilege), and in a cpuset cgroup a CPU outside
// the set refused the binding, so placement depended on CPU numbers. 0
// CPUs (the mask could not be read) leaves every thread where the OS puts
// it.
#define AETHER_PLACE_MAX_CPUS 1024
static int g_place_cpus[AETHER_PLACE_MAX_CPUS];
static int g_place_count = 0;

static void read_process_cpus(void) {
    g_place_count = 0;
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        for (int c = 0; c < CPU_SETSIZE && g_place_count < AETHER_PLACE_MAX_CPUS; c++)
            if (CPU_ISSET(c, &set)) g_place_cpus[g_place_count++] = c;
    }
#elif defined(_WIN32)
    // The process mask covers its processor group, numbered as
    // SetThreadIdealProcessor numbers them.
    DWORD_PTR proc_mask = 0, sys_mask = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask)) {
        for (int c = 0; c < (int)(sizeof(DWORD_PTR) * 8); c++)
            if (proc_mask & ((DWORD_PTR)1 << c)) g_place_cpus[g_place_count++] = c;
    }
#endif
}

// The CPU scheduler thread `core_id` is placed on, or -1 for none.
int scheduler_core_cpu(int core_id) {
    if (core_id < 0 || g_place_count <= 0) return -1;
    return g_place_cpus[core_id % g_place_count];
}

// Keep a scheduler thread on its CPU (NUMA awareness): bound to it on Linux,
// a hint on macOS and Windows.
//
// Linux keeps the hard binding (#3089). Measured on a 4-CPU CI runner
// (kernel 6.17) against the same threads unbound, under busy loops: bound
// won 7 of the 12 loaded cases (thread ring 10.8 against 7.4 M msg/s beside
// two loops the kernel placed, skynet up to 2.4x), lost only where another
// program's thread was pinned to a scheduler thread's own CPU (1.1x to
// 1.5x), and tied on a quiet machine. Linux moves movable load off a bound
// thread's CPU; Windows did not, which is why #3087 made it a hint there.
static void pin_to_core(int core_id) {
#ifdef __linux__
    int cpu = scheduler_core_cpu(core_id);
    if (cpu < 0) return;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpu, &cpuset);
#if defined(__ANDROID__)
    // bionic has no pthread_setaffinity_np; sched_setaffinity on the calling
    // thread's own id (0) is the same request.
    sched_setaffinity(0, sizeof(cpu_set_t), &cpuset);
#else
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
#endif
#elif defined(__APPLE__)
    // macOS uses thread affinity tags - threads with same tag tend to run on same core
    // This is a hint to the scheduler, not a hard binding (macOS design philosophy)
    thread_affinity_policy_data_t policy = { core_id + 1 };  // Tag must be > 0
    thread_policy_set(pthread_mach_thread_np(pthread_self()),
                      THREAD_AFFINITY_POLICY,
                      (thread_policy_t)&policy,
                      THREAD_AFFINITY_POLICY_COUNT);

    // Set high QoS to encourage P-core usage on Apple Silicon
    // QOS_CLASS_USER_INTERACTIVE has highest priority and prefers performance cores
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(_WIN32)
    // The ideal processor, a hint, not SetThreadAffinityMask's hard binding
    // (#3087). Bound to one logical CPU, a scheduler thread could not leave
    // it when another program's thread ran there (an editor's indexer, a
    // browser), and shared it a time slice at a time: a thread ring whose
    // path crossed such a CPU ran at a quarter of its speed, so runs fell
    // into a fast or a slow mode by where the other load landed. With the
    // hint Windows keeps the thread on its CPU and moves it when that CPU is
    // busy, as macOS's affinity tag above lets it.
    int cpu = scheduler_core_cpu(core_id);
    if (cpu >= 0) SetThreadIdealProcessor(GetCurrentThread(), (DWORD)cpu);
#endif
}

// ---------------------------------------------------------------------------
// Per-core actor table (#2486)
//
// Every writer (registration, deregistration, migration, work stealing) holds
// the core's actor_lock. Readers do not: the owning scheduler thread scans its
// table whenever it is idle, and the main thread walks every table in
// aether_scheduler_poll() and scheduler_wait(). So each word a reader looks at
// is atomic, and the orderings carry this protocol:
//
//  - A slot is stored with release and loaded with acquire. A reader that
//    finds an actor pointer also sees that actor's initialization, including
//    when the pointer reached the slot through a later swap-remove rather than
//    the append that published it.
//
//  - A table is published (release) before any count that needs it, and a
//    reader loads the count (acquire) BEFORE the table (acquire). The count it
//    reads was stored after a table large enough to hold it was published, so
//    the table it loads next is that one or a newer one, and tables only grow:
//    the count never exceeds the capacity of the table it is paired with. The
//    other order can pair a new count with the old table and index past its
//    end.
//
//  - A table that is grown out of is not freed: a reader may still be walking
//    it. It is chained on `retired` and freed by scheduler_cleanup(), after the
//    threads are joined. Each table doubles the one before, so the chain costs
//    less than the live table.
//
//  - Every slot at or past actor_count is NULL. A new table is zeroed past the
//    prefix copied into it, and a removal clears the slot it vacates, so a
//    reader holding an older, larger count finds NULL there and skips it.
// ---------------------------------------------------------------------------

// A table of `capacity` empty slots. aether_numa_alloc() is plain malloc()
// without libnuma, so the slots start as garbage until set here.
static AetherActorTable* actor_table_alloc(int capacity, int numa_node) {
    size_t size = sizeof(AetherActorTable) + (size_t)capacity * sizeof(_Atomic(ActorBase*));
    AetherActorTable* table = aether_numa_alloc(size, numa_node);
    if (!table) return NULL;
    table->retired = NULL;
    table->alloc_size = size;
    table->capacity = capacity;
    for (int i = 0; i < capacity; i++) atomic_init(&table->slots[i], NULL);
    return table;
}

// Frees a table and every table it replaced. Only once no reader is left.
static void actor_table_free_chain(AetherActorTable* table) {
    while (table) {
        AetherActorTable* older = table->retired;
        aether_numa_free(table, table->alloc_size);
        table = older;
    }
}

// The view of a core's actors for a reader that does not hold actor_lock:
// returns the table, with the number of slots to visit in *count. The count is
// loaded first; see the notes above.
static inline AetherActorTable* actor_table_snapshot(Scheduler* sched, int* count) {
    *count = atomic_load_explicit(&sched->actor_count, memory_order_acquire);
    return atomic_load_explicit(&sched->actor_table, memory_order_acquire);
}

static inline ActorBase* actor_table_read(AetherActorTable* table, int i) {
    return atomic_load_explicit(&table->slots[i], memory_order_acquire);
}

// The *_locked helpers below are for a caller holding sched->actor_lock, which
// orders them against each other; their loads are relaxed for that reason.
// Their stores are release, for the readers that do not take the lock.

static inline int actor_table_has_room_locked(Scheduler* sched) {
    AetherActorTable* table = atomic_load_explicit(&sched->actor_table, memory_order_relaxed);
    return atomic_load_explicit(&sched->actor_count, memory_order_relaxed) < table->capacity;
}

// Index of `actor` in the table, or -1 when it is not there. `hint` is the
// slot the caller last saw it in (-1 for none), checked before the scan.
static int actor_table_find_locked(Scheduler* sched, ActorBase* actor, int hint) {
    AetherActorTable* table = atomic_load_explicit(&sched->actor_table, memory_order_relaxed);
    int count = atomic_load_explicit(&sched->actor_count, memory_order_relaxed);
    if (!table) return -1;   // freed by teardown: nothing is registered
    if (hint >= 0 && hint < count &&
        atomic_load_explicit(&table->slots[hint], memory_order_relaxed) == actor) {
        return hint;
    }
    for (int i = 0; i < count; i++) {
        if (atomic_load_explicit(&table->slots[i], memory_order_relaxed) == actor) return i;
    }
    return -1;
}

// Appends `actor`. The caller has checked there is room. The actor keeps its
// slot (ActorBase.table_slot), the hint a find of it checks first and the
// tag of its ready list and timer heap entries (#3540). With `fresh`, the
// core gets an entry for it at that slot whatever entries it had (a move, a
// caller's registration): an entry made for a slot it is no longer at is
// dropped unread, so a placement makes one that holds. Under the table's
// lock, so the actor cannot leave the table, and be freed, meanwhile.
static inline void actor_table_push_locked(Scheduler* sched, ActorBase* actor, int fresh) {
    AetherActorTable* table = atomic_load_explicit(&sched->actor_table, memory_order_relaxed);
    int count = atomic_load_explicit(&sched->actor_count, memory_order_relaxed);
    atomic_store_explicit(&actor->table_slot, count, memory_order_relaxed);
    atomic_store_explicit(&table->slots[count], actor, memory_order_release);
    atomic_store_explicit(&sched->actor_count, count + 1, memory_order_release);
    if (fresh) ready_push_fresh(actor, sched->core_id, count);
}

// Removes slot `i` by moving the last actor into it, which keeps its new
// slot and gets an entry for it there (its entries name the slot it left);
// the actor removed keeps none (-1).
static inline void actor_table_remove_locked(Scheduler* sched, int i) {
    AetherActorTable* table = atomic_load_explicit(&sched->actor_table, memory_order_relaxed);
    int last = atomic_load_explicit(&sched->actor_count, memory_order_relaxed) - 1;
    ActorBase* gone = atomic_load_explicit(&table->slots[i], memory_order_relaxed);
    ActorBase* moved = atomic_load_explicit(&table->slots[last], memory_order_relaxed);
    if (moved && moved != gone) atomic_store_explicit(&moved->table_slot, i, memory_order_relaxed);
    atomic_store_explicit(&table->slots[i], moved, memory_order_release);
    atomic_store_explicit(&table->slots[last], NULL, memory_order_release);
    atomic_store_explicit(&sched->actor_count, last, memory_order_release);
    if (gone) atomic_store_explicit(&gone->table_slot, -1, memory_order_relaxed);
    if (moved && moved != gone) ready_push_fresh(moved, sched->core_id, i);
}

/* The slot `actor` last had in its core's table: a hint, which a find under
 * the table's lock checks before it scans (actor_table_find_locked). */
static inline int actor_table_slot(ActorBase* actor) {
    return atomic_load_explicit(&actor->table_slot, memory_order_relaxed);
}

// Replaces a full table with one twice its size. The new table is published
// before the caller stores the count that needs it, and the old one is kept
// for readers still walking it. Returns 0, or -1 when the allocation fails.
static int actor_table_grow_locked(Scheduler* sched, int numa_node) {
    AetherActorTable* old = atomic_load_explicit(&sched->actor_table, memory_order_relaxed);
    int count = atomic_load_explicit(&sched->actor_count, memory_order_relaxed);
    AetherActorTable* table = actor_table_alloc(old->capacity * 2, numa_node);
    if (!table) return -1;
    for (int i = 0; i < count; i++) {
        atomic_store_explicit(&table->slots[i],
                              atomic_load_explicit(&old->slots[i], memory_order_relaxed),
                              memory_order_relaxed);
    }
    table->retired = old;
    atomic_store_explicit(&sched->actor_table, table, memory_order_release);
    return 0;
}

// ---------------------------------------------------------------------------
// Actor reclamation (#2509)
//
// The table readers above take no lock, so taking a released actor out of its
// table is not enough to free it: a reader may have loaded its pointer before
// the removal, or still walk a table that was grown out of and keeps a stale
// copy of it. A released actor is therefore retired and freed later, once no
// reader can still hold it. The readers are of two kinds.
//
//  - Each core's scheduler thread is always reading: it walks its table and
//    steps actors for the whole of a loop iteration. The top of the loop is
//    its quiescent point, where it holds no actor pointer from a table. There
//    it publishes the global epoch it has just loaded (acquire) in its
//    `reclaim_epoch`. The thread starts reading only after publishing an
//    epoch (with a seq_cst fence, below) and stores 0 when it exits.
//
//  - Any other thread that walks a table (aether_scheduler_poll(),
//    scheduler_wait()) brackets the walk: it claims one of the external
//    slots with the global epoch, issues a seq_cst fence, walks, and stores 0.
//
// Releasing removes the actor from its table under the core's lock, issues a
// seq_cst fence, and takes E = the global epoch while incrementing it. The
// actor is freed once every published epoch is 0 or greater than E. Why that
// is safe, for a reader R that could have found the actor:
//
//  - R's slot store and fence, against the releaser's removal and fence, is
//    the store-buffering pattern: one of the two fences comes first in the
//    single order of seq_cst fences. If the releaser's comes first, R's table
//    loads after its own fence see the removal (and the newest table, whose
//    grow happened before the removal under the lock), so R never finds the
//    actor. If R's comes first, the reclaimer, which reads the slots after the
//    releaser's fence (through the retired list's lock), sees R's slot store
//    or a later one, and the epoch R stored was loaded before R's fence, so it
//    is at most E. Either R does not hold the actor, or its slot keeps it.
//
//  - A core thread's per-iteration store has no fence. If the reclaimer reads
//    a value greater than E there, the thread loaded that value from the
//    global epoch, which was written by the increment that produced E + 1 or a
//    later one; its acquire load synchronizes with that release, so
//    everything the thread reads afterwards sees the removal. A stale (older)
//    value only delays the free.
//
// Hence no reader dereferences a freed actor, and no reader takes a lock. A
// core blocked in a long step holds the epoch back and delays every free
// until the step returns; an idle core still wakes every PARK_MS_MAX at most.
// ---------------------------------------------------------------------------

#define AETHER_EXTERNAL_READER_SLOTS 32

/* The epoch, never 0: 0 means "not reading". Every core loads it at the top
 * of every loop iteration, so it has a line to itself (#3774): placed by
 * the linker, it sat beside next_actor_id, and each spawn anywhere took the
 * line from every core. */
static struct {
    _Atomic uint64_t epoch;
    char pad[64 - sizeof(uint64_t)];
} AETHER_ALIGNED(64) g_reclaim = { .epoch = 1 };
static _Atomic uint64_t g_external_reader[AETHER_EXTERNAL_READER_SLOTS];

// Set on a core's scheduler thread, whose own `reclaim_epoch` already covers
// any walk it makes (aether_scheduler_poll() called from a step, say).
static AETHER_TLS int t_reclaim_core_thread = 0;

// Readers that are neither a core thread nor a bracketed walk (#2517): a
// per-actor thread (aether_actor_thread) runs a step whose sends read their
// targets' state (dead, assigned_core, inflight) and may touch them after the
// step. It sends as a foreign thread (#3246), so it never steps another actor
// itself, but it reads them as a core does. Such a thread holds a
// record for as long as it runs and treats it as a core treats its
// `reclaim_epoch`: the epoch in it is refreshed at the top of its loop, the
// one point where it holds no actor it found through a table. The records
// live for the process (a thread exits without a join to wait for, so none
// is freed) and are reused; the list only grows.
typedef struct ReclaimReader {
    _Atomic uint64_t epoch;      // 0 while nothing reads through this record
    _Atomic int in_use;
    struct ReclaimReader* next;
} ReclaimReader;

static _Atomic(ReclaimReader*) g_readers = NULL;
static AETHER_TLS ReclaimReader* t_reader = NULL;

void scheduler_reader_online(void) {
    if (t_reader) return;
    ReclaimReader* r = atomic_load_explicit(&g_readers, memory_order_acquire);
    for (; r; r = r->next) {
        int expected = 0;
        if (atomic_compare_exchange_strong_explicit(&r->in_use, &expected, 1,
                                                    memory_order_acquire,
                                                    memory_order_relaxed)) {
            break;
        }
    }
    if (!r) {
        r = (ReclaimReader*)calloc(1, sizeof(ReclaimReader));
        if (!r) {
            // Without a record the thread cannot hold a free back: it
            // must not step at all, which the caller cannot do either.
            // Reading on is the use after free of #2517; say so.
            fprintf(stderr, "aether: out of memory registering a reader thread\n");
            return;
        }
        atomic_store_explicit(&r->in_use, 1, memory_order_relaxed);
        ReclaimReader* head = atomic_load_explicit(&g_readers, memory_order_relaxed);
        do {
            r->next = head;
        } while (!atomic_compare_exchange_weak_explicit(&g_readers, &head, r,
                                                        memory_order_release,
                                                        memory_order_relaxed));
    }
    t_reader = r;
    // As reclaim_core_online: publish first, then the fence that pairs with
    // a releaser's.
    uint64_t epoch = atomic_load_explicit(&g_reclaim.epoch, memory_order_acquire);
    atomic_store_explicit(&r->epoch, epoch, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
}

void scheduler_reader_quiescent(void) {
    ReclaimReader* r = t_reader;
    if (!r) return;
    // The same store a core makes at the top of its loop.
    uint64_t epoch = atomic_load_explicit(&g_reclaim.epoch, memory_order_acquire);
    if (epoch != atomic_load_explicit(&r->epoch, memory_order_relaxed)) {
        atomic_store_explicit(&r->epoch, epoch, memory_order_release);
    }
}

void scheduler_reader_offline(void) {
    ReclaimReader* r = t_reader;
    if (!r) return;
    t_reader = NULL;
    atomic_store_explicit(&r->epoch, 0, memory_order_release);
    atomic_store_explicit(&r->in_use, 0, memory_order_release);
}

typedef struct {
    ActorBase* actor;
    uint64_t epoch;
} RetiredActor;

// Released actors in the order of their epochs, oldest first. Guarded by
// g_retired_lock, which only releasing and reclaiming take.
static atomic_flag g_retired_lock = ATOMIC_FLAG_INIT;
static RetiredActor* g_retired = NULL;
static int g_retired_count = 0;
static int g_retired_capacity = 0;
static _Atomic int g_retired_pending = 0;  // g_retired_count, read without the lock

static inline void retired_lock(void) {
    while (atomic_flag_test_and_set_explicit(&g_retired_lock, memory_order_acquire)) {
        AETHER_PAUSE();
    }
}

static inline int retired_trylock(void) {
    return !atomic_flag_test_and_set_explicit(&g_retired_lock, memory_order_acquire);
}

static inline void retired_unlock(void) {
    atomic_flag_clear_explicit(&g_retired_lock, memory_order_release);
}

// A core thread starts reading: publish an epoch, then the fence that pairs
// with a releaser's (the first bullet above).
static void reclaim_core_online(Scheduler* sched) {
    t_reclaim_core_thread = 1;
    uint64_t epoch = atomic_load_explicit(&g_reclaim.epoch, memory_order_acquire);
    atomic_store_explicit(&sched->reclaim_epoch, epoch, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
}

static void reclaim_core_offline(Scheduler* sched) {
    atomic_store_explicit(&sched->reclaim_epoch, 0, memory_order_release);
    t_reclaim_core_thread = 0;
}

// Claims an external reader slot; returns its index, or -1 when the caller is
// a core thread or a registered reader thread, whose own slot or record
// already covers it.
static int reclaim_reader_enter(void) {
    if (t_reclaim_core_thread || t_reader) return -1;
    for (;;) {
        uint64_t epoch = atomic_load_explicit(&g_reclaim.epoch, memory_order_acquire);
        for (int i = 0; i < AETHER_EXTERNAL_READER_SLOTS; i++) {
            uint64_t expected = 0;
            if (atomic_load_explicit(&g_external_reader[i], memory_order_relaxed) == 0 &&
                atomic_compare_exchange_strong_explicit(&g_external_reader[i], &expected, epoch,
                                                        memory_order_relaxed,
                                                        memory_order_relaxed)) {
                atomic_thread_fence(memory_order_seq_cst);
                return i;
            }
        }
        // More concurrent walkers than slots: wait for one to finish.
        aether_sched_yield();
    }
}

static void reclaim_reader_exit(int slot) {
    if (slot >= 0) atomic_store_explicit(&g_external_reader[slot], 0, memory_order_release);
}

// ---------------------------------------------------------------------------
// Released actors keep their memory (#2517)
//
// A send takes a raw ActorBase* and reads `dead` first. Nothing may send to a
// released actor, but a send that breaks the contract must not read freed
// memory, so a reclaimed actor's block does not go back to the allocator: it
// stays marked released, in the bucket for its size, and the next spawn of
// that size takes it back. A late send to it is dropped, counted and reported
// once. One made after the block has become another actor reaches that
// actor: a raw pointer cannot tell the two apart. A block goes back to its
// bucket once it is reclaimed, and a spawn takes it once no message is on
// its way to it; a spawn before then takes a fresh block. So a bucket holds
// at most as many blocks as were once, at the same time, live, released and
// not yet reclaimed, or awaited by a message: how many depends on the cores'
// timing as well as on the program (#3385). The buckets are freed with the
// tables.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Fresh actor blocks (#3967)
//
// A spawn that finds no kept block of its size (below) takes a fresh one
// from its thread's chunk: AETHER_ACTOR_ALIGN-aligned blocks carved, in
// order, from an allocation of AETHER_ACTOR_CHUNK bytes. An aligned
// allocation per actor cost a spawn 0.30 of its 0.39 us on Windows
// (_aligned_malloc), in skynet, whose spawning was 59% of its core's busy
// time. A block never goes back on its own: a released actor's block is
// kept for the next spawn of its size, as before, and the chunks are freed
// with the kept blocks, when the tables go. A block larger than an eighth of
// a chunk, and one for a core other than the spawning thread's (another
// NUMA node, perhaps), is allocated on its own, as before.
// ---------------------------------------------------------------------------

#ifndef AETHER_ACTOR_CHUNK
#define AETHER_ACTOR_CHUNK (256 * 1024)
#endif
// Under AddressSanitizer every block stays an allocation of its own: carved
// side by side, a write past one actor would land in the next unseen.
#if defined(__SANITIZE_ADDRESS__)
#  define AETHER_ACTOR_CHUNKS 0
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define AETHER_ACTOR_CHUNKS 0
#  endif
#endif
#ifndef AETHER_ACTOR_CHUNKS
#  define AETHER_ACTOR_CHUNKS 1
#endif

typedef struct {
    char* base;
} ActorChunk;

static atomic_flag g_chunk_lock = ATOMIC_FLAG_INIT;
static ActorChunk* g_chunks = NULL;
static int g_chunk_count = 0;
static int g_chunk_cap = 0;
static AETHER_TLS char* t_chunk_at = NULL;    // the next block of this thread's chunk
static AETHER_TLS char* t_chunk_end = NULL;
static AETHER_TLS int t_chunk_node = -2;      // the NUMA node it is on
// The chunks' lifetime, counted: chunks_free_all ends one. A thread that is
// no core's (the main thread, a worker, an actor's own thread) spawns from
// a chunk too and outlives the scheduler, so its carving point is good only
// in the lifetime it was taken in (t_chunk_gen); in a later one it named a
// freed chunk.
static atomic_uint g_chunk_gen = 1;
static AETHER_TLS unsigned t_chunk_gen = 0;

// A block of `size` (a multiple of AETHER_ACTOR_ALIGN) on `node`, from this
// thread's chunk; NULL when the block is not one a chunk holds, or no chunk
// could be had.
static ActorBase* actor_block_from_chunk(size_t size, int node) {
    if (!AETHER_ACTOR_CHUNKS || size > AETHER_ACTOR_CHUNK / 8) return NULL;
    unsigned gen = atomic_load_explicit(&g_chunk_gen, memory_order_acquire);
    if (t_chunk_gen != gen) {   // taken in a lifetime whose chunks are freed
        t_chunk_at = t_chunk_end = NULL;
        t_chunk_node = -2;
        t_chunk_gen = gen;
    }
    if (!t_chunk_at || t_chunk_node != node || (size_t)(t_chunk_end - t_chunk_at) < size) {
        char* base = aether_numa_alloc_aligned(AETHER_ACTOR_CHUNK, AETHER_ACTOR_ALIGN, node);
        if (!base) return NULL;
        while (atomic_flag_test_and_set_explicit(&g_chunk_lock, memory_order_acquire)) AETHER_PAUSE();
        if (g_chunk_count == g_chunk_cap) {
            int cap = g_chunk_cap ? g_chunk_cap * 2 : 64;
            ActorChunk* grown = realloc(g_chunks, (size_t)cap * sizeof(ActorChunk));
            if (!grown) {
                atomic_flag_clear_explicit(&g_chunk_lock, memory_order_release);
                aether_numa_free_aligned(base, AETHER_ACTOR_CHUNK);
                return NULL;
            }
            g_chunks = grown;
            g_chunk_cap = cap;
        }
        g_chunks[g_chunk_count++].base = base;
        atomic_flag_clear_explicit(&g_chunk_lock, memory_order_release);
        // The rest of the chunk before stays unused: at most an eighth.
        t_chunk_at = base;
        t_chunk_end = base + AETHER_ACTOR_CHUNK;
        t_chunk_node = node;
    }
    ActorBase* block = (ActorBase*)(void*)t_chunk_at;
    t_chunk_at += size;
    return block;
}

// For tests (#4166): whether this thread's carving point is a chunk of the
// scheduler's current lifetime, 1 or 0; -1 where actors are not carved from
// chunks. What a spawn after a restart must leave true: the point it had
// named a chunk the cleanup freed. An address test of the same property
// flaked, the allocator handing the freed region back.
int scheduler_thread_chunk_current(void) {
    if (!AETHER_ACTOR_CHUNKS) return -1;
    return t_chunk_at != NULL &&
           t_chunk_gen == atomic_load_explicit(&g_chunk_gen, memory_order_acquire);
}

static int chunk_cmp(const void* a, const void* b) {
    const char* x = ((const ActorChunk*)a)->base;
    const char* y = ((const ActorChunk*)b)->base;
    return x < y ? -1 : x > y;
}

// Whether `p` is a block of a chunk: by a walk of the chunks, or, with
// `sorted` (the chunks sorted by chunks_sort), by halving.
static int in_chunk(const void* p, int sorted) {
    const char* c = (const char*)p;
    if (!sorted) {
        for (int i = 0; i < g_chunk_count; i++)
            if (c >= g_chunks[i].base && c < g_chunks[i].base + AETHER_ACTOR_CHUNK) return 1;
        return 0;
    }
    int lo = 0, hi = g_chunk_count - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (c < g_chunks[mid].base) hi = mid - 1;
        else if (c >= g_chunks[mid].base + AETHER_ACTOR_CHUNK) lo = mid + 1;
        else return 1;
    }
    return 0;
}

// Gives an actor's block back, unless a chunk holds it (the chunk goes with
// the tables). `sorted` as in_chunk.
static void actor_block_free(ActorBase* actor, int sorted) {
    if (in_chunk(actor, sorted)) return;
    aether_numa_free_aligned(actor, actor->alloc_size);
}

// The chunks, once nothing is carved from them any more.
static void chunks_free_all(void) {
    while (atomic_flag_test_and_set_explicit(&g_chunk_lock, memory_order_acquire)) AETHER_PAUSE();
    for (int i = 0; i < g_chunk_count; i++) aether_numa_free_aligned(g_chunks[i].base, AETHER_ACTOR_CHUNK);
    free(g_chunks);
    g_chunks = NULL;
    g_chunk_count = g_chunk_cap = 0;
    // Every thread's carving point named a freed chunk: each drops its own
    // at its next spawn (actor_block_from_chunk), this one now.
    atomic_fetch_add_explicit(&g_chunk_gen, 1, memory_order_release);
    atomic_flag_clear_explicit(&g_chunk_lock, memory_order_release);
    t_chunk_at = t_chunk_end = NULL;
    t_chunk_node = -2;
}

typedef struct {
    size_t size;
    ActorBase** blocks;
    int count;
    int capacity;
} TombstoneBucket;

static atomic_flag g_tombstone_lock = ATOMIC_FLAG_INIT;
static TombstoneBucket* g_tombstones = NULL;
static int g_tombstone_buckets = 0;
static int g_tombstone_bucket_cap = 0;

static inline void tombstone_lock(void) {
    while (atomic_flag_test_and_set_explicit(&g_tombstone_lock, memory_order_acquire)) {
        AETHER_PAUSE();
    }
}

static inline void tombstone_unlock(void) {
    atomic_flag_clear_explicit(&g_tombstone_lock, memory_order_release);
}

static TombstoneBucket* tombstone_bucket_locked(size_t size, int create) {
    for (int i = 0; i < g_tombstone_buckets; i++) {
        if (g_tombstones[i].size == size) return &g_tombstones[i];
    }
    if (!create) return NULL;
    if (g_tombstone_buckets == g_tombstone_bucket_cap) {
        int cap = g_tombstone_bucket_cap ? g_tombstone_bucket_cap * 2 : 8;
        TombstoneBucket* grown = realloc(g_tombstones, (size_t)cap * sizeof(TombstoneBucket));
        if (!grown) return NULL;
        g_tombstones = grown;
        g_tombstone_bucket_cap = cap;
    }
    TombstoneBucket* b = &g_tombstones[g_tombstone_buckets++];
    b->size = size;
    b->blocks = NULL;
    b->count = 0;
    b->capacity = 0;
    return b;
}

// Keeps a reclaimed actor's block for the next spawn of its size.
static void tombstone_keep(ActorBase* actor) {
    tombstone_lock();
    TombstoneBucket* b = tombstone_bucket_locked(actor->alloc_size, 1);
    if (b && b->count == b->capacity) {
        int cap = b->capacity ? b->capacity * 2 : 16;
        ActorBase** grown = realloc(b->blocks, (size_t)cap * sizeof(ActorBase*));
        if (grown) {
            b->blocks = grown;
            b->capacity = cap;
        }
    }
    if (b && b->count < b->capacity) {
        b->blocks[b->count++] = actor;
        tombstone_unlock();
        return;
    }
    tombstone_unlock();
    // Out of memory to keep it: a late send would then read freed memory,
    // which is the contract violation's own risk; the block goes back
    // (a chunk's goes with the chunk).
    while (atomic_flag_test_and_set_explicit(&g_chunk_lock, memory_order_acquire)) AETHER_PAUSE();
    int chunked = in_chunk(actor, 0);
    atomic_flag_clear_explicit(&g_chunk_lock, memory_order_release);
    if (!chunked) aether_numa_free_aligned(actor, actor->alloc_size);
}

// The most recently kept block of this size that no message is on its way
// to, or NULL. A message sent to the released actor before its release can
// still be in a core's queue, counted in the block's `inflight` (#3090); the
// core that dequeues it drops it, the block still marked released, and
// uncounts it. Handed to a new actor first, the block would have taken that
// message as the new actor's, and its uncount from the new actor's count.
static ActorBase* tombstone_take(size_t size) {
    ActorBase* actor = NULL;
    tombstone_lock();
    TombstoneBucket* b = tombstone_bucket_locked(size, 0);
    for (int k = b ? b->count - 1 : -1; k >= 0 && !actor; k--) {
        if (atomic_load_explicit(&b->blocks[k]->inflight, memory_order_acquire) != 0) continue;
        // An entry a core's ready list or timer heap may still hold for the
        // block is not a reason to keep it (#3540): a core reads an entry's
        // actor only while its table holds it at the entry's slot, and a
        // block placed there again is that actor, which a look costs nothing.
        actor = b->blocks[k];
        b->blocks[k] = b->blocks[--b->count];
    }
    tombstone_unlock();
    return actor;
}

// Returns every kept block to the allocator: the scheduler's tables are
// going, and with them any pointer a late send could still use.
static void tombstone_free_all(void) {
    tombstone_lock();
    // Sorted once, so each block's look is a halving (a million actors are
    // about four thousand chunks).
    if (g_chunk_count > 1) qsort(g_chunks, (size_t)g_chunk_count, sizeof(ActorChunk), chunk_cmp);
    for (int i = 0; i < g_tombstone_buckets; i++) {
        TombstoneBucket* b = &g_tombstones[i];
        for (int k = 0; k < b->count; k++) {
            actor_block_free(b->blocks[k], 1);
        }
        free(b->blocks);
    }
    free(g_tombstones);
    g_tombstones = NULL;
    g_tombstone_buckets = 0;
    g_tombstone_bucket_cap = 0;
    tombstone_unlock();
}

// Sends dropped because their target had been released, and the one
// diagnostic they get.
static _Atomic uint64_t g_released_sends = 0;
static atomic_flag g_released_send_reported = ATOMIC_FLAG_INIT;

uint64_t scheduler_released_sends(void) {
    return atomic_load_explicit(&g_released_sends, memory_order_relaxed);
}

// A message `actor` will not handle: what travels with it is released,
// what its fields own among it (#3142), and an ask's asker learns that no
// reply is coming. Any processed credit is the caller's: a message to a dead
// actor is not counted yet, one taken from its queues is. A released target
// means a send against the release contract.
static void release_undelivered(ActorBase* actor, Message* msg) {
    aether_mailbox_untake(actor, msg->type);   // its place under a bound (#2974)
    aether_message_drop(actor, msg);
    if (msg->_reply_slot) reply_slot_fail((ActorReplySlot*)msg->_reply_slot, AETHER_ASK_DEAD);
}

/* As release_undelivered, for what an ended actor leaves undelivered as its
 * death is finalized (#3401): a panic in the release is reported and the
 * drain goes on (aether_message_drop_at_end). */
static void release_undelivered_at_end(ActorBase* actor, Message* msg) {
    aether_mailbox_untake(actor, msg->type);
    aether_message_drop_at_end(actor, msg);
    if (msg->_reply_slot) reply_slot_fail((ActorReplySlot*)msg->_reply_slot, AETHER_ASK_DEAD);
}

AETHER_COLD static void send_to_dead_actor(ActorBase* actor, Message* msg) {
    AETHER_TRACE_EVENT(AE_TRACE_DROP_DEAD, actor ? actor->id : 0, msg->type, msg->sender_id);
    release_undelivered(actor, msg);
    if (actor && (atomic_load_explicit(&actor->dead, memory_order_relaxed) & AETHER_ACTOR_RELEASED)) {
        atomic_fetch_add_explicit(&g_released_sends, 1, memory_order_relaxed);
        if (!atomic_flag_test_and_set_explicit(&g_released_send_reported, memory_order_relaxed)) {
            fprintf(stderr, "aether: message type %d sent to actor %d after its release; "
                            "dropped (reported once)\n", msg->type, actor->id);
        }
    } else if (actor) {
        scheduler_count_dead_sends(1);   // a panicked, killed or stopped one (#2974)
    }
}

// Plain sends dropped at a full bounded mailbox (#2974), and their one
// diagnostic.
static _Atomic uint64_t g_full_drops = 0;
static atomic_flag g_full_drop_reported = ATOMIC_FLAG_INIT;

uint64_t scheduler_full_drops(void) {
    return atomic_load_explicit(&g_full_drops, memory_order_relaxed);
}

/* A send to a bounded actor (#2974): 1 when `msg` is accepted (or the
 * actor has no bound). Refused, it is released here, never blocked on:
 * an ask learns at once that the mailbox is full, a plain send is counted
 * in the actor's full_drops and the total, reported once. It never took a
 * place, so the release is not release_undelivered's. */
static int bound_admits(ActorBase* actor, Message* msg) {
    if (aether_mailbox_admit(actor, msg->type)) return 1;
    aether_message_drop(actor, msg);
    if (msg->_reply_slot) {
        reply_slot_fail((ActorReplySlot*)msg->_reply_slot, AETHER_ASK_FULL);
        return 0;
    }
    atomic_fetch_add_explicit(&actor->full_drops, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_full_drops, 1, memory_order_relaxed);
    if (!atomic_flag_test_and_set_explicit(&g_full_drop_reported, memory_order_relaxed)) {
        fprintf(stderr, "aether: message type %d to actor %d dropped: its mailbox is full "
                        "(bound %d); counted by actors.full_drops (reported once)\n",
                msg->type, actor->id,
                atomic_load_explicit(&actor->mailbox_bound, memory_order_relaxed));
    }
    return 0;
}

/* #2912: a thread the scheduler does not own (the main thread, a std.worker
 * job, an http pool worker, a C host's thread) reaches a core's queues and
 * lock only while the scheduler runs. It counts itself in g_foreign_senders,
 * then reads the state; teardown changes the state, then waits for the
 * count to drain before it touches a core. So a sender either sees the
 * scheduler not running, and its send is dropped and reported, or finishes
 * before any core goes. */
static _Atomic uint64_t g_stopped_sends = 0;
static atomic_flag g_stopped_send_reported = ATOMIC_FLAG_INIT;

uint64_t scheduler_stopped_sends(void) {
    return atomic_load_explicit(&g_stopped_sends, memory_order_relaxed);
}

static int foreign_send_enter(void) {
    atomic_fetch_add(&g_foreign_senders, 1);
    if (atomic_load(&g_sched_state) == 2) return 1;
    atomic_fetch_sub(&g_foreign_senders, 1);
    return 0;
}

static void foreign_send_leave(void) {
    atomic_fetch_sub(&g_foreign_senders, 1);
}

AETHER_COLD static void send_while_stopped(ActorBase* actor, Message* msg) {
    release_undelivered(actor, msg);
    atomic_fetch_add_explicit(&g_stopped_sends, 1, memory_order_relaxed);
    if (!atomic_flag_test_and_set_explicit(&g_stopped_send_reported, memory_order_relaxed)) {
        fprintf(stderr, "aether: message type %d sent to actor %d while the scheduler is not "
                        "running; dropped (reported once)\n", msg->type, actor ? actor->id : 0);
    }
}

/* Teardown's side, once g_sched_state no longer says running. */
static void wait_for_foreign_senders(void) {
    while (atomic_load(&g_foreign_senders) != 0) AETHER_PAUSE();
}

AetherActorRef scheduler_actor_ref(ActorBase* actor) {
    AetherActorRef ref = { actor, actor ? __atomic_load_n(&actor->id, __ATOMIC_ACQUIRE) : 0 };
    return ref;
}

void scheduler_send_ref(AetherActorRef ref, Message msg) {
    if (ref.actor && __atomic_load_n(&ref.actor->id, __ATOMIC_ACQUIRE) == ref.id) {
        scheduler_send_remote(ref.actor, msg, current_core_id);
        return;
    }
    // The block is another actor's now: the one the reference was taken
    // from was released. Its message definitions need not be the
    // sender's, so the payload alone is freed.
    release_undelivered(NULL, &msg);
    atomic_fetch_add_explicit(&g_released_sends, 1, memory_order_relaxed);
    if (!atomic_flag_test_and_set_explicit(&g_released_send_reported, memory_order_relaxed)) {
        fprintf(stderr, "aether: message type %d sent to actor %d after its release; "
                        "dropped (reported once)\n", msg.type, ref.id);
    }
}

static void actor_free_now(ActorBase* actor) {
    // Whatever is still in the mailbox was sent against the release contract.
    // Release it and credit it as processed, as a panicked actor's drain does,
    // or scheduler_wait() would wait for it forever.
    int drained = 0;
    Message discard;
    while (mailbox_receive(&actor->mailbox, &discard)) {
        release_undelivered(actor, &discard);
        drained++;
    }
    if (drained > 0) {
        count_processed((uint64_t)drained);
    }
    // So is whatever still waits in an actor thread's inbox (#2598): it was
    // counted as sent and is released and credited the same way. The inbox
    // is the actor's alone, as is the SPSC queue send_buffer_flush makes;
    // the block kept below covers neither.
    ActorInbox* ib = atomic_exchange_explicit(&actor->inbox, NULL, memory_order_acq_rel);
    if (ib) {
        int left = 0;
        Message spill[AETHER_INBOX_RING];
        int got;
        while ((got = actor_inbox_take(ib, spill, AETHER_INBOX_RING)) > 0) {
            for (int k = 0; k < got; k++) release_undelivered(actor, &spill[k]);
            left += got;
        }
        if (left > 0) {
            count_processed((uint64_t)left);
        }
        free(ib);
    }
    // Its death notices go with it (#2974).
    aether_watch_free(actor);
    if (actor->spsc_queue) {
        free(actor->spsc_queue);
        actor->spsc_queue = NULL;
    }
    // A caller's actor (scheduler_register_actor) is the caller's to free.
    if (!actor->scheduler_owned) return;
    // What the state owns goes before the block is kept (#2528). Nothing
    // steps the actor any more: a retired one is freed only past every
    // reader's epoch, a teardown's once the threads are joined.
    if (actor->destroy_state) {
        actor->destroy_state(actor);
        actor->destroy_state = NULL;
    }
    tombstone_keep(actor);
}

// Frees every retired actor that no reader can still hold. `wait` takes the
// lock even when contended; a core thread passes 0 and tries again next time.
static void actor_reclaim(int wait) {
    if (atomic_load_explicit(&g_retired_pending, memory_order_relaxed) == 0) return;
    if (wait) retired_lock();
    else if (!retired_trylock()) return;

    // The oldest epoch any reader still holds.
    uint64_t oldest = UINT64_MAX;
    for (int c = 0; c < MAX_CORES; c++) {
        uint64_t e = atomic_load_explicit(&schedulers[c].reclaim_epoch, memory_order_acquire);
        if (e != 0 && e < oldest) oldest = e;
    }
    for (int i = 0; i < AETHER_EXTERNAL_READER_SLOTS; i++) {
        uint64_t e = atomic_load_explicit(&g_external_reader[i], memory_order_acquire);
        if (e != 0 && e < oldest) oldest = e;
    }
    for (ReclaimReader* r = atomic_load_explicit(&g_readers, memory_order_acquire);
         r; r = r->next) {
        uint64_t e = atomic_load_explicit(&r->epoch, memory_order_acquire);
        if (e != 0 && e < oldest) oldest = e;
    }

    // Past every reader's epoch. An entry a core's ready list or timer heap
    // still holds for it does not keep it (#3540): a retired actor is out of
    // its table, and a core reads an entry's actor only while its table
    // holds it at the entry's slot; a core that read it there before the
    // release is in a pass that holds the actor's epoch back.
    int passed = 0, kept = 0;
    while (passed < g_retired_count && g_retired[passed].epoch < oldest) {
        actor_free_now(g_retired[passed].actor);
        passed++;
    }
    if (passed > kept) {
        memmove(g_retired + kept, g_retired + passed,
                (size_t)(g_retired_count - passed) * sizeof(RetiredActor));
        g_retired_count -= passed - kept;
        atomic_store_explicit(&g_retired_pending, g_retired_count, memory_order_relaxed);
    }
    retired_unlock();
}

// Waits until every released actor has been ended (its state destroyed, its
// block kept for reuse), which otherwise happens on the core threads' own
// schedule once every reader has moved past it (#2528). For a host or a test
// that wants the memory of released actors settled before it measures or
// goes on; bounded, so a core blocked in a long step cannot hang it.
int scheduler_reclaim_released(void) {
    // A parked core keeps the epoch it last published until it wakes (up to
    // PARK_MS_MAX), so the cores are woken to republish, and the wait is by
    // time, well past one park, not by spins.
    for (int rounds = 0; rounds < 2500; rounds++) {
        if (atomic_load_explicit(&g_retired_pending, memory_order_acquire) == 0) return 0;
        actor_reclaim(1);
        if (atomic_load_explicit(&g_retired_pending, memory_order_acquire) == 0) return 0;
        for (int c = 0; c < num_cores; c++) sched_wake(&schedulers[c]);
        aether_usleep(200);
    }
    return atomic_load_explicit(&g_retired_pending, memory_order_acquire);
}

// Frees every retired actor without asking. Only once no reader is left:
// the threads are joined and nothing else walks the tables.
static void actor_reclaim_all(void) {
    retired_lock();
    for (int i = 0; i < g_retired_count; i++) actor_free_now(g_retired[i].actor);
    free(g_retired);
    g_retired = NULL;
    g_retired_count = 0;
    g_retired_capacity = 0;
    atomic_store_explicit(&g_retired_pending, 0, memory_order_relaxed);
    retired_unlock();
}

// Queues an actor that is no longer in any table to be freed.
static void actor_retire(ActorBase* actor) {
    // The releaser's fence of the store-buffering pair: it orders the removal
    // the caller made before the epoch is taken.
    atomic_thread_fence(memory_order_seq_cst);
    retired_lock();
    if (g_retired_count == g_retired_capacity) {
        int cap = g_retired_capacity ? g_retired_capacity * 2 : 64;
        RetiredActor* grown = realloc(g_retired, (size_t)cap * sizeof(RetiredActor));
        if (!grown) {
            // Freeing now could hand a reader freed memory; keeping the actor
            // costs only its memory.
            retired_unlock();
            fprintf(stderr, "aether: out of memory retiring actor %d; it is not freed\n",
                    actor->id);
            return;
        }
        g_retired = grown;
        g_retired_capacity = cap;
    }
    // Taken under the lock, so the list stays in epoch order.
    uint64_t epoch = atomic_fetch_add_explicit(&g_reclaim.epoch, 1, memory_order_seq_cst);
    g_retired[g_retired_count].actor = actor;
    g_retired[g_retired_count].epoch = epoch;
    g_retired_count++;
    atomic_store_explicit(&g_retired_pending, g_retired_count, memory_order_relaxed);
    retired_unlock();
}

int scheduler_released_actors_pending(void) {
    return atomic_load_explicit(&g_retired_pending, memory_order_relaxed);
}

// Whether any from_queue of this core holds a message: the park's last look
// before it sleeps. The loops that step an actor many times yield on the
// `inbound` hint instead (inbound_pending, #3541), one load where this is
// the head and tail of every queue.
static inline int has_pending_cross_core(Scheduler* sched) {
    for (int q = 0; q <= MAX_CORES; q++) {
        if (queue_size(&sched->from_queues[q]) > 0) return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// The ready list and the timer heap (#3540)
//
// A core's loop looks at the actors that have something for it to do, not
// at every actor it has. It used to walk its whole table whenever no
// message came in through its queues, loading the mailbox count and
// migrate_to of each actor, idle ones included, and reading the clock for
// each actor with a receive timeout: the steps were skipped for idle
// actors, the loads were not, a cache miss per idle actor per pass. A core
// with 100,000 idle actors paid 100,000 misses on every idle pass.
//
// What an actor of a core can have for it to do, and how the core learns it:
//
//  - Messages in its mailbox. A message that comes through the core's
//    queues is delivered and stepped by the loop's batch, as before. Every
//    delivery that steps nothing pushes the actor (a send to an actor in
//    its own step or past the inline depth, a same-core remote send, a
//    flush, a relief's delivery), every loop that steps it pushes it when
//    it stops with one left (its budget spent, a yield, a step lock held
//    elsewhere), and so does a step that refills the mailbox from the
//    overflow (#3241). So a mailbox that holds a message has an entry,
//    unless a loop stepping it is under way, which pushes it as it stops.
//  - A move asked of it (#3090): a sender's ask comes with a message, which
//    the batch delivers; a work steal pushes the actor it asks for; a move
//    that fails pushes it again, so it is tried on every pass while the ask
//    stands, as the scan tried it.
//  - A receive timeout: in the core's timer heap, a min-heap of deadlines.
//    The countdown is armed at spawn (scheduler_spawn_ready tells the core,
//    through scheduler_timeout_armed), at the end of a message's handling
//    (the core reads it after the step), or by hand (scheduler_timeout_armed
//    again). Each pass reads the clock once while the heap holds anything,
//    and fires what is due. A heap key is never later than the countdown's
//    deadline: the countdown only moves later between two looks (a message
//    disarms it, its handling's end arms it again), so a key that comes due
//    is checked against the actor and moved on, or dropped when disarmed.
//    The park sleeps no longer than the earliest key.
//  - A placement in the core's table at a slot the actor's entries do not
//    name: a move onto the core, a caller's registration, the removal of
//    another actor that moves it into the hole. Each makes a fresh entry
//    for the new slot, whatever entries the actor had. And a restart in
//    place (scheduler_actor_revived).
//
// Who pushes: the core's own thread onto its `ready` vector, any other
// thread onto its `ready_in`, a vector under a spinlock that the core takes
// into `ready` on each pass. An entry is pushed only by the push that turns
// the actor's `ready_queued` byte from 0 to 1 (an exchange), and the core
// clears it (an exchange) as it takes the entry, before it looks at it. So an
// actor has at most one entry anywhere, which a duplicate push never adds
// to, and a push that comes while the core looks either sees the byte
// cleared and pushes again, or its exchange comes first and the core's
// exchange, which reads it, sees what the pusher wrote before (the mailbox,
// the countdown). The owner core's own push skips the exchange when it reads
// the byte set: the entry is then in its own lists.
//
// An entry names the actor and the slot of the core's table the actor was
// at (ActorBase.table_slot), and so does a timer heap entry. A core reads an
// entry's actor only once its table holds that actor at that slot: one read
// of the table, which holds the pointer, and none of the actor. An entry
// that does not hold (the actor moved to another core, left its table by a
// deregister or a release, or sits at another slot since a removal moved
// it) is dropped unread. So no entry a deregister leaves is read again once
// the actor is out of the table; a look at it that passed its check before
// is what the deregister waits for (below, #3718). Every placement at a
// slot the entries do not name makes a fresh entry (above), so an actor in
// a table always has one that
// holds while ready_queued is set; a dropped entry leaves ready_queued as it
// is, the fresh one clears it. The timer heap entry goes with a move too:
// the source removes it before the actor is the destination's, and the
// destination reads the countdown when it takes the actor's fresh entry.
//
// A released actor (#2509) leaves its table before it is retired, so its
// entries are dropped unread, and its block is freed once the epochs allow
// whatever entries remain: a core that read the actor through its table
// before the release is in a pass that holds the actor's epoch back (the
// reclamation notes above). A block placed again at the same slot is that
// slot's actor, and an old entry for it is a look at it, which a ready list
// entry may always be.
//
// A deregister waits for the looks under way (#3718). A caller's actor is
// not retired: the caller frees it after its deregister. The table check
// takes no lock, so a core could pass it, a deregister and a free on
// another thread could come next, and the core then read and write the
// freed block: the dead bit, ready_queued and the step in ready_service, the
// countdown and the step in timers_fire, timer_slot in timer_place. Each
// core has three words that name the actor it looks at (Scheduler.serving,
// .placing, .relieving), one per kind of look, since one kind runs inside
// another (a heap move inside a ready list look, a relief inside a step):
//
//   core:       W = actor (LOOK_NAME);  load table, slot (seq_cst);  use;
//               W = 0 (release)
//   deregister: slot = other (under the table's lock);  fence (seq_cst);
//               the heavy barrier, where there is one (looks_barrier);
//               load W (seq_cst);  wait while it names the actor
//
// Where there is no heavy barrier, LOOK_NAME is a seq_cst store and this is
// Dekker's pair: of the core's store to W and the deregister's fence, one
// comes first in the single order of seq_cst operations. Core first: the
// deregister's load of W comes after both, so it reads the actor or a later
// value of W, which the core stores only once the look is over (a release:
// the deregister returns after everything the look did). Fence first: the
// core's loads of the table come after it, and the slot store comes before
// it, so the core reads the slot as the deregister left it (or later) and
// drops the entry unread. A stale table pointer (one a growth replaced)
// cannot be read either: the growth's store comes before the fence too. A
// look that begins after the deregister read W is the second case.
//
// A seq_cst store is a full barrier on x86 (an xchg), on every look, which
// is a look per message where each message wakes its actor: on Linux CI
// send_string_fresh went from 101 to 112 ns a message.
// So where the system has a barrier that every thread of the process runs
// at once, the cost goes to the deregister, which is rare (a caller's actor:
// scheduler_release_actor does not deregister). That is the asymmetric
// barrier of hazard pointers (folly's asymmetricLightBarrier and
// asymmetricHeavyBarrier). LOOK_NAME is then a release store and a compiler
// barrier (atomic_signal_fence), which keeps the store before the table's
// loads in the instructions the core runs, and the deregister, after its
// fence, makes every thread of the process run a full memory barrier before
// it goes on: membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED), on Linux only
// (elsewhere the store stays seq_cst, see AETHER_LOOK_BARRIER). The core's
// thread runs that barrier
// at some point B of its instructions, after the deregister's slot store is
// visible to it (the deregister's fence, and the call's own barrier, come
// first) and before the call returns. B after the store of W: the store is
// visible before the call returns, and the deregister's load of W reads the
// actor or a later value, each stored with a release. B before the store:
// the table's loads come after B too, so they read the slot as the
// deregister left it, and a stale table pointer cannot be read either; the
// core drops the entry unread. A look that begins after the call is the
// second case. Without the compiler
// barrier the compiler could sink the store below the loads, and B could
// fall between them. Linux asks for a registration at scheduler_init
// (MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED); a kernel or a seccomp filter
// that refuses it leaves the seq_cst store, chosen by a flag the cores read
// at each look. The seq_cst store stays on AArch64, where it is an stlr and
// the loads ldar, cheap already (and TLB tricks for a heavy barrier do not
// interrupt the other cores there); on macOS, the BSDs and other systems,
// which have no such call; on Android, whose seccomp policy ends a process
// on a call it does not allow instead of refusing it; and under
// ThreadSanitizer, which does not model the call's barrier.
//
// The steal reads the victim's table under its lock, which the deregister
// takes too, and needs no word. A walk of the tables by a thread no core
// owns (scheduler_wait's look for countdowns) holds an external reader slot
// with a seq_cst fence after it, and the deregister keeps its own fence
// before the heavy barrier, so the two fences are the same pair as above:
// a deregister waits for each walk under way. A message's delivery and
// handling are the caller's (a deregister does not wait for a message on
// its way).
//
// Each wait is bounded by the look under way: a look that steps nothing
// runs no actor code and takes no lock it waits on, and one that steps
// ends with its step. Never by a countdown: a look at a countdown not due
// is the heap move alone. Never on the caller's own core: no look of that
// core is under way while its thread runs a deregister. And from a thread
// that runs actors (a core's, an actor's own), not for a step: two steps
// on two cores could deregister each other's actors while each is being
// stepped, and wait on each other. The core marks the step in its word
// (bit 0 of `serving`), and such a deregister waits only for the looks
// that step nothing; the free is the caller's to time (the header says
// how). The cost on the busy path: two plain stores per ready list look and
// per due countdown where there is a heavy barrier (a seq_cst store and a
// plain one elsewhere), and the table check's loads made seq_cst, which are
// plain loads on x86 and ldar on AArch64. The cost of a deregister: the
// heavy barrier, a system call that interrupts each CPU running a thread of
// the process.
//
// The pass is O(actors with work), not O(actors). The cost on the busy
// paths: a load of the receive timeout's interval after each step (on the
// line the step's death check reads), the mailbox count a loop already
// reads as it stops, and one exchange each way when it left a message.
// ---------------------------------------------------------------------------

/* The barrier pair of a look and a deregister (#3718, the notes above):
 * LOOK_NAME stores a core's word, looks_barrier is the deregister's side,
 * looks_barrier_init (scheduler_init) asks Linux for the registration. */
#if defined(__SANITIZE_THREAD__)
#  define AETHER_LOOK_TSAN 1
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define AETHER_LOOK_TSAN 1
#  endif
#endif
#ifndef AETHER_LOOK_TSAN
#  define AETHER_LOOK_TSAN 0
#endif

#define AETHER_LOOK_SEQ_CST    0   /* a seq_cst store; the fence alone */
#define AETHER_LOOK_MEMBARRIER 1   /* Linux, once registered */
/* Windows keeps the seq_cst store, measured: with a release store and
 * FlushProcessWriteBuffers on the deregister's side, pingpong_idle_1k and
 * _100k ran about 1 ns per message slower than with the xchg on an
 * i7-13700K (23.2 -> 24.2, 27.0 -> 28.2 ns, best of 25), and the send rows
 * gained nothing. Linux CI is where the xchg showed (send_string_fresh). */
#if AETHER_LOOK_TSAN || defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#  define AETHER_LOOK_BARRIER AETHER_LOOK_SEQ_CST
#elif defined(__linux__) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__) && \
      !defined(__wasi__) && defined(__NR_membarrier)
#  define AETHER_LOOK_BARRIER AETHER_LOOK_MEMBARRIER
#else
#  define AETHER_LOOK_BARRIER AETHER_LOOK_SEQ_CST
#endif

#define LOOK_NAME_LIGHT(w, v) do {                                  \
        atomic_store_explicit((w), (v), memory_order_release);      \
        atomic_signal_fence(memory_order_seq_cst);                  \
    } while (0)

#if AETHER_LOOK_BARRIER == AETHER_LOOK_MEMBARRIER
/* The commands of <linux/membarrier.h> (Linux 4.14), by value: the header
 * is not on every system that has the call. */
#define AETHER_MEMBARRIER_CMD_QUERY                       0
#define AETHER_MEMBARRIER_CMD_PRIVATE_EXPEDITED           (1 << 3)
#define AETHER_MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED  (1 << 4)

/* 1 once the process is registered: set by scheduler_init before the cores'
 * threads start, read at each look (a branch that always goes one way). */
static _Atomic int g_look_membarrier = 0;

static inline long look_membarrier(int cmd) {
    return syscall(__NR_membarrier, cmd, 0, 0);
}

#define LOOK_NAME(w, v) do {                                                    \
        if (likely(atomic_load_explicit(&g_look_membarrier, memory_order_relaxed))) \
            LOOK_NAME_LIGHT(w, v);                                              \
        else                                                                    \
            atomic_store_explicit((w), (v), memory_order_seq_cst);              \
    } while (0)
#else
#define LOOK_NAME(w, v) atomic_store_explicit((w), (v), memory_order_seq_cst)
#endif

static void looks_barrier_init(void) {
#if AETHER_LOOK_BARRIER == AETHER_LOOK_MEMBARRIER
    long cmds = look_membarrier(AETHER_MEMBARRIER_CMD_QUERY);
    int ok = cmds > 0 && (cmds & AETHER_MEMBARRIER_CMD_PRIVATE_EXPEDITED) &&
             look_membarrier(AETHER_MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED) == 0;
    atomic_store_explicit(&g_look_membarrier, ok, memory_order_relaxed);
#endif
}

/* The deregister's side: after the table's slot store, before it reads the
 * cores' words. */
static void looks_barrier(void) {
    // Pairs with a seq_cst LOOK_NAME, and with an external reader's fence.
    atomic_thread_fence(memory_order_seq_cst);
#if AETHER_LOOK_BARRIER == AETHER_LOOK_MEMBARRIER
    if (!atomic_load_explicit(&g_look_membarrier, memory_order_relaxed)) return;
    if (look_membarrier(AETHER_MEMBARRIER_CMD_PRIVATE_EXPEDITED) == 0) return;
    // Refused once registered: a fork's child may not be. Registered again,
    // or the cores' release stores are not ordered and a free could land
    // under a look: the process stops.
    if (look_membarrier(AETHER_MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED) == 0 &&
        look_membarrier(AETHER_MEMBARRIER_CMD_PRIVATE_EXPEDITED) == 0) return;
    int err = errno;
    aether_fatal_flush();   /* the program's lines first (#3435, aether_fatal.h) */
    fprintf(stderr, "aether: membarrier refused after its registration (%s); a "
                    "deregister cannot wait for the cores' looks\n", strerror(err));
    abort();
#endif
}

/* The entries a core's ready lists and timer heap have room for when
 * scheduler_init makes them; each grows past it on demand. */
#define READY_INITIAL 64

typedef struct AetherTimer {
    uint64_t deadline;
    ActorBase* actor;
    int slot;   // the table slot the actor was at, as a ready list entry's
} AetherTimer;

/* Whether core `s`'s table holds `actor` at `slot`: an entry for it holds,
 * and the actor may be read. Reads the table, which holds the pointer, and
 * nothing of the actor (#3540). Called on `s`'s thread after one of its
 * words names the actor (#3718): its loads are seq_cst, the second half of
 * the pair with a deregister's fence where LOOK_NAME is a seq_cst store;
 * where there is a heavy barrier, it orders them instead (the notes
 * above). */
static inline int entry_holds(Scheduler* s, ActorBase* actor, int slot) {
    AetherActorTable* table = atomic_load_explicit(&s->actor_table, memory_order_seq_cst);
    return table && slot >= 0 && slot < table->capacity &&
           atomic_load_explicit(&table->slots[slot], memory_order_seq_cst) == actor;
}

/* Out of memory for a ready list or the timer heap: an actor with work left
 * where no core would look at it waits forever, so the process stops, as an
 * out-of-memory deferred send does (overflow_append). */
static void ready_out_of_memory(ActorBase* actor, const char* what) {
    aether_fatal_flush();   /* the program's lines first (#3435, aether_fatal.h) */
    fprintf(stderr, "aether: out of memory growing a core's %s (actor %d)\n", what,
            actor ? actor->id : 0);
    abort();
}

static void ready_vec_push(AetherReady** v, int* n, int* cap, AetherReady e) {
    if (unlikely(*n == *cap)) {
        int grown_cap = *cap ? *cap * 2 : READY_INITIAL;
        AetherReady* grown = (AetherReady*)realloc(*v, (size_t)grown_cap * sizeof(AetherReady));
        if (!grown) ready_out_of_memory(NULL, "ready list");
        *v = grown;
        *cap = grown_cap;
    }
    (*v)[(*n)++] = e;
}

/* An entry from another thread: into the core's ready_in, and the core is
 * woken (its park reads ready_in.count after its fence, sched_wake has the
 * other). */
static void ready_push_in(Scheduler* s, AetherReady e) {
    while (atomic_flag_test_and_set_explicit(&s->ready_in.lock, memory_order_acquire)) AETHER_PAUSE();
    int n = atomic_load_explicit(&s->ready_in.count, memory_order_relaxed);
    ready_vec_push(&s->ready_in.list, &n, &s->ready_in.cap, e);
    atomic_store_explicit(&s->ready_in.count, n, memory_order_release);
    atomic_flag_clear_explicit(&s->ready_in.lock, memory_order_release);
    sched_wake(s);
}

/* What other threads pushed, into this core's own list. */
static void ready_take_in(Scheduler* s) {
    if (likely(atomic_load_explicit(&s->ready_in.count, memory_order_acquire) == 0)) return;
    while (atomic_flag_test_and_set_explicit(&s->ready_in.lock, memory_order_acquire)) AETHER_PAUSE();
    int n = atomic_load_explicit(&s->ready_in.count, memory_order_relaxed);
    for (int i = 0; i < n; i++)
        ready_vec_push(&s->ready, &s->ready_count, &s->ready_cap, s->ready_in.list[i]);
    atomic_store_explicit(&s->ready_in.count, 0, memory_order_relaxed);
    atomic_flag_clear_explicit(&s->ready_in.lock, memory_order_release);
}

/* The actor has work for its core: one entry for it in that core's lists,
 * unless one is there already. From any thread. */
static void ready_push(ActorBase* actor) {
    if (unlikely(actor->auto_process)) return;   // its own thread runs it
    int me = t_core;
    int core = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
    // Its own core reading the byte set: the entry is in its own lists, or
    // in another core's, which forwards it here; this thread takes it after
    // what it wrote before this call.
    if (me >= 0 && core == me && atomic_load_explicit(&actor->ready_queued, memory_order_relaxed)) return;
    if (atomic_exchange_explicit(&actor->ready_queued, 1, memory_order_acq_rel)) return;
    // Read again under the claim: a move since the read above has its new
    // core take the entry (or forward it from the old one).
    core = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
    if (unlikely(core < 0 || core >= num_cores)) {
        // On no core (not registered, or the scheduler is gone): no core
        // would take the entry, and none looks at the actor.
        atomic_store_explicit(&actor->ready_queued, 0, memory_order_release);
        return;
    }
    Scheduler* s = &schedulers[core];
    // Tagged with the slot it is at, read under the claim: a removal that
    // moves it to another slot after this read makes an entry for that one.
    AetherReady e = { actor, atomic_load_explicit(&actor->table_slot, memory_order_acquire) };
    if (core == me) ready_vec_push(&s->ready, &s->ready_count, &s->ready_cap, e);
    else ready_push_in(s, e);
}

/* An entry for `actor` at `slot` of core `core`'s table, whatever entries it
 * has: they name another slot or core and are dropped unread, and the byte
 * is set again so the push of nothing else adds a second one before this
 * is taken. Under the table's lock (actor_table_push_locked,
 * actor_table_remove_locked), so the actor is in the table, and stays. */
static void ready_push_fresh(ActorBase* actor, int core, int slot) {
    if (unlikely(actor->auto_process)) return;   // its own thread runs it
    atomic_exchange_explicit(&actor->ready_queued, 1, memory_order_acq_rel);
    AetherReady e = { actor, slot };
    Scheduler* s = &schedulers[core];
    if (core == t_core) ready_vec_push(&s->ready, &s->ready_count, &s->ready_cap, e);
    else ready_push_in(s, e);
}

/* The heap's slot i holds `t`, and the actor knows where, when the entry
 * holds: one that does not (its actor left this core's table, maybe freed)
 * is moved with the others and its actor is not written (#3540). The actor
 * is named in `placing` from before the check to after the write, so a
 * deregister waits for the write (#3718). */
static inline void timer_place(Scheduler* s, int i, AetherTimer t) {
    s->timers[i] = t;
    LOOK_NAME(&s->placing, t.actor);
    if (entry_holds(s, t.actor, t.slot))
        atomic_store_explicit(&t.actor->timer_slot, i + 1, memory_order_relaxed);
    atomic_store_explicit(&s->placing, NULL, memory_order_release);
}

static void timer_sift_up(Scheduler* s, int i) {
    AetherTimer t = s->timers[i];
    while (i > 0) {
        int parent = (i - 1) / 2;
        if (s->timers[parent].deadline <= t.deadline) break;
        timer_place(s, i, s->timers[parent]);
        i = parent;
    }
    timer_place(s, i, t);
}

static void timer_sift_down(Scheduler* s, int i) {
    AetherTimer t = s->timers[i];
    int n = s->timer_count;
    for (;;) {
        int child = 2 * i + 1;
        if (child >= n) break;
        if (child + 1 < n && s->timers[child + 1].deadline < s->timers[child].deadline) child++;
        if (s->timers[child].deadline >= t.deadline) break;
        timer_place(s, i, s->timers[child]);
        i = child;
    }
    timer_place(s, i, t);
}

/* The heap index of `actor`, or -1: its slot, checked against the heap. */
static inline int timer_index(Scheduler* s, ActorBase* actor) {
    int i = atomic_load_explicit(&actor->timer_slot, memory_order_relaxed) - 1;
    return (i >= 0 && i < s->timer_count && s->timers[i].actor == actor) ? i : -1;
}

static void timer_set_key(Scheduler* s, int i, uint64_t deadline) {
    uint64_t was = s->timers[i].deadline;
    s->timers[i].deadline = deadline;
    if (deadline < was) timer_sift_up(s, i);
    else timer_sift_down(s, i);
}

static void timer_insert(Scheduler* s, ActorBase* actor, int slot, uint64_t deadline) {
    if (unlikely(s->timer_count == s->timer_cap)) {
        int cap = s->timer_cap ? s->timer_cap * 2 : READY_INITIAL;
        AetherTimer* grown = (AetherTimer*)realloc(s->timers, (size_t)cap * sizeof(AetherTimer));
        if (!grown) ready_out_of_memory(actor, "timer heap");
        s->timers = grown;
        s->timer_cap = cap;
    }
    AetherTimer t = { deadline, actor, slot };
    s->timers[s->timer_count++] = t;
    timer_sift_up(s, s->timer_count - 1);
}

/* The heap's entry i goes; the actor it named is not touched. */
static void timer_remove_at(Scheduler* s, int i) {
    int last = --s->timer_count;
    if (i != last) {
        timer_place(s, i, s->timers[last]);
        if (i > 0 && s->timers[i].deadline < s->timers[(i - 1) / 2].deadline) timer_sift_up(s, i);
        else timer_sift_down(s, i);
    }
}

/* Out of the heap: an actor this core's table holds. */
static void timer_remove(Scheduler* s, ActorBase* actor) {
    int i = timer_index(s, actor);
    if (i < 0) return;
    timer_remove_at(s, i);
    atomic_store_explicit(&actor->timer_slot, 0, memory_order_release);
}

/* The heap follows the actor's countdown, on its core's thread: in it with
 * a key no later than the deadline while the countdown is armed, out of it
 * while it is not. `slot`: where this core's table holds the actor, the
 * entry's tag; an actor it holds nowhere (-1) has no countdown here. */
static void timer_sync(Scheduler* s, ActorBase* actor, int slot) {
    uint64_t armed = actor->last_activity_ns;
    uint64_t interval = actor->timeout_ns;
    int i = timer_index(s, actor);
    if (interval == 0 || armed == 0 || !actor->step || slot < 0 ||
        atomic_load_explicit(&actor->dead, memory_order_acquire) != 0) {
        if (i >= 0) timer_remove(s, actor);
        return;
    }
    uint64_t deadline = armed + interval;
    if (i < 0) {
        timer_insert(s, actor, slot, deadline);
        return;
    }
    s->timers[i].slot = slot;   // where it is now, if a removal moved it
    if (deadline < s->timers[i].deadline) timer_set_key(s, i, deadline);
}

/* After a step of a core's actor with a receive timeout, on the thread that
 * stepped it, which is its core's (every step of a core's actor holds its
 * step lock on its core's thread): the countdown the step left goes in the
 * heap. A message the step left needs nothing here: every delivery that
 * steps nothing pushes the actor, and every loop that steps it pushes it
 * when it stops with one left. */
static void ready_after_step(ActorBase* actor) {
    int me = t_core;
    if (me >= 0 && atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == me)
        timer_sync(&schedulers[me], actor, actor_table_slot(actor));
    else
        ready_push(actor);   // its core reads the countdown when it takes it
}

void scheduler_timeout_armed(ActorBase* actor) {
    if (actor && actor->timeout_ns != 0) ready_push(actor);
}

// Partitioned scheduler thread with work-stealing fallback for idle cores
/* A message dropped instead of delivered (its target died mid-flight)
 * still owns its payload, what its fields own, and, for asks, a
 * handler-side reply-slot reference. Release them and credit the processed
 * counter: the send was already counted, so without the credit a stream of
 * in-flight messages to a panicking actor leaves sent > processed forever
 * and parks wait_for_idle. */
static void scheduler_drop_dead_message(Scheduler* sched, ActorBase* actor, Message* msg) {
    /* Its target ended with it on its way: it is what the end left
     * undelivered, as the finalize's drain of the mailbox is, but found on
     * a core's queue after that drain, by whichever thread meets it there (a
     * core's loop, a flush, an ask's relief). The release is the program's
     * code (a field's drop) and runs contained, as the drain's does (#3401):
     * run bare on a core's thread it met no frame, and a drop that panicked
     * ended the program; met on a relief, it would have been the stepping
     * actor's panic. */
    release_undelivered_at_end(actor, msg);
    count_processed(1);
    // On its way when its target died (#2974); a released target's are its
    // own count's. Counted by the caller's finding, the target dead: a
    // restart in place may have cleared the bit since.
    if (actor && !(atomic_load_explicit(&actor->dead, memory_order_relaxed) & AETHER_ACTOR_RELEASED))
        scheduler_count_dead_sends(1);
}

// Whether nothing sent from core `core` is still on its way: no core's queue
// from it holds a message, and this thread (that core's) has no overflow.
// A core receives through one queue per sending core and drains them in
// index order, so an actor that left `core` with a message still in one of
// them could have its next message, sent from its new core, delivered
// first (#3240). Called on `core`'s own thread.
static int core_outbound_idle(int core) {
    if (tls_overflow_any) return 0;
    for (int k = 0; k < num_cores; k++)
        if (queue_size(&schedulers[k].from_queues[core]) > 0) return 0;
    return 1;
}

// Whether nothing `actor` sent from this core can still be on its way
// (#3240): it sent nothing into a queue or the overflow since this core last
// saw them all empty (out_gen), or they are all empty now. The rule is the
// actor's own: an actor that sent nothing (a child spawned here and not yet
// stepped) moves while the core's other messages are on their way (#3967);
// read for the whole core, one message to a core busy in a long step kept
// every actor of this one from moving for as long.
static int actor_outbound_idle(Scheduler* sched, ActorBase* actor) {
    unsigned m = actor->out_gen;
    if (m == 0 || (int)(sched->out_idle_gen - m) >= 0) return 1;
    if (!core_outbound_idle(sched->core_id)) return 0;
    unsigned g = sched->out_idle_gen + 1;
    sched->out_idle_gen = g ? g : 1;
    return 1;
}

// Move `actor` from `sched`, its core, to core `dst`, on `sched`'s own thread
// while it steps nothing (or relieves its core from an ask, #3197): every
// move of an actor between cores is made here
// (#3090, #3093). Takes both cores' table locks without waiting, in
// ascending core order as every two-lock path does, then the actor's step
// lock, then move_begin: no message for it may be on its way through any
// core. Returns 1 when moved; the new core is woken to step whatever is in
// the mailbox that moved with it. Returns 0, the actor where it was, when a
// lock is taken or a message is in flight: a move to ask again. Returns -1
// when no move is to be made from here now: the actor is in no table of
// this core (deregistered, or carried over a restart and not registered
// yet, #3540), ended, its own thread's, `dst` names no other core, or the
// destination's table is full (it grows at a registration; the move is
// asked again when the actor next has work).
// `onto_waiter`: a relief's move (#3197), which may take the actor onto a
// core blocked in an ask when that ask waits on this very actor.
static int move_actor(Scheduler* sched, ActorBase* actor, int dst, int slot_hint, int onto_waiter) {
    if (dst < 0 || dst >= num_cores || dst == sched->core_id || actor->auto_process ||
        atomic_load_explicit(&actor->dead, memory_order_acquire))
        return -1;
    /* What the actor sent from here and is still on its way leaves no
     * order behind it: moved, its next messages leave from another core's
     * queues, which a receiver may drain first (#3240). */
    if (!actor_outbound_idle(sched, actor)) return 0;
    Scheduler* to = &schedulers[dst];
    OptimizedSpinlock* first  = sched->core_id < dst ? &sched->actor_lock : &to->actor_lock;
    OptimizedSpinlock* second = sched->core_id < dst ? &to->actor_lock : &sched->actor_lock;
    if (atomic_flag_test_and_set_explicit(&first->lock, memory_order_acquire)) return 0;
    if (atomic_flag_test_and_set_explicit(&second->lock, memory_order_acquire)) {
        atomic_flag_clear_explicit(&first->lock, memory_order_release);
        return 0;
    }
    /* Never onto a core blocked in an ask (#3220): it runs nothing until its
     * reply, and an actor taken there, the one asked among them, waited with
     * it. A handler that sent to an actor and then asked it was the common
     * case: the send asked the actor's core to gather it onto the asker's
     * (#3090), which did so as the ask's message reached it, and the round
     * waited out the timeout. Read under the destination's lock, under
     * which the asking core sets it: a move either ended before the mark,
     * and the asker finds the actor on its core and steps it, or sees it.
     * The move is asked for again once the core runs. A relief takes there
     * the actor the core waits on, and only it (#3197): the waiting thread
     * steps its own target, woken through the slot below. */
    int waiting = atomic_load_explicit(&to->asking, memory_order_acquire) > 0;
    if (waiting && !(onto_waiter &&
                     atomic_load_explicit(&to->ask_target, memory_order_acquire) == actor)) {
        atomic_flag_clear_explicit(&second->lock, memory_order_release);
        atomic_flag_clear_explicit(&first->lock, memory_order_release);
        return 0;
    }
    int moved = 0;
    int at = actor_table_find_locked(sched, actor, slot_hint);
    int movable = at >= 0 && actor_table_has_room_locked(to);
    if (!movable) at = -1;
    if (at >= 0 && !atomic_flag_test_and_set_explicit(&actor->step_lock, memory_order_acquire)) {
        if (move_begin(actor)) {
            // Its countdown leaves this core's timer heap before the actor
            // is the destination's, whose thread may put it in its own
            // heap at once; the destination reads the countdown when it
            // takes the actor from its ready list (#3540).
            timer_remove(sched, actor);
            actor_table_remove_locked(sched, at);
            // Nothing it sent from here is on its way (the check above):
            // none from its new core yet (#3967).
            actor->out_gen = 0;
            atomic_store_explicit(&actor->assigned_core, dst, memory_order_release);
            atomic_store_explicit(&actor->migrate_to, -1, memory_order_relaxed);
            // With a fresh entry on the new core, which looks at what moved
            // with it (its mailbox, its countdown), made while both locks
            // keep the actor in a table (#3540). Its entries left here
            // name this core and are dropped unread.
            actor_table_push_locked(to, actor, 1);
            move_end(actor);
            moved = 1;
        }
        atomic_flag_clear_explicit(&actor->step_lock, memory_order_release);
    }
    /* Taken to the core waiting on it: its thread waits on the ask's slot,
     * not on its park, so the slot is what wakes it. The slot stays while
     * the destination's lock is held: the asker puts ask_slot back under it
     * before it lets the slot go. */
    if (moved && waiting) {
        ActorReplySlot* slot = atomic_load_explicit(&to->ask_slot, memory_order_acquire);
        if (slot) {
            pthread_mutex_lock(&slot->mutex);
            pthread_cond_signal(&slot->cond);
            pthread_mutex_unlock(&slot->mutex);
        }
    }
    atomic_flag_clear_explicit(&second->lock, memory_order_release);
    atomic_flag_clear_explicit(&first->lock, memory_order_release);
    return moved ? 1 : (movable ? 0 : -1);
}

// Step `actor`, this core's, once to make room in its full mailbox, so a
// message for it keeps its place instead of going to the back of a queue
// (#3093). Waits out a step lock another thread holds for a moment. Returns
// 0 when the actor will take no more messages: dead, or with no handler.
static int make_room(Scheduler* sched, ActorBase* actor) {
    if (atomic_load_explicit(&actor->dead, memory_order_acquire) || !actor->step) return 0;
    if (!atomic_flag_test_and_set_explicit(&actor->step_lock, memory_order_acquire)) {
        // Down to half full, as the loop's drain before delivering did, so
        // a run of messages does not take the lock once per message.
        int stepped = 0;
        while (atomic_load_explicit(&actor->mailbox.count, memory_order_acquire) > MAILBOX_SIZE / 2 &&
               !atomic_load_explicit(&actor->dead, memory_order_acquire)) {
            // A run of the steps this loop made, ending where it ends (#3858).
            int took = aether_step_safe_run(actor, MAILBOX_SIZE / 2, NULL, NULL, MAILBOX_SIZE);
            stepped += took;
            if (!took) break;   // dead: the loop's own check ends it too
        }
        count_processed((uint64_t)stepped);
        atomic_flag_clear_explicit(&actor->step_lock, memory_order_release);
    } else {
        AETHER_PAUSE();
    }
    // Dead by a step here (a panic, a stop): it takes no more. Its death
    // drained the mailbox, and what the caller would put there next would
    // wait, never handled nor credited, in a dead actor's mailbox.
    return !atomic_load_explicit(&actor->dead, memory_order_acquire);
}

/* An entry taken from this core's ready list (#3540), on its thread while it
 * steps nothing: the actor's messages stepped, a move asked of it made, its
 * countdown in the heap, as the scan did for each actor with work. Returns 1
 * when there was something to do. Inside the look of ready_service, which
 * names the actor in `serving` (#3718). */
static int ready_look(Scheduler* sched, ActorBase* actor, int slot) {
    const int me = sched->core_id;
    // Not read unless this core's table holds it where the entry says: an
    // actor that moved on has a fresh entry on its new core, and one that
    // left every table (a deregister, a release) may be freed already.
    if (!entry_holds(sched, actor, slot)) return 0;
    int dead = atomic_load_explicit(&actor->dead, memory_order_acquire);
    if (unlikely(dead & AETHER_ACTOR_RELEASED)) {
        // Released, its table not left yet: it steps no more.
        timer_remove(sched, actor);
        atomic_store_explicit(&actor->ready_queued, 0, memory_order_release);
        return 0;
    }
    // Cleared before the look: a push from now on adds an entry again.
    atomic_exchange_explicit(&actor->ready_queued, 0, memory_order_acq_rel);
    // Read again after the clear: a push made before it found the entry
    // here and added none, and what it was told of is seen now. A restart
    // in place tells the core while the actor is still dead, then clears
    // the bits and pushes again (scheduler_spawn_ready); the death read
    // above, before that push, took its countdown out of the heap with
    // nothing to put it back (#3540).
    dead = atomic_load_explicit(&actor->dead, memory_order_acquire);
    if (unlikely(dead != 0) || unlikely(!actor->step)) {
        // Ended (its finalize drains what waits) or never stepped: its
        // countdown will not fire. A restart in place pushes it again.
        timer_remove(sched, actor);
        return 0;
    }
    int did = 0;
    if (atomic_load_explicit(&actor->mailbox.count, memory_order_acquire) > 0) {
        did = 1;
        atomic_store_explicit(&actor->active, 1, memory_order_relaxed);
        if (!atomic_flag_test_and_set_explicit(&actor->step_lock, memory_order_acquire)) {
            int processed = 0, steps = 0;
            // Stepping: a deregister on a thread that runs actors waits no
            // longer (#3718).
            atomic_store_explicit(&sched->serving, (uintptr_t)actor | 1, memory_order_release);
            while (atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) > 0 &&
                   steps < 64 &&
                   atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == me) {
                int took = aether_step_safe(actor);
                processed += took;
                steps++;
                if (!took) break;   // dead: its finalize credits what waits
                // Yield to outer loop if cross-core messages arrived
                // (e.g. StopAnimation sent from main while actor sleeps).
                if (inbound_pending(sched)) break;
            }
            atomic_store_explicit(&sched->serving, (uintptr_t)actor, memory_order_release);
            atomic_flag_clear_explicit(&actor->step_lock, memory_order_release);
            count_processed((uint64_t)processed);
            if (atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) > 0) {
                // Left with messages (the budget spent, a yield): the next
                // pass. A dead actor's finalize drained its mailbox.
                ready_push(actor);
            } else if (steps > 0 &&
                       atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == me) {
                atomic_store_explicit(&actor->active, 0, memory_order_relaxed);
            }
        } else {
            // Its step lock is another thread's for a moment (a move from
            // here waits for no step, a restart claim): looked at again on
            // the next pass, as the scan looked at it on every pass.
            ready_push(actor);
        }
    }
    // THEN: a move another core asked for (message-driven migration, or a
    // steal, #3090). Processing first ensures the actor makes progress even
    // under constant migration pressure. move_actor moves it only with no
    // message of it in flight; one that cannot move now is asked again on
    // the next pass while the request stands, as the scan asked it. One
    // that is in no table here is not asked again: the scan never saw it,
    // and the push on every pass kept its core from parking (#3540). Its
    // registration pushes it, and the move is asked then.
    int mig = atomic_load_explicit(&actor->migrate_to, memory_order_relaxed);
    if (unlikely(mig >= 0 && mig != me) &&
        atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == me) {
        int moved = move_actor(sched, actor, mig, slot, 0);
        if (moved >= 0) did = 1;
        if (moved == 0) ready_push(actor);
    }
    // Its countdown, as the step or a spawn left it, at the slot it is at
    // now (a step can move it, a release of another actor too).
    if (actor->timeout_ns != 0 &&
        atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == me)
        timer_sync(sched, actor, actor_table_slot(actor));
    return did;
}

/* A ready list entry's look, its actor named in `serving` from before the
 * table check to its end, the step included: a deregister on another
 * thread waits for it (#3718, the notes above). */
static inline int ready_service(Scheduler* sched, ActorBase* actor, int slot) {
    LOOK_NAME(&sched->serving, (uintptr_t)actor);
    int did = ready_look(sched, actor, slot);
    atomic_store_explicit(&sched->serving, 0, memory_order_release);
    return did;
}

/* What this core's ready list holds for an idle core to take (#3967): the
 * count when it is two or more, else 0, written only when it changes, so a
 * core stepping one actor after another (a ring, a ping-pong) never writes
 * it. Idle cores read it every few spin passes. */
static inline void runnable_publish(Scheduler* sched, int n) {
    int v = n >= 2 ? n : 0;
    if (atomic_load_explicit(&sched->runnable, memory_order_relaxed) != v)
        atomic_store_explicit(&sched->runnable, v, memory_order_relaxed);
}

/* An idle core's ask (#3967), between two entries of the pass: up to half of
 * the entries left, at most AETHER_STEAL_MAX, taken from the end of the pass
 * and moved to that core, which steps them while this one steps the rest.
 * Go's idle P takes half of a busy P's run queue the same way. Only work is
 * taken: an actor with messages in its mailbox. An entry whose actor has
 * none (its registration's, a look that found its mailbox drained) stays,
 * in its order: moving it took the actor from the core the program placed
 * it on for nothing to step there, and an asker so moved waited on another
 * core than the actors it was placed beside (test_ask_relief). The move is
 * this core's, as every move between cores is (#3090): move_actor moves an
 * actor with nothing of it in flight, stepping on no core, onto a core that
 * waits on no ask, and gives it a fresh entry there. An entry whose actor
 * left the slot it names is one the pass would drop unread; it goes. The
 * first actor with work that cannot move ends the share. Returns whether
 * any moved. */
static int ready_share(Scheduler* sched) {
    int thief = atomic_exchange_explicit(&sched->steal_ask, 0, memory_order_relaxed) - 1;
    int left = sched->ready_work_count - sched->ready_at;
    if (thief < 0 || thief >= num_cores || thief == sched->core_id || left < 2) return 0;
    int give = left / 2;
    if (give > AETHER_STEAL_MAX) give = AETHER_STEAL_MAX;
    AetherReady* work = sched->ready_work;
    int end = sched->ready_work_count;   // the entries kept from the tail go below it
    int keep_at = end;
    int i = end - 1;
    int moved = 0, kept_work = 0;
    // Never the pass's next entry, ready_at: this core steps it now.
    for (; i > sched->ready_at && moved < give; i--) {
        AetherReady e = work[i];
        // Named while it is looked at, as a service names it: a deregister
        // on another thread waits for the look (#3718).
        LOOK_NAME(&sched->serving, (uintptr_t)e.actor);
        int r = 2;   // gone from its slot: dropped
        if (entry_holds(sched, e.actor, e.slot)) {
            if (atomic_load_explicit(&e.actor->mailbox.count, memory_order_relaxed) > 0) {
                r = move_actor(sched, e.actor, thief, e.slot, 0);
                if (r != 1 && r != 2) kept_work = 1;
            } else {
                r = 0;   // nothing to step: it stays
            }
        }
        atomic_store_explicit(&sched->serving, 0, memory_order_release);
        if (r == 1) moved++;
        if (r != 1 && r != 2) work[--keep_at] = e;   // kept, in order
        if (kept_work) { i--; break; }
    }
    // The entries not looked at, ready_at..i, then the ones kept.
    int kept = end - keep_at;
    if (kept > 0 && keep_at != i + 1) memmove(&work[i + 1], &work[keep_at], (size_t)kept * sizeof(AetherReady));
    sched->ready_work_count = i + 1 + kept;
    if (moved > 0) {
        atomic_fetch_add_explicit(&schedulers[thief].steal_attempts, moved, memory_order_relaxed);
        sched_wake(&schedulers[thief]);
    }
    // Looked at to the pass's next entry and no work left for another core:
    // none is published until the next pass, so idle cores stop asking.
    int rest = sched->ready_work_count - sched->ready_at;
    int unseen = i - sched->ready_at;   // after the next entry, not looked at
    runnable_publish(sched, unseen > 0 || kept_work ? rest : 0);
    // More than one core's work left: another idle core is woken to ask,
    // as Go's spinning M wakes another when it finds work.
    if (rest >= 2 && (unseen > 0 || kept_work)) wake_one_idle(sched);
    return moved > 0;
}

/* The ready list's pass: every entry pushed before it, each serviced once.
 * What the services push goes in the next pass. */
static int ready_pass(Scheduler* sched) {
    ready_take_in(sched);
    if (sched->ready_count == 0) return 0;
    // The list becomes the pass's, and an empty vector (the last pass's)
    // takes the pushes made meanwhile.
    AetherReady* work = sched->ready;
    int work_cap = sched->ready_cap;
    sched->ready_work_count = sched->ready_count;
    sched->ready = sched->ready_work;
    sched->ready_cap = sched->ready_work_cap;
    sched->ready_count = 0;
    sched->ready_work = work;
    sched->ready_work_cap = work_cap;
    // Two actors or more to step: an idle core can take some (#3967). One
    // is woken when none is spinning, as Go's scheduler wakes an idle P
    // for new work (wakep); a spinning one asks by itself.
    runnable_publish(sched, sched->ready_work_count);
    if (sched->ready_work_count >= 2) wake_one_idle(sched);
    int did = 0;
    for (sched->ready_at = 0; sched->ready_at < sched->ready_work_count;) {
        if (unlikely(atomic_load_explicit(&sched->steal_ask, memory_order_relaxed) != 0) &&
            ready_share(sched))
            did = 1;
        AetherReady e = sched->ready_work[sched->ready_at++];
        if (ready_service(sched, e.actor, e.slot)) did = 1;
    }
    sched->ready_work_count = 0;
    sched->ready_at = 0;
    // What the next pass holds, pushed during this one.
    runnable_publish(sched, sched->ready_count);
    return did;
}

/* The receive timeouts that are due, fired by stepping their actors, as the
 * generated step fires one: armed, the interval past, the mailbox empty. */
static int timers_fire(Scheduler* sched) {
    if (likely(sched->timer_count == 0)) return 0;
    uint64_t now = aether_now_ns();
    int did = 0;
    while (sched->timer_count > 0 && sched->timers[0].deadline <= now) {
        ActorBase* actor = sched->timers[0].actor;
        int slot = sched->timers[0].slot;
        // Named before the check, until the next entry's or the end, its
        // step included: a deregister on another thread waits for the look
        // (#3718, the notes above).
        LOOK_NAME(&sched->serving, (uintptr_t)actor);
        // An entry whose actor this core's table no longer holds at its slot
        // goes unread (#3540): the actor left (a deregister, a release, a
        // move) and may be freed; a move or a removal that moved it made a
        // fresh ready entry, whose look puts its countdown back. One the
        // actor's slot does not name (a second entry for it) goes too, the
        // slot left to the entry it names. Neither is stepped: before, the
        // second was removed through a slot naming no entry of the heap,
        // which removed nothing, and the loop came back to it forever.
        if (unlikely(!entry_holds(sched, actor, slot) || timer_index(sched, actor) != 0)) {
            timer_remove_at(sched, 0);
            continue;
        }
        uint64_t armed = actor->last_activity_ns;
        if (actor->timeout_ns == 0 || armed == 0 || !actor->step ||
            atomic_load_explicit(&actor->dead, memory_order_acquire) != 0) {
            timer_remove(sched, actor);   // disarmed since, or ended
            continue;
        }
        uint64_t due = armed + actor->timeout_ns;
        if (due > now) {   // armed again since its key was set
            timer_set_key(sched, 0, due);
            continue;
        }
        did = 1;
        if (atomic_load_explicit(&actor->mailbox.count, memory_order_acquire) > 0) {
            // A message came first: it disarms the countdown, and the step
            // that takes it arms it again (ready_after_step reads it).
            timer_remove(sched, actor);
            ready_push(actor);
            continue;
        }
        if (atomic_flag_test_and_set_explicit(&actor->step_lock, memory_order_acquire)) break;   // next pass
        scheduler_countdown_enter();   // until its arm returns (#3443)
        atomic_store_explicit(&sched->serving, (uintptr_t)actor | 1, memory_order_release);   // stepping
        /* A message that came first is what it takes: counted (#3464). */
        count_processed((uint64_t)aether_step_safe(actor));
        atomic_store_explicit(&sched->serving, (uintptr_t)actor, memory_order_release);
        scheduler_countdown_leave();
        atomic_flag_clear_explicit(&actor->step_lock, memory_order_release);
        // The step left the countdown disarmed, or armed again from now;
        // a step that left it as it was (one that does not fire it) is
        // looked at again on the next pass, as the scan looked at it.
        int i = timer_index(sched, actor);
        if (i >= 0 && sched->timers[i].deadline <= now) {
            if (actor->last_activity_ns == armed && actor->timeout_ns != 0 &&
                atomic_load_explicit(&actor->dead, memory_order_acquire) == 0)
                timer_set_key(sched, i, now + 1);
            else
                timer_sync(sched, actor, actor_table_slot(actor));
        }
    }
    atomic_store_explicit(&sched->serving, 0, memory_order_release);
    return did;
}

/* The ms a core may park before its next receive timeout is due: `ms`, or
 * less; 0 when one is due now. */
static int timers_park_ms(Scheduler* sched, int ms) {
    if (likely(sched->timer_count == 0)) return ms;
    uint64_t now = aether_now_ns();
    uint64_t next = sched->timers[0].deadline;
    if (next <= now) return 0;
    uint64_t until = (next - now + 999999ULL) / 1000000ULL;
    return until < (uint64_t)ms ? (int)until : ms;
}

/* `actor`, this core's, just given messages by the loop's delivery: moved
 * where a sender asked for it before it runs (#3090), else stepped here
 * while it has messages, the step budget lasts and nothing inbound waits,
 * and left on the ready list with what remains (#3540). */
static void delivered_run(Scheduler* sched, ActorBase* actor) {
    atomic_store_explicit(&actor->active, 1, memory_order_relaxed);

    // A sender on another core asked for this actor (#3090): it
    // moves there before it runs, so what it sends next leaves from
    // that core. A chain of sends (a ring, a pipeline) gathers on one
    // core this way, where its sends are local; moved after running,
    // as it used to be, each actor took the place its sender had just
    // left, and the chain only shifted.
    int ask = atomic_load_explicit(&actor->migrate_to, memory_order_relaxed);
    if (ask >= 0 && ask != sched->core_id &&
        move_actor(sched, actor, ask, actor_table_slot(actor), 0) > 0) {
        return;
    }

    // Immediate processing: if actor is on our core and step_lock
    // is available, drain its mailbox right here. FUSED DELIVER +
    // PROCESS: no second pass over every actor of the core, so the
    // loop is O(batch_size) instead of O(actor_count).
    if (likely(actor->step) &&
        atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == sched->core_id &&
        !atomic_flag_test_and_set_explicit(&actor->step_lock, memory_order_acquire)) {
        int processed = 0, steps = 0;
        while (atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) > 0 &&
               steps < 64 &&
               atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == sched->core_id) {
            // A run of the steps this loop made, ending where it
            // ends: a death, the budget, the actor gone from this
            // core, inbound to yield to (#3858). `steps` counts the
            // steps that took a message (it counted calls, one of
            // which could find the actor dead): the loop's entry
            // needs a message, so it is above 0 whenever any ran.
            int took = aether_step_safe_run(actor, 0, drain_steps_again, sched, 64 - steps);
            processed += took;
            steps += took;
            if (!took) break;   // dead: its finalize credits what waits
            // Yield to outer loop if cross-core messages arrived
            // (e.g. StopAnimation sent from main while actor sleeps).
            if (inbound_pending(sched)) break;
        }
        atomic_flag_clear_explicit(&actor->step_lock, memory_order_release);
        count_processed((uint64_t)processed);
        if (atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) == 0) {
            if (steps > 0) atomic_store_explicit(&actor->active, 0, memory_order_relaxed);
        } else {
            // Left with messages (the drain's budget spent, a yield
            // to the queues): the ready list brings this core back
            // (#3540).
            ready_push(actor);
        }
    } else if (atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) > 0) {
        // Not stepped here (its step lock held elsewhere, no
        // handler): the same.
        ready_push(actor);
    }
}

/* A move asked for while `actor` was busy (its messages ran here first, or
 * another core's message was in flight), asked again once the loop has
 * delivered its batch: unless no move can be made from here (in no table),
 * asked again on the next pass while the ask stands (#3540). */
static void move_asked_again(Scheduler* sched, ActorBase* actor) {
    int mig_to = atomic_load_explicit(&actor->migrate_to, memory_order_relaxed);
    if (unlikely(mig_to >= 0 && mig_to != sched->core_id &&
                 atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == sched->core_id)) {
        if (move_actor(sched, actor, mig_to, actor_table_slot(actor), 0) == 0)
            ready_push(actor);
    }
}

/* Whether the loop may put messages for `actor` from a channel into its
 * mailbox itself: alive, this core's, stepped by a handler, and with
 * nothing in its overflow to go behind (#3241). Any other message takes
 * the batch's way, which knows the rest. */
static inline int deliverable_here(const Scheduler* sched, ActorBase* actor) {
    return actor && !actor->auto_process && actor->step &&
           atomic_load_explicit(&actor->dead, memory_order_acquire) == 0 &&
           atomic_load_explicit(&actor->assigned_core, memory_order_acquire) == sched->core_id &&
           actor_overflow_pending(actor) == NULL;
}

/* How many slots a run from a channel holds before it gives them back to
 * the producer: an eighth of the channel. Held to the run's end, a burst
 * from main that had filled the channel waited out the whole run before it
 * could add more, and the core then found less to take (bench-core's
 * fanin_main_burst 7% slower over 25 interleaved runs); given back after
 * each part of the run, the head's line moved for every few messages. */
#define CHANNEL_GIVE_BACK_AT (QUEUE_SIZE / 8)

/* #3867: a run of one actor's messages at the head of channel `q`, put in
 * its mailbox straight from the channel's slots, while the batch the loop
 * is gathering holds nothing yet. The batch would change nothing for them:
 * they are the oldest of their sender, they would go into the mailbox in
 * this order, and nothing older is in the batch for a relief to wait on
 * (#3197). Copied into the batch first, as they were, each message was
 * copied once more than it needs. A full mailbox is made room in by
 * stepping the actor, as the batch's delivery does (#3093); what is still
 * in the channel then is in it, in order, for a relief during the step to
 * take, so the channel's next item is read again after each step. The
 * slots of what it took go back to the producer every CHANNEL_GIVE_BACK_AT
 * messages, and the caller gives back the rest after its last run
 * (lockfree_queue.h); a relief gives back all of them. The run ends
 * at another actor's message, at `budget`, and wherever the actor stops
 * being one the loop may deliver to here: the rest goes the batch's way.
 * The run is uncounted at its end, every message of it the actor's, as the
 * batch's delivery uncounts its runs (#3090). Returns how many it took.
 *
 * It takes only what came before `end`, the pass's look at the channel
 * (queue_mark): what the channel held when the pass came to it, as the
 * batch takes it with one read. A relief during a step can take that and
 * more, and the producer fill the channel again behind it: the look counts
 * takes, so the pass then finds none of it left. What comes in during the
 * run's steps waits
 * for the next pass, the batch's take included, and the pass goes on to
 * the other channels; the next pass finds it at the channel's head, for
 * this path again. A step's sends can go into this very channel: a core's
 * own, where an actor's sends to itself go while a message for it from
 * another sender is counted in flight (#3093). Read again after each step,
 * the channel gave the pass the step's self-send, whose step sent the next
 * one, until the pass's budget was spent on it, on every pass: a channel
 * after it was never read, and the message from main the actor's
 * self-sends waited behind never came. */
static int deliver_from_channel(Scheduler* sched, LockFreeQueue* q, int budget, unsigned end) {
    QueueItem* it = queue_peek_before(q, end);
    if (!it) return 0;
    ActorBase* actor = (ActorBase*)it->actor;
    if (!deliverable_here(sched, actor)) return 0;
    int placed = 0;
    while (placed < budget) {
        int took = queue_deliver_run(q, actor, &actor->mailbox, budget - placed, end);
        if (took > 0) {
            placed += took;
            if (((queue_next(q) - atomic_load_explicit(&q->head, memory_order_relaxed)) & QUEUE_MASK) >=
                CHANNEL_GIVE_BACK_AT)
                queue_give_back(q);
            continue;
        }
        it = queue_peek_before(q, end);
        if (!it || it->actor != (void*)actor) break;
        if (!make_room(sched, actor) || !deliverable_here(sched, actor)) break;
    }
    if (placed == 0) return 0;
    inflight_leave(actor, placed);
    delivered_run(sched, actor);
    move_asked_again(sched, actor);
    return placed;
}


void* AETHER_HOT scheduler_thread(void* arg) {
    Scheduler* sched = (Scheduler*)arg;
    current_core_id = sched->core_id;
    t_core = sched->core_id;   // its ready list and timer heap are this thread's (#3540)
    // Its overflow buffers are counted on its own word (#3876), empty now
    // as its buffers are.
    atomic_store_explicit(&sched->overflow_held, 0, memory_order_relaxed);
    t_overflow_held = &sched->overflow_held;

    // Initialize thread-local send buffer for this core
    send_buffer_init(sched->core_id);

    // TIER 2 AUTO-DETECT: Pin thread if OS supports it
    if (aether_has_cpu_pinning()) {
        pin_to_core(sched->core_id);
    }

    // Signal scheduler_start() that this thread is fully initialised and
    // ready to drain from_queues.  scheduler_start() sleeps on
    // g_threads_ready until it equals num_cores, so callers are guaranteed
    // that every thread is in the polling loop before scheduler_start()
    // returns. The last thread wakes it (#3969): an earlier one's count
    // changes the word, which ends a sleep that has not started yet, and a
    // sleep under way waits for the last.
    if (atomic_fetch_add_explicit(&g_threads_ready, 1, memory_order_release) + 1 >= num_cores)
        word_wake(&g_threads_ready, 1);

    // A core starts as one whose spin has ended: it parks until it is given
    // work, and spins only once it has had some (#3931). The spin is there
    // for a message that comes a moment after the last, and a core that
    // has had none has no last. Started spinning, every core of a program
    // spun its 2 ms at once at the start, whether any actor ever ran on it:
    // with 16 cores, 27 to 30 ms of the 75 ms of CPU a 1M-message stream
    // to one actor took.
    int idle_count = AETHER_IDLE_SPIN_PASSES + 1;
    int park_ms = PARK_MS_MIN;
    uint64_t idle_since = 0;   // when this idle stretch began (#3540)
    int spinning = 0;          // within AETHER_IDLE_SPIN_NS of it
    // This core changed what wait_for_idle() counts since it last told it
    // (#3966): it handled, dropped or moved messages, or finalized deaths.
    int quiet_due = 0;

    // From here on this thread reads its table: publish an epoch first (#2509).
    reclaim_core_online(sched);
    unsigned reclaim_tick = 0;

    while (atomic_load_explicit(&sched->running, memory_order_acquire)) {
        int work_done = 0;

        // Quiescent point (#2509): no actor pointer from a table is held here.
        // Publish the epoch now in effect. Each core tries to free right
        // after it moves its own epoch on, so the last core to move frees
        // what all of them have passed. While a free is held back (a core
        // in a long step, another thread walking the tables) the attempt is
        // repeated only every 1024 iterations, not on every spin.
        {
            uint64_t epoch = atomic_load_explicit(&g_reclaim.epoch, memory_order_acquire);
            if (epoch != atomic_load_explicit(&sched->reclaim_epoch, memory_order_relaxed)) {
                atomic_store_explicit(&sched->reclaim_epoch, epoch, memory_order_release);
                actor_reclaim(0);
            } else if (unlikely(++reclaim_tick % 1024 == 0)) {
                actor_reclaim(0);
            }
        }

        // Deaths to finalize here, posted from elsewhere (#2974).
        if (control_run(sched)) quiet_due = 1;

        // Flush any deferred sends from the previous iteration before draining
        // from_queues.  This ensures deferred messages land on every loop and
        // prevents them from indefinitely blocking behind a saturated queue.
        if (overflow_flush(sched->core_id)) quiet_due = 1;

        // Poll I/O events (non-blocking) — delivers MSG_IO_READY to actor mailboxes.
        // Must run every iteration so I/O events are picked up promptly,
        // not only when the scheduler is idle.
        scheduler_io_poll(sched, 0);

        // TIER 1 ALWAYS ON: Adaptive batch sizing
        int batch_size = sched->batch_state.current_batch_size;
        if (batch_size > SCHEDULER_DRAIN_BATCH) batch_size = SCHEDULER_DRAIN_BATCH;
        
        // TIER 1 ALWAYS ON: Message coalescing (batch dequeue reduces atomics from N to 1)
        // Drain all per-sender SPSC channels round-robin into the coalesce buffer.
        // Each channel has exactly one producer (SPSC), so no locks needed.
        int received = 0;   // messages taken from the channels this pass
        {
            // The inbound hint is cleared before the queues are read, with
            // the fence that pairs with sched_wake's (#3541): a message this
            // drain misses had its sender read the cleared hint and set it
            // again.
            if (atomic_load_explicit(&sched->inbound, memory_order_relaxed)) {
                atomic_store_explicit(&sched->inbound, 0, memory_order_relaxed);
                atomic_thread_fence(memory_order_seq_cst);
            }
            // While the batch is empty (the last one fully delivered,
            // [next, count) empty), the runs of one actor's after another
            // at a channel's head go straight into their mailboxes (#3867);
            // `direct` counts them against the batch's size.
            //
            // The pass starts at channel_first, the channel after the one
            // the last pass that took the batch's size stopped in. A pass
            // ends once it has taken that size (at most 512), and a channel
            // holds up to QUEUE_SIZE - 1: started at channel 0 every time,
            // a sender that kept more than a batch queued in a low channel
            // at every look kept every pass from the channels after it,
            // main's (the last) among them. Each channel is still read in
            // its order, the only order a channel's messages have.
            int total = 0, direct = 0;
            int first = sched->channel_first, at = first;
            for (int i = 0; i <= MAX_CORES && total + direct < batch_size; i++) {
                int q = first + i <= MAX_CORES ? first + i : first + i - (MAX_CORES + 1);
                at = q;
                LockFreeQueue* fq = &sched->from_queues[q];
                // Most channels are empty on most passes: one look each.
                // The pass takes what the look found, no more: what comes
                // in while its runs step waits for the next pass
                // (deliver_from_channel).
                unsigned end = queue_mark(fq);
                if (queue_left_before(fq, end) == 0) continue;
                if (total == 0) {
                    int took, before = direct;
                    while (direct < batch_size &&
                           (took = deliver_from_channel(sched, fq, batch_size - direct, end)) > 0)
                        direct += took;
                    if (direct > before) queue_give_back(fq);
                    if (direct >= batch_size) break;
                }
                int want = batch_size - total - direct;
                int left = queue_left_before(fq, end);
                if (left < want) want = left;
                if (want == 0) continue;
                int got = queue_dequeue_batch(
                    &sched->from_queues[q],
                    sched->coalesce_buffer.actors + total,
                    sched->coalesce_buffer.messages + total,
                    want);
                total += got;
            }
            // Stopped at the batch's size: what this pass did not come to
            // comes first in the next.
            if (total + direct >= batch_size)
                sched->channel_first = at < MAX_CORES ? at + 1 : 0;
            sched->coalesce_buffer.count = total;
            sched->coalesce_buffer.next = 0;   // the step sites below say how far
            received = total + direct;
            if (direct > 0) work_done = 1;
            if (received > 0) {
                // A full batch may have left more in the queues: the loops
                // below yield to them, as they yielded to what they read.
                if (received == batch_size)
                    atomic_store_explicit(&sched->inbound, 1, memory_order_relaxed);
                // This core's load, counted by the core alone (#3541).
                unsigned int load = (unsigned int)atomic_load_explicit(&sched->work_count, memory_order_relaxed);
                atomic_store_explicit(&sched->work_count, (int)(load + (unsigned int)received),
                                      memory_order_relaxed);
            }
        }

        // Process coalesced batch with minimal overhead
        for (int i = 0; i < sched->coalesce_buffer.count; i++) {
            ActorBase* actor = (ActorBase*)sched->coalesce_buffer.actors[i];
            // Taken into its mailbox by a relief during a step (#3197).
            if (unlikely(!actor)) continue;
            Message msg = sched->coalesce_buffer.messages[i];

            // Target died after this message was enqueued: drop it with
            // payload/slot cleanup and a processed credit, or the
            // sent/processed balance never converges (#1301 drain test).
            if (unlikely(atomic_load_explicit(&actor->dead, memory_order_acquire))) {
                /* The drop reads the actor (its release function, its death
                 * bits); the count is what keeps its block from a new spawn
                 * (tombstone_take), so it is given back after. And the entry
                 * goes: the move pass below reads the batch's actors again, by
                 * when the block can be another actor's. */
                int counted = !actor->auto_process;
                sched->coalesce_buffer.actors[i] = NULL;
                scheduler_drop_dead_message(sched, actor, &msg);
                if (counted) inflight_leave(actor, 1);
                work_done = 1;
                continue;
            }

            // Not this core's actor. A counted message holds its actor where
            // it was routed (move_begin waits for none), so this is a message
            // routed by a stale read or one of the runtime's own: forward it,
            // still counted, to the actor's core.
            // An actor whose assigned_core names no core of this lifecycle (a
            // caller's actor carried over a restart into fewer cores, or one
            // sent to before its registration): this core takes it and is
            // its mailbox's one writer from then on (#3673). Delivered here
            // while it stayed no core's, as it was, the core its
            // registration gave it wrote the mailbox too. The bit first, so
            // the registration that reads this core's id keeps it here.
            {
                int ac = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
                if (unlikely(ac < 0 || ac >= num_cores) && !actor->auto_process) {
                    atomic_fetch_or_explicit(&actor->exit_flags, AETHER_EXIT_ROUTED, memory_order_seq_cst);
                    atomic_compare_exchange_strong_explicit(&actor->assigned_core, &ac, sched->core_id,
                                                            memory_order_seq_cst, memory_order_acquire);
                }
            }
            if (unlikely(atomic_load_explicit(&actor->assigned_core, memory_order_acquire) != sched->core_id)) {
                int new_core = atomic_load_explicit(&actor->assigned_core, memory_order_relaxed);
#ifdef AETHER_DEBUG_ORDERING
                if (msg.type <= 2) {
                    fprintf(stderr, "[FWD c%d->c%d] actor=%d msg_type=%d\n",
                            sched->core_id, new_core, actor->id, msg.type);
                }
#endif
                if (new_core >= 0 && new_core < num_cores) {
                    // Bounded retry: actor may have migrated again during retry.
                    // On failure defer to overflow buffer — never spin indefinitely
                    // inside the scheduler loop (causes back-pressure deadlock).
                    int forwarded = 0;
                    for (int r = 0; r < 8; r++) {
                        if (queue_enqueue(&schedulers[new_core].from_queues[sched->core_id], actor, msg)) {
                            sched_wake(&schedulers[new_core]);
                            forwarded = 1; break;
                        }
                        int cur = atomic_load_explicit(&actor->assigned_core, memory_order_relaxed);
                        if (cur >= 0 && cur < num_cores) new_core = cur;
                        AETHER_PAUSE();
                    }
                    if (!forwarded) overflow_append(new_core, actor, msg);
                } else if (actor->auto_process) {
                    // An actor with a thread of its own and no core: its
                    // thread takes every message in its inbox (#2598), its
                    // mailbox is the thread's alone.
                    scheduler_actor_thread_deliver(actor, msg);
                } else {
                    // Taken by no core above (another value since?): it waits
                    // here, counted, until it has one (#3673).
                    requeue_own(sched->core_id, actor, msg);
                }
                work_done = 1;
                continue;
            }

            // An actor with its own thread takes messages in its inbox
            // (#2598). Sends put them there directly; what comes through a
            // channel is the runtime's own (an I/O readiness event, say).
            if (unlikely(actor->auto_process)) {
                scheduler_actor_thread_deliver(actor, msg);
                work_done = 1;
                continue;
            }


            // From here the message is this core's to deliver, and so is
            // every message of the same actor that follows it in the batch:
            // a run (a fan-out's batch holds a worker's messages together).
            // They go into the mailbox in their order, a full mailbox made
            // room in by stepping the actor here, its owner, so no message
            // gives up its place: re-queued at the back of this core's
            // queue, as it was, a message could be overtaken by a later one
            // of the same sender (#3093). Behind the actor's overflow while
            // it holds anything (#3241). The run is then uncounted at once,
            // with every message of it the actor's (#3090), which keeps the
            // count off this loop's per-message path.
            int run_end = i + 1;
            while (run_end < sched->coalesce_buffer.count &&
                   sched->coalesce_buffer.actors[run_end] == (void*)actor) {
                run_end++;
            }
            int placed = i;
            while (placed < run_end) {
                // As many as fit at once, in order, with one store of the
                // count, when nothing waits in its overflow (#3858): what
                // deliver_owned does one message at a time. Behind an
                // overflow, one at a time into it.
                if (likely(actor_overflow_pending(actor) == NULL)) {
                    int took = mailbox_send_batch(&actor->mailbox,
                                                  &sched->coalesce_buffer.messages[placed],
                                                  run_end - placed);
                    if (took > 0) {
                        placed += took;
                        continue;
                    }
                } else if (deliver_owned(actor, sched->coalesce_buffer.messages[placed])) {
                    placed++;
                    continue;
                }
                sched->coalesce_buffer.next = placed;   // its steps' reliefs (#3197)
                if (!make_room(sched, actor)) break;
            }
            if (placed > i) inflight_leave(actor, placed - i);
            for (int k = placed; k < run_end; k++) {
                // Dead, or never stepped (no handler): it takes no more
                // messages, as a send to a dead actor is dropped.
                if (actor->step) {
                    scheduler_drop_dead_message(sched, actor, &sched->coalesce_buffer.messages[k]);
                } else {
                    release_undelivered(actor, &sched->coalesce_buffer.messages[k]);
                    count_processed(1);
                }
                inflight_leave(actor, 1);   // after the drop, which reads it
            }
            int delivered = placed - i;
            i = run_end - 1;
            sched->coalesce_buffer.next = run_end;
            work_done = 1;
            if (delivered == 0) continue;
            delivered_run(sched, actor);
        }
        sched->coalesce_buffer.next = sched->coalesce_buffer.count;

        // TIER 1 ALWAYS ON: Adjust adaptive batch size based on what we received
        adaptive_batch_adjust(&sched->batch_state, received);

        // Moves asked for while an actor was busy (its messages ran here
        // first, or another core's message was in flight): this batch's
        // actors are asked again now. O(coalesce_count), not O(actor_count).
        for (int mi = 0; mi < sched->coalesce_buffer.count; mi++) {
            ActorBase* mig_actor = (ActorBase*)sched->coalesce_buffer.actors[mi];
            if (unlikely(!mig_actor)) continue;
            move_asked_again(sched, mig_actor);
        }

        // The actors with work this pass did not reach through the queues
        // (#3540): a ready list, not a walk of the table. See the notes on
        // the ready list and the timer heap, above move_actor:
        // the walk loaded every actor's mailbox count and migrate_to, and
        // read the clock for every actor with a receive timeout, whenever
        // no message had come in through the queues, so an idle core paid a
        // cache miss per idle actor per pass. The list holds the actors
        // whose mailbox a step or a delivery left with a message, those a
        // move or a steal asks something of, and those another thread
        // pushed (a move onto this core, a restart, a countdown armed at
        // spawn); the heap holds the armed receive timeouts. Both are looked
        // at on every pass, busy or not: what they hold has work.
        if (ready_pass(sched)) work_done = 1;
        if (timers_fire(sched)) work_done = 1;

        // Partitioned assignment: actors stay on their assigned core for cache locality.
        
        if (!work_done) {
            idle_count++;
            atomic_fetch_add_explicit(&sched->idle_cycles, 1, memory_order_relaxed);

            // Nothing to do for a few passes after changing the counts: the
            // program may have gone quiet, and a wait_for_idle() asleep is
            // told (#3966). A pass that only flushed or finalized changed
            // them too, without resetting idle_count, so it is told on the
            // next idle pass.
            if (unlikely(quiet_due) && idle_count >= AETHER_QUIET_POKE_PASSES) {
                quiet_due = 0;
                quiet_poke();
            }

            // Keep spinning aggressively for high-throughput workloads
            // The spin before a park is a time, not a count of passes
            // (#3540): it was 10,000 passes, calibrated against a pass that
            // read every actor of the core; with the ready list a pass costs
            // the same with 10 actors or a million, so the spin ends sooner
            // in time (here 1.3 to 2 ms against 2 to 3 ms, and less where
            // PAUSE is short, as on AMD), and a pause between two messages
            // that outlasts it (an ask's round trip from another core on a
            // loaded runner) parks the core, whose next message pays the
            // park and its wake. The clock is read first after
            // AETHER_IDLE_SPIN_PASSES passes, then every 64: a pause shorter
            // than those passes (a round trip's turn, the next message of a
            // stream) reads no clock. Read at the first idle pass, it sat
            // between a reply and the pickup of the next ask from a thread
            // no core owns, a cost of one clock read per ask, which a slow
            // clock source (a VM's) made large.
            if (idle_count <= AETHER_IDLE_SPIN_PASSES) {
                spinning = 1;
                if (idle_count == AETHER_IDLE_SPIN_PASSES) idle_since = aether_now_ns();
            } else if (spinning && (idle_count & 63) == 0 &&
                       aether_now_ns() - idle_since >= AETHER_IDLE_SPIN_NS) {
                spinning = 0;
            }
            // In g_spinning while it spins, so a busy core wakes no other
            // (#3967); out of it once the spin ends, before any park.
            if (spinning && !sched->spin_counted) {
                atomic_fetch_add_explicit(&g_spinning, 1, memory_order_relaxed);
                sched->spin_counted = 1;
            } else if (!spinning && sched->spin_counted) {
                atomic_fetch_sub_explicit(&g_spinning, 1, memory_order_relaxed);
                sched->spin_counted = 0;
            }
            // WORK STEALING (#3967): while it spins, every
            // AETHER_IDLE_YIELD_PASSES passes from its first, a core with
            // nothing to do asks the core whose ready list holds the most
            // actors, two or more, to share them, by its steal_ask; that core
            // hands it actors from the end of its pass (ready_share). It
            // looked only after 5000 idle passes, past the spin that parks
            // it, and only at a core that had taken 100 messages from its
            // queues, so the work a core's own actors made (a spawned tree)
            // was never taken; and what it asked for, one actor at a time,
            // moved only once that core had stepped it.
            if (spinning && (idle_count & (AETHER_IDLE_YIELD_PASSES - 1)) == 1) {
                int busiest_core = -1;
                int max_work = 1;
                for (int i = 0; i < num_cores; i++) {
                    if (i == sched->core_id) continue;
                    int work = atomic_load_explicit(&schedulers[i].runnable, memory_order_relaxed);
                    if (work > max_work) {
                        max_work = work;
                        busiest_core = i;
                    }
                }
                // One ask at a time on a core: another idle core's stands.
                // Read first: the busy core reads the word before each
                // entry, and a compare-exchange that fails still takes its
                // line.
                Scheduler* victim = busiest_core >= 0 ? &schedulers[busiest_core] : NULL;
                if (victim && atomic_load_explicit(&victim->steal_ask, memory_order_relaxed) == 0) {
                    int none = 0;
                    atomic_compare_exchange_strong_explicit(&victim->steal_ask, &none, sched->core_id + 1,
                                                            memory_order_relaxed, memory_order_relaxed);
                }
            }

            if (spinning) {
                // Spin with the architecture's pause, and yield the processor
                // every AETHER_IDLE_YIELD_PASSES passes, from the first
                // (#3931). The spin assumed a CPU of its own, and a program's
                // cores are one per CPU plus the main thread, so a thread
                // with work (the main thread sending a fan-out, a core whose
                // queue that thread was waiting to put a batch in) waited
                // behind an idle core for its whole spin, 2 ms, every time
                // there were more runnable threads than CPUs: 1.1M fork-join
                // messages a second on 4 CPUs. Yielding only past the first
                // AETHER_IDLE_SPIN_PASSES passes still held the CPU through
                // every gap shorter than those passes (about 60 us), and a
                // fan-out's gaps are shorter: each core of a fork-join on 4
                // CPUs is given a batch about every 20 us by the main thread,
                // so the cores never yielded: the main thread spent 42 of its
                // 53 ms of sending waiting on full channels whose cores could
                // not run, and a stream to one actor whose core shared the
                // main thread's CPU ran at 8M messages a second against 61M
                // on CPUs of their own. A yield with nothing else to run
                // returns at once (a fraction of a microsecond), so a pause
                // shorter than a few passes, a round trip's turn, still finds
                // the core spinning.
                if ((idle_count & (AETHER_IDLE_YIELD_PASSES - 1)) == 0)
                    aether_sched_yield();
                else
                    AETHER_PAUSE();
            } else if (tls_overflow_any) {
                // Messages of this core's still to deliver (#3611): its
                // overflow buffer holds what the target core's queue had no
                // room for, and only this thread flushes it, at the top of
                // each turn. Parked, it held them until the park ended, up
                // to PARK_MS_MAX each time: a target with nothing else to
                // do waited, and a dead one's restart waited on its count
                // in flight (#3606). It is not idle: it yields the CPU, so
                // a target core sharing it can make room, and flushes again.
                aether_sched_yield();
            } else {
                // A free held back by a reader (another thread walking the
                // tables, a core in a long step) is retried here, once per
                // park, so an idle core frees it within PARK_MS_MAX of the
                // reader leaving, not after the 1024 loop iterations a busy
                // core waits (#2509). It returns at once when nothing waits.
                actor_reclaim(0);

                // Extended idle. With descriptors registered the poller blocks
                // for its timeout and that is the sleep. With none registered
                // it returns immediately, which is what used to turn this
                // branch into an unbounded spin (#1517): a program with no I/O
                // pegged every core forever. Park on `parked` instead (#3968).
                // No longer than until the next receive timeout is due (#3540).
                int io_events = scheduler_io_poll(sched, timers_park_ms(sched, park_ms));
                if (io_events > 0) {
                    idle_count = 0;
                    park_ms = PARK_MS_MIN;
                } else if (sched->io_registered_count > 0) {
                    // The poll above already blocked for park_ms.
                    if (park_ms < PARK_MS_MAX) park_ms *= 2;
                } else {
                    atomic_store_explicit(&sched->parked, 1, memory_order_relaxed);
                    // Publish `parked` BEFORE the last look at the queues,
                    // with the fence that pairs with sched_wake's: a producer
                    // either sees parked==1 and wakes it, or its enqueue is
                    // seen here. Neither order sleeps on pending work.
                    atomic_thread_fence(memory_order_seq_cst);
                    // Its ready list too (#3540): another thread pushes into
                    // ready_in and then wakes it, as an enqueue does. And no
                    // longer than until its next receive timeout is due.
                    int wait_ms = atomic_load_explicit(&g_core_park_ms, memory_order_relaxed);
                    int sleep_ms = timers_park_ms(sched, wait_ms > 0 ? wait_ms : park_ms);
                    // Work another core published after this one's spin
                    // ended: no sleep, and the spin starts again to ask for
                    // it (#3967, wake_one_idle's fence pairs with the one
                    // above).
                    int work_elsewhere = other_core_has_work(sched);
                    if (work_elsewhere) idle_count = 0;
                    if (!work_elsewhere && atomic_load_explicit(&sched->running, memory_order_acquire) &&
                        !has_pending_cross_core(sched) && sleep_ms > 0 && sched->ready_count == 0 &&
                        atomic_load_explicit(&sched->ready_in.count, memory_order_relaxed) == 0) {
                        // Until a waker takes `parked` back to 0, which ends
                        // the sleep before it starts if it came first.
                        word_wait(&sched->parked, 1, sleep_ms);
                    }
                    // Woken by another thread (sched_wake clears the word):
                    // the spin starts again, so a core woken to take work
                    // (wake_one_idle) asks for some (#3967). Past its spin,
                    // it parked again at once, and the wake took nothing.
                    // Asleep to its timeout, it keeps parking.
                    if (atomic_load_explicit(&sched->parked, memory_order_relaxed) == 0)
                        idle_count = 0;
                    atomic_store_explicit(&sched->parked, 0, memory_order_release);
                    if (park_ms < PARK_MS_MAX) park_ms *= 2;
                }
            }
        } else {
            idle_count = 0;
            park_ms = PARK_MS_MIN;
            quiet_due = 1;
            atomic_store_explicit(&sched->idle_cycles, 0, memory_order_relaxed);
            if (sched->spin_counted) {
                atomic_fetch_sub_explicit(&g_spinning, 1, memory_order_relaxed);
                sched->spin_counted = 0;
            }
        }
        
        // Explicit check to ensure timely exit on all platforms
        if (!atomic_load_explicit(&sched->running, memory_order_acquire)) {
            break;
        }
    }

    if (sched->spin_counted) {
        atomic_fetch_sub_explicit(&g_spinning, 1, memory_order_relaxed);
        sched->spin_counted = 0;
    }
    atomic_store_explicit(&sched->runnable, 0, memory_order_relaxed);

    // Its loop takes no more finalize requests (a death posted from now on
    // is finalized by the thread that ended the actor), and what was posted
    // is done here, now that the thread steps nothing (#2974).
    while (atomic_flag_test_and_set_explicit(&sched->control_lock, memory_order_acquire)) AETHER_PAUSE();
    sched->control_closed = 1;
    atomic_flag_clear_explicit(&sched->control_lock, memory_order_release);
    control_run(sched);

    // Final flush: drain any remaining overflow entries before thread exits.
    // scheduler_wait waits for count_pending_messages()==0 (which includes
    // the overflow counts) before calling scheduler_stop, so normally overflow is
    // empty here.  But under extreme contention a late overflow_append could
    // slip in — flush it so no messages are lost.
    overflow_flush(sched->core_id);
    // The buffers are this thread's: they go back with it.
    overflow_release(sched);
    t_overflow_held = NULL;   // what this thread sends from now on counts shared

    // Done reading: this core no longer holds back any free (#2509).
    reclaim_core_offline(sched);
    actor_reclaim(0);
    t_core = -1;

    aether_unwind_thread_cleanup();

    return NULL;
}

static void scheduler_free_core_tables(void);

void scheduler_init(int cores) {
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&g_sched_state, &expected, 1,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        // Already initialized, or another thread is initializing it: wait for
        // that to finish so the caller can use the scheduler on return.
        while (atomic_load_explicit(&g_sched_state, memory_order_acquire) == 1) {
            AETHER_PAUSE();
        }
        return;
    }

    // Before this copy's first step, its sandbox joins another copy's count
    // holding levels this copy's steps may run inside (#3438). Through a
    // pointer, so the scheduler links nothing of the sandbox (#3393).
    void (*join)(void) = atomic_load_explicit(&aether_sandbox_join, memory_order_acquire);
    if (join) join();

    // A scheduler stopped by scheduler_shutdown() keeps its per-core tables
    // (an executable exits right after). Starting it again -- a host running
    // an --emit=lib program's aether_main() a second time -- allocates new
    // ones below, so release the previous lifecycle's first rather than leak
    // them. num_cores is still that lifecycle's count; 0 on a first init or
    // after scheduler_cleanup().
    scheduler_free_core_tables();

    // Opt-in SIGSEGV/SIGFPE/SIGBUS → panic handlers. No-op unless
    // AETHER_CATCH_SIGNALS=1 in the environment. Safe to call multiple times
    // — sigaction just overwrites.
    aether_panic_install_signal_handlers();

    // Reset join guard so the scheduler can be restarted (e.g. in tests).
    atomic_store_explicit(&g_threads_joined, 0, memory_order_relaxed);
    // Reset thread-started flag for the upcoming scheduler_start() call.
    atomic_store_explicit(&g_threads_started, 0, memory_order_relaxed);
    // Reset thread-ready counter for the upcoming scheduler_start() call.
    atomic_store_explicit(&g_threads_ready, 0, memory_order_relaxed);
    // Reset global overflow counter between scheduler lifecycles.
    atomic_store_explicit(&g_overflow_total, 0, memory_order_relaxed);
    // Reset main-thread send counter between scheduler lifecycles.
    // Without this, count_pending_messages() sees a stale sent > processed
    // delta from the prior run and scheduler_wait() spins forever.
    atomic_store_explicit(&main_thread_sent, 0, memory_order_relaxed);
    atomic_store_explicit(&g_foreign_processed, 0, memory_order_relaxed);

    // TIER 2: Auto-detect hardware capabilities first
    aether_detect_hardware();

    // Initialize the profile from env vars
    aether_init_from_env();

    // Tests call scheduler_init/cleanup in sequence: the count starts afresh.
    atomic_store_explicit(&g_aether_config.actor_count, 0, memory_order_relaxed);

    // Initialize NUMA topology detection
    (void)aether_numa_init();  // NUMA topology initialized for future use
    
    if (cores <= 0 || cores > MAX_CORES) {
        // Use auto-detected core count if not specified
        cores = cpu_recommend_cores();
        if (cores <= 0 || cores > MAX_CORES) cores = 4;
    }
    num_cores = cores;

    // The deregister's heavy barrier, chosen before the cores' threads
    // start, which read the choice at each look (#3718).
    looks_barrier_init();

    for (int i = 0; i < num_cores; i++) {
        schedulers[i].core_id = i;
        
        // NUMA-aware allocation: allocate scheduler data on same NUMA node as core
        int numa_node = aether_numa_node_of_cpu(i);
        // Not reading until its thread starts (#2509).
        atomic_store_explicit(&schedulers[i].reclaim_epoch, 0, memory_order_relaxed);
        // Every slot starts NULL (actor_table_alloc); the threads that read the
        // table are created after this, which publishes it to them.
        AetherActorTable* table = actor_table_alloc(MAX_ACTORS_PER_CORE, numa_node);
        if (!table) {
            fprintf(stderr, "ERROR: Failed to allocate memory for scheduler %d actors\n", i);
            exit(1);
        }
        atomic_store_explicit(&schedulers[i].actor_table, table, memory_order_relaxed);
        atomic_store_explicit(&schedulers[i].actor_count, 0, memory_order_relaxed);
        for (int q = 0; q <= MAX_CORES; q++) {
            queue_init(&schedulers[i].from_queues[q]);
        }
        atomic_store(&schedulers[i].running, 0);
        atomic_store(&schedulers[i].work_count, 0);
        atomic_store(&schedulers[i].steal_attempts, 0);
        atomic_store(&schedulers[i].runnable, 0);
        atomic_store(&schedulers[i].steal_ask, 0);
        schedulers[i].spin_counted = 0;
        atomic_store(&schedulers[i].overflow_held, 0);
        atomic_store(&schedulers[i].idle_cycles, 0);
        spinlock_init(&schedulers[i].actor_lock);
        // Looking at no actor (#3718).
        atomic_store_explicit(&schedulers[i].serving, 0, memory_order_relaxed);
        atomic_store_explicit(&schedulers[i].placing, NULL, memory_order_relaxed);
        atomic_store_explicit(&schedulers[i].relieving, NULL, memory_order_relaxed);

        // Per-core message counters (no atomics needed - core-local)
        schedulers[i].messages_sent = 0;
        schedulers[i].messages_processed = 0;

        // TIER 1 ALWAYS ON: Initialize adaptive batching
        adaptive_batch_init(&schedulers[i].batch_state);

        // I/O event loop: per-core platform poller (epoll/kqueue/poll)
        if (aether_io_poller_init(&schedulers[i].io_poller) < 0) {
            fprintf(stderr, "WARNING: I/O poller init failed for core %d\n", i);
        }
        schedulers[i].io_map = calloc(AETHER_IO_MAX_FDS, sizeof(AetherIoEntry));
        // On failure leave the capacity at 0 so scheduler_io_register grows the
        // map lazily (realloc from NULL) on first use, instead of writing through
        // a NULL map that a non-zero capacity would let it index directly.
        schedulers[i].io_map_capacity = schedulers[i].io_map ? AETHER_IO_MAX_FDS : 0;
        schedulers[i].io_registered_count = 0;

        // This lifecycle's; scheduler_free_core_tables() destroys it.
        pthread_mutex_init(&schedulers[i].foreign_lock, NULL);
        atomic_store_explicit(&schedulers[i].parked, 0, memory_order_relaxed);
        atomic_store_explicit(&schedulers[i].asking, 0, memory_order_relaxed);
        atomic_store_explicit(&schedulers[i].ask_target, NULL, memory_order_relaxed);
        atomic_store_explicit(&schedulers[i].ask_slot, NULL, memory_order_relaxed);
        atomic_store_explicit(&schedulers[i].ask_asker, NULL, memory_order_relaxed);
        atomic_flag_clear_explicit(&schedulers[i].control_lock, memory_order_relaxed);
        atomic_store_explicit(&schedulers[i].control_pending, 0, memory_order_relaxed);
        schedulers[i].control = NULL;
        schedulers[i].control_count = 0;
        schedulers[i].control_cap = 0;
        schedulers[i].control_closed = 0;
        schedulers[i].relief_cursor = 0;
        schedulers[i].channel_first = 0;
        schedulers[i].coalesce_buffer.count = 0;
        schedulers[i].coalesce_buffer.next = 0;
        // The ready list and the timer heap (#3540): made here with room for
        // READY_INITIAL entries each, and grown past that on demand. Made
        // on first use, as they were, a core's first push or countdown in a
        // program's steady state allocated them then: memory held for the
        // lifecycle, which a test that measures a window of steady work for
        // growth (test_actor_ref_state_store) read as a leak whenever the
        // window was the one that first stepped some core. Out of memory
        // here, they start empty and grow on first use.
        schedulers[i].ready = (AetherReady*)malloc(READY_INITIAL * sizeof(AetherReady));
        schedulers[i].ready_count = 0;
        schedulers[i].ready_cap = schedulers[i].ready ? READY_INITIAL : 0;
        schedulers[i].ready_work = (AetherReady*)malloc(READY_INITIAL * sizeof(AetherReady));
        schedulers[i].ready_work_count = 0;
        schedulers[i].ready_work_cap = schedulers[i].ready_work ? READY_INITIAL : 0;
        schedulers[i].ready_at = 0;
        schedulers[i].timers = (AetherTimer*)malloc(READY_INITIAL * sizeof(AetherTimer));
        schedulers[i].timer_count = 0;
        schedulers[i].timer_cap = schedulers[i].timers ? READY_INITIAL : 0;
        atomic_flag_clear_explicit(&schedulers[i].ready_in.lock, memory_order_relaxed);
        atomic_store_explicit(&schedulers[i].ready_in.count, 0, memory_order_relaxed);
        schedulers[i].ready_in.list = (AetherReady*)malloc(READY_INITIAL * sizeof(AetherReady));
        schedulers[i].ready_in.cap = schedulers[i].ready_in.list ? READY_INITIAL : 0;
    }
    actor_park_init_once();
    // The calls a parked core, the start and wait_for_idle() sleep on
    // (#3968), found before any thread sleeps on them.
    word_wait_init();
    atomic_store_explicit(&g_sched_state, 2, memory_order_release);
}

// The first spawn in a process whose main() never initialized the scheduler:
// a library's actors in a program without actors of its own, or a C host
// that calls into an Aether library (#2297). Initialize and start it the way
// a generated main() does. The program's own main(), when it has actors,
// initializes it before any spawn, so this is a single load on that path.
static void scheduler_init_on_demand(void) {
    if (atomic_load_explicit(&g_sched_state, memory_order_acquire) == 2) return;
    scheduler_init(cpu_recommend_cores());
    scheduler_start();
}

// Initialize with explicit optimization flags (TIER 3 opt-in)
void scheduler_init_with_opts(int cores, AetherOptFlags opts) {
    aether_runtime_configure(opts);
    scheduler_init(cores);
}

void scheduler_start(void) {
    // Only start threads once (idempotent: safe to call multiple times)
    if (atomic_exchange_explicit(&g_threads_started, 1, memory_order_acq_rel) == 1) {
        return;  // Threads already running
    }

    // Reset per this start() call in case scheduler_init was not called again.
    atomic_store_explicit(&g_threads_ready, 0, memory_order_relaxed);

    // The CPUs the threads are placed among, read before any of them binds
    // itself (#3106); pthread_create publishes them to the threads.
    read_process_cpus();

    for (int i = 0; i < num_cores; i++) {
        atomic_store_explicit(&schedulers[i].running, 1, memory_order_release);
        int rc = pthread_create(&schedulers[i].thread, NULL, scheduler_thread, &schedulers[i]);
        if (rc != 0) {
            fprintf(stderr, "ERROR: Failed to create scheduler thread for core %d: %d\n", i, rc);
        }
    }

    // Wait until every scheduler thread has finished its setup (pin_to_core,
    // send_buffer_init) and entered its main polling loop.  Without this
    // barrier, a caller that sends messages immediately after scheduler_start()
    // returns may enqueue to from_queues before the threads are running — the
    // messages sit unprocessed until the thread finally gets scheduled, which
    // can be hundreds of milliseconds later under OS thread-scheduling pressure
    // (commonly observed in test suites that create/join many threads).
    //
    // Asleep, not spinning (#3969): the spin held a CPU that a thread still
    // starting could have run on, which matters on a machine with few CPUs
    // or a loaded one. The last thread wakes this one (once every core is
    // ready), and a sleep woken early only reads the count again. On an
    // idle i7-13700K the threads were all ready 0.15 to 0.2 ms after the
    // start with 4 cores and 0.4 to 0.9 ms with 16, spinning or asleep.
    int ready;
    while ((ready = atomic_load_explicit(&g_threads_ready, memory_order_acquire)) < num_cores) {
        word_wait(&g_threads_ready, ready, PARK_MS_MAX);
    }
}

void scheduler_stop(void) {
    // Set all running flags to 0 with release semantics. `running` is the
    // word a core that is spinning reads on every pass of its loop, so this
    // store is what wakes it.
    //
    // It also rewrote each core's foreign queue tail with the value it had
    // just loaded, for an MWAIT on that word that no core makes. That store
    // took no foreign_lock, so a send from a thread the scheduler does not
    // own landing between the load and the store had the tail moved back
    // under it: its message lost, or slots past the tail delivered again
    // (#3521). Nothing reads the tail as a wake signal, so nothing writes it
    // here: taking the lock would have kept a store that wakes no one.
    for (int i = 0; i < num_cores; i++) {
        atomic_store_explicit(&schedulers[i].running, 0, memory_order_release);
    }

    // And wake any core that is parked, or shutdown waits out its timeout
    // for no reason (#1517): its park reads `running` after publishing
    // `parked`, with the fence sched_wake pairs with. The actor threads of
    // each core too (#2592): they leave their loop once their core has
    // stopped.
    for (int i = 0; i < num_cores; i++) {
        sched_wake(&schedulers[i]);
        actor_park_broadcast(i);
    }
}

// Count total pending messages across all from_queues, TLS overflow buffers,
// AND the sent-vs-processed counter delta (catches messages sitting in actor
// mailboxes that aren't visible in queue/overflow counts).
// Called from the main thread during scheduler_wait().
static inline int count_pending_messages(void) {
    int total = 0;
    uint64_t total_sent = 0, total_proc = 0;
    /* Every core's handled count first, then every core's sent count: a
     * message is counted sent before its receiver can count it handled (the
     * count comes before the enqueue the receiver takes it from), so one
     * counted handled here is counted sent too, and one pending all along
     * counts. Read one core at a time, the two counts let a message sent on
     * a core already read and handled on one read after cancel the reply it
     * sent, which was still pending: the wait returned with it in flight
     * (std.stream's credits under UBSan). */
    // What threads that are no core's handled (#3541), with the cores'.
    total_proc += atomic_load_explicit(&g_foreign_processed, memory_order_seq_cst);
    for (int i = 0; i < num_cores; i++) {
        Scheduler* core = &schedulers[i];
        total_proc += atomic_load_explicit(&core->messages_processed, memory_order_seq_cst);
        for (int q = 0; q <= MAX_CORES; q++) {
            total += queue_size(&core->from_queues[q]);
        }
        // A death still to be finalized here (#2974): its Downs are not
        // sent yet.
        total += atomic_load_explicit(&core->control_pending, memory_order_acquire);
    }
    for (int i = 0; i < num_cores; i++)
        total_sent += atomic_load_explicit(&schedulers[i].messages_sent, memory_order_seq_cst);
    // Include main thread sends
    total_sent += atomic_load_explicit(&main_thread_sent, memory_order_seq_cst);
    // Include messages deferred in scheduler threads' TLS overflow buffers.
    int overflow = atomic_load_explicit(&g_overflow_total, memory_order_relaxed);
    for (int i = 0; i < num_cores; i++)
        overflow += atomic_load_explicit(&schedulers[i].overflow_held, memory_order_relaxed);
    if (overflow > 0) total += overflow;
    // sent > processed means messages are in actor mailboxes being processed.
    // This catches the ping-pong case where work-inlined messages bounce between
    // mailboxes without ever appearing in from_queues or overflow.
    if (total_sent > total_proc) {
        int64_t delta = (int64_t)(total_sent - total_proc);
        if (delta > 0 && delta < 100000000) {  // sanity bound
            total += (int)delta;
        }
    }
    return total;
}

// Wait for all pending messages to be processed (quiescence).
// Does NOT stop or join scheduler threads — they keep running and can
// process new messages sent after this function returns.
// Safe to call multiple times in a program (e.g. between test phases).
// Check if any actor has a pending timeout
/* Receive timeouts firing now (#3443): the generated step disarms its
 * countdown before the arm runs (codegen_actor.c, #3162), so from then on
 * the actor looks idle while its arm still runs, and may still send. A step
 * that fires a countdown is counted from before it starts until it returns,
 * and wait_for_idle() waits for it as for a message. */
static _Atomic int g_countdowns_firing = 0;
/* How many such steps ever returned: an arm that sent its last message and
 * returned inside a quiet window, after the window's counts, moves it on,
 * so the wait starts its window again (has_pending_actor_timeout alone read
 * the firing count once, at the window's end). */
static _Atomic uint64_t g_countdowns_done = 0;

void scheduler_countdown_enter(void) {
    atomic_fetch_add_explicit(&g_countdowns_firing, 1, memory_order_relaxed);
    /* Before the step's disarm, a plain store: a fence, which an RMW alone
     * is not for the stores after it (AArch64 without LSE). */
    atomic_thread_fence(memory_order_seq_cst);
}

void scheduler_countdown_leave(void) {
    atomic_fetch_add_explicit(&g_countdowns_done, 1, memory_order_release);
    atomic_fetch_sub_explicit(&g_countdowns_firing, 1, memory_order_release);
}

static int has_pending_actor_timeout(void) {
    int found = 0;
    int slot = reclaim_reader_enter();  // #2509
    for (int c = 0; c < num_cores && !found; c++) {
        int count;
        AetherActorTable* table = actor_table_snapshot(&schedulers[c], &count);
        for (int i = 0; i < count; i++) {
            ActorBase* a = actor_table_read(table, i);
            /* Armed, not merely configured: an `after` keeps its interval
             * once it fired, and is armed again only by a message (#3162).
             * A dead actor is never stepped, so its countdown never ends. */
            if (a && a->timeout_ns > 0 && a->last_activity_ns > 0 &&
                atomic_load_explicit(&a->dead, memory_order_relaxed) == 0) {
                found = 1;
                break;
            }
        }
    }
    reclaim_reader_exit(slot);
    /* A countdown seen disarmed above may be firing: its step counted itself
     * (a full barrier) before it disarmed. Acquire: a step seen done here
     * (its decrement read) has its count of the done read after it too, in
     * the caller's check, which a relaxed load let a weak memory read first
     * (AArch64, POWER). */
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&g_countdowns_firing, memory_order_acquire) > 0) found = 1;
    return found;
}

/* Until every message sent has been handled, and with `countdowns`, until
 * no live actor's receive timeout is armed either (each fires once its
 * deadline passes, and its arm may send more). wait_for_idle() waits for
 * both (#3102); the end of main for the messages alone (#3219). */
static void scheduler_wait_quiet(int countdowns);

/* wait_for_idle() waits for every actor, the calling one too, so inside an
 * actor's step (a handler, a receive timeout's arm) it waited for a step
 * that cannot end while it waits: forever in a handler, whose message stays
 * counted, and in an arm until the bound (#3463). So it did on any thread
 * that runs actors, after a step as much as in one: a core's, where a drop
 * or a death hook runs once the in-step flag is off and the step's message
 * not yet counted handled, and an actor's own. There it panics, as the
 * actor's code: the step barrier, or the death hook's or a contained drop's
 * own frame, takes it, and the actor's watchers are told; a drop run outside
 * any frame (a message to a dead actor) ends the process with the reason,
 * as any panic there does. */
AETHER_TLS int aether_in_actor_thread = 0;   /* set by aether_actor_thread.c */

void scheduler_wait(void) {
    if (g_aether_in_actor_step || current_core_id >= 0 || aether_in_actor_thread)
        aether_panic(AETHER_WAIT_IN_STEP_REASON);
    scheduler_wait_quiet(1);
}

/* One sleep of the wait while messages are pending (#3966; the protocol is
 * described with quiet_poke): armed, it counts again, and sleeps only if
 * something is still pending, until a poke or the park's timed bound. */
static void quiet_sleep(void) {
    int seen = atomic_load_explicit(&g_quiet_seq, memory_order_acquire);
    atomic_store_explicit(&g_quiet_armed, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    if (count_pending_messages() == 0) return;
    // As long as a core's park when a test sets it (#3087): a wake that
    // never came shows as a stall, not as a delay a slow machine explains.
    int ms = atomic_load_explicit(&g_core_park_ms, memory_order_relaxed);
    word_wait(&g_quiet_seq, seen, ms > 0 ? ms : PARK_MS_MAX);
    // The poker's bump, read with acquire: the counts it made before are
    // seen by the count that follows.
    (void)atomic_load_explicit(&g_quiet_seq, memory_order_acquire);
}

static void scheduler_wait_quiet(int countdowns) {
    batch_flush_pending();
    // Check if scheduler is still running
    int still_running = 0;
    for (int i = 0; i < num_cores; i++) {
        if (atomic_load_explicit(&schedulers[i].running, memory_order_acquire)) {
            still_running = 1;
            break;
        }
    }
    if (!still_running) {
        return;  // Threads already stopped, nothing to wait for
    }

    // Wait until there are no pending messages in any from_queue or
    // overflow buffer.  We use a stability check: 5 consecutive reads
    // that return 0 with aether_usleep(100) between them (~500us total).
    // This gives scheduler threads time to finish any in-progress step()
    // calls and enqueue any resulting messages.
    int stable_count = 0;
    uint64_t last_processed = 0;
    int stall_checks = 0;
    int timeout_rounds = 0;
    uint64_t quiet_done = 0;   // countdown steps done when the window began (#3443)
    while (stable_count < 5) {
        atomic_thread_fence(memory_order_acquire);

        int pending = count_pending_messages();

        if (pending == 0) {
            if (stable_count == 0)
                quiet_done = atomic_load_explicit(&g_countdowns_done, memory_order_acquire);
            stable_count++;
            // Quiet, but a receive timeout is armed (#3102): its core fires
            // it once the deadline passes, and its arm may send more, so the
            // wait goes on, polling every millisecond (100000 times at most).
            // So it does when an arm ended inside the window, after the
            // counts that found it quiet (#3443).
            if (countdowns && stable_count == 5 && timeout_rounds < 100000 &&
                (has_pending_actor_timeout() ||
                 atomic_load_explicit(&g_countdowns_done, memory_order_acquire) != quiet_done)) {
                stable_count = 0;
                timeout_rounds++;
                aether_usleep(1000);
                continue;
            }
        } else {
            stable_count = 0;
        }

        // Periodic progress check (diagnostics only)
        stall_checks++;
#ifdef AETHER_DEBUG_ORDERING
        if (stall_checks % 2000 == 0) {
            uint64_t total_p = 0, total_s = 0;
            for (int i = 0; i < num_cores; i++) {
                total_p += schedulers[i].messages_processed;
                total_s += schedulers[i].messages_sent;
            }
            fprintf(stderr, "[WAIT %dk] pending=%d sent=%llu proc=%llu delta=%lld\n",
                    stall_checks/1000, pending,
                    (unsigned long long)total_s, (unsigned long long)total_p,
                    (long long)(total_s - total_p));
            fflush(stderr);
            if (total_p == last_processed && pending > 0) {
                fprintf(stderr, "  WARNING: no progress since last check!\n");
                fflush(stderr);
            }
            last_processed = total_p;
        }
#else
        (void)last_processed;
        (void)stall_checks;
#endif

        // Quiet: the next count of the stability check, a moment later, as
        // before; after the fifth, the wait is over, and the pause that
        // followed it waited for no count (#3966: about 7 us of the
        // detection's 35 to 38 us on an i7-13700K). Not quiet: asleep until
        // a thread that has handled messages finds nothing more to do. It
        // polled here, 200 PAUSEs and a yield between counts while 10,000 or
        // fewer were pending (a 100 us sleep above that), and the yield,
        // with nothing else to run, returned at once: the wait held a CPU
        // for as long as the actors worked.
        if (pending == 0) {
            if (stable_count < 5) {
                for (int sp = 0; sp < 200; sp++) AETHER_PAUSE();
                aether_sched_yield();
            }
        } else {
            quiet_sleep();
        }
    }
}

// Full shutdown: wait for quiescence, stop threads, join them.
// Called once at program exit.  Safe to call even if threads were never
// started or already shut down.
void scheduler_shutdown(void) {
    /* The messages already sent are handled; a receive timeout still armed
     * is not waited for (#3219). The program is over, so the silence the
     * countdown waits on will not be broken, and an actor with `after
     * 60000` that handled a message just before main returned held the exit
     * for that minute and then ran its arm at shutdown. wait_for_idle()
     * still waits for countdowns: a program that wants one to fire says so.
     * The cooperative scheduler ends the same way. */
    scheduler_wait_quiet(0);

    // Stopping (3): a send from a thread the scheduler does not own is
    // refused from here on, not queued for cores about to stop (#2912).
    int running = 2;
    atomic_compare_exchange_strong(&g_sched_state, &running, 3);
    wait_for_foreign_senders();

    // Signal threads to stop
    scheduler_stop();

    // Join threads — but only once.
    // pthread_join on an already-joined thread is undefined behaviour (crash on Linux).
    if (atomic_exchange_explicit(&g_threads_joined, 1, memory_order_acq_rel) == 0) {
        for (int i = 0; i < num_cores; i++) {
            if (schedulers[i].thread) {
                int result = pthread_join(schedulers[i].thread, NULL);
                (void)result;  // Suppress unused warning
            }
        }

        // Cleanup NUMA resources
        aether_numa_cleanup();
    }

    // The core threads are gone; free what no other walker holds (#2509).
    actor_reclaim(1);

    /* Write the trace here, not from atexit: every scheduler thread has been
     * joined by this point, so the per-core buffers are quiescent and the join
     * supplies the happens-before the merge relies on. It also keeps the exit
     * path free of the hang the worker pool hit when it tried to do teardown
     * work from atexit. Compiles to nothing without -DAETHER_TRACE. */
    AETHER_TRACE_FLUSH();

    // A stopped scheduler can be initialized again.
    atomic_store_explicit(&g_sched_state, 0, memory_order_release);
}

// Free the per-core tables scheduler_init allocated: the actor slots, the
// I/O poller and its fd map, the park and foreign-send locks.
// scheduler_cleanup() and a scheduler_init() that follows a
// scheduler_shutdown() both release them this way.
static void scheduler_free_core_tables(void) {
    // g_sched_state is not running here (init has claimed it, or cleanup
    // cleared it); a foreign sender still on its way out finishes first.
    wait_for_foreign_senders();
    int threads_running = 0;   // actors whose own thread was still running
    // Actors never released (a program or host that stops the scheduler
    // with actors alive, a panicked actor) are reachable only through the
    // tables freed here. Those the scheduler spawned end the way a release
    // ends them; the core threads are joined and no reader is left. One a
    // caller registered stays the caller's. Each table is scanned and taken
    // away under its core's lock: an actor's own thread can be ending its
    // actor meanwhile (scheduler_actor_thread_exit), and its deregister,
    // which takes the same lock, then finds the table whole or gone.
    for (int i = 0; i < num_cores; i++) {
        Scheduler* sched = &schedulers[i];
        spinlock_lock(&sched->actor_lock);
        AetherActorTable* table = atomic_load_explicit(&sched->actor_table, memory_order_relaxed);
        int count = atomic_load_explicit(&sched->actor_count, memory_order_relaxed);
        for (int k = 0; table && k < count; k++) {
            ActorBase* actor = atomic_load_explicit(&table->slots[k], memory_order_relaxed);
            if (!actor) continue;
            if (!actor->scheduler_owned) {
                // A caller's actor outlives this lifecycle, and its count of
                // messages in flight (#3090) starts again from none with the
                // queues that go with it: no sender is counting one now (a
                // send is refused while the scheduler is not running, and
                // the last foreign one has finished, above).
                atomic_store_explicit(&actor->inflight, 0, memory_order_relaxed);
                // In no ready list or timer heap: they go with the tables
                // (#3540). And the core it is on stays its core (#3673): a
                // send made after the next scheduler_init and before its
                // registration goes there, and that core delivers it, so
                // the registration keeps it there (AETHER_EXIT_ROUTED).
                atomic_store_explicit(&actor->ready_queued, 0, memory_order_relaxed);
                atomic_store_explicit(&actor->timer_slot, 0, memory_order_relaxed);
                atomic_fetch_or_explicit(&actor->exit_flags, AETHER_EXIT_ROUTED, memory_order_release);
                // Its overflow (#3241) is the runtime's and goes with the
                // queues, what it holds dropped as a release drops it: the
                // caller frees the actor's memory, which is all it knows of.
                if (!actor->auto_process) {
                    ActorInbox* ib = atomic_exchange_explicit(&actor->inbox, NULL,
                                                              memory_order_acq_rel);
                    if (ib) {
                        Message spill[AETHER_INBOX_RING];
                        int got;
                        while ((got = actor_inbox_take(ib, spill, AETHER_INBOX_RING)) > 0)
                            for (int m = 0; m < got; m++) release_undelivered(actor, &spill[m]);
                        free(ib);
                    }
                }
                aether_watch_free(actor);   // its death notices (#2974)
                continue;
            }
            if (actor->auto_process) {
                // Its own thread may still be running it (#2517): this is a
                // release, and the second of it and the thread's exit ends
                // the actor. Its block is freed here only when the thread
                // has already left.
                int was = atomic_fetch_or_explicit(&actor->dead, AETHER_ACTOR_RELEASED,
                                                   memory_order_acq_rel);
                if (!(was & AETHER_ACTOR_THREAD_GONE)) {
                    threads_running++;
                    continue;
                }
            }
            actor_free_now(actor);
        }
        atomic_store_explicit(&sched->actor_table, NULL, memory_order_release);
        atomic_store_explicit(&sched->actor_count, 0, memory_order_relaxed);
        spinlock_unlock(&sched->actor_lock);
        // An actor thread asleep in its park sees the mark set above now,
        // not at the end of its timed wait (#2592).
        actor_park_broadcast(i);
        // The live table and every table it replaced, each with its own size:
        // a grown table is bigger than MAX_ACTORS_PER_CORE slots (#2486).
        actor_table_free_chain(table);
    }
    // Released actors not reclaimed yet: no reader is left either (#2509).
    // Then the kept blocks go back to the allocator (#2517).
    actor_reclaim_all();
    tombstone_free_all();
    // The chunks the fresh blocks came from (#3967), unless an actor's own
    // thread is still running in one: its block stays, as it did when it
    // was an allocation of its own, and the chunks go at a later shutdown.
    if (threads_running == 0) chunks_free_all();
    for (int i = 0; i < num_cores; i++) {
        // Clean up thread resources
        schedulers[i].thread = 0;

        // The core's foreign-send lock lives for one lifecycle:
        // scheduler_init() makes it and it ends here, with the core's thread
        // joined. On Windows a critical section that has once been contended
        // holds a heap block (its 48-byte debug record) until
        // DeleteCriticalSection, so making it again without this lost a
        // block for each lifecycle in which two threads off the cores sent
        // at once.
        pthread_mutex_destroy(&schedulers[i].foreign_lock);
        // Finalize requests left at the stop: the actors end with the tables.
        free(schedulers[i].control);
        schedulers[i].control = NULL;
        schedulers[i].control_count = 0;
        schedulers[i].control_cap = 0;
        atomic_store_explicit(&schedulers[i].control_pending, 0, memory_order_relaxed);
        // The ready list and timer heap (#3540): their actors went with the
        // tables above; a caller's actor registered again starts with no
        // entry (scheduler_register_actor).
        free(schedulers[i].ready);
        free(schedulers[i].ready_work);
        free(schedulers[i].timers);
        free(schedulers[i].ready_in.list);
        schedulers[i].ready = NULL;
        schedulers[i].ready_work = NULL;
        schedulers[i].timers = NULL;
        schedulers[i].ready_in.list = NULL;
        schedulers[i].ready_count = schedulers[i].ready_cap = 0;
        schedulers[i].ready_work_count = schedulers[i].ready_work_cap = schedulers[i].ready_at = 0;
        schedulers[i].timer_count = schedulers[i].timer_cap = 0;
        schedulers[i].ready_in.cap = 0;
        atomic_store_explicit(&schedulers[i].ready_in.count, 0, memory_order_relaxed);

        // Clean up I/O event loop
        aether_io_poller_destroy(&schedulers[i].io_poller);
        free(schedulers[i].io_map);
        schedulers[i].io_map = NULL;
        schedulers[i].io_registered_count = 0;
    }
}

void scheduler_cleanup(void) {
    atomic_store(&g_sched_state, 0);
    // Free allocated scheduler resources
    scheduler_free_core_tables();
    num_cores = 0;
}

static int register_actor(ActorBase* actor, int preferred_core);
static int register_actor_ex(ActorBase* actor, int preferred_core, int expect, int check);

// An actor the caller allocated: the scheduler runs it and never frees it.
// Its count of messages in flight is left as it is: a caller's actor can be
// registered again after a shutdown and a scheduler_init() while a thread of
// the caller's is sending to it, and a message counted for it before the
// registration is still on its way. Set to 0 here, as it used to be, the
// delivery of that message took the count to -1, which reads as a move in
// progress, and the next sender waited for it forever (#3090). The count
// starts at 0 in a zeroed actor, and teardown sets it back to 0
// (scheduler_free_core_tables).
int scheduler_register_actor(ActorBase* actor, int preferred_core) {
    actor->scheduler_owned = 0;
    actor->release_message = NULL;   // its messages are the caller's (#3142)
    actor->step_payload = NULL;
    /* Stores, not atomic_init: a caller's actor can be registered again while
     * a thread of the caller's is sending to it (above), and every send reads
     * the bound and its count. atomic_init is a plain store, which raced
     * those atomic loads. */
    atomic_store_explicit(&actor->thread_parked, 0, memory_order_relaxed);
    atomic_store_explicit(&actor->death_watch, NULL, memory_order_relaxed);         // #2974
    atomic_store_explicit(&actor->incarnation, 0, memory_order_relaxed);
    atomic_store_explicit(&actor->mailbox_bound, 0, memory_order_relaxed);      // the generated spawn sets a bound (#2974)
    atomic_store_explicit(&actor->mailbox_pending, 0, memory_order_relaxed);
    atomic_store_explicit(&actor->full_drops, 0, memory_order_relaxed);
    /* An actor a core may already be delivering to keeps that core (#3673):
     * one carried over a restart, whose messages since scheduler_init went
     * to the core its last lifecycle left in assigned_core, and one a core
     * took because its assigned_core named none (AETHER_EXIT_ROUTED, set
     * before that core stored its id). That core is its mailbox's one
     * writer; giving the actor another core here, as the registration did,
     * had both write it, the second while the first was still delivering.
     * It goes into the table of the core it is on, and a core the caller
     * asked for is asked of that core as a move (migrate_to), which hands
     * the actor over with nothing of it in flight, as every move does
     * (#3090). Read in this order, against a core's take of it (the bit,
     * then its id): a core id read here that a take stored has the bit
     * with it. */
    int core;
    for (;;) {
        int cur = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
        int routed = atomic_load_explicit(&actor->exit_flags, memory_order_acquire) & AETHER_EXIT_ROUTED;
        if (routed && cur >= 0 && cur < num_cores) {
            // The move asked before the placement, whose fresh entry has
            // the core look at it.
            if (preferred_core >= 0 && preferred_core < num_cores && preferred_core != cur)
                atomic_store_explicit(&actor->migrate_to, preferred_core, memory_order_relaxed);
            core = register_actor_ex(actor, cur, 0, 0);
            atomic_store_explicit(&actor->exit_flags, 0, memory_order_release);
            break;
        }
        // No core delivers to it (a new actor) or none can yet (its core is
        // past this lifecycle's count): placed as any actor is, unless a
        // core takes it first, which the compare-and-swap sees. Its overflow,
        // ready list byte and timer slot are left as they are: a core that
        // takes it before the compare-and-swap may have set them already,
        // and a reset here, before it, wrote over them (the byte cleared
        // under the core's entry, an overflow the core had started
        // dropped). A new actor has them zeroed; one carried over a restart
        // has them reset by teardown with the lists and queues they named;
        // a deregistered one has entries that name no table it is in, which
        // its cores drop unread, and its overflow is still its own.
        core = register_actor_ex(actor, preferred_core, cur, 1);
        if (core == -2) continue;   // a core took it meanwhile: it keeps it
        atomic_store_explicit(&actor->exit_flags, 0, memory_order_release);
        break;
    }
    /* Its core looked at it once at the placement (#3540), as the scan
     * looked at every actor of its table on its next pass: the ready list
     * brings a core only to the actors it is told of, and the placement of
     * a caller's actor makes it a fresh entry (actor_table_push_locked). A
     * countdown armed before is found this way (one carried over a restart
     * lost its heap entry with the last lifecycle's tables; one armed
     * before the registration was told when it was on no core, and the
     * push went nowhere), as are messages already in its mailbox and a move
     * asked of it. */
    return core;
}
static int register_actor(ActorBase* actor, int preferred_core) {
    return register_actor_ex(actor, preferred_core, 0, 0);
}

/* With `check`, assigned_core is set only if it still reads `expect` (a
 * compare-and-swap, under the core's lock): -2 when a core took the actor
 * meanwhile (#3673), and nothing is changed. */
static int register_actor_ex(ActorBase* actor, int preferred_core, int expect, int check) {
    // Default placement: pick the worker with the lowest combined
    // load right now. The previous shape — `actor_id % num_cores` —
    // gave perfect distribution only on long actor sequences; on
    // small actor counts (e.g. a two-actor site-poller) two ids
    // reliably collide on the same core and the second actor
    // starves while the first runs a long handler.
    //
    // The scan is O(num_cores) of relaxed atomic loads, sub-microsecond
    // on every reasonable box. The user-supplied `core: N` override
    // skips it. Combining work_count (in-flight messages) and
    // actor_count (total actors assigned) reflects both queue
    // depth AND lifetime load; ties broken by lowest core index for
    // deterministic placement under cold-start.
    //
    // Strictly better than the modulo: same-or-better distribution on
    // small N, identical on large N (cores fill evenly anyway).
    if (preferred_core < 0) {
        if (num_cores <= 1) {
            preferred_core = 0;
        } else {
            int target = 0;
            long best  = LONG_MAX;
            for (int c = 0; c < num_cores; c++) {
                long load = (long)atomic_load_explicit(
                                &schedulers[c].work_count,
                                memory_order_relaxed)
                          + (long)atomic_load_explicit(
                                &schedulers[c].actor_count,
                                memory_order_relaxed);
                if (load < best) {
                    best = load;
                    target = c;
                }
            }
            preferred_core = target;
        }
    }

    Scheduler* sched = &schedulers[preferred_core];

    spinlock_lock(&sched->actor_lock);

    // A full table is replaced by one twice its size, published before the
    // count that needs it; the old one stays for readers still walking it.
    if (!actor_table_has_room_locked(sched) &&
        actor_table_grow_locked(sched, aether_numa_node_of_cpu(preferred_core)) != 0) {
        spinlock_unlock(&sched->actor_lock);
        fprintf(stderr, "Fatal: Failed to grow actor array for core %d\n", preferred_core);
        return -1;
    }

    if (check) {
        int seen = expect;
        if (!atomic_compare_exchange_strong_explicit(&actor->assigned_core, &seen, preferred_core,
                                                     memory_order_acq_rel, memory_order_acquire)) {
            spinlock_unlock(&sched->actor_lock);
            return -2;
        }
    } else {
        atomic_store_explicit(&actor->assigned_core, preferred_core, memory_order_relaxed);
    }

    // The SPSC queue and an actor thread's inbox are both made on first use
    // (saves 3 KB/actor).

    // A caller's actor gets a fresh entry (scheduler_register_actor); a
    // spawned one has nothing to look at yet, and its first push tags the
    // slot it has.
    actor_table_push_locked(sched, actor, !actor->scheduler_owned);

    spinlock_unlock(&sched->actor_lock);

    return preferred_core;
}

// Remove an actor from its scheduler's actor array.
// Must be called before freeing actor memory to avoid dangling pointers.
// assigned_core is read again under the core's lock (#2509). Every move to
// another core (migration, work stealing) stores it with the source core's
// lock held, so while it names the locked core the actor is in that core's
// table and stays there. Read before the lock, it could name a core the actor
// had just left, and the removal missed it.
/* Out of its core's table. Returns 0 when it is on no core. */
static int actor_table_leave(ActorBase* actor) {
    for (;;) {
        int core = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
        // Not num_cores: an actor's own thread can be here while the main
        // thread's scheduler_cleanup sets it to 0. The lock settles that
        // race, and teardown leaves no table to find the actor in.
        if (core < 0 || core >= MAX_CORES) return 0;

        Scheduler* sched = &schedulers[core];
        spinlock_lock(&sched->actor_lock);
        if (atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == core) {
            int at = actor_table_find_locked(sched, actor, actor_table_slot(actor));
            if (at >= 0) actor_table_remove_locked(sched, at);
            spinlock_unlock(&sched->actor_lock);
            return 1;
        }
        spinlock_unlock(&sched->actor_lock);
    }
}


/* After `actor` left its table: until no look at it that passed its table
 * check before is under way on another thread (#3718, "A deregister waits
 * for the looks under way" above). A look that began after the barrier below
 * finds the actor in no table and does not read it. On a thread that runs
 * actors (as scheduler_wait tells them), not for a step: the actor's step on
 * another core could be waiting on this thread's. */
static void deregister_wait_looks(ActorBase* actor) {
    int runs_actors = g_aether_in_actor_step || current_core_id >= 0 || aether_in_actor_thread;
    uintptr_t named = (uintptr_t)actor;
    // The pair's other half: the table's slot was stored under its lock.
    looks_barrier();
    for (int c = 0; c < num_cores; c++) {
        if (c == t_core) continue;   // its own: no look is under way here now
        Scheduler* s = &schedulers[c];
        for (;;) {
            uintptr_t w = atomic_load_explicit(&s->serving, memory_order_seq_cst);
            if (w != named && (runs_actors || w != (named | 1))) break;
            AETHER_PAUSE();
        }
        while (atomic_load_explicit(&s->placing, memory_order_seq_cst) == actor) AETHER_PAUSE();
        while (atomic_load_explicit(&s->relieving, memory_order_seq_cst) == actor) AETHER_PAUSE();
    }
    // A walk of the tables by a thread no core owns (has_pending_actor_timeout)
    // holds an external reader slot from before its first read of a table,
    // with a fence; each walk under way ends without waiting on anything.
    // Only threads that run no actors walk, so only they wait for walks.
    if (runs_actors) return;
    for (int i = 0; i < AETHER_EXTERNAL_READER_SLOTS; i++) {
        uint64_t walk = atomic_load_explicit(&g_external_reader[i], memory_order_seq_cst);
        if (walk == 0) continue;
        while (atomic_load_explicit(&g_external_reader[i], memory_order_seq_cst) == walk) AETHER_PAUSE();
    }
}

/* Out of its core's table, and so out of the scheduler's reach (#3540): its
 * entries in the cores' ready lists and timer heaps name a table slot that
 * no longer holds it, and their cores drop them without reading the actor.
 * Then the looks at it that passed that check already (#3718): waited for,
 * each to its end (a step under way at most), never for a countdown, never
 * on its own core, and from a thread that runs actors not for a step. A
 * deregister that waited for the cores to drop the entries held its caller
 * for the length of an armed countdown, forever on the actor's own core, and
 * deadlocked two cores whose steps deregistered each other's actors; one
 * that waited for nothing let a core step or write a block its caller had
 * freed. Called again on an actor in no table, it waits the same way. */
void scheduler_deregister_actor(ActorBase* actor) {
    if (!actor) return;
    (void)actor_table_leave(actor);
    deregister_wait_looks(actor);
}

// ---------------------------------------------------------------------------
// I/O event integration (platform-agnostic: epoll/kqueue/poll)
// ---------------------------------------------------------------------------

// Grow io_map to accommodate fd. Returns 0 on success, -1 on failure.
static int scheduler_io_map_grow(Scheduler* sched, int fd) {
    // Start from at least 1 so a zero capacity (initial map allocation failed)
    // grows normally instead of looping forever on new_cap *= 2.
    int new_cap = sched->io_map_capacity > 0 ? sched->io_map_capacity : 1;
    while (new_cap <= fd) new_cap *= 2;

    AetherIoEntry* new_map = realloc(sched->io_map, (size_t)new_cap * sizeof(AetherIoEntry));
    if (!new_map) return -1;

    // Zero-initialize the new entries
    memset(&new_map[sched->io_map_capacity], 0,
           (size_t)(new_cap - sched->io_map_capacity) * sizeof(AetherIoEntry));
    sched->io_map = new_map;
    sched->io_map_capacity = new_cap;
    return 0;
}

int scheduler_io_register(int core_id, int fd, void* actor, uint32_t events) {
    if (core_id < 0 || core_id >= num_cores) return -1;
    if (fd < 0) return -1;

    Scheduler* sched = &schedulers[core_id];

    // Grow io_map if fd exceeds current capacity
    if (fd >= sched->io_map_capacity) {
        if (scheduler_io_map_grow(sched, fd) != 0) return -1;
    }

    if (aether_io_poller_add(&sched->io_poller, fd, actor, events) != 0)
        return -1;

    sched->io_map[fd].fd = fd;
    sched->io_map[fd].actor = actor;
    sched->io_map[fd].events = events;
    if (!sched->io_map[fd].active) {
        sched->io_map[fd].active = 1;
        sched->io_registered_count++;
    }
    return 0;
}

void scheduler_io_unregister(int core_id, int fd) {
    if (core_id < 0 || core_id >= num_cores) return;
    if (fd < 0 || fd >= schedulers[core_id].io_map_capacity) return;

    Scheduler* sched = &schedulers[core_id];
    aether_io_poller_remove(&sched->io_poller, fd);

    if (sched->io_map[fd].active) {
        sched->io_map[fd].active = 0;
        sched->io_map[fd].actor = NULL;
        sched->io_registered_count--;
    }
}

// Drain I/O events for a scheduler core, delivering MSG_IO_READY messages.
// Called from the scheduler's main loop. Returns number of events processed.
static int scheduler_io_poll(Scheduler* sched, int timeout_ms) {
    if (sched->io_registered_count == 0) return 0;

    AetherIoEvent events[64];
    int n = aether_io_poller_poll(&sched->io_poller, events, 64, timeout_ms);
    if (n <= 0) return 0;

    for (int i = 0; i < n; i++) {
        int fd = events[i].fd;
        if (fd < 0 || fd >= sched->io_map_capacity) continue;

        AetherIoEntry* entry = &sched->io_map[fd];
        if (!entry->active || !entry->actor) continue;

        ActorBase* actor = (ActorBase*)entry->actor;

        // Build and deliver MSG_IO_READY directly to mailbox
        IoReadyMessage io_msg;
        io_msg.type = MSG_IO_READY;
        io_msg.fd = fd;
        io_msg.events = events[i].events;

        Message msg;
        msg.type = MSG_IO_READY;
        msg.sender_id = 0;
        msg.payload_int = fd;

        // Allocate payload copy for mailbox ownership
        void* payload = malloc(sizeof(IoReadyMessage));
        if (!payload) continue;
        memcpy(payload, &io_msg, sizeof(IoReadyMessage));
        msg.payload_ptr = payload;
        msg.zerocopy.data = NULL;
        msg.zerocopy.size = 0;
        msg.zerocopy.owned = AETHER_MSG_ZC_BORROWED;
        msg._reply_slot = NULL;

        // One-shot: the backend auto-disables the fd after firing.
        // Mark our io_map entry inactive so we don't try to unregister again.
        entry->active = 0;
        entry->actor = NULL;
        sched->io_registered_count--;

        // Route through the scheduler's self-channel (from_queues[core_id])
        // instead of mailbox_send. The mailbox is SPSC and the accept thread
        // is already the producer via direct_send — adding a second producer
        // (this scheduler thread) would corrupt the ring buffer. Into the
        // queues: counted as every such message is (#3090).
        if (!actor->auto_process) inflight_enter(actor, 1);
        requeue_own(sched->core_id, actor, msg);
        atomic_store_explicit(&actor->active, 1, memory_order_relaxed);
    }
    return n;
}

// Thread-local recursion guard for work inlining (prevent stack overflow)
static AETHER_TLS int inline_depth = 0;
#define MAX_INLINE_DEPTH 2
// One actor stepped inline per step (#3967), as Go's scheduler runs one of
// the goroutines a goroutine readies next (runnext) and queues the rest,
// where an idle P takes them. A step's later local sends leave their
// targets on the ready list, where an idle core can take some
// (ready_share); stepped inline one after another, the children a step
// spawned and sent to (a fan-out, a tree) all ran in that step, on its
// core, and no other core ever saw them. A chain of sends (a ring, a
// ping-pong) sends once per step and is stepped inline as before. The
// step is its actor and that actor's mailbox head: each step takes one
// message, which moves the head (the step barrier names the actor). One
// per depth. A send outside any step is stepped inline as before.
static AETHER_TLS void* inline_step_actor[MAX_INLINE_DEPTH];
static AETHER_TLS int inline_step_head[MAX_INLINE_DEPTH];

static void send_local_admitted(ActorBase* actor, Message msg);
static void send_remote_admitted(ActorBase* actor, Message msg, int from_core);

/* A send's way in (#2974): a bounded actor's place is taken first, so every
 * drop on the way, a dead target's included, gives one back. The bound is
 * on the line `dead` is on. */
void scheduler_send_local(ActorBase* actor, Message msg) {
    if (unlikely(actor && atomic_load_explicit(&actor->mailbox_bound, memory_order_relaxed)) &&
        !bound_admits(actor, &msg))
        return;
    send_local_admitted(actor, msg);
}

void scheduler_send_remote(ActorBase* actor, Message msg, int from_core) {
    if (unlikely(actor && atomic_load_explicit(&actor->mailbox_bound, memory_order_relaxed)) &&
        !bound_admits(actor, &msg))
        return;
    send_remote_admitted(actor, msg, from_core);
}

const char* scheduler_try_send(ActorBase* actor, Message msg) {
    if (!actor || atomic_load_explicit(&actor->dead, memory_order_acquire)) {
        aether_message_drop(actor, &msg);
        return "the actor is dead";
    }
    if (!aether_mailbox_admit(actor, msg.type)) {
        aether_message_drop(actor, &msg);
        return "the mailbox is full";
    }
    int me = current_core_id;
    if (me >= 0 && me == atomic_load_explicit(&actor->assigned_core, memory_order_relaxed))
        send_local_admitted(actor, msg);
    else
        send_remote_admitted(actor, msg, me);
    return "";
}

static void send_local_admitted(ActorBase* actor, Message msg) {
    AETHER_TRACE_EVENT(AE_TRACE_SEND_LOCAL, actor ? actor->id : 0,
                       msg.type, msg.sender_id);
    // Drop messages to dead actors: they can't process them and we don't
    // want to grow their mailbox or fire their step(). A released actor's
    // block is kept, so this read is defined after its release (#2517).
    if (unlikely(!actor || atomic_load_explicit(&actor->dead, memory_order_acquire))) {
        send_to_dead_actor(actor, &msg);
        return;
    }

    /* Only the actor's own core thread writes its mailbox: a send from any
     * other thread (a C host's main thread, a core thread sending to an
     * actor of another core) goes the way scheduler_send_remote takes it,
     * through the target core's queues. Written here, as it was from a
     * thread that is no core's, it was a second producer on the mailbox's
     * single producer ring, beside the core thread's own deliveries: a
     * message overwrote another or was taken twice. Acquire: a core that has
     * just been handed the actor (move_actor's release store of its id)
     * writes the mailbox only once it sees what the core that had it wrote
     * there, its tail and the count, last; read relaxed, its write raced
     * the other core's last delivery. */
    if (unlikely(!actor->auto_process &&
                 (current_core_id < 0 ||
                  current_core_id != atomic_load_explicit(&actor->assigned_core,
                                                          memory_order_acquire)))) {
        send_remote_admitted(actor, msg, current_core_id);
        return;
    }

    // NOTE: Inline mode optimization is handled by the existing WORK INLINING
    // code below (lines 590+), which is safe because it checks for scheduler
    // thread context (current_core_id >= 0 && actor->assigned_core == current_core_id).
    //
    // The profile-based inline mode (aether_inline_mode_active) is NOT used here
    // because it would cause races when main thread sends to actors being
    // processed by scheduler threads.

    // Counted sent: a core's thread on its own counter, with no atomic add
    // (#3541), any other thread on the shared one.
    count_sent(1);
    // An actor with its own thread owns its mailbox: the message goes in its
    // inbox (#2598).
    if (unlikely(actor->auto_process)) {
        scheduler_actor_thread_deliver(actor, msg);
    } else {
        AETHER_TRACE_EVENT(AE_TRACE_MAILBOX_SEND, actor->id, msg.type, msg.sender_id);
        // Set active=1 BEFORE the mailbox_send count++ (release).
        // mailbox_send does atomic_fetch_add(&count, release), which publishes
        // both the message data AND this active=1 to any thread that subsequently
        // reads count with acquire (mailbox_receive or the scheduler loop's
        // acquire pre-check).  This is the cross-thread happens-before required
        // for the work-stealing handoff: if the actor is stolen to another core
        // after this send, the new owner will see both active=1 and the message.
        atomic_store_explicit(&actor->active, 1, memory_order_relaxed);
        // Straight into the mailbox only when nothing of the actor's is in
        // the queues (#3093): a message of it waiting in this core's queue,
        // its mailbox full when it was sent, is older, and one put in the
        // mailbox past it was stepped first. Otherwise queued behind it.
        // With nothing queued, behind what its overflow holds (#3241).
        int queued = atomic_load_explicit(&actor->inflight, memory_order_relaxed) != 0;
        if (unlikely(queued || !deliver_owned(actor, msg))) {
            // Mailbox full: re-queue via self-channel or overflow buffer.
            // Without this, the message is lost but messages_sent was already
            // incremented, causing scheduler_wait to hang forever. This is
            // the actor's core thread (above). Into the queues: counted as
            // every such message is (#3090).
            inflight_enter(actor, 1);
            requeue_own(current_core_id, actor, msg);
        }
    }

    // WORK INLINING: If actor is idle and we're not too deep, run it immediately.
    // This eliminates scheduler loop overhead for tight request-response patterns.
    // Re-check assigned_core with relaxed: if work-stealing fired between the
    // mailbox write and here, assigned_core will have changed and we skip inline.
    //
    // When overflow sends are pending, still allow inlining (to make progress)
    // but flush overflow between inline calls to prevent unbounded growth.
    //
    // Never an actor with its own thread: that thread steps it, without the
    // step_lock, and its mailbox is the thread's alone. Its count can read 1
    // here when the thread has just moved a message in and is about to step,
    // and stepping it here as well ran its handler on two threads at once
    // (#2598).
    ActorBase* stepping = (ActorBase*)g_current_step_actor;
    if (likely(current_core_id >= 0) &&
        !actor->auto_process &&
        inline_depth < MAX_INLINE_DEPTH &&
        atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == current_core_id &&
        atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) == 1 &&
        (!stepping || inline_step_actor[inline_depth] != stepping ||
         inline_step_head[inline_depth] != stepping->mailbox.head) &&
        !atomic_flag_test_and_set_explicit(&actor->step_lock, memory_order_acquire)) {
        if (stepping) {
            inline_step_actor[inline_depth] = stepping;
            inline_step_head[inline_depth] = stepping->mailbox.head;
        }
        inline_depth++;
        count_processed((uint64_t)aether_step_safe(actor));
        int left = atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) > 0;
        if (!left) {
            atomic_store_explicit(&actor->active, 0, memory_order_relaxed);
        }
        // Flush overflow accumulated during step() before next inline.
        // This prevents unbounded overflow growth from recursive inlining.
        if (tls_overflow_any) {
            overflow_flush(current_core_id);
        }
        inline_depth--;
        atomic_flag_clear_explicit(&actor->step_lock, memory_order_release);
        // Stepped and still holding one: its core's ready list (#3540).
        if (left) ready_push(actor);
    } else if (!actor->auto_process &&
               atomic_load_explicit(&actor->mailbox.count, memory_order_relaxed) > 0) {
        // Not stepped here (it is stepping, the inline depth is spent, a
        // message of it was already waiting): its core's ready list brings
        // the loop to it (#3540). This is its core's thread, so a push
        // already made costs one load.
        ready_push(actor);
    }
}

static void send_through_core(ActorBase* actor, Message msg, int from_core);

static void send_remote_admitted(ActorBase* actor, Message msg, int from_core) {
    AETHER_TRACE_EVENT(AE_TRACE_SEND_REMOTE, actor ? actor->id : 0,
                       msg.type, msg.sender_id);
    // Drop messages to dead actors (see scheduler_send_local).
    if (unlikely(!actor || atomic_load_explicit(&actor->dead, memory_order_acquire))) {
        send_to_dead_actor(actor, &msg);
        return;
    }
    // An actor with its own thread takes the message in its inbox, from any
    // thread (#2598): not through a core, which would only pass it on, and
    // never stepped inline here, which would run it on a second thread.
    if (unlikely(actor->auto_process)) {
        count_sent(1);
        scheduler_actor_thread_deliver(actor, msg);
        return;
    }
    if (current_core_id >= 0) {
        send_through_core(actor, msg, from_core);
        return;
    }
    batch_flush_pending();
    if (!foreign_send_enter()) {
        send_while_stopped(actor, &msg);
        return;
    }
    send_through_core(actor, msg, from_core);
    foreign_send_leave();
}

static void send_through_core(ActorBase* actor, Message msg, int from_core) {
    // Counted sent: a core's thread on its own counter, with no atomic add
    // (#3541), any other thread on the shared one.
    count_sent(1);
    // Acquire, as in send_local_admitted (#3683): the direct delivery below
    // writes the mailbox when this core has the actor, after the core that
    // had it before moved it here with a release store of the id.
    int target_core = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);

    // Guard against uninitialized or invalid assigned_core
    if (unlikely(target_core < 0 || target_core >= num_cores)) {
        target_core = actor->id % num_cores;
    }


    // Already same-core AND caller is actually running on that core's
    // scheduler thread — deliver directly to mailbox (no queue overhead).
    // The current_core_id check prevents non-scheduler threads (e.g. main)
    // from racing with the scheduler thread on mailbox access. Not counted:
    // only this core moves the actor, and not while it is sending.
    if (from_core >= 0 && from_core == target_core &&
        from_core == current_core_id) {
        // Behind anything of the actor's already in the queues, as in
        // scheduler_send_local (#3093), or in its overflow (#3241).
        if (unlikely(atomic_load_explicit(&actor->inflight, memory_order_relaxed) != 0 ||
                     !deliver_owned(actor, msg))) {
            // Mailbox full: re-queue via self-channel or overflow, counted
            // as every message in the queues is.
            inflight_enter(actor, 1);
            requeue_own(from_core, actor, msg);
        } else {
            ready_push(actor);   // nothing steps it here (#3540)
        }
        atomic_store_explicit(&actor->active, 1, memory_order_relaxed);
        AETHER_STAT_INC(direct_sends);
        return;
    }

    // Through a core's queues (#3090, #3093): counted before the actor's core
    // is read again, so the actor cannot move from the core this message is
    // routed to before the message reaches its mailbox there.
    if (!actor->auto_process) {
        inflight_enter(actor, 1);
        /* Its target's death is read again now that it is counted (#2974):
         * a send takes effect at this read. One counted before a death is
         * dropped where it arrives, and an actor with a message counted is
         * not reborn (scheduler restart), so none reaches a later
         * incarnation; one counted after it drops itself here. */
        if (unlikely(atomic_load_explicit(&actor->dead, memory_order_acquire) != 0)) {
            send_to_dead_actor(actor, &msg);
            inflight_leave(actor, 1);   // after the drop, which reads it
            count_processed(1);
            return;
        }
        target_core = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
        if (unlikely(target_core < 0 || target_core >= num_cores)) {
            target_core = actor->id % num_cores;
        }
    }

    // A sender on another core asks for the actor (message-driven
    // migration): its core moves it here before it runs this message, when
    // no other message of it is in flight (scheduler_thread, move_actor), so
    // communicating actors gather on one core and their sends turn local. A
    // ring gathers in its first lap. Asked for only once it had run, as it
    // used to be, an actor in a chain was never asked: the next one is idle
    // when the message reaches it (#3090). Not for an ask (#3196): the
    // asking core runs nothing until the reply comes, so its target moved
    // there could not run to give it.
    if (from_core >= 0 && from_core == current_core_id && !actor->auto_process &&
        from_core != target_core && !msg._reply_slot) {
        atomic_store_explicit(&actor->migrate_to, from_core, memory_order_relaxed);
    }

    // Enqueue to target core's per-sender SPSC channel (SPSC: only current_core_id writes here).
    int from_idx = (current_core_id >= 0 && current_core_id < MAX_CORES) ? current_core_id : MAX_CORES;

    // Not a scheduler thread: the main thread, or a foreign C thread (a
    // std.http pool worker, a std.worker thread, a library callback). They
    // all share the [MAX_CORES] channel, whose SPSC producer side tolerates
    // exactly one writer, so they take the channel's lock and enqueue under
    // it (#2083: two such threads writing the slot at once lost messages
    // with no diagnostic). Spinning here is safe — none of these threads
    // drains from_queues, so it cannot be part of a circular wait — and a
    // foreign thread has no TLS overflow buffer anyone would ever flush.
    if (from_idx == MAX_CORES) {
        pthread_mutex_lock(&schedulers[target_core].foreign_lock);
        int retries = 0;
        while (!queue_enqueue(&schedulers[target_core].from_queues[MAX_CORES], actor, msg)) {
            if (++retries % AETHER_FULL_YIELD_LOOKS == 0) aether_sched_yield();
            AETHER_PAUSE();
        }
        pthread_mutex_unlock(&schedulers[target_core].foreign_lock);
        sched_wake(&schedulers[target_core]);
        AETHER_STAT_INC(queue_sends);
        return;
    }

    out_mark_sender();   // into a queue or the overflow, from a core (#3967)
    // Ordering invariant: if any messages are already pending for this target core,
    // we must defer this one too — otherwise it would arrive before the pending ones.
    if (from_core >= 0 && unlikely(tls_overflow[target_core].count > 0)) {
        overflow_append(target_core, actor, msg);
        AETHER_STAT_INC(queue_sends);
        return;
    }

    // Bounded retry: a short spin is fine; an indefinite spin inside the scheduler
    // loop causes back-pressure deadlock (all threads block, nobody drains queues).
    for (int r = 0; r < 8; r++) {
        if (queue_enqueue(&schedulers[target_core].from_queues[from_idx], actor, msg)) {
            sched_wake(&schedulers[target_core]);
            AETHER_STAT_INC(queue_sends);
            return;
        }
        AETHER_PAUSE();
    }

    // Queue still full after bounded retry. This is a scheduler thread (the
    // non-scheduler producers returned above): defer to overflow and return —
    // never block the loop.
    overflow_append(target_core, actor, msg);
    AETHER_STAT_INC(queue_sends);
}

/* Messages to an actor of another core, enqueued in one batch. */
#define SEND_MANY_CHUNK 256

void scheduler_send_many(ActorBase* actor, const Message* msgs, int n) {
    const int me = current_core_id;
    // Not a core's thread, an actor with a thread of its own, or no actor:
    // each message by the path an unbuffered send of it takes (the shared
    // channel under its lock, refused while the scheduler is stopped, the
    // inbox, the drop). So with a mailbox bound (#2974): each message takes
    // its own place, or is refused, as it goes.
    if (!actor || me < 0 || me >= num_cores || actor->auto_process ||
        atomic_load_explicit(&actor->mailbox_bound, memory_order_relaxed)) {
        for (int i = 0; i < n; i++) scheduler_send_remote(actor, msgs[i], me);
        return;
    }
    int i = 0;
    while (i < n) {
        // Dead, or this core's own: one message as aether_send_message
        // sends it (a local send goes behind what is queued for the actor
        // and its overflow, #3093, #3241, and may step it inline).
        if (atomic_load_explicit(&actor->dead, memory_order_acquire) ||
            atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == me) {
            if (atomic_load_explicit(&actor->assigned_core, memory_order_relaxed) == me)
                scheduler_send_local(actor, msgs[i]);
            else
                scheduler_send_remote(actor, msgs[i], me);
            i++;
            continue;
        }
        // Another core's: counted in flight before its core is read again
        // (#3090), as send_through_core does, then one batch through this
        // core's channel to it. Behind this thread's deferred sends to that
        // core, or the batch would pass them (#3093): with any, one message
        // goes the way send_through_core takes it.
        int k = n - i < SEND_MANY_CHUNK ? n - i : SEND_MANY_CHUNK;
        inflight_enter(actor, k);
        int tc = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
        if (tc == me || tc < 0 || tc >= num_cores || tls_overflow[tc].count > 0 ||
            atomic_load_explicit(&actor->dead, memory_order_acquire) != 0) {
            inflight_leave(actor, k);
            scheduler_send_remote(actor, msgs[i], me);
            i++;
            continue;
        }
        out_mark_sender();   // into a queue or the overflow (#3967)
        void* actors[SEND_MANY_CHUNK];
        for (int j = 0; j < k; j++) actors[j] = actor;
        // Counted before the receiver can take them, as a single send counts
        // (count_pending_messages relies on it).
        count_sent((uint64_t)k);
        int enq = queue_enqueue_batch(&schedulers[tc].from_queues[me], actors,
                                      (Message*)(msgs + i), k);
        // What the queue had no room for waits in this thread's deferred
        // sends, in order and still counted, as a single send's would.
        for (int j = enq; j < k; j++) overflow_append(tc, actor, msgs[i + j]);
        if (enq > 0) {
            sched_wake(&schedulers[tc]);
        }
        // The gather a single send asks for (#3090). An ask is never batched
        // (#3196: its target is not gathered).
        atomic_store_explicit(&actor->migrate_to, me, memory_order_relaxed);
        i += k;
    }
}

// ==============================================================================
// BATCH SEND OPTIMIZATION (for main thread fan-out patterns)
// ==============================================================================
// Reduces atomic operations from N to num_cores by grouping messages by target
// core and using queue_enqueue_batch for bulk insertion.
//
// Performance: For fork-join with 8 workers and 1M messages:
//   - Without batching: ~1M atomic ops (one per message)
//   - With batching: ~4K atomic ops (256 messages per batch, 8 cores)

#define BATCH_SEND_SIZE 256

typedef struct {
    ActorBase* actors[BATCH_SEND_SIZE];
    Message messages[BATCH_SEND_SIZE];
    int count;
    int by_core[MAX_CORES];  // Count per target core for efficient sorting
    /* The batches open on this thread, by the `try` depth each was opened at
     * (#3826): a batch opened inside an open one shares the buffer with it.
     * While open_at[d] is not 0, &open_at[d] is the journal's entry for the
     * batches of depth d (scheduler_send_batch_start). */
    int open_at[AETHER_PANIC_MAX_DEPTH + 1];
} BatchSendBuffer;

static AETHER_TLS BatchSendBuffer* g_batch_buffer = NULL;

/* #3117: a send from this thread that does not join its pending batch, or a
 * wait for quiescence, sends the batch first: the batch's messages are older,
 * and messages nobody has sent are not pending to the wait. */
static inline void batch_flush_pending(void) {
    if (unlikely(g_batch_buffer && g_batch_buffer->count > 0)) batch_send_out();
}

/* A panic out of a batched loop (#3826): the drain of the panic's frame
 * sends what the loop sent before it, in order, as the loop's end would
 * have, and the drain takes the entry out of the journal. The batches opened
 * in that frame are closed; one opened in a frame below keeps its own entry
 * and goes on. */
static void batch_unwind_send(const void* open) {
    g_batch_buffer->open_at[(const int*)open - g_batch_buffer->open_at] = 0;
    batch_send_out();
}

/* The thread's buffer, made on first use. NULL when there is no memory for
 * it: batching stays off, and callers send unbatched. */
static BatchSendBuffer* batch_buffer(void) {
    if (!g_batch_buffer) g_batch_buffer = calloc(1, sizeof(BatchSendBuffer));
    return g_batch_buffer;
}

/* Opening a batch never drops what one holds (#3117): only a flush empties
 * the buffer. An inner loop's start emptied it and lost the outer loop's
 * messages.
 *
 * The open batch is in the unwind journal (#3826): the loop's end
 * (scheduler_send_batch_flush) sends it and closes it, and a panic that
 * leaves the loop for a `try` sends it from the drain. The loop jumped past
 * its end, and its messages stayed in the buffer until this thread's next
 * send or wait: never, on a thread with nothing more to send (a worker's).
 *
 * A batch opened inside an open one (a nested start) shares the buffer, and
 * the journal keeps one entry per pointer: the inner batch once re-tracked
 * the outer one's entry and its end forgot it, so the outer batch's later
 * sends were journaled by nothing, and an inner batch in a `try` of its own
 * moved the entry to that frame, whose drain took it. So the entry is per
 * `try` depth: the first batch opened at a depth journals &open_at[depth],
 * at that depth, and the last one closed there forgets it. The outer batch
 * keeps its entry until its own end, and a panic that leaves a deeper `try`
 * closes that frame's batches alone. Outside every frame nothing is
 * journaled (the panic ends the program), and a scheduler thread batches
 * nothing. */
void scheduler_send_batch_start(void) {
    BatchSendBuffer* b = batch_buffer();
    if (!b || current_core_id >= 0) return;
    int depth = aether_try_depth();
    if (b->open_at[depth]++ == 0 && depth > 0)
        (void)aether_unwind_track(&b->open_at[depth], batch_unwind_send);
}

/* The loop's end: its batch sent and closed, in the frame it was opened in
 * (a loop's end is in its loop's frame). */
void scheduler_send_batch_flush(void) {
    batch_send_out();
    BatchSendBuffer* b = g_batch_buffer;
    if (!b || current_core_id >= 0) return;
    int* open = &b->open_at[aether_try_depth()];
    if (*open > 0 && --*open == 0) aether_unwind_forget(open);
}

void scheduler_send_batch_add(ActorBase* actor, Message msg) {
    // A bounded actor's message takes its place as it joins the batch, or
    // is refused (#2974); every way on from here routes it as admitted.
    if (unlikely(actor && atomic_load_explicit(&actor->mailbox_bound, memory_order_relaxed)) &&
        !bound_admits(actor, &msg))
        return;
    // Drop messages to dead actors (see scheduler_send_local).
    if (unlikely(!actor || atomic_load_explicit(&actor->dead, memory_order_acquire))) {
        send_to_dead_actor(actor, &msg);
        return;
    }
    // An actor with its own thread: straight to its inbox, as from
    // scheduler_send_remote, never stepped inline (#2598). And nothing is
    // batched on a scheduler thread (#3117): its sends keep its own core's
    // channel and overflow order.
    if (unlikely(actor->auto_process) || current_core_id >= 0) {
        send_remote_admitted(actor, msg, current_core_id);
        return;
    }
    // BATCH PATH: Multi-actor fan-out optimization. The buffer is made here
    // when no start made it, and no batch is opened: none would close it.
    if (!batch_buffer()) {
        // No buffer: the send goes out on its own, as an unbatched one.
        send_remote_admitted(actor, msg, current_core_id);
        return;
    }

    // If buffer is full, flush first
    if (g_batch_buffer->count >= BATCH_SEND_SIZE) {
        batch_send_out();
    }

    int idx = g_batch_buffer->count++;
    g_batch_buffer->actors[idx] = actor;
    g_batch_buffer->messages[idx] = msg;

    // Track per-core counts for O(1) sorting later
    int target_core = atomic_load_explicit(&actor->assigned_core, memory_order_relaxed);
    if (target_core >= 0 && target_core < num_cores) {
        g_batch_buffer->by_core[target_core]++;
    }
}

/* `cnt` messages, counted and routed to core `c` already, into its foreign
 * channel, all of them (#3860). A channel with room for part of them takes
 * that part, and the rest waits for the core to drain it, under the channel's
 * lock, spinning and yielding as send_through_core's foreign path does for
 * one message: the core is told first, so it is not asleep on a full
 * channel. They were sent one at a time after a partial batch, each given
 * back its counts, counted again and routed again, the channel's lock taken
 * and the core told for each, with a yield every 1000 spins: a sender that
 * outruns one consumer lived in that path. The counts the batch made hold
 * each actor where it was routed (move_begin waits for them), so the core
 * read once is still its core. */
static void enqueue_foreign_batch(int c, void** actors, Message* msgs, int cnt) {
    pthread_mutex_lock(&schedulers[c].foreign_lock);
    int done = queue_enqueue_batch(&schedulers[c].from_queues[MAX_CORES], actors, msgs, cnt);
    if (unlikely(done < cnt)) {
        sched_wake(&schedulers[c]);
        int retries = 0;
        while (done < cnt) {
            int got = queue_enqueue_batch(&schedulers[c].from_queues[MAX_CORES],
                                          actors + done, msgs + done, cnt - done);
            done += got;
            if (got > 0) continue;
            if (++retries % AETHER_FULL_YIELD_LOOKS == 0) aether_sched_yield();
            AETHER_PAUSE();
        }
    }
    pthread_mutex_unlock(&schedulers[c].foreign_lock);
    // A core that went idle and parked between two batches is told, as
    // every other enqueue tells it (#3087). It was not: it slept on the
    // batch until its timed wait ran out, so a fan-out from main (a
    // fork-join's workers) stalled for a park timeout at every gap longer
    // than the idle spin, and on Windows for at least a 15.6 ms tick.
    sched_wake(&schedulers[c]);
}

static void batch_send_out(void) {
    if (!g_batch_buffer || g_batch_buffer->count == 0) return;

    int count = g_batch_buffer->count;
    if (!foreign_send_enter()) {
        for (int i = 0; i < count; i++)
            send_while_stopped(g_batch_buffer->actors[i], &g_batch_buffer->messages[i]);
        g_batch_buffer->count = 0;
        memset(g_batch_buffer->by_core, 0, sizeof(g_batch_buffer->by_core));
        return;
    }

    // === PHASE 1: Snapshot target cores and compute per-core counts ===
    // Read assigned_core ONCE per message and store it.  The by_core[] counts
    // recorded in batch_add can be stale if an actor migrated between add and
    // flush — recomputing from a single consistent snapshot prevents the
    // sorted_actors[] overflow that would result from a count/core mismatch.
    int targets[BATCH_SEND_SIZE];
    int by_core[MAX_CORES];
    memset(by_core, 0, sizeof(by_core));

    // Every message is counted in flight before its actor's core is read
    // (#3090, #3093), as in send_through_core. batch_add sent an actor with
    // its own thread elsewhere, so each one here goes through a queue. One
    // count per actor in the batch, not per message: a fan-out's batch holds
    // a few actors many times each, and each count is a write to a line its
    // actor's core is using.
    {
        ActorBase* seen[32];
        int seen_n[32];
        int nseen = 0;
        for (int i = 0; i < count; i++) {
            ActorBase* a = g_batch_buffer->actors[i];
            int k = 0;
            while (k < nseen && seen[k] != a) k++;
            if (k < nseen) {
                seen_n[k]++;
            } else if (nseen < 32) {
                seen[nseen] = a;
                seen_n[nseen++] = 1;
            } else {
                inflight_enter(a, 1);
            }
        }
        for (int k = 0; k < nseen; k++) inflight_enter(seen[k], seen_n[k]);
    }

    for (int i = 0; i < count; i++) {
        // Its target's death read again now that it is counted (#2974), as
        // in send_through_core, when a restart claim is live: with none, a
        // later claim sees this message in flight and waits for it, and a
        // dead target drops it where it arrives. The death is on a line its
        // core writes at every step, read here a whole batch after the add
        // read it, so reading it for every message cost fork_join 2%. Not
        // counted as sent yet, so no credit.
        if (unlikely((atomic_load_explicit(&aether_caps_slow, memory_order_seq_cst) &
                      AETHER_CAPS_SPAWN_MASK) != 0) &&
            atomic_load_explicit(&g_batch_buffer->actors[i]->dead, memory_order_acquire) != 0) {
            send_to_dead_actor(g_batch_buffer->actors[i], &g_batch_buffer->messages[i]);
            inflight_leave(g_batch_buffer->actors[i], 1);   // after the drop, which reads it
            targets[i] = -1;
            continue;
        }
        int tc = atomic_load_explicit(&g_batch_buffer->actors[i]->assigned_core, memory_order_acquire);
        if (tc < 0 || tc >= num_cores) tc = g_batch_buffer->actors[i]->id % num_cores;
        targets[i] = tc;
        by_core[tc]++;
    }

    // Batch send is always called from main thread (current_core_id = -1),
    // so it uses the non-scheduler channel (from_queues[MAX_CORES]), under
    // its lock, since a foreign thread may be writing it too (#2083). Each
    // core's messages are counted sent before the core can take them, as
    // every send is (count_pending_messages relies on it, #3464): counted
    // after, a core that handled the batch while this thread waited on
    // another core's lock made the handled count pass the sent count.

    // One core takes the whole batch (a burst to one actor, the actors of
    // one core): its messages go in from the buffer as they stand, in their
    // order, with no sorted copy of them (#3860). The actors are copied as
    // the channel's void* entries; the messages are the buffer's own.
    int only = -1;
    for (int c = 0; c < num_cores; c++) {
        if (by_core[c] == 0) continue;
        if (by_core[c] == count) only = c;
        break;
    }
    if (only >= 0) {
        void* actors[BATCH_SEND_SIZE];
        for (int i = 0; i < count; i++) actors[i] = g_batch_buffer->actors[i];
        atomic_fetch_add_explicit(&main_thread_sent, (uint64_t)count, memory_order_relaxed);
        enqueue_foreign_batch(only, actors, g_batch_buffer->messages, count);
        foreign_send_leave();
        g_batch_buffer->count = 0;
        memset(g_batch_buffer->by_core, 0, sizeof(g_batch_buffer->by_core));
        return;
    }

    // === PHASE 2: Compute offsets for radix sort by core ===
    int offsets[MAX_CORES] = {0};
    int offset = 0;
    for (int c = 0; c < num_cores; c++) {
        offsets[c] = offset;
        offset += by_core[c];
    }

    // === PHASE 3: Sort messages into per-core buckets ===
    void* sorted_actors[BATCH_SEND_SIZE];
    Message sorted_msgs[BATCH_SEND_SIZE];
    int positions[MAX_CORES];
    memcpy(positions, offsets, num_cores * sizeof(int));

    for (int i = 0; i < count; i++) {
        if (targets[i] < 0) continue;   // dropped above
        int pos = positions[targets[i]]++;
        sorted_actors[pos] = g_batch_buffer->actors[i];
        sorted_msgs[pos] = g_batch_buffer->messages[i];
    }
    g_batch_buffer->count = 0;
    memset(g_batch_buffer->by_core, 0, sizeof(g_batch_buffer->by_core));

    // === PHASE 4: Batch enqueue to each core (ONE atomic per core!) ===
    for (int c = 0; c < num_cores; c++) {
        int start = offsets[c];
        int cnt = by_core[c];
        if (cnt == 0) continue;
        atomic_fetch_add_explicit(&main_thread_sent, (uint64_t)cnt, memory_order_relaxed);
        enqueue_foreign_batch(c, &sorted_actors[start], &sorted_msgs[start], cnt);
    }

    foreign_send_leave();

    // Reset buffer
    g_batch_buffer->count = 0;
    memset(g_batch_buffer->by_core, 0, sizeof(g_batch_buffer->by_core));
}

// Spawn actor with NUMA-aware allocation.  actor_size must be >= sizeof(ActorBase)
// and cover the full derived-actor struct (e.g. sizeof(PingActor)).
ActorBase* scheduler_spawn_actor(int preferred_core, void (*step)(void*), size_t actor_size) {
    scheduler_init_on_demand();
    if (preferred_core < 0 || preferred_core >= num_cores) {
        // Spawn on caller's core so parent→child messaging stays local.
        // Main-thread spawns have no parent core: keep -1 so registration
        // balances the pool instead of pinning every worker to core 0.
        preferred_core = current_core_id;
    }
    if (actor_size < sizeof(ActorBase)) actor_size = sizeof(ActorBase);

    // A restart in place (#2974): the factory's spawn of the child's type
    // takes the child's own block, already registered on its core.
    ActorBase* reborn = aether_rebirth_take(step, actor_size);
    if (reborn) return reborn;

    // A released actor's block of this size first (#2517), then the allocator.
    ActorBase* actor = tombstone_take(actor_size);
    if (!actor) {
        int numa_node = aether_numa_node_of_cpu(preferred_core >= 0 ? preferred_core : 0);
        // Generated actor structs are aligned(64), which plain malloc does not
        // honour (#2485). From this thread's chunk when the actor is for
        // this thread's core (or a main-thread spawn), which goes with the
        // tables; else a block of its own, which goes back through the
        // matching aether_numa_free_aligned then (#3967).
        size_t block = (actor_size + AETHER_ACTOR_ALIGN - 1) & ~(size_t)(AETHER_ACTOR_ALIGN - 1);
        if (preferred_core == current_core_id) actor = actor_block_from_chunk(block, numa_node);
        if (!actor) actor = aether_numa_alloc_aligned(actor_size, AETHER_ACTOR_ALIGN, numa_node);
        if (!actor) return NULL;
        AETHER_STAT_INC(actors_malloced);
    }
    mailbox_init(&actor->mailbox);

    actor->alloc_size = actor_size;
    actor->destroy_state = NULL;   // the generated spawn sets it (#2528)
    actor->release_message = NULL; // and this (#3142)
    actor->step_payload = NULL;
    /* Published for scheduler_send_ref, which may read a reused block's id
     * from another thread (#2527). */
    __atomic_store_n(&actor->id, atomic_fetch_add(&next_actor_id, 1), __ATOMIC_RELEASE);
    actor->step = step;
    atomic_init(&actor->active, 0);  // inactive until first message send
    actor->thread = 0;
    actor->auto_process = 0;
    actor->spsc_queue = NULL;  // filled by nothing since #3292
    atomic_init(&actor->inbox, NULL);
    atomic_init(&actor->thread_parked, 0);
    atomic_init(&actor->inflight, 0);
    atomic_init(&actor->death_watch, NULL);         // #2974
    atomic_init(&actor->exit_flags, 0);
    atomic_init(&actor->incarnation, 0);
    atomic_init(&actor->mailbox_bound, 0);      // the generated spawn sets a bound (#2974)
    atomic_init(&actor->mailbox_pending, 0);
    atomic_init(&actor->full_drops, 0);
    atomic_init(&actor->assigned_core, preferred_core);
    atomic_init(&actor->migrate_to, -1);
    atomic_init(&actor->reply_slot, NULL);
    // #3540: entries a reused block's last actor left name a slot it is
    // not at, or are a look at this actor, if it lands at the same one.
    atomic_init(&actor->ready_queued, 0);
    atomic_init(&actor->timer_slot, 0);
    atomic_flag_clear_explicit(&actor->step_lock, memory_order_relaxed);
    actor->timeout_ns = 0;
    actor->last_activity_ns = 0;
    actor->out_gen = 0;   // nothing sent yet (#3967)
    atomic_init(&actor->dead, 0);

    aether_on_actor_spawn();

    actor->scheduler_owned = 1;
    register_actor(actor, preferred_core);

    return actor;
}

// The rest of a release, once the actor is marked and nothing of its own
// runs it any more: out of its table, off the count, retired.
static void actor_end(ActorBase* actor) {
    // Out of its table: its entries in the ready lists and the heap are
    // dropped unread from then on (#3540).
    (void)actor_table_leave(actor);

    // Track actor count for inline mode auto-detection
    aether_on_actor_terminate();

    // Freed once no reader can hold it (see the reclamation notes), which is
    // never before this call returns: a step can release its own actor.
    actor_retire(actor);
}

void scheduler_release_actor(ActorBase* actor) {
    if (!actor) return;

    // Read before the mark: once it is set, the actor's own thread may end
    // the actor at any moment, and nothing below touches it after that.
    int own_thread = actor->auto_process;
    int park_core = own_thread ? actor_park_core(actor) : -1;

    // Its watchers are told now (#2974), before the mark: once it is set the
    // actor may be ended at any moment, its watch list with it. A release is
    // a normal end unless something ended the actor first; one told already
    // (a death finalized) is told nothing more.
    if (!(atomic_load_explicit(&actor->dead, memory_order_acquire) & AETHER_ACTOR_RELEASED)) {
        aether_actor_claim_reason(actor, "normal");
        aether_watch_notify(actor, aether_actor_death_reason(actor));
    }

    // A message that still reaches the actor is dropped, not delivered.
    int was = atomic_fetch_or_explicit(&actor->dead, AETHER_ACTOR_RELEASED, memory_order_acq_rel);
    if (was & AETHER_ACTOR_RELEASED) return;   // released twice: ended once

    // An actor with its own thread (#2517): that thread holds the actor for
    // as long as it runs, outside the epochs, which only cover pointers found
    // through a table, and this never waits for it (its step may be waiting
    // on the releasing core). The thread leaves its loop at the mark just
    // set and ends the actor itself (scheduler_actor_thread_exit), unless it
    // has left already, in which case that is done here. The two bits make
    // the second of the two the one that ends it.
    // If the thread is asleep in its idle park (#2592), it is woken to see
    // the mark now rather than at the end of its timed wait.
    if (own_thread && !(was & AETHER_ACTOR_THREAD_GONE)) {
        actor_park_broadcast(park_core);
        return;
    }
    actor_end(actor);
}

void scheduler_actor_thread_exit(ActorBase* actor) {
    // Whether the death is final already (scheduler_actor_thread_finalize
    // ran it), read while this thread still holds the actor. Past the mark
    // below another thread may see the thread gone and free the actor, so
    // nothing here touches it then unless the mark makes this thread the
    // one to finalize. actor_finalize's own once-only test is a write, and
    // made a second time on a death already final it raced that free
    // (#3789, TSan in test_actor_thread_panic_drains_inbox).
    int final = atomic_load_explicit(&actor->exit_flags, memory_order_acquire) & AETHER_EXIT_FINALIZED;
    int was = atomic_fetch_or_explicit(&actor->dead, AETHER_ACTOR_THREAD_GONE, memory_order_acq_rel);
    // Ended after the thread's last look at its bits (#2974): a kill that
    // came then finds the thread gone, or this finds the kill; whichever
    // is second finalizes, once.
    if ((was & AETHER_ACTOR_ENDED) && !(was & AETHER_ACTOR_RELEASED) && !final) actor_finalize(actor);
    if (was & AETHER_ACTOR_RELEASED) actor_end(actor);
}


// ============================================================================
// Ask/Reply support
// ============================================================================

// The ask's reply slot rides in its Message._reply_slot (aether_ask_message).
// The receiver's step function copies Message._reply_slot into
// g_current_reply_slot after mailbox_receive, so scheduler_reply can find it.
AETHER_TLS void* g_current_reply_slot = NULL;

/* The reply slots (#3533). Every ask used to calloc one, build its mutex and
 * condition variable, and destroy and free all of it on the way out. They
 * are made once now and lent: an ask takes one whose count is 0 (nobody
 * holds it) by setting the count to 2, the asker and the actor side, and
 * the last of the two to let go puts it back to 0. The asking thread's last
 * slot is tried first, so a thread that asks again and again uses one slot
 * and touches no shared word; a slot a timed out ask left with the actor is
 * still held, and the next ask takes another until the reply comes and lets
 * it go. They live for the process, on g_reply_slots, as the reclaim
 * readers do: a thread can end without anything telling the runtime, and a
 * slot on the list is still reachable for whoever asks next. */
static _Atomic(ActorReplySlot*) g_reply_slots = NULL;
static AETHER_TLS ActorReplySlot* t_reply_slot = NULL;

static int reply_slot_take(ActorReplySlot* slot) {
    int none = 0;
    if (!atomic_compare_exchange_strong_explicit(&slot->refcount, &none, 2,
                                                 memory_order_acquire, memory_order_relaxed))
        return 0;
    /* Free means both sides are done with the last ask's fields. */
    slot->reply_data = NULL;
    slot->reply_size = 0;
    slot->reply_ready = 0;
    slot->timed_out = 0;
    slot->failed = 0;
    slot->deadline_ns = 0;
    t_reply_slot = slot;
    return 1;
}

/* A slot for an ask, its count 2; NULL when none is free and no memory is
 * left for another. */
static ActorReplySlot* reply_slot_lend(void) {
    ActorReplySlot* mine = t_reply_slot;
    if (mine && reply_slot_take(mine)) return mine;
    for (ActorReplySlot* s = atomic_load_explicit(&g_reply_slots, memory_order_acquire); s; s = s->all_next)
        if (s != mine && reply_slot_take(s)) return s;
    ActorReplySlot* slot = (ActorReplySlot*)calloc(1, sizeof(ActorReplySlot));
    if (!slot) return NULL;
    pthread_mutex_init(&slot->mutex, NULL);
    pthread_cond_init(&slot->cond, NULL);
    atomic_init(&slot->refcount, 2);  // asker + actor handler
    ActorReplySlot* head = atomic_load_explicit(&g_reply_slots, memory_order_relaxed);
    do {
        slot->all_next = head;
    } while (!atomic_compare_exchange_weak_explicit(&g_reply_slots, &head, slot,
                                                    memory_order_release, memory_order_relaxed));
    t_reply_slot = slot;
    return slot;
}

/* One side lets go. At zero the slot is free for the next ask: nothing of
 * it may be touched after this by the side that let go. */
static void reply_slot_decref(ActorReplySlot* slot) {
    atomic_fetch_sub_explicit(&slot->refcount, 1, memory_order_acq_rel);
}

/* An ask that can get no reply (#3151): its message was dropped (a dead or
 * released target, a mailbox drained at death) or the actor died handling
 * it. The asker is woken with the reason instead of waiting out its timeout,
 * and the reference held for the reply goes. */
static void reply_slot_fail(ActorReplySlot* slot, int why) {
    pthread_mutex_lock(&slot->mutex);
    if (!slot->reply_ready && !slot->failed) {
        slot->failed = why;
        pthread_cond_signal(&slot->cond);
    }
    pthread_mutex_unlock(&slot->mutex);
    reply_slot_decref(slot);
}

/* ---------------------------------------------------------------------------
 * Relief of a core whose thread waits in an ask (#3197)
 *
 * An ask made in a handler blocks its core's scheduler thread until the
 * reply, and nothing else runs the core meanwhile: its queued messages are
 * not delivered, and its other actors are not stepped. An actor elsewhere
 * that, while answering, asks one of them waited for the reply too, to the
 * timeout, and every other actor of the core waited with the asker.
 *
 * So the waiting thread, once its wait has lasted ASK_RELIEF_NS and then
 * every ASK_RELIEF_NS (ASK_RELIEF_BUSY_NS after a relief that did
 * something), does the part of its loop that steps nothing:
 *
 * - its deferred sends go out, its own core's through its own queue;
 * - its queued messages go where the loop would put them, in order: into
 *   its actors' mailboxes, to an actor's own thread, or on to the core an
 *   actor moved to. A sender's queue is taken up to the first message that
 *   cannot go now (its actor's mailbox is full, or the batch the loop was
 *   delivering when the wait began still holds a message for it), which
 *   the loop delivers once it runs again;
 * - its actors with work (a message, a receive timeout due) and nothing in
 *   flight are moved by move_actor, as every move between cores is, to a
 *   core that will run them: the core waiting on that very actor, whose
 *   thread steps it, else a parked core, else the least loaded core that
 *   is not waiting in an ask. move_actor moves nothing while a message sent
 *   from this core is still on its way (#3240). An actor stepping on this
 *   thread (the asker, and any below it) holds its step lock and stays.
 *
 * A message for an actor whose mailbox is full goes into the actor's
 * overflow, which starts there (#3241, see the overflow notes at the top):
 * the actor's from then on, it no longer holds the actor on this core, and
 * an actor with more messages queued than its mailbox holds moves with all
 * of them, in order. Left in the queue, as it was, it kept the actor here
 * until the ask ended, since moved, its senders' next messages would leave
 * through other queues and could overtake it.
 *
 * Nothing is stepped here. An actor stepped on this thread would run inside
 * the asker's handler, and one that asked the asker in turn could never be
 * answered; moved to another core it runs on that core's thread, and an ask
 * of the asker waits there until the asker's handler is done, as it would
 * have.
 * ------------------------------------------------------------------------- */
#define ASK_RELIEF_NS 1000000ULL          /* 1 ms */
#define ASK_RELIEF_BUSY_NS 50000ULL       /* 50 us, after a relief that did something */
#define ASK_RELIEF_IDLE_MAX_NS 8000000ULL /* 8 ms, the gap reliefs that find nothing grow to */
#define ASK_RELIEF_DELIVER_MAX 4096       /* messages placed per relief */
#define ASK_RELIEF_SCAN_MAX 4096          /* actors looked at per relief */

/* Whether the batch the loop was delivering still holds a message for
 * `actor`: those are older than anything still queued. */
static int relief_batch_holds(const Scheduler* sched, const void* actor) {
    for (int k = sched->coalesce_buffer.next; k < sched->coalesce_buffer.count; k++)
        if (sched->coalesce_buffer.actors[k] == actor) return 1;
    return 0;
}

/* A message for `actor`, this core's, whose mailbox is full and whose
 * overflow is empty: the overflow starts with it (#3241). 0 only when the
 * overflow cannot be made or grown; the message then stays where it was. */
static int actor_overflow_start(ActorBase* actor, Message msg) {
    ActorInbox* ib = actor_inbox_of(actor);
    return ib && actor_inbox_push(ib, msg);
}

/* The batch's messages for actors of this core that are not stepping, into
 * their mailboxes in order (behind their overflows, or starting them, #3241),
 * taken out of the batch: they are the oldest each has, and an actor asked
 * while its message waited there was stepped by nothing until the ask timed
 * out. The loop skips a taken entry. An actor stepping (its step lock held:
 * the asker, one below it, the one make_room is making room in) keeps its
 * entries, and so does one whose message finds no place, from that entry
 * on, so none of its messages passes another. */
static int relief_claim_batch(Scheduler* sched) {
    ActorBase* kept[64];
    int nkept = 0, taken = 0;
    for (int k = sched->coalesce_buffer.next; k < sched->coalesce_buffer.count; k++) {
        ActorBase* actor = (ActorBase*)sched->coalesce_buffer.actors[k];
        if (!actor) continue;
        int skip = 0;
        for (int j = 0; j < nkept && !skip; j++) skip = kept[j] == actor;
        if (skip) continue;
        int mine = !actor->auto_process && actor->step &&
                   !atomic_load_explicit(&actor->dead, memory_order_acquire) &&
                   atomic_load_explicit(&actor->assigned_core, memory_order_acquire) == sched->core_id;
        int placed = 0;
        if (mine && !atomic_flag_test_and_set_explicit(&actor->step_lock, memory_order_acquire)) {
            Message msg = sched->coalesce_buffer.messages[k];
            placed = deliver_owned(actor, msg) || actor_overflow_start(actor, msg);
            atomic_flag_clear_explicit(&actor->step_lock, memory_order_release);
        }
        if (placed) {
            sched->coalesce_buffer.actors[k] = NULL;
            inflight_leave(actor, 1);
            atomic_store_explicit(&actor->active, 1, memory_order_relaxed);
            ready_push(actor);   // stepped by the loop, or moved by the relief (#3540)
            taken++;
        } else if (nkept < 64) {
            kept[nkept++] = actor;
        } else {
            break;   // more actors refused than tracked: the rest waits for the loop
        }
    }
    return taken;
}

/* The queue's next message, where the loop would put it, or 0 when it has to
 * wait for the loop. */
static int relief_place(Scheduler* sched, ActorBase* actor, Message* msg) {
    if (atomic_load_explicit(&actor->dead, memory_order_acquire)) {
        int counted = !actor->auto_process;
        scheduler_drop_dead_message(sched, actor, msg);
        if (counted) inflight_leave(actor, 1);   // after the drop, which reads it
        return 1;
    }
    if (relief_batch_holds(sched, actor)) return 0;
    // An actor with a thread of its own takes it in its inbox, from any thread.
    if (actor->auto_process) {
        scheduler_actor_thread_deliver(actor, *msg);
        return 1;
    }
    int ac = atomic_load_explicit(&actor->assigned_core, memory_order_acquire);
    if (ac != sched->core_id) {
        // Another core's now: forwarded, still counted, as the loop does.
        if (ac < 0 || ac >= num_cores ||
            !queue_enqueue(&schedulers[ac].from_queues[sched->core_id], actor, *msg))
            return 0;
        sched_wake(&schedulers[ac]);
        return 1;
    }
    // Into the mailbox, or behind the overflow, and a full mailbox starts
    // one (#3241). One with no handler takes nothing more: the loop drops
    // what is queued for it.
    if (!deliver_owned(actor, *msg) && !(actor->step && actor_overflow_start(actor, *msg))) return 0;
    inflight_leave(actor, 1);
    atomic_store_explicit(&actor->active, 1, memory_order_relaxed);
    ready_push(actor);   // stepped by the loop, or moved by the relief (#3540)
    return 1;
}

static int relief_deliver(Scheduler* sched) {
    // The slots a run from a channel took while it was cut short by this
    // ask, back to their producers now (#3867): from its first relief on,
    // about ASK_RELIEF_NS into the ask, a core waiting holds none. Before
    // that, and while a handler of a run blocks on anything but an ask (a
    // join, a blocking C call), the core holds up to a run's part of the
    // channel, QUEUE_SIZE / 8 - 1 slots, taken but not given back: a
    // producer to it finds the channel full that much sooner. Giving the
    // slots back after each step instead cost fanin_main_burst 7 to 11%.
    for (int q = 0; q <= MAX_CORES; q++) queue_give_back(&sched->from_queues[q]);
    int claimed = relief_claim_batch(sched);
    int budget = ASK_RELIEF_DELIVER_MAX;
    for (int q = 0; q <= MAX_CORES && budget > 0; q++) {
        LockFreeQueue* fq = &sched->from_queues[q];
        QueueItem* it;
        while (budget > 0 && (it = queue_peek(fq)) != NULL &&
               relief_place(sched, (ActorBase*)it->actor, &it->msg)) {
            queue_pop(fq);
            budget--;
        }
    }
    return claimed + ASK_RELIEF_DELIVER_MAX - budget;
}

/* The core to take `actor` to: the one waiting on it, else one parked for
 * want of work, else the one with the fewest messages queued for it, not
 * waiting in an ask (a core in a long step runs nothing either, and its
 * queue shows it); -1 for none. */
static int relief_destination(const Scheduler* sched, ActorBase* actor) {
    int best = -1, best_work = 0, best_parked = 0;
    for (int k = 0; k < num_cores; k++) {
        if (k == sched->core_id) continue;
        Scheduler* s = &schedulers[k];
        if (atomic_load_explicit(&s->asking, memory_order_acquire) > 0) {
            if (atomic_load_explicit(&s->ask_target, memory_order_acquire) == actor) return k;
            continue;
        }
        int parked = atomic_load_explicit(&s->parked, memory_order_relaxed) != 0;
        int work = 0;
        for (int q = 0; q <= MAX_CORES; q++) work += queue_size(&s->from_queues[q]);
        if (best < 0 || parked > best_parked || (parked == best_parked && work < best_work)) {
            best = k;
            best_work = work;
            best_parked = parked;
        }
    }
    return best;
}

static int relief_evacuate(Scheduler* sched) {
    int n = 0;
    AetherActorTable* table = actor_table_snapshot(sched, &n);
    if (n <= 0 || !core_outbound_idle(sched->core_id)) return 0;
    int moved = 0;
    ActorBase* waited = atomic_load_explicit(&sched->ask_target, memory_order_relaxed);
    uint64_t now = aether_now_ns();
    int start = sched->relief_cursor < n ? sched->relief_cursor : 0;
    int looked = n < ASK_RELIEF_SCAN_MAX ? n : ASK_RELIEF_SCAN_MAX;
    for (int k = 0; k < looked; k++) {
        int i = (start + k) % n;
        ActorBase* actor = actor_table_read(table, i);
        // The actor this thread waits on is stepped by its wait.
        if (!actor || actor == waited) continue;
        // Named in `relieving` and the table read again before the actor
        // is: a deregister on another thread waits for the look (#3718).
        LOOK_NAME(&sched->relieving, actor);
        if (entry_holds(sched, actor, i) && !actor->auto_process && actor->step &&
            atomic_load_explicit(&actor->inflight, memory_order_acquire) == 0) {
            uint64_t armed = actor->last_activity_ns;
            int work = atomic_load_explicit(&actor->mailbox.count, memory_order_acquire) > 0 ||
                       (actor->timeout_ns > 0 && armed > 0 && now > armed &&
                        now - armed >= actor->timeout_ns);
            int dst = work ? relief_destination(sched, actor) : -1;
            if (dst >= 0 && move_actor(sched, actor, dst, i, 1) > 0) moved++;
        }
        atomic_store_explicit(&sched->relieving, NULL, memory_order_release);
    }
    sched->relief_cursor = (start + looked) % n;
    return moved;
}

/* One relief. Returns whether it did anything (placed a message, moved an
 * actor), when the next comes ASK_RELIEF_BUSY_NS later. */
static int ask_relieve(Scheduler* sched) {
    control_run(sched);   // deaths to finalize (#2974); one stepping here waits for its step
    overflow_flush_ex(sched->core_id, 0);
    int placed = relief_deliver(sched);
    // Each actor it moves has a fresh entry on its new core (#3540), which
    // looks at it before this ask ends; its entries left here are dropped.
    int moved = relief_evacuate(sched);
    return placed + moved > 0;
}


/* How deep the asks this thread steps targets for are nested (#3220): each
 * step is a frame on this thread's stack. */
static AETHER_TLS int ask_help_depth = 0;
#define MAX_ASK_HELP_DEPTH 32

/* Asks and waits: the reply's bytes, which are the caller's to free, with
 * their size and what they carry in `size` and `value` (#4295), or NULL with
 * the reason in `status`. */
static void* ask_wait(ActorBase* target, void* msg_data, size_t msg_size, int timeout_ms,
                      int* status, size_t* size, AetherReplyValue* value) {
    *status = AETHER_ASK_DEAD;
    if (!target || !msg_data) return NULL;
    /* A dead actor answers nothing: no message, no wait (#3151). What the
     * message holds is given back (#3847). */
    if (atomic_load_explicit(&target->dead, memory_order_acquire)) {
        aether_ask_message_unsent(target, msg_data);
        return NULL;
    }

    ActorReplySlot* slot = reply_slot_lend();
    if (!slot) {
        /* The script gets the error; a library call ends at its next safe
         * point with AETHER_OUT_OF_MEMORY (#2956). */
        aether_ask_message_unsent(target, msg_data);
        aether_alloc_failed(AETHER_STOP_OUT_OF_MEMORY);
        *status = AETHER_ASK_NO_MEMORY;
        return NULL;
    }

    /* Its message, with the slot in it (#3395), before anything of this
     * thread's or its core's is marked: a copy that finds no memory fails
     * the ask, as the slot's own allocation does, with nothing to restore
     * (#3387). An unwind from here once left the core marked as asking and
     * the slot set for every later send. */
    Message ask_msg;
    if (!aether_ask_message(target, msg_data, msg_size, slot, &ask_msg)) {
        /* Nobody else has seen it: both references go back at once. */
        atomic_store_explicit(&slot->refcount, 0, memory_order_release);
        aether_alloc_failed(AETHER_STOP_OUT_OF_MEMORY);
        *status = AETHER_ASK_NO_MEMORY;
        return NULL;
    }

    /* An ask blocks this thread until the reply. Made by a handler, this is
     * a core's scheduler thread, which then steps nothing else (#3196,
     * #3220). So the core is marked as asking, and from then until the
     * reply no actor is moved onto it (move_actor checks the mark under the
     * locks a move takes, and the mark is set under this core's own): a
     * send the handler made earlier asked the target's core to gather it
     * here (#3090), which it did as the ask's message reached it. And the
     * target, if it is this core's, is stepped by this thread while it
     * waits (below), as a send steps an idle actor of the core: nothing
     * else will step it. The target and the slot are the core's too, for
     * another core's relief, which brings that actor here; this thread
     * relieves its own core as it waits (#3197). An actor with a thread of
     * its own reads its core's id but is not that core's loop, and marks
     * nothing. */
    Scheduler* asking_core = NULL;
    ActorBase* outer_target = NULL;
    ActorReplySlot* outer_slot = NULL;
    ActorBase* outer_asker = NULL;
    /* The actor whose handler asks, if any: killed while it waits, its ask
     * ends at once (#2974). */
    ActorBase* asker = (ActorBase*)g_current_step_actor;
    int killed = 0;
    /* Only a core's own scheduler thread (#3246): it alone may step for the
     * core, deliver its queues and move its actors. */
    if (t_reclaim_core_thread && current_core_id >= 0 && current_core_id < num_cores) {
        asking_core = &schedulers[current_core_id];
        while (atomic_flag_test_and_set_explicit(&asking_core->actor_lock.lock, memory_order_acquire))
            AETHER_PAUSE();
        atomic_fetch_add_explicit(&asking_core->asking, 1, memory_order_acq_rel);
        outer_target = atomic_load_explicit(&asking_core->ask_target, memory_order_relaxed);
        outer_slot = atomic_load_explicit(&asking_core->ask_slot, memory_order_relaxed);
        atomic_store_explicit(&asking_core->ask_target, target, memory_order_release);
        atomic_store_explicit(&asking_core->ask_slot, slot, memory_order_release);
        outer_asker = atomic_load_explicit(&asking_core->ask_asker, memory_order_relaxed);
        atomic_store_explicit(&asking_core->ask_asker, asker, memory_order_release);
        atomic_flag_clear_explicit(&asking_core->actor_lock.lock, memory_order_release);
    }

    // Each Message carries its own slot, so concurrent asks to one actor
    // each get their own reply.
    aether_send_built(target, ask_msg);

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    // A core's wait wakes for its reliefs (#3197), by the monotonic clock.
    uint64_t waited_from = asking_core ? aether_now_ns() : 0;
    uint64_t deadline_ns = waited_from + (uint64_t)timeout_ms * 1000000ULL;
    uint64_t relief_at = waited_from + ASK_RELIEF_NS;
    uint64_t relief_gap = ASK_RELIEF_NS;   // doubles while reliefs find nothing

    pthread_mutex_lock(&slot->mutex);
    while (!slot->reply_ready && !slot->failed) {
        if (asker && (atomic_load_explicit(&asker->dead, memory_order_acquire) & AETHER_ACTOR_KILLED)) {
            killed = 1;
            break;
        }
        /* The target is this core's, with a message still in the batch the
         * loop was delivering when the ask began: the ask's own message
         * waits behind it, and nothing would place either (#3197). The
         * relief's delivery takes them into its mailbox, in order, now. */
        if (asking_core && !target->auto_process &&
            atomic_load_explicit(&target->assigned_core, memory_order_acquire) == current_core_id &&
            relief_batch_holds(asking_core, target)) {
            pthread_mutex_unlock(&slot->mutex);
            int got = relief_deliver(asking_core);
            pthread_mutex_lock(&slot->mutex);
            if (got > 0) continue;
        }
        /* The target is this core's: this thread steps it, a message at a
         * time, until the reply comes or it has nothing left (#3220). An
         * ask it makes in turn does the same for its own target, so a chain
         * of asks among this core's actors runs here, bounded in depth as
         * inline steps are. A target that is stepping (the asking actor
         * itself, higher up this thread) is waited for, to the timeout. One
         * with a thread of its own is that thread's to step, without the
         * step lock, whatever core id it reads (#2598). */
        if (asking_core && ask_help_depth < MAX_ASK_HELP_DEPTH && !target->auto_process &&
            atomic_load_explicit(&target->assigned_core, memory_order_acquire) == current_core_id &&
            atomic_load_explicit(&target->mailbox.count, memory_order_acquire) > 0 &&
            !atomic_load_explicit(&target->dead, memory_order_acquire) &&
            !atomic_flag_test_and_set_explicit(&target->step_lock, memory_order_acquire)) {
            pthread_mutex_unlock(&slot->mutex);   /* the reply takes it */
            ask_help_depth++;
            int took = aether_step_safe(target);
            ask_help_depth--;
            count_processed((uint64_t)took);
            if (atomic_load_explicit(&target->mailbox.count, memory_order_relaxed) == 0)
                atomic_store_explicit(&target->active, 0, memory_order_relaxed);
            atomic_flag_clear_explicit(&target->step_lock, memory_order_release);
            pthread_mutex_lock(&slot->mutex);
            continue;
        }
        if (asking_core) {
            /* A core's thread: relieve the core on schedule, and wait no
             * longer than the next relief in between. */
            uint64_t now = aether_now_ns();
            if (now >= deadline_ns) break;
            if (now >= relief_at) {
                pthread_mutex_unlock(&slot->mutex);
                int busy = ask_relieve(asking_core);
                pthread_mutex_lock(&slot->mutex);
                // Soon after one that did something; further apart while
                // they find nothing, up to ASK_RELIEF_IDLE_MAX_NS.
                uint64_t next = busy ? ASK_RELIEF_BUSY_NS : relief_gap;
                relief_gap = busy ? ASK_RELIEF_NS
                                  : (relief_gap * 2 < ASK_RELIEF_IDLE_MAX_NS ? relief_gap * 2
                                                                             : ASK_RELIEF_IDLE_MAX_NS);
                relief_at = aether_now_ns() + next;
                continue;
            }
            uint64_t until = relief_at < deadline_ns ? relief_at : deadline_ns;
            struct timespec slice;
            clock_gettime(CLOCK_REALTIME, &slice);
            uint64_t ns = (uint64_t)slice.tv_nsec + (until - now);
            slice.tv_sec += (time_t)(ns / 1000000000ULL);
            slice.tv_nsec = (long)(ns % 1000000000ULL);
            pthread_cond_timedwait(&slot->cond, &slot->mutex, &slice);
            continue;
        }
        if (pthread_cond_timedwait(&slot->cond, &slot->mutex, &ts) == ETIMEDOUT) break;
    }
    void* result = slot->reply_ready ? slot->reply_data : NULL;
    if (slot->reply_ready) {
        *size = slot->reply_size;
        /* Field by field: read back whole just after it was written in
         * parts, the copy waited for the writes (a stalled store forward). */
        value->kind = slot->reply_value.kind;
        value->offset = slot->reply_value.offset;
        value->release = slot->reply_value.release;
        *status = AETHER_ASK_REPLIED;
    } else if (slot->failed) {
        *status = slot->failed;
    } else {
        // Given up, at the timeout or killed (#2974): a reply that comes
        // later frees the slot itself.
        slot->timed_out = 1;
        *status = killed ? AETHER_ASK_KILLED : AETHER_ASK_TIMED_OUT;
    }
    pthread_mutex_unlock(&slot->mutex);
    if (asking_core) {
        /* Under the lock a relief's move reads them with: once it is let go
         * the slot may be freed, and no relief may wake it after. */
        while (atomic_flag_test_and_set_explicit(&asking_core->actor_lock.lock, memory_order_acquire))
            AETHER_PAUSE();
        atomic_store_explicit(&asking_core->ask_target, outer_target, memory_order_release);
        atomic_store_explicit(&asking_core->ask_slot, outer_slot, memory_order_release);
        atomic_store_explicit(&asking_core->ask_asker, outer_asker, memory_order_release);
        atomic_fetch_sub_explicit(&asking_core->asking, 1, memory_order_acq_rel);
        atomic_flag_clear_explicit(&asking_core->actor_lock.lock, memory_order_release);
    }

    /* The replier lets go of the slot just after it wakes this thread, from
     * its own thread. Answered or failed, the ask spins a moment for that,
     * so the slot is free for this thread's next ask (#3533), and lets go
     * of it here either way. It does not wait any longer: a replier
     * preempted between its unlock and its decref may not run again for a
     * time slice or more, and waiting it out (#3245 waited until it came,
     * yielding) held the asker for up to 3.5 s on an oversubscribed
     * FreeBSD host, where sched_yield gives the CPU to nothing on another
     * run queue, and failed test_ask_slot_reuse. #3245 waited so the slot
     * was freed before the ask returned; slots are lent, not freed, since
     * #3533, so a slot the replier still holds is simply let go by it, as a
     * timed out ask's is, and the next ask takes another meanwhile. A timed
     * out ask, and one its killed asker gave up, do not spin at all. */
    if (*status != AETHER_ASK_TIMED_OUT && *status != AETHER_ASK_KILLED) {
        for (int spins = 0; spins < 256 &&
             atomic_load_explicit(&slot->refcount, memory_order_acquire) > 1; spins++)
            AETHER_PAUSE();
    }
    reply_slot_decref(slot);
    // The reply copy can fail on another thread. Report it in the asker's
    // execution, after restoring the core and returning the slot.
    if (*status == AETHER_ASK_NO_MEMORY) aether_alloc_failed(AETHER_STOP_OUT_OF_MEMORY);
    return result;
}

void* scheduler_ask_message_status(ActorBase* target, void* msg_data, size_t msg_size,
                                   int timeout_ms, int* status) {
    int why;
    size_t size;
    AetherReplyValue value;
    return ask_wait(target, msg_data, msg_size, timeout_ms, status ? status : &why, &size, &value);
}

void* scheduler_ask_value(ActorBase* target, void* msg_data, size_t msg_size, int timeout_ms,
                          int* status, unsigned kind, void* out, size_t out_size) {
    int why;
    size_t size;
    AetherReplyValue value;   /* both filled when there is a reply */
    if (!status) status = &why;
    void* reply = ask_wait(target, msg_data, msg_size, timeout_ms, status, &size, &value);
    if (reply) *status = aether_reply_take(reply, size, &value, kind, out, out_size);
    return out;
}

void* scheduler_ask_message(ActorBase* target, void* msg_data, size_t msg_size, int timeout_ms) {
    return scheduler_ask_message_status(target, msg_data, msg_size, timeout_ms, NULL);
}

void scheduler_reply_value(ActorBase* self, void* data, size_t data_size,
                           void (*release)(void*), unsigned kind, size_t offset) {
    (void)self;
    ActorReplySlot* slot = (ActorReplySlot*)g_current_reply_slot;
    g_current_reply_slot = NULL;
    if (!slot) {
        if (release && data) release(data);   // nobody asked: nothing takes the fields
        return;
    }

    pthread_mutex_lock(&slot->mutex);
    int delivered = 0;
    if (!slot->timed_out) {
        if (data && data_size > 0) {
            slot->reply_data = aether_alloc_test_refuses() ? NULL : malloc(data_size);
            if (slot->reply_data) {
                memcpy(slot->reply_data, data, data_size);
                slot->reply_size = data_size;
                slot->reply_value.kind = kind;
                slot->reply_value.offset = offset;
                slot->reply_value.release = release;
                delivered = 1;
            } else {
                slot->failed = AETHER_ASK_NO_MEMORY;
            }
        }
        slot->reply_ready = !slot->failed;
        pthread_cond_signal(&slot->cond);
    }
    pthread_mutex_unlock(&slot->mutex);
    // The asker gave up (or the copy failed): what the reply owns, the
    // strings copied and closures taken for the asker, has no taker but the
    // replier (#2528). Delivered, the bytes are the asker's to release.
    if (!delivered && release && data) release(data);

    reply_slot_decref(slot);
}

void scheduler_reply_owned(ActorBase* self, void* data, size_t data_size,
                           void (*release)(void*)) {
    scheduler_reply_value(self, data, data_size, release, AETHER_REPLY_ANY, 0);
}

void scheduler_reply(ActorBase* self, void* data, size_t data_size) {
    scheduler_reply_owned(self, data, data_size, NULL);
}

// aether_scheduler_poll: the scheduler threads run every actor from the first
// spawn on (#3112), so a host thread has nothing to drain. See the header.
int aether_scheduler_poll(int max_per_actor) {
    (void)max_per_actor;
    return 0;
}


/* See multicore_scheduler.h: generated code reaches these through calls, never
 * by naming the thread-local, so the TLS model stays inside this archive. */
int  aether_core_id_get(void)            { return current_core_id; }
void aether_core_id_set(int core_id)     { current_core_id = core_id; }
void aether_reply_slot_set(void* slot)   { g_current_reply_slot = slot; }
void aether_step_actor_set(void* actor)  { g_current_step_actor = actor; }
