/**
 * A core's pass over its channels (#3867).
 *
 * The pass looks at each channel once and takes only what the channel held
 * at that look (queue_mark, queue_left_before): what comes in while its runs
 * step waits for the next pass. A run's step can ask, and the ask's relief
 * (#3197) takes from the same channel, past what the pass looked at, and
 * gives every slot back, so the producer can fill the channel again behind
 * it. The pass must then find nothing left of what it looked at: read as
 * positions in the ring alone, a relief that took d past the look and a
 * producer that refilled read as QUEUE_SIZE - d items still to take, and
 * the pass took messages that came after its look, read from slots its
 * look did not cover (on a weak memory model, a slot's previous lap).
 *
 * These drive the channel's functions as the pass and the relief call them
 * on the core's thread, the producer's sends in between.
 */

#include "test_harness.h"
#include "../../runtime/scheduler/lockfree_queue.h"

static LockFreeQueue g_channel;   // 57 KB: not on the stack

#define CP_ACTOR ((void*)0x1000)

/* The producer's send of message `seq`: 1 when the channel took it. */
static int cp_send(LockFreeQueue* q, int seq) {
    return queue_enqueue(q, CP_ACTOR, message_create_simple(1, 0, seq));
}

/* The producer fills every free slot, from `seq` on; returns the next seq. */
static int cp_fill(LockFreeQueue* q, int seq) {
    while (cp_send(q, seq)) seq++;
    return seq;
}

/* A relief's take (relief_deliver): the next `count` messages, one by one,
 * every slot given back. Returns the seq of the last one taken. */
static int cp_relief_take(LockFreeQueue* q, int count) {
    int last = -1;
    for (int i = 0; i < count; i++) {
        QueueItem* it = queue_peek(q);
        if (!it) break;
        last = (int)it->msg.payload_int;
        queue_pop(q);
    }
    queue_give_back(q);
    return last;
}

/* Whether the pass, at its look `end`, finds nothing left: no count, no
 * next item, no run into a mailbox and no batch take. */
static void cp_assert_nothing_left(LockFreeQueue* q, unsigned end) {
    ASSERT_EQ(0, queue_left_before(q, end));
    ASSERT_NULL(queue_peek_before(q, end));
    Mailbox mbox;
    mailbox_init(&mbox);
    ASSERT_EQ(0, queue_deliver_run(q, CP_ACTOR, &mbox, 1000, end));
    ASSERT_EQ(0, atomic_load(&mbox.count));
}

/* The look finds 10; a run takes 4 and its step asks; the relief takes the
 * other 6 and 3 sent since the look; the producer fills the channel. Once
 * from a fresh channel, once with the count of takes about to wrap. */
static void cp_relief_past_look(unsigned taken_before) {
    LockFreeQueue* q = &g_channel;
    queue_init(q);
    q->taken = taken_before;
    int seq = 0;
    for (; seq < 10; seq++) ASSERT_TRUE(cp_send(q, seq));
    unsigned end = queue_mark(q);

    Mailbox mbox;
    mailbox_init(&mbox);
    ASSERT_EQ(4, queue_deliver_run(q, CP_ACTOR, &mbox, 4, end));
    ASSERT_EQ(6, queue_left_before(q, end));

    for (; seq < 13; seq++) ASSERT_TRUE(cp_send(q, seq));
    ASSERT_EQ(12, cp_relief_take(q, 9));   // 4..12: three past the look
    cp_fill(q, seq);
    ASSERT_EQ(QUEUE_SIZE - 1, queue_size(q));

    cp_assert_nothing_left(q, end);
}

TEST_CATEGORY(channel_pass_relief_past_look, TEST_CATEGORY_RUNTIME) {
    cp_relief_past_look(0);
    cp_relief_past_look(0xFFFFFFF8u);
}

/* Several reliefs in one long ask take more than a channel past the look,
 * the producer refilling between them: the ring's positions come round to
 * any distance from the look. */
TEST_CATEGORY(channel_pass_reliefs_lap_past_look, TEST_CATEGORY_RUNTIME) {
    static const int laps[] = { 1, QUEUE_SIZE / 2, QUEUE_SIZE - 1, QUEUE_SIZE, QUEUE_SIZE + 7 };
    for (size_t k = 0; k < sizeof laps / sizeof laps[0]; k++) {
        LockFreeQueue* q = &g_channel;
        queue_init(q);
        int seq = 0;
        for (; seq < 10; seq++) ASSERT_TRUE(cp_send(q, seq));
        unsigned end = queue_mark(q);
        Mailbox mbox;
        mailbox_init(&mbox);
        ASSERT_EQ(4, queue_deliver_run(q, CP_ACTOR, &mbox, 4, end));

        /* The reliefs take the 6 left and then `past` more, the producer
         * filling the channel before each. */
        int past = QUEUE_SIZE + laps[k];
        int want = 6 + past, taken = 0;
        while (taken < want) {
            seq = cp_fill(q, seq);
            int chunk = want - taken < queue_size(q) ? want - taken : queue_size(q);
            cp_relief_take(q, chunk);
            taken += chunk;
        }
        cp_fill(q, seq);
        cp_assert_nothing_left(q, end);
    }
}

/* A relief that stops short of the look leaves the rest of it to the pass,
 * however full the producer makes the channel behind it: exactly what was
 * there at the look and not taken, in order, and nothing after it. */
TEST_CATEGORY(channel_pass_relief_short_of_look, TEST_CATEGORY_RUNTIME) {
    LockFreeQueue* q = &g_channel;
    queue_init(q);
    int seq = 0;
    for (; seq < 10; seq++) ASSERT_TRUE(cp_send(q, seq));
    unsigned end = queue_mark(q);
    Mailbox mbox;
    mailbox_init(&mbox);
    ASSERT_EQ(4, queue_deliver_run(q, CP_ACTOR, &mbox, 4, end));
    ASSERT_EQ(5, cp_relief_take(q, 2));   // 4 and 5
    cp_fill(q, seq);

    ASSERT_EQ(4, queue_left_before(q, end));
    Mailbox rest;
    mailbox_init(&rest);
    ASSERT_EQ(4, queue_deliver_run(q, CP_ACTOR, &rest, 1000, end));
    for (int i = 6; i < 10; i++) {
        Message m;
        ASSERT_TRUE(mailbox_receive(&rest, &m));
        ASSERT_EQ(i, (int)m.payload_int);
    }
    cp_assert_nothing_left(q, end);
}

/* ---------------------------------------------------------------------------
 * The pass over the channels reaches every one of them.
 *
 * A pass ends once it has taken the batch's size (512), and a channel holds
 * up to QUEUE_SIZE - 1 (1023). Every pass started at channel 0: a producer
 * on core 0 that kept more than a batch queued for core 1 at every look
 * kept core 1's passes from going past channel 0, and main's channel, the
 * last, was never read while it did. Here a flooder on core 0 keeps core 1's
 * channel 0 about full for a sink on core 1 that takes 50 us a message (a
 * pass's 512 take some 25 ms, the flooder refills in microseconds), and
 * main sends one message to another actor of core 1. It must arrive while
 * the flood goes on.
 *
 * The flood stays a channel's at any pace. The flooder's sends ask core 1
 * to move the sink to core 0 (the gather, #3090), and core 1 does once it
 * has delivered every message of the sink: a pause of the flooder as short
 * as 2 ms at the flood's start (its thread descheduled, a sanitizer's
 * slower sends) let it, and the flooder's sends were local from then on,
 * never through the channel its look at a free slot reads. They went on
 * without bound (2.3 million in the test's seconds), and the shutdown
 * waited for each at 50 us. So the flood waits for the sink to send an
 * actor of core 0 one message: core 0 drains nothing while the flooder
 * steps, so the message is on its way until the flood ends, and an actor
 * does not move while a message it sent is on its way (#3240). The rule is
 * the actor's own since #3967: a holder, another actor of core 1, sent that
 * message here before, and it kept only itself on core 1. Under a
 * sanitizer the sink's channel ran dry for a moment, the sink moved, and
 * the flood ended within microseconds of its start, between two of the
 * test's looks at it (#4072). And the flooder sends only while the sink is
 * core 1's: what the sink has to take is never more than the channel and
 * its mailbox.
 *
 * "Core 0" and "core 1" are the flooder's core and the other one, placed
 * once the flood's step has begun (#4072). With every actor registered
 * before the start, core 0's first pass could hold two entries or more,
 * and idle core 1 asked it to share (#3967): the flooder, with CP_FLOOD in
 * its mailbox, could move to core 1, and then it spun there for the
 * sink's message, which its own core could not step (the test's 6 s,
 * flooding never seen). A stepping actor does not move (it holds its step
 * lock), so the rest are placed only then, around the core it steps on.
 * ------------------------------------------------------------------------- */

#include "../../runtime/actors/aether_send_message.h"
#include "../../runtime/scheduler/multicore_scheduler.h"
#include "../../runtime/utils/aether_thread.h"
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#define cp_sleep_ms(ms) Sleep(ms)
#else
#include <unistd.h>
#define cp_sleep_ms(ms) usleep((ms) * 1000)
#endif

typedef struct {
    int type;   // the message id comes first, as in every typed payload
    int value;
} CpMsg;

enum { CP_FLOOD = 1, CP_WORK = 2, CP_MARK = 3, CP_HOLD = 4 };

typedef struct CpActor {
    AETHER_ACTOR_BASE_FIELDS
    ActorBase* to;          // a flooder's sink, a sink's actor of core 0
    LockFreeQueue* ch;      // a flooder's channel: the sink's core's, from its own
    int sink_core;          // the core a flooder's sink was placed on
    int cost_us;            // a sink's time per message
    atomic_int stop;        // a flooder floods until this is set
    atomic_int stepping;    // a flooder is in its flood's step
    atomic_int flooding;    // and has this set while it floods
    atomic_int held;        // a sink has sent its message to core 0
    atomic_int got;
} CpActor;

static void cp_step(CpActor* self) {
    Message msg;
    if (!mailbox_receive(&self->mailbox, &msg)) {
        atomic_store_explicit(&self->active, 0, memory_order_relaxed);
        return;
    }
    CpMsg m = *(CpMsg*)aether_message_payload(&msg);
    aether_message_free_payload(&msg);
    if (m.type == CP_FLOOD) {
        /* Sends while the channel has a slot free, as its producer sees it
         * (the consumer gives slots back in parts, so fewer than it has not
         * taken), so none waits in this core's overflow, which goes out only
         * after this step; until told to stop or 10 s. Only once the
         * sink's message waits in this core's channel, and only while the
         * sink is core 1's (above). The channel and the sink's core are
         * set before the sink is sent CP_HOLD, so they are read after
         * `held`. */
        uint64_t until = aether_now_ns() + 10000ULL * 1000000ULL;
        atomic_store(&self->stepping, 1);
        CpActor* sink = (CpActor*)self->to;
        int held;
        while (!(held = atomic_load(&sink->held)) &&
               !atomic_load(&self->stop) && aether_now_ns() < until) {}
        atomic_store(&self->flooding, held);
        LockFreeQueue* ch = self->ch;
        while (held && !atomic_load(&self->stop) && aether_now_ns() < until &&
               atomic_load_explicit(&self->to->assigned_core, memory_order_acquire) == self->sink_core) {
            int head = atomic_load_explicit(&ch->head, memory_order_acquire);
            int tail = atomic_load_explicit(&ch->tail, memory_order_relaxed);
            if (((head - tail - 1) & QUEUE_MASK) > 0) {
                CpMsg w = { CP_WORK, 0 };
                aether_send_message(self->to, &w, sizeof w);
            }
        }
        atomic_store(&self->flooding, 0);
    } else if (m.type == CP_HOLD) {
        CpMsg h = { CP_WORK, 0 };
        aether_send_message(self->to, &h, sizeof h);
        atomic_store(&self->held, 1);
    } else if (self->cost_us) {
        uint64_t until = aether_now_ns() + (uint64_t)self->cost_us * 1000ULL;
        while (aether_now_ns() < until) {}
    }
    atomic_fetch_add(&self->got, 1);
    atomic_store_explicit(&self->active, self->mailbox.count > 0, memory_order_relaxed);
}

static CpActor* cp_actor(void) {
    CpActor* a = calloc(1, sizeof(CpActor));
    static int next_id = 9400;
    a->id = next_id++;
    a->step = (void (*)(void*))cp_step;
    atomic_init(&a->assigned_core, -1);
    atomic_init(&a->migrate_to, -1);
    atomic_init(&a->reply_slot, NULL);
    atomic_flag_clear_explicit(&a->step_lock, memory_order_relaxed);
    mailbox_init(&a->mailbox);
    return a;
}

static int cp_wait(atomic_int* v, int want, int limit_ms) {
    uint64_t until = aether_now_ns() + (uint64_t)limit_ms * 1000000ULL;
    while (atomic_load(v) < want && aether_now_ns() < until) cp_sleep_ms(1);
    return atomic_load(v) >= want;
}

TEST_CATEGORY(channel_pass_reaches_main_channel_under_flood, TEST_CATEGORY_RUNTIME) {
    scheduler_init(2);
    CpActor* flooder = cp_actor();
    CpActor* anchor = cp_actor();
    CpActor* sink = cp_actor();
    CpActor* mark = cp_actor();
    flooder->to = (ActorBase*)sink;
    sink->to = (ActorBase*)anchor;
    sink->cost_us = 50;
    scheduler_register_actor((ActorBase*)flooder, 0);
    scheduler_start();

    /* The flooder steps; the rest are placed around the core it steps on
     * (above); the sink sends core 0 its message; the flood begins. */
    CpMsg go = { CP_FLOOD, 0 };
    aether_send_message(flooder, &go, sizeof go);
    int stepped = cp_wait(&flooder->stepping, 1, 3000);
    int fc = atomic_load(&flooder->assigned_core);
    int placed = stepped && (fc == 0 || fc == 1);
    int oc = 1 - fc;
    int flooding = 0, full = 0, arrived = 0, still_flooding = 0, sink_core = -1;
    long took_ms = 0;
    if (placed) {
        scheduler_register_actor((ActorBase*)anchor, fc);
        scheduler_register_actor((ActorBase*)sink, oc);
        scheduler_register_actor((ActorBase*)mark, oc);
        LockFreeQueue* ch = &schedulers[oc].from_queues[fc];
        flooder->ch = ch;
        flooder->sink_core = oc;
        CpMsg hold = { CP_HOLD, 0 };
        aether_send_message(sink, &hold, sizeof hold);
        flooding = cp_wait(&flooder->flooding, 1, 3000);
        /* The flood is under way once core 1 has taken from it and the
         * channel still holds more than a pass takes. */
        uint64_t until = aether_now_ns() + 3000ULL * 1000000ULL;
        while ((atomic_load(&sink->got) < 64 || queue_size(ch) < SCHEDULER_DRAIN_BATCH + 64) &&
               aether_now_ns() < until)
            cp_sleep_ms(1);
        full = queue_size(ch) >= SCHEDULER_DRAIN_BATCH + 64;

        CpMsg m = { CP_MARK, 0 };
        aether_send_message(mark, &m, sizeof m);
        uint64_t t0 = aether_now_ns();
        arrived = cp_wait(&mark->got, 1, 2000);
        took_ms = (long)((aether_now_ns() - t0) / 1000000ULL);
        still_flooding = atomic_load(&flooder->flooding);
        sink_core = atomic_load(&sink->assigned_core);
    }

    atomic_store(&flooder->stop, 1);
    if (placed) cp_wait(&mark->got, 1, 5000);
    scheduler_shutdown();
    scheduler_cleanup();

    ASSERT_TRUE(placed);            // the flooder stepped, on one of the two cores
    ASSERT_TRUE(flooding);
    ASSERT_TRUE(full);
    ASSERT_EQ(oc, sink_core);       // the flood stayed a channel's, core 0 to core 1
    ASSERT_TRUE(still_flooding);    // and lasted until the mark was looked for
    if (!arrived) printf("    main's message waited %ld ms behind the flood\n", took_ms);
    ASSERT_TRUE(arrived);
    free(flooder);
    free(anchor);
    free(sink);
    free(mark);
}
