/**
 * A fan-out spreads over the cores (#3967).
 *
 * An actor's spawns land on its own core, so a parent that spawns workers
 * and sends each a piece of work leaves them all queued on one core. Idle
 * cores must take part of that work: a core whose ready list holds two or
 * more runnable actors publishes the count, a spinning core asks it for a
 * share, and the owner hands half its ready tail over between two steps.
 * Before, a send to a child stepped it inline in the parent's step, one
 * after another, and the idle cores never saw a runnable actor to take: every
 * child ran on the parent's core.
 */

#include "test_harness.h"
#include "../../runtime/actors/actor_state_machine.h"
#include "../../runtime/actors/aether_send_message.h"
#include "../../runtime/scheduler/multicore_scheduler.h"
#include <stdatomic.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#define spread_sleep_ms(ms) Sleep(ms)
static uint64_t spread_now_us(void) {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart / f.QuadPart) * 1000000u +
           (uint64_t)(c.QuadPart % f.QuadPart) * 1000000u / (uint64_t)f.QuadPart;
}
#else
#include <time.h>
#include <unistd.h>
#define spread_sleep_ms(ms) usleep((ms) * 1000)
static uint64_t spread_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
#endif

enum { SPREAD_GO = 1, SPREAD_WORK = 2 };
enum { SPREAD_CORES = 4, SPREAD_CHILDREN = 32, SPREAD_WORK_US = 2000 };

typedef struct {
    int type;   // the message id comes first, as in every typed payload
    int value;
} SpreadMsg;

typedef struct {
    AETHER_ACTOR_BASE_FIELDS
} SpreadChild;

typedef struct {
    AETHER_ACTOR_BASE_FIELDS
} SpreadParent;

static atomic_int spread_done;
static atomic_int spread_cores;   // a bit per core a child's work ran on
static atomic_int spread_spawned;

static void spread_child_step(SpreadChild* self) {
    Message msg;
    if (!mailbox_receive(&self->mailbox, &msg)) {
        atomic_store_explicit(&self->active, 0, memory_order_relaxed);
        return;
    }
    aether_message_free_payload(&msg);
    // The core that owns the actor while its step runs.
    int core = atomic_load(&self->assigned_core);
    if (core >= 0 && core < 31) atomic_fetch_or(&spread_cores, 1 << core);
    uint64_t until = spread_now_us() + SPREAD_WORK_US;
    while (spread_now_us() < until) { }
    atomic_fetch_add(&spread_done, 1);
    atomic_store_explicit(&self->active, self->mailbox.count > 0, memory_order_relaxed);
}

static void spread_parent_step(SpreadParent* self) {
    Message msg;
    if (!mailbox_receive(&self->mailbox, &msg)) {
        atomic_store_explicit(&self->active, 0, memory_order_relaxed);
        return;
    }
    aether_message_free_payload(&msg);
    // Spawned from this step, each child lands on this core.
    for (int i = 0; i < SPREAD_CHILDREN; i++) {
        SpreadChild* c = (SpreadChild*)scheduler_spawn_actor(
            -1, (void (*)(void*))spread_child_step, sizeof(SpreadChild));
        if (!c) continue;
        atomic_fetch_add(&spread_spawned, 1);
        SpreadMsg m = { SPREAD_WORK, i };
        aether_send_message(c, &m, sizeof m);
    }
    atomic_store_explicit(&self->active, self->mailbox.count > 0, memory_order_relaxed);
}

static int spread_popcount(int v) {
    int n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}

static void test_fan_out_spreads(void) {
    atomic_store(&spread_done, 0);
    atomic_store(&spread_cores, 0);
    atomic_store(&spread_spawned, 0);
    scheduler_init(SPREAD_CORES);
    scheduler_start();
    SpreadParent* p = (SpreadParent*)scheduler_spawn_actor(
        0, (void (*)(void*))spread_parent_step, sizeof(SpreadParent));
    SpreadMsg go = { SPREAD_GO, 0 };
    aether_send_message(p, &go, sizeof go);
    for (int w = 0; w < 10000 && atomic_load(&spread_done) < SPREAD_CHILDREN; w++)
        spread_sleep_ms(1);
    int done = atomic_load(&spread_done);
    int spawned = atomic_load(&spread_spawned);
    int cores = atomic_load(&spread_cores);
    scheduler_shutdown();
    scheduler_cleanup();

    ASSERT_EQ(SPREAD_CHILDREN, spawned);
    ASSERT_EQ(SPREAD_CHILDREN, done);
    // 32 pieces of 2 ms queued on one core of four: idle cores took some.
    ASSERT_TRUE(spread_popcount(cores) >= 2);
}

void register_spawn_spread_tests(void) {
    register_test_with_category("A fan-out spreads over the cores",
        test_fan_out_spreads, TEST_CATEGORY_RUNTIME);
}
