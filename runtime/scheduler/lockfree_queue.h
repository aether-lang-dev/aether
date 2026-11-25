#ifndef LOCKFREE_QUEUE_H
#define LOCKFREE_QUEUE_H

#include <stdatomic.h>
#include <stdlib.h>
#include "../actors/actor_state_machine.h"

// Per-direction queue size per sender→receiver SPSC channel.
// With MAX_CORES+1 channels per receiver, total capacity per core = 17×1024 = 17408.
// Overflow beyond this goes to TLS deferred buffers (no deadlock).
// 1024 balances throughput vs memory: each queue = 1024 × 56 = 57 KB.
#ifndef QUEUE_SIZE  // overridable with -D; must be a power of two
#define QUEUE_SIZE 1024  // Slots per sender→receiver SPSC channel
#endif
#define QUEUE_MASK (QUEUE_SIZE - 1)

typedef struct {
    void* actor;
    Message msg;
} QueueItem;

// Cache-line aligned to prevent false sharing between cores.
// `head` is what the consumer gives back: the slots from tail up to it are
// the producer's to fill. `next` is the first item the consumer has not
// taken; head is at it or behind it. Every consumer function reads next, so
// an item taken is never seen again, and so does queue_size, so a taken
// item is out of the queue for every thread that asks (a core's look at
// whether what it sent has arrived, #3240, among them). Most consumer
// functions give the slots back at once (head = next). A run the core
// delivers from the slots into a mailbox gives them back at its end
// (queue_deliver_run, queue_give_back, #3867): with a step between two of
// its parts, given back each time, the head's line went to a producer
// spinning on a full channel and back for every few messages. So next has a
// line of its own too: beside head, each store of it took the line from that
// producer the same way. Only the consumer writes it.
typedef struct {
    atomic_int head;
    char padding1[60];  // Pad to 64 bytes
    atomic_int tail;
    char padding2[60];  // Pad to 64 bytes
    atomic_int next;
    char padding3[60];  // Pad to 64 bytes
    QueueItem items[QUEUE_SIZE];
} AETHER_ALIGNED(64) LockFreeQueue;

static inline void queue_init(LockFreeQueue* q) {
    atomic_store(&q->head, 0);
    atomic_store(&q->next, 0);
    atomic_store(&q->tail, 0);
}

// The consumer's own index: its last store is what it reads.
static inline int queue_next(LockFreeQueue* q) {
    return atomic_load_explicit(&q->next, memory_order_relaxed);
}

// Taken up to `next`. Release: what was read from the slots is read before
// a thread that acquires next could see them gone.
static inline void queue_take_to(LockFreeQueue* q, int next) {
    atomic_store_explicit(&q->next, next, memory_order_release);
}

// The slots of every item taken, back to the producer.
static inline void queue_give_back(LockFreeQueue* q) {
    atomic_store_explicit(&q->head, queue_next(q), memory_order_release);
}

static inline int queue_enqueue(LockFreeQueue* q, void* actor, Message msg) {
    int tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    int next_tail = (tail + 1) & QUEUE_MASK;  // Fast power-of-2 masking
    int head = atomic_load_explicit(&q->head, memory_order_acquire);

    if (unlikely(next_tail == head)) {  // Full is unlikely
        return 0;
    }

    q->items[tail].actor = actor;
    q->items[tail].msg = msg;
    atomic_store_explicit(&q->tail, next_tail, memory_order_release);
    return 1;
}

static inline int queue_dequeue(LockFreeQueue* q, void** actor, Message* msg) {
    int head = queue_next(q);
    int tail = atomic_load_explicit(&q->tail, memory_order_acquire);

    if (unlikely(head == tail)) {  // Empty is unlikely
        return 0;
    }

    *actor = q->items[head].actor;
    *msg = q->items[head].msg;
    queue_take_to(q, (head + 1) & QUEUE_MASK);  // Fast power-of-2 masking
    queue_give_back(q);
    return 1;
}

// Batch enqueue - reduces atomic operations from N to 1
// Returns number of messages actually enqueued (partial enqueue if queue is near full)
static inline int queue_enqueue_batch(LockFreeQueue* q, void** actors, Message* msgs, int count) {
    int tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    int head = atomic_load_explicit(&q->head, memory_order_acquire);

    int space = (head - tail - 1) & QUEUE_MASK;
    if (unlikely(space == 0)) return 0;

    // Enqueue as many as fit — partial batch is better than dropping the whole batch
    int to_enqueue = count < space ? count : space;

    for (int i = 0; i < to_enqueue; i++) {
        q->items[tail].actor = actors[i];
        q->items[tail].msg = msgs[i];
        tail = (tail + 1) & QUEUE_MASK;
    }

    // Single atomic update for entire batch
    atomic_store_explicit(&q->tail, tail, memory_order_release);
    return to_enqueue;
}

// Batch dequeue - reduces atomic operations from N to 1
static inline int queue_dequeue_batch(LockFreeQueue* q, void** actors, Message* msgs, int max_count) {
    int head = queue_next(q);
    int tail = atomic_load_explicit(&q->tail, memory_order_acquire);

    int available = (tail - head) & QUEUE_MASK;
    if (unlikely(available == 0)) {
        return 0;  // Empty
    }

    int count = available < max_count ? available : max_count;

    // Copy batch from queue
    for (int i = 0; i < count; i++) {
        actors[i] = q->items[head].actor;
        msgs[i] = q->items[head].msg;
        head = (head + 1) & QUEUE_MASK;
    }

    // Single atomic update for entire batch
    queue_take_to(q, head);
    queue_give_back(q);
    return count;
}

// The producer's tail, read by the consumer: the end of what the queue holds
// now. Acquire: the items before it are read after their writes.
static inline int queue_tail(LockFreeQueue* q) {
    return atomic_load_explicit(&q->tail, memory_order_acquire);
}

// How many of the items before `end`, a tail the consumer read
// (queue_tail), it has not taken yet: what the queue held then, less what was
// taken since. 0 once next is at end or past it (a relief can take past it,
// #3197). Past it, end - next wraps to more than the queue holds now: what
// came in since end was read is less than a queue, so tail - end is too.
static inline int queue_left_before(LockFreeQueue* q, int end) {
    int next = queue_next(q);
    int left = (end - next) & QUEUE_MASK;
    int held = (atomic_load_explicit(&q->tail, memory_order_relaxed) - next) & QUEUE_MASK;
    return left <= held ? left : 0;
}

// The consumer's next item if it is before `end`, else NULL.
static inline QueueItem* queue_peek_before(LockFreeQueue* q, int end) {
    return queue_left_before(q, end) > 0 ? &q->items[queue_next(q)] : NULL;
}

// The consumer's run of `actor`'s items at the front of the queue, of those
// before `end` (queue_left_before), as many as follow one another for it (at
// most `max`, and what `mbox` has room for), copied from their slots
// straight into the mailbox in their order and taken (#3867). Their slots
// stay the consumer's until queue_give_back. 0 when the next item is another
// actor's, none is left before end or the mailbox is full. A full mailbox is
// looked at first, before the producer's tail: the run that filled it asks
// again at once (deliver_from_channel), and that ask read the tail, a line
// the producer writes, for nothing.
static inline int queue_deliver_run(LockFreeQueue* q, const void* actor, Mailbox* mbox, int max, int end) {
    int room = MAILBOX_SIZE - atomic_load_explicit(&mbox->count, memory_order_relaxed);
    if (room <= 0) return 0;
    int head = queue_next(q);
    int n = queue_left_before(q, end);
    if (n > max) n = max;
    if (n > room) n = room;
    int k = 0;
    while (k < n && q->items[(head + k) & QUEUE_MASK].actor == actor) k++;
    if (k == 0) return 0;
    int before_wrap = QUEUE_SIZE - head;
    int first = k < before_wrap ? k : before_wrap;
    mailbox_send_strided(mbox, &q->items[head].msg, sizeof(QueueItem), first);
    if (k > first) mailbox_send_strided(mbox, &q->items[0].msg, sizeof(QueueItem), k - first);
    queue_take_to(q, (head + k) & QUEUE_MASK);
    return k;
}

// The next item, left in the queue for the consumer to look at first; NULL
// when the queue is empty. queue_pop() takes it (#3197).
static inline QueueItem* queue_peek(LockFreeQueue* q) {
    int head = queue_next(q);
    int tail = atomic_load_explicit(&q->tail, memory_order_acquire);
    return head == tail ? NULL : &q->items[head];
}

static inline void queue_pop(LockFreeQueue* q) {
    queue_take_to(q, (queue_next(q) + 1) & QUEUE_MASK);
    queue_give_back(q);
}

// Get current queue size (approximate - may change between read of next/tail):
// what the consumer has not taken, read from any thread.
static inline int queue_size(LockFreeQueue* q) {
    int head = atomic_load_explicit(&q->next, memory_order_relaxed);
    int tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    return (tail - head) & QUEUE_MASK;
}

#endif
