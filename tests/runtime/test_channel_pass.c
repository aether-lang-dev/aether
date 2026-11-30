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
