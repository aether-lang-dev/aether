"""Separate instrumented builds. Never use these for throughput comparisons."""
from pathlib import Path
import sys

C = r'''
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
typedef struct {
    long long entry, before, after, ready, io[12];
    int key, kind, status;
    long long queued, picked, route[7];
    int worker, origin, admitted, target;
    long long wake_begin, wake_end;
} Event;

static Event events[8192];
static _Atomic unsigned allocated, completed, reads;
static _Thread_local Event *current_event;

static long long stamp(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (long long)t.tv_sec * 1000000000 + t.tv_nsec;
}
// origin 1 is a new connection, 2 is a resume, 3 is another
// request served by the same worker without a return to the queue.
static _Atomic long long started[64];
static _Atomic unsigned workers;
static _Thread_local unsigned worker_id;
static _Thread_local long long enqueued, dequeued;
static _Thread_local int origin;
long long trace_clock(void) { return stamp(); }
void trace_start(void) {
    worker_id = atomic_fetch_add(&workers, 1);
    if (worker_id >= 64) abort();
    atomic_store(&started[worker_id], stamp());
}
void trace_pick(long long queued, int resumed) {
    enqueued = queued;
    dequeued = stamp();
    origin = resumed ? 2 : 1;
}
// HTTP/1.1 diagnostic only. Each worker serves a single request at a
// time. A read returning idle or EOF never reaches trace_enter. Reset on
// every new attempt, including after a parked connection is resumed.
static _Thread_local long long io[12];
void trace_read_stage(int stage) {
    if (stage == 0) {
        for (int j=0; j<12; j++) io[j]=0;
    }
    if (stage<0 || stage>=6 || io[stage]) abort();
    io[stage]=stamp();
#ifdef __linux__
    struct timespec t;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) abort();
    io[6+stage]=(long long)t.tv_sec*1000000000+t.tv_nsec;
#endif
}
static void trace_enter(void) {
    unsigned i = atomic_fetch_add(&allocated, 1);
    if (i >= 8192 || current_event) abort();
    current_event = &events[i];
    trace_read_stage(5);
    current_event->entry = io[5];
    for (int j=0; j<12; j++) current_event->io[j]=io[j];
    current_event->worker = worker_id;
    current_event->queued = enqueued;
    current_event->picked = dequeued;
    current_event->origin = origin;
    origin = 3;
}
void trace_wake(int core, int phase) {
    Event *e = current_event;
    if (!e) abort();
    if (!phase) {
        if (e->target) abort();
        e->target = core;
    } else {
        if (e->target != core) abort();
        long long *at = phase == 1 ? &e->wake_begin : &e->wake_end;
        if (*at) abort();
        *at = stamp();
    }
}
void trace_before(void) { current_event->before = stamp(); }
void trace_after(int admitted) {
    current_event->after = stamp();
    current_event->admitted = admitted;
}
// Sender writes 0..2. The consumer may see the message before 2.
unsigned trace_id(void) {
    if (!current_event) abort();
    return (unsigned)(current_event - events);
}
void trace_point(unsigned id, int phase) {
    if (id >= 8192 || phase < 0 || phase >= 7) abort();
    long long *t = &events[id].route[phase];
    if (*t) {
        if (phase == 3) return; // same message visible on a later drain pass
        abort();
    }
    *t = stamp();
}
static void trace_finish(int key, int kind, int status) {
    Event *e = current_event;
    e->ready = stamp();
    e->key = key;
    e->kind = kind;
    e->status = status;
    current_event = NULL;
    atomic_fetch_add(&completed, 1);
    if (kind || atomic_fetch_add(&reads, 1) != 23) return;
    unsigned n = atomic_load(&completed);
    if (n != atomic_load(&allocated)) abort();
    extern void save_scheduler(unsigned);
    save_scheduler(n);
    FILE *f = fopen("events.txt", "wb");
    if (!f) abort();
    for (unsigned i=0; i<n; ++i) {
        e = &events[i];
        fprintf(f, "%d %d %d %lld %lld %lld %lld\n", e->key, e->kind,
                e->status, e->entry, e->before, e->after, e->ready);
    }
    if (fclose(f)) abort();
    f = fopen("io.txt", "wb");
    if (!f) abort();
    for (unsigned i=0; i<n; i++) {
        fprintf(f, "%u", i);
        for (int k=0; k<12; k++) fprintf(f," %lld",events[i].io[k]);
        fputc(10,f);
    }
    if (fclose(f)) abort();
    f = fopen("workers.txt", "wb");
    if (!f) abort();
    unsigned nw = atomic_load(&workers);
    for (unsigned j=0; j<nw; j++)
        fprintf(f, "%lld\n", atomic_load(&started[j]));
    if (fclose(f)) abort();
    f = fopen("picks.txt", "wb");
    if (!f) abort();
    for (unsigned j=0; j<n; j++) {
        e = &events[j];
        fprintf(f, "%d %d %lld %lld %d %d %lld %lld\n", e->worker, e->origin,
                e->queued, e->picked, e->admitted, e->target, e->wake_begin, e->wake_end);
    }
    if (fclose(f)) abort();
    f = fopen("routes.txt", "wb");
    if (!f) abort();
    for (unsigned j=0; j<n; j++) {
        long long *t = events[j].route;
        fprintf(f, "%u %lld %lld %lld %lld %lld %lld %lld\n",
                j, t[0], t[1], t[2], t[3], t[4], t[5], t[6]);
    }
    if (fclose(f)) abort();
}
'''

def once(source, token, replacement):
    if source.count(token) != 1:
        raise ValueError(token)
    return source.replace(token, replacement)

def instrument(dest):
    server=Path('std/net/aether_http_server.c').read_text(encoding='utf8')
    token='    char* hdr_end = NULL;'
    server=once(server,token,'    extern void trace_read_stage(int);\n    trace_read_stage(0);\n'+token)
    token='    int header_size = (int)(hdr_end - conn->buf) + 4 - conn->read_pos;'
    server=once(server,token,'    trace_read_stage(1);\n'+token)
    # The diagnostic counter sends exactly one byte per HTTP/1.1 body.
    # It is either already present or there is a single additional read.
    token='            int n = conn_recv_body(conn, conn->buf + conn->write_pos, chunk);'
    server=once(server,token,'            trace_read_stage(2);\n'+token+'\n            trace_read_stage(3);')
    token='    HttpRequest* req = http_parse_request_n(req_start, (size_t)request_total);'
    server=once(server,token,'    trace_read_stage(4);\n'+token)
    (dest/'http-read.c').write_text(server,encoding='utf8')
    scheduler = Path('runtime/scheduler/multicore_scheduler.c').read_text(encoding='utf8')
    token = '    if (aether_mailbox_admit(actor, msg->type)) return 1;'
    scheduler = once(scheduler,token,"""    extern void trace_before(void), trace_after(int);
    trace_before();
    int admitted = aether_mailbox_admit(actor, msg->type);
    trace_after(admitted);
    if (admitted) return 1;""")
    # The only asks in this build use reply_slot_lend. Its private storage
    # carries a request index until both participants drop their references.
    token = '#include "multicore_scheduler.h"'
    scheduler = once(scheduler,token,token+"""
typedef struct { ActorReplySlot base; unsigned id; } TraceSlot;
extern unsigned trace_id(void);
extern void trace_point(unsigned, int);
// Diagnostic-only scheduler accounting. Index by request, never expose a pointer.
// Queue observation precedes delivery. Signal completion is still protected
// by the reply mutex. Both samples are complete before the client returns.
#ifdef __linux__
#include <sys/resource.h>
#endif
extern long long trace_clock(void);
static _Thread_local int trace_core, trace_sending;
extern void trace_wake(int, int);
static long long thread_clock_ns(void) {
#ifdef __linux__
    struct timespec t;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) abort();
    return (long long)t.tv_sec * 1000000000 + t.tv_nsec;
#else
    return 0; // local smoke checks only
#endif
}
static _Thread_local long long yields, parks, cpu_before_wait, cpu_after_wait, park_begin, park_end;
static long long snapshot[8192][2][12];
static void record_scheduler(unsigned id, int signal_done) {
    if (id >= 8192) abort();
    long long *out = snapshot[id][signal_done];
    if (out[0]) {
        if (!signal_done) return;
        abort();
    }
    out[0] = trace_clock();
    out[1] = trace_core;
#ifdef __linux__
    struct rusage ru;
    struct timespec cpu;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) ||
        getrusage(RUSAGE_THREAD, &ru)) abort();
    out[2] = (long long)cpu.tv_sec * 1000000000 + cpu.tv_nsec;
    out[3] = ru.ru_nvcsw;
    out[4] = ru.ru_nivcsw;
#endif
    out[5] = yields; out[6] = cpu_before_wait; out[7] = cpu_after_wait;
    out[8] = parks; out[9] = park_begin; out[10] = park_end;
    out[11] = trace_clock();
}
void save_scheduler(unsigned n) {
    FILE *f = fopen("scheduler.txt","wb");
    if (!f) abort();
    for (unsigned j=0; j<n; j++) {
        fprintf(f,"%u",j);
        for (int i=0; i<2; i++)
            for (int k=0; k<12; k++)
                fprintf(f," %lld",snapshot[j][i][k]);
        fputc(10,f);
    }
    if (fclose(f)) abort();
}
void trace_consumer(void *p, int phase) {
    if (!p) abort();
    unsigned id = ((TraceSlot *)p)->id;
    if (phase != 7) trace_point(id, phase);
    if (phase == 3 || phase == 7) record_scheduler(id, phase == 7);
}
""")
    scheduler = once(scheduler, 'calloc(1, sizeof(ActorReplySlot))', 'calloc(1, sizeof(TraceSlot))')
    token = '    aether_send_built(target, ask_msg);'
    scheduler = once(scheduler,token,'    ((TraceSlot *)slot)->id = trace_id();\n'+token)
    token = '        pthread_mutex_lock(&schedulers[target_core].foreign_lock);'
    scheduler = once(scheduler,token,"""        unsigned request = trace_id();
        trace_point(request, 0);
"""+token+"""
        trace_point(request, 1);""")
    token = '        pthread_mutex_unlock(&schedulers[target_core].foreign_lock);'
    scheduler = once(scheduler,token,'        trace_point(request, 2);\n'+token)
    token += '\n        sched_wake(&schedulers[target_core]);'
    scheduler = once(scheduler,token,"""        pthread_mutex_unlock(&schedulers[target_core].foreign_lock);
        trace_wake(target_core + 1, 0);
        trace_sending = 1;
        sched_wake(&schedulers[target_core]);
        trace_sending = 0;""")
    token = '        word_wake(&target->parked, 0);'
    scheduler = once(scheduler,token,"""    {
        if (trace_sending) trace_wake(target->core_id + 1, 1);
        word_wake(&target->parked, 0);
        if (trace_sending) trace_wake(target->core_id + 1, 2);
    }""")
    # Mark only the acquired snapshot, before any delivery or slot release.
    token = '                if (queue_left_before(fq, end) == 0) continue;'
    scheduler = once(scheduler,token,token+"""
                if (q == MAX_CORES) {
                    int count = queue_left_before(fq, end), head = queue_next(fq);
                    for (int j=0; j<count; ++j)
                        trace_consumer(fq->items[(head+j) & QUEUE_MASK].msg._reply_slot, 3);
                }""")
    token = '        slot->reply_ready = !slot->failed;'
    scheduler = once(scheduler,token,token+'\n        trace_consumer(slot, 6);')
    token = '    current_core_id = sched->core_id;'
    scheduler = once(scheduler,token,token+'\n    trace_core = sched->core_id + 1;')
    token = '        trace_consumer(slot, 6);\n        pthread_cond_signal(&slot->cond);'
    scheduler = once(scheduler,token,token+'\n        trace_consumer(slot, 7);')
    token = '                        word_wait(&sched->parked, 1, sleep_ms);'
    scheduler = once(scheduler,token,"""                        parks++;
                        cpu_before_wait = thread_clock_ns();
                        park_begin = trace_clock();
"""+token+"""
                        park_end = trace_clock();
                        cpu_after_wait = thread_clock_ns();""")
    token = """                if ((idle_count & (AETHER_IDLE_YIELD_PASSES - 1)) == 0)
                    aether_sched_yield();
                else"""
    scheduler = once(scheduler,token,"""                if ((idle_count & (AETHER_IDLE_YIELD_PASSES - 1)) == 0) {
                    yields++;
                    aether_sched_yield();
                } else""")
    (dest/'scheduler.c').write_text(scheduler, encoding='utf8')
    for variant in ('stock',):
        pool=(dest/(variant+'-pool.c')).read_text(encoding='utf8')
        pool=once(pool,'    int       fd;', '    long long queued;\n    int       fd;')
        token='    http_server_thread_enter(pool->server);'
        pool=once(pool,token,"""    extern void trace_start(void), trace_pick(long long, int);
    trace_start();
"""+token)
        token='    pool->queue[pool->tail] = item;'
        pool=once(pool,token,"""    extern long long trace_clock(void);
    item.queued = trace_clock();
"""+token)
        token='        atomic_fetch_add(&http_pool_busy_workers, 1);'
        pool=once(pool,token,token+'\n        trace_pick(item.queued, item.conn != NULL);')
        (dest/(variant+'-instrumented.c')).write_text(pool,encoding='utf8')
        source=(dest/(variant+'.c')).read_text(encoding='utf8')
        assert source.count('value = _ae_serial_mod_i32(')==1
        token='    aether_mailbox_took(&self->_aether_base, msg.type);'
        source=once(source,token,"""    extern void trace_consumer(void *, int);
    trace_consumer(msg._reply_slot, 4);
"""+token+"""
    trace_consumer(msg._reply_slot, 5);""")
        token='void handle(void* req, void* res, void* ud) {'
        source=once(source,token,C+'\n'+token+'\n    trace_enter();')
        token='    _tuple_string_string _tup1 = { _ask_v1,'
        source=once(source,token,'    trace_finish(key, add, _ask_st1 == AETHER_ASK_REPLIED ? 200 : _ask_st1 == AETHER_ASK_FULL ? 429 : 503);\n'+token)
        (dest/(variant+'-trace.c')).write_text(source,encoding='utf8')
if __name__=='__main__':
    assert __debug__
    instrument(Path(sys.argv[1]))
