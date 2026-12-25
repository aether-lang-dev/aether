"""Diagnostic only. Record successful moves between updates, outside the counter loop."""
import gzip
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile

HOOK = r'''
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int count, src, dst, baseline, decision, transfer, stepping, snapshot;
    const char *reason;
    unsigned long long ask, decision_load, before_move, queues;
} Transfer;
typedef struct {
    _Atomic(Counter *) who;
    int reads, n, initial;
    Transfer events[8192];
} History;
static History history[8];

static History *history_of(ActorBase *a) {
    for (int k=0; k<8; ++k) {
        Counter *who = atomic_load_explicit(&history[k].who, memory_order_acquire);
        if (who && &who->_aether_base == a) return &history[k];
    }
    abort();
}

// Both this hook and the read handler run with the actor's step lock held.
extern int trace_stepping(void);
extern int trace_snapshot(void);
extern unsigned long long trace_load(int index);
// The eight counter actors live for the life of this process. A sample
// is a sequence of atomic reads, not a synchronized snapshot.
unsigned long long pending_keys(void) {
    unsigned long long bits = 0;
    for (int k=0; k<8; ++k) {
        Counter *who = atomic_load_explicit(&history[k].who, memory_order_acquire);
        if (!who) return 0;
        ActorBase *a = &who->_aether_base;
        int cpu = atomic_load_explicit(&a->assigned_core, memory_order_acquire);
        int n = atomic_load_explicit(&a->mailbox_pending, memory_order_relaxed);
        if (cpu < 0 || cpu > 1 || n < 0 || n > 2) abort();
        bits |= (unsigned long long)(cpu * 4 + n) << (3*k);
    }
    return bits | (1ULL << 63);
}
extern void trace_activity(int core, int entering);
void record_transfer(ActorBase *a, int src, int dst, const char *reason,
                     int baseline, int decision, int transfer) {
    History *h = history_of(a);
    if (h->n >= 8192) abort();
    Counter *self = (Counter *)a;
    h->events[h->n++] = (Transfer){AETHER_STATE_LOAD(self->count),src,dst,baseline,decision,transfer,trace_stepping(),trace_snapshot(),reason,
        trace_load(0),trace_load(1),trace_load(2),trace_load(3)};
}

static void record_read(Counter *self) {
    History *h = history_of(&self->_aether_base);
    int core = atomic_load_explicit(&self->_aether_base.assigned_core, memory_order_acquire);
    if (++h->reads == 1) h->initial = core;
    if (h->reads < 3) {
        if (AETHER_STATE_LOAD(self->count) || h->initial != core || h->n) abort();
        return;
    }
    if (h->reads != 3) abort();
    int key = (int)(h - history);
    char name[32];
    snprintf(name,sizeof(name),"moves-%d.txt",key);
    FILE *f = fopen(name,"wb");
    if (!f) abort();
    fprintf(f,"%d %d %d %d %d\n",key,h->initial,core,AETHER_STATE_LOAD(self->count),h->n);
    for (int i=0; i<h->n; ++i) {
        Transfer t = h->events[i];
        fprintf(f,"%d %d %d %s_x%d_i%d_w%d_s%d_p%d_d%d_t%d %llu %llu %llu %llu\n",t.count,t.src,t.dst,t.reason,
                t.snapshot & 3,(t.snapshot >> 2) & 1,t.snapshot >> 3,t.stepping,
                t.baseline,t.decision,t.transfer,t.ask,t.decision_load,t.before_move,t.queues);
    }
    if (fclose(f)) abort();
}
'''

def once(s, token, repl):
    assert s.count(token) == 1, token
    return s.replace(token, repl)

ACTIVITY = r"""
// Only for the diagnostic with exactly two scheduler threads. The logical phase
// is odd while a counter handler runs. Each core writes its own line.
typedef struct {
    _Alignas(64) atomic_int phase;
    atomic_int baseline;
    _Atomic unsigned long long ask_load;
} TraceActivity;
static TraceActivity trace_cores[2];
static AETHER_TLS int trace_base, trace_decision;

// The serving bit and the handler phase are sampled separately. A scheduler
// can enter or leave a step between samples. Only ready_share uses this bit.
static AETHER_TLS int observed_step, trace_path, snapshot;
int trace_snapshot(void) { return snapshot; }
int trace_stepping(void) { return observed_step; }
extern unsigned long long pending_keys(void);
static AETHER_TLS unsigned long long loads[4];
unsigned long long trace_load(int index) { return loads[index]; }
static unsigned long long sample_load(void) {
    unsigned long long bits = pending_keys();
    if (!bits) return 0;
    for (int i=0; i<2; ++i) {
        int n = atomic_load_explicit(&schedulers[i].actor_count, memory_order_relaxed);
        int r = atomic_load_explicit(&schedulers[i].runnable, memory_order_relaxed);
        if (n < 0 || n > 255 || r < 0 || r > 2047) abort();
        bits |= (unsigned long long)(n | (r << 8)) << (24 + i*19);
    }
    return bits;
}

static int sample_activity(int core) {
    if (num_cores != 2 || core < 0 || core > 1) abort();
    return atomic_load_explicit(&trace_cores[core].phase, memory_order_relaxed);
}

static int sample_phase(int core) { return sample_activity(core) >> 2; }

void trace_activity(int core, int entering) {
    if (core != t_core) abort();
    // Store path and phase together so we cannot pair different handlers.
    int site = entering ? (trace_path ? trace_path : 3) : 0;
    int phase = sample_phase(core);
    if ((phase & 1) == entering) abort();
    atomic_store_explicit(&trace_cores[core].phase, ((phase + 1) << 2) | site, memory_order_relaxed);
}
"""


def mark_waits(s):
    # Only one possible requester per donor. Publish the baseline before
    # the CAS. Copy it before clearing the slot so a second ask cannot
    # replace the first baseline while an actor is in transit.
    token = "atomic_compare_exchange_strong_explicit(&victim->steal_ask"
    begin = s.index(token)
    end = s.index(");", begin) + 2
    cas = s[begin:end]
    s = once(s, cas, """int base = sample_phase(sched->core_id);
                    if (base & 1) abort();
                    atomic_store_explicit(&trace_cores[sched->core_id].ask_load, sample_load(), memory_order_relaxed);
                    atomic_store_explicit(&trace_cores[sched->core_id].baseline, base, memory_order_relaxed);
                    """ + once(cas, "memory_order_relaxed,", "memory_order_release,"))
    token = "    int thief = atomic_exchange_explicit(&sched->steal_ask"
    s = once(s, token, """    int peer = atomic_load_explicit(&sched->steal_ask, memory_order_acquire) - 1;
    if (peer != 1 - sched->core_id) abort();
    loads[0] = atomic_load_explicit(&trace_cores[peer].ask_load, memory_order_relaxed);
    trace_base = atomic_load_explicit(&trace_cores[peer].baseline, memory_order_relaxed);
    trace_decision = sample_phase(peer);
""" + token)
    # Only ready_share consumes steal_ask. An observed request is the same
    # request until the exchange, even if a second core asks immediately after.
    token = 'static int ready_share(Scheduler* sched) {'
    s = once(s, token, 'static AETHER_TLS int seen_empty, seen_idle;\n' + token)
    token = '    runnable_publish(sched, sched->ready_count);'
    s = once(s, token, token + '''
    if (!sched->ready_count && atomic_load_explicit(&sched->steal_ask, memory_order_relaxed))
        seen_empty = 1;''')
    token = '            idle_count++;'
    s = once(s, token, token + '''
            if (idle_count == 1 && atomic_load_explicit(&sched->steal_ask, memory_order_relaxed))
                seen_idle = 1;''')
    token = '    int thief = atomic_exchange_explicit(&sched->steal_ask, 0, memory_order_relaxed) - 1;'
    s = once(s, token, token + '''
    loads[1] = sample_load();
    int old = seen_empty + 2 * seen_idle;
    seen_empty = seen_idle = 0;''')
    # Pair clearing the slot with the next producer's check, so the
    # producer cannot overwrite a sample before the donor copies it.
    s = once(s, token, token.replace('memory_order_relaxed', 'memory_order_release'))
    token = 'atomic_load_explicit(&victim->steal_ask, memory_order_relaxed)'
    s = once(s, token, token.replace('memory_order_relaxed', 'memory_order_acquire'))
    token = '    int give = left / 2;'
    s = once(s, token, '''    // Observe the decision without declining any transfer.
    Scheduler* target = &schedulers[thief];
    // Only the donor can inspect its ready lists. Both incoming queue
    // lengths are approximate and use atomic indices, even on the peer.
    unsigned long long here = (unsigned)queue_size(&sched->from_queues[MAX_CORES]);
    unsigned long long there = (unsigned)queue_size(&target->from_queues[MAX_CORES]);
    if (left > 65535 || (unsigned)sched->ready_count > 65535 || here > 32767 || there > 32767) abort();
    loads[3] = (1ULL << 63) | (unsigned)left | ((unsigned long long)sched->ready_count << 16)
             | (here << 32) | (there << 47);
    observed_step = atomic_load_explicit(&target->serving, memory_order_relaxed) & 1;
    int point = sample_activity(thief);
    int idle = atomic_load_explicit(&target->idle_cycles, memory_order_relaxed) != 0;
    snapshot = ((point >> 2) << 3) | (idle << 2) | (point & 3);
    int busy = atomic_load_explicit(&schedulers[thief].runnable, memory_order_relaxed) >= 2;
    static const char *labels[4][2] = {
        {"ready_share_new", "ready_share_new_busy"},
        {"ready_share_empty", "ready_share_empty_busy"},
        {"ready_share_idle", "ready_share_idle_busy"},
        {"ready_share_both", "ready_share_both_busy"}
    };
''' + token)
    token = 'r = move_actor(sched, e.actor, thief, e.slot, 0);'
    return once(s, token, 'loads[2] = sample_load();\n                r = traced_move_actor(labels[old][busy], sched, e.actor, thief, e.slot, 0);')


def check_marks(s):
    # An ask that could not be served still consumes the observed marks.
    begin = s.index('static int ready_share(Scheduler* sched) {')
    end = s.index('static int ready_pass(Scheduler* sched) {',begin)
    assert '&victim->steal_ask, memory_order_acquire)' in s
    assert '&sched->steal_ask, 0, memory_order_release)' in s
    assert s.count("trace_cores[sched->core_id].baseline, base,") == 1
    assert "sample_phase(dst));" in s
    assert s.count('ask_load, sample_load(),') == 1
    assert s.count('pending_keys();') == 1
    assert s.index('ask_load, sample_load(),') < s.index('atomic_compare_exchange_strong_explicit(&victim->steal_ask')
    order = ['memory_order_acquire', 'loads[0] = atomic_load_explicit', 'trace_base =', 'trace_decision = sample_phase(peer);',
             'atomic_exchange_explicit(&sched->steal_ask', 'loads[1] = sample_load();', 'int old = seen_empty + 2 * seen_idle;',
             'seen_empty = seen_idle = 0;', 'if (thief < 0',
             'queue_size(&sched->from_queues[MAX_CORES])','queue_size(&target->from_queues[MAX_CORES])','loads[3] =',
             'observed_step = atomic_load_explicit(&target->serving, memory_order_relaxed) & 1;',
             'int busy =', 'loads[2] = sample_load();', 'traced_move_actor(labels[old][busy]']
    offsets = [s.index(item,begin,end) for item in order]
    assert offsets == sorted(offsets)
    assert s.count('seen_empty = 1;')==s.count('seen_idle = 1;')==1
    assert s.count('atomic_exchange_explicit(&sched->steal_ask')==1
    assert s.count('ready_share_')==8

def build(folder):
    s = Path('runtime/scheduler/multicore_scheduler.c').read_text(encoding='utf8')
    token = 'static int move_actor(Scheduler* sched, ActorBase* actor, int dst, int slot_hint, int onto_waiter) {'
    s = once(s, token, ACTIVITY + '''extern void record_transfer(ActorBase *, int, int, const char *, int, int, int);
#define move_actor(...) traced_move_actor(__func__, __VA_ARGS__)
static int traced_move_actor(const char *reason, Scheduler* sched, ActorBase* actor, int dst, int slot_hint, int onto_waiter) {''')
    token = '            move_end(actor);\n            moved = 1;'
    s = once(s, token, token + '\n            record_transfer(actor, sched->core_id, dst, reason, trace_base, trace_decision, sample_phase(dst));')
    # Mark only the two observed dispatch sites. Preserve other paths as 3.
    for path, call in enumerate(('aether_step_safe_run(actor, 0, drain_steps_again, sched, 64 - steps)',
                                 'aether_step_safe(actor)'), 1):
        token = 'int took = ' + call + ';'
        s = once(s, token, f'trace_path = {path};\n            {token}\n            trace_path = 0;')
    s = mark_waits(s)
    check_marks(s)
    for token in ('trace_decision = sample_phase(peer);', 'trace_base =',
                  'trace_cores[sched->core_id].baseline, base,', 'sample_phase(dst));',
                  'seen_empty = seen_idle = 0;', 'seen_empty = 1;', 'seen_idle = 1;',
                  'ask_load, sample_load(),', 'loads[0] = atomic_load_explicit',
                  'loads[1] = sample_load();', 'loads[2] = sample_load();', 'pending_keys();',
             'queue_size(&sched->from_queues[MAX_CORES])','queue_size(&target->from_queues[MAX_CORES])','loads[3] =',
                  '&target->serving', '&victim->steal_ask, memory_order_acquire)',
                  '&sched->steal_ask, 0, memory_order_release)',
                  'traced_move_actor(labels[old][busy]'):
        try:
            check_marks(once(s,token,''))
        except (AssertionError,ValueError):
            continue
        raise AssertionError('missed removed mark: ' + token)
    print('PASS request marks and nineteen mutations')
    (folder/'scheduler.c').write_text(s,encoding='utf8')
    c = (folder/'counter.c').read_text(encoding='utf8')
    token = 'static AETHER_HOT void Counter_handle_Update(Counter* self, void* _msg_data) {'
    c = once(c, token, HOOK + '\n' + token)
    token = '    intptr_t add = _pattern->add;'
    c = once(c, token, token + """
    int trace_core = atomic_load_explicit(&self->_aether_base.assigned_core, memory_order_acquire);
    trace_activity(trace_core, 1);
    if (!add) record_read(self);""")
    start = c.index('    trace_activity(trace_core, 1);')
    end = c.index('\n}', start)
    assert c[start:end].count("scheduler_reply_owned(") == 1
    assert 'return ' not in c[start:end]
    c = c[:end] + '\n    trace_activity(trace_core, 0);' + c[end:]
    token = ' = spawn_Counter(-1));'
    c = once(c, token, token + '\n    atomic_store_explicit(&history[i].who, app->workers[i], memory_order_release);')
    (folder/'counter-traced.c').write_text(c,encoding='utf8')

def activity(reason):
    label, p, d, t = reason.rsplit('_', 3)
    assert p.startswith('p') and d.startswith('d') and t.startswith('t')
    base, decision, transfer = int(p[1:]), int(d[1:]), int(t[1:])
    if not label.startswith('ready_share_'):
        return None
    _, path, idle, when, step = label.rsplit('_', 4)
    assert step in ('s0','s1') and idle in ('i0','i1')
    assert path in ('x0','x1','x2','x3') and when.startswith('w')
    point = int(when[1:])
    assert decision <= point <= transfer and (point % 2 == 1) == (path != 'x0')
    assert 0 <= base <= decision <= transfer and base % 2 == 0
    return decision - base, transfer - base


def unpack(value):
    assert 1 << 63 <= value < (1 << 63) + (1 << 62)
    owner = [(value >> (k*3 + 2)) & 1 for k in range(8)]
    queued = [(value >> (k*3)) & 3 for k in range(8)]
    actors = [(value >> (24 + i*19)) & 255 for i in range(2)]
    runnable = [(value >> (32 + i*19)) & 2047 for i in range(2)]
    assert max(queued) <= 2 and max(actors) <= 8 and 1 not in runnable
    return owner, queued, actors, runnable


def queue_fields(value):
    assert 1 << 63 <= value < (1 << 63) + (1 << 62)
    left = value & 65535
    assert left >= 2
    return left, (value >> 16) & 65535, (value >> 32) & 32767, (value >> 47) & 32767

def decode(text, key, expected):
    header,*lines = text.splitlines()
    k,initial,final,total,n = map(int,header.split())
    assert k == key and total == expected and 0 <= n <= 8192 and n == len(lines)
    assert initial in (0,1)
    events, loads = [], []
    core = initial
    previous = 0
    for line in lines:
        count,src,dst,reason,ask,decision,before,queues = line.split()
        sample = list(map(int,(ask,decision,before,queues)))
        if reason.startswith('ready_share_'):
            queue_fields(sample[3])
            for value in sample[:3]:
                unpack(value)
            owner,queued,_,_ = unpack(sample[2])
            assert owner[key] == int(src) and queued[key] > 0
            loads.append(sample)
        else:
            loads.append(None)
        count,src,dst = map(int,(count,src,dst))
        assert previous <= count <= total and src == core and dst == 1-src
        assert reason.isidentifier() and reason.isascii()
        activity(reason)
        events.append([count,src,dst,reason])
        previous,core = count,dst
    assert core == final
    return dict(initial=initial,final=final,total=total,moves=events,loads=loads)

def placements(h):
    # A move at count N happens after write N, before N+1. Consecutive
    # moves may occur without an intervening write.
    pos = [None]
    core = h['initial']
    for count,src,dst,_ in h['moves']:
        assert core == src and count >= len(pos)-1
        pos.extend([src]*(count-len(pos)+1))
        core = dst
    assert core == h['final']
    pos.extend([core]*(h['total']+1-len(pos)))
    return pos

def tests():
    assert activity('ready_share_new_x0_i1_w6_s0_p6_d6_t6') == (0, 0)
    assert activity('ready_share_idle_x2_i0_w7_s1_p6_d7_t8') == (1, 2)
    assert activity('ready_share_both_x1_i1_w9_s0_p6_d8_t9') == (2, 3)
    for bad in ('p5_d7_t8', 'p6_d5_t8', 'p6_d9_t8', 'p6_d8_m8'):
        try:
            activity('ready_share_both_x0_i0_w8_s0_' + bad)
        except (AssertionError, ValueError):
            continue
        raise AssertionError(bad)
    text = '3 1 0 4 3\n0 1 0 ready_share\n2 0 1 ready_share\n2 1 0 ready_share'
    text = text.replace('ready_share', 'ready_share_new_x1_i0_w1_s0_p0_d1_t2')
    queues = (1<<63) | (13<<47) | (7<<32) | (5<<16) | 3
    assert queue_fields(queues) == (3,5,7,13)
    def fixture(core):
        q = (1<<63) | (4<<24) | (4<<43) | (2<<32) | (3<<51) | ((core*4+2)<<9)
        return f' {q} {q} {q} {queues}'
    text = '\n'.join(line if not i else line + fixture(int(line.split()[1]))
                     for i,line in enumerate(text.splitlines()))
    assert placements(decode(text,3,4))[1:5] == [0,0,0,0]
    example = '1 0 1 4 1\n2 0 1 ready_share_new_x0_i0_w0_s0_p0_d0_t0'
    q = (1<<63) | (3<<24) | (5<<43) | (2<<32) | (3<<51) | (2<<3) | 5
    assert unpack(q) == ([1]+[0]*7,[1,2]+[0]*6,[3,5],[2,3])
    assert placements(decode(example+f' {q} {q} {q} {queues}',1,4))[1:5] == [0,0,1,1]
    for bad in (3,1<<63,(1<<63)+1,queues|(1<<62),queues|(1<<64)):
        try:
            decode(example+f' {q} {q} {q} {bad}',1,4)
        except AssertionError:
            continue
        raise AssertionError(bad)
    for bad in (0,q|(1<<62),q|2,q^(4<<3),q^(2<<3),q|(8<<24),q^(3<<32)):
        try:
            decode(example+f' {q} {q} {bad} {queues}',1,4)
        except AssertionError:
            continue
        raise AssertionError(bad)
    for old,new in [('3 1','4 1'),('0 4 3','1 4 3'),('0 4 3','0 5 3'),('0 4 3','0 4 2'),
                    ('0 1 0','0 1 1'),('0 1 0','0 0 1'),('2 0 1','3 0 1'),('2 1 0','5 1 0'),
                    ('ready_share','?'),('_s0_', '_s2_'),('_s0_', '_'), ('_x1_', '_x4_'),
                    ('_x1_', '_x0_'), ('_w1_', '_w2_'), ('_w1_', '_w3_'), ('_i0_', '_i2_')]:
        try:
            decode(text.replace(old,new),3,4)
        except (AssertionError,ValueError):
            continue
        raise AssertionError((old,new))
    print('PASS transfer sequence boundaries and 28 corruptions')

def verify(record, histories, steps, waves):
    import compare
    a,b = 1,0
    for i in range(steps):
        a,b = a*31%65521,(b*31+i)%65521
    assert len(record['rows']) == waves+4 and len(histories)==8
    compare.check_observations(record,steps,a,b,'move trace')
    assert [x['total'] for x in histories] == [int(t[1].split(':')[0]) for t in record['totals']]
    assert record['summary']['accepted']+record['summary']['rejected'] == 17*waves
    assert all(len(batch)==16 for batch,_ in record['rows'])
    positions = [placements(h) for h in histories]
    for batch,probe in record['rows']:
        for key,status,body,*_ in batch+[probe]:
            if status==200:
                assert positions[key][int(body.split(':')[0])] in (0,1)

def collect(folder, smoke):
    import run
    exe = folder/('traced.exe' if os.name=='nt' else 'traced')
    parent = run.psutil.Process()
    available = sorted(parent.cpu_affinity())
    assert len(available)>=4 and run.CLIENTS==16 and run.CLIENT_GC=='before_server'
    cores,client = available[:2],available[2:4]
    parent.cpu_affinity(client)
    waves = 2 if smoke else 1200
    cases = [(150000 if i%6 else 0,'spread') for i in range(1,37)]
    if smoke: cases = [(s,m) for s in (0,150000) for m in ('hot','spread')]
    def background():
        sample=run.psutil.cpu_percent(interval=1,percpu=True)
        return [sample[i] for i in cores+client]
    meta=dict(diagnostic=True,cores=cores,client=client,waves=waves,initial_workers=None,
              sha256=hashlib.sha256(exe.read_bytes()).hexdigest(),cases=cases)
    if not smoke: meta['before']=background()
    target=folder/('smoke.jsonl.gz' if smoke else 'moves.jsonl.gz')
    with gzip.open(target,'wt') as out:
        print(json.dumps(meta),file=out)
        for n,(steps,mode) in enumerate(cases,1):
            with tempfile.TemporaryDirectory(dir=folder) as td:
                old=Path.cwd()
                try:
                    os.chdir(td)
                    record = run.run(exe,cores,mode,waves,None,steps)
                    record['mode']=mode
                    histories=[decode(Path(f'moves-{k}.txt').read_text(),k,int(r[1].split(':')[0]))
                               for k,r in enumerate(record['totals'])]
                finally:
                    os.chdir(old)
            verify(record,histories,steps,waves)
            print(json.dumps(dict(n=n,steps=steps,record=record,history=histories),
                             separators=(',',':')),file=out,flush=True)
            print(n,mode,steps,'transfers',sum(len(h['moves']) for h in histories),flush=True)
        print(json.dumps(dict(complete=len(cases),after=[] if smoke else background())),file=out)

if __name__=='__main__':
    assert __debug__
    tests()
    if len(sys.argv)>1:
        action,path=sys.argv[1:]
        folder=Path(path).resolve()
        if action=='build': build(folder)
        elif action=='smoke': collect(folder,True)
        elif action=='trace' and sys.platform=='linux': collect(folder,False)
        else: raise ValueError(action)
