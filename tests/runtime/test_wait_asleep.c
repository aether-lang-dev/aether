/* wait_for_idle() sleeps while the actors work (#3966).
 *
 * The wait polled while messages were pending: 200 PAUSEs, a yield, a count
 * of every core's counters, and again. A yield with nothing else to run
 * returns at once, so the waiting thread held a CPU for as long as the
 * actors worked, as much CPU as the core running a serial ring. It now
 * sleeps until a thread that handled messages runs out of work.
 *
 * A token goes around a ring of actors on one core for a second, while this
 * thread waits; the CPU this thread spends in the wait must stay under 5% of
 * the wall time it waits. Read from the thread's own CPU clock:
 * GetThreadTimes on Windows (it ticks at 15.6 ms, fine against 50 ms),
 * CLOCK_THREAD_CPUTIME_ID elsewhere.
 *
 * The cores park for a minute here, and so does the wait's own sleep
 * (scheduler_set_core_park_ms): only a wake ends either before that. A
 * wait that no poke woke would sit out its minute, past the bound on the
 * wall time; with the usual 32 ms bound it would end on its own timeout and
 * the test could not tell.
 *
 * Idle cores sleep in their park (#3968): two cores with nothing to do,
 * parked, and the process's CPU over half a second. A park that returns at
 * once, as the futex wait did on a 32-bit target with a 64-bit time_t (it
 * read the timeout in the wrong layout, as 0), spins every idle core. */
#include "test_harness.h"
#include "../../runtime/actors/actor_state_machine.h"
#include "../../runtime/actors/aether_send_message.h"
#include "../../runtime/scheduler/multicore_scheduler.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
static double wa_thread_cpu_ms(void) {
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return -1.0;
    ULARGE_INTEGER k, u;
    k.LowPart = kernel.dwLowDateTime;
    k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime;
    u.HighPart = user.dwHighDateTime;
    return (double)(k.QuadPart + u.QuadPart) / 10000.0;   // 100 ns units
}
static double wa_process_cpu_ms(void) {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1.0;
    ULARGE_INTEGER k, u;
    k.LowPart = kernel.dwLowDateTime;
    k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime;
    u.HighPart = user.dwHighDateTime;
    return (double)(k.QuadPart + u.QuadPart) / 10000.0;
}
static void wa_sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <time.h>
static double wa_thread_cpu_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) != 0) return -1.0;
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}
static double wa_process_cpu_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t) != 0) return -1.0;
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}
static void wa_sleep_ms(int ms) {
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) != 0) {}
}
#endif

#define WA_RING 16

typedef struct {
    int type;
    int value;
} WaMsg;

typedef struct {
    AETHER_ACTOR_BASE_FIELDS
    void* next;
    atomic_long hops;
} WaActor;

static uint64_t g_wa_until;   // the clock at which the token stops

static void wa_step(WaActor* self) {
    Message msg;
    if (!mailbox_receive(&self->mailbox, &msg)) {
        atomic_store_explicit(&self->active, 0, memory_order_relaxed);
        return;
    }
    aether_message_free_payload(&msg);
    atomic_fetch_add_explicit(&self->hops, 1, memory_order_relaxed);
    if (aether_now_ns() < g_wa_until) {
        WaMsg m = { 1, 0 };
        aether_send_message(self->next, &m, sizeof m);
    }
}

TEST_CATEGORY(wait_for_idle_sleeps_while_actors_work, TEST_CATEGORY_RUNTIME) {
    // Two cores: one runs the ring, the other has nothing to do.
    scheduler_init(2);
    scheduler_set_core_park_ms(60000);
    WaActor* ring[WA_RING];
    for (int i = 0; i < WA_RING; i++) {
        ring[i] = calloc(1, sizeof(WaActor));
        ASSERT_NOT_NULL(ring[i]);
        ring[i]->id = 9800 + i;
        ring[i]->step = (void (*)(void*))wa_step;
        atomic_init(&ring[i]->assigned_core, -1);
        atomic_init(&ring[i]->migrate_to, -1);
        atomic_init(&ring[i]->reply_slot, NULL);
        atomic_init(&ring[i]->hops, 0);
        atomic_flag_clear_explicit(&ring[i]->step_lock, memory_order_relaxed);
        mailbox_init(&ring[i]->mailbox);
        scheduler_register_actor((ActorBase*)ring[i], 0);
    }
    for (int i = 0; i < WA_RING; i++) ring[i]->next = ring[(i + 1) % WA_RING];
    scheduler_start();

    g_wa_until = aether_now_ns() + 1000000000ULL;
    double cpu0 = wa_thread_cpu_ms();
    uint64_t wall0 = aether_now_ns();
    WaMsg m = { 1, 0 };
    aether_send_message(ring[0], &m, sizeof m);
    scheduler_wait();
    double wall_ms = (double)(aether_now_ns() - wall0) / 1e6;
    double cpu_ms = wa_thread_cpu_ms() - cpu0;

    scheduler_shutdown();
    scheduler_cleanup();
    scheduler_set_core_park_ms(0);
    long hops = 0;
    for (int i = 0; i < WA_RING; i++) {
        hops += atomic_load(&ring[i]->hops);
        free(ring[i]);
    }
    printf("  wait_for_idle(): %.1f ms of this thread's CPU in %.1f ms (%ld hops)\n",
           cpu_ms, wall_ms, hops);

    ASSERT_TRUE(cpu0 >= 0.0);
    ASSERT_TRUE(hops > WA_RING);           // the ring ran
    ASSERT_TRUE(wall_ms >= 900.0);         // and the wait lasted it out
    ASSERT_TRUE(wall_ms < 10000.0);        // woken, not out of its minute
    ASSERT_TRUE(cpu_ms < 0.05 * wall_ms);
}

static int wa_core_parked(int core) {
    for (int waited = 0; waited < 10000; waited++) {
        if (atomic_load(&schedulers[core].parked)) return 1;
        wa_sleep_ms(1);
    }
    return 0;
}

TEST_CATEGORY(idle_cores_sleep_in_their_park, TEST_CATEGORY_RUNTIME) {
    scheduler_init(2);
    scheduler_start();
    int parked = wa_core_parked(0) && wa_core_parked(1);
    double cpu0 = wa_process_cpu_ms();
    uint64_t wall0 = aether_now_ns();
    wa_sleep_ms(500);
    double wall_ms = (double)(aether_now_ns() - wall0) / 1e6;
    double cpu_ms = wa_process_cpu_ms() - cpu0;
    scheduler_shutdown();
    scheduler_cleanup();
    printf("  two idle cores: %.1f ms of the process's CPU in %.1f ms\n", cpu_ms, wall_ms);

    ASSERT_TRUE(parked);
    ASSERT_TRUE(cpu0 >= 0.0);
    // A spinning core alone would spend about wall_ms. Parked, each wakes at
    // most every 32 ms for a pass; the clock ticks at 15.6 ms on Windows.
    ASSERT_TRUE(cpu_ms < 0.25 * wall_ms);
}
