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
extern int trace_declines(int core);
extern void trace_activity(int core, int entering);
void record_transfer(ActorBase *a, int src, int dst, const char *reason,
                     int baseline, int decision, int transfer) {
    History *h = history_of(a);
    if (h->n >= 8192) abort();
    Counter *self = (Counter *)a;
    h->events[h->n++] = (Transfer){AETHER_STATE_LOAD(self->count),src,dst,baseline,decision,transfer,trace_stepping(),trace_snapshot(),reason};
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
    if (key == 7) {
        FILE *counts = fopen("declines.txt","wb");
        if (!counts) abort();
        fprintf(counts,"%d %d\n",trace_declines(0),trace_declines(1));
        if (fclose(counts)) abort();
    }
    char name[32];
    snprintf(name,sizeof(name),"moves-%d.txt",key);
    FILE *f = fopen(name,"wb");
    if (!f) abort();
    fprintf(f,"%d %d %d %d %d\n",key,h->initial,core,AETHER_STATE_LOAD(self->count),h->n);
    for (int i=0; i<h->n; ++i) {
        Transfer t = h->events[i];
        fprintf(f,"%d %d %d %s_x%d_i%d_w%d_s%d_p%d_d%d_t%d\n",t.count,t.src,t.dst,t.reason,
                t.snapshot & 3,(t.snapshot >> 2) & 1,t.snapshot >> 3,t.stepping,
                t.baseline,t.decision,t.transfer);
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
} TraceActivity;
static TraceActivity trace_cores[2];
static AETHER_TLS int trace_base, trace_decision;

// The serving bit and the handler phase are sampled separately. A scheduler
// can enter or leave a step between samples. Only ready_share uses this bit.
static AETHER_TLS int observed_step, trace_path, snapshot;
int trace_snapshot(void) { return snapshot; }
static atomic_int declines[2];
int trace_stepping(void) { return observed_step; }
int trace_declines(int core) {
    return atomic_load_explicit(&declines[core], memory_order_relaxed);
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
                    atomic_store_explicit(&trace_cores[sched->core_id].baseline, base, memory_order_relaxed);
                    """ + once(cas, "memory_order_relaxed,", "memory_order_release,"))
    token = "    int thief = atomic_exchange_explicit(&sched->steal_ask"
    s = once(s, token, """    int peer = atomic_load_explicit(&sched->steal_ask, memory_order_acquire) - 1;
    if (peer != 1 - sched->core_id) abort();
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
    int old = seen_empty + 2 * seen_idle;
    seen_empty = seen_idle = 0;''')
    token = '    int give = left / 2;'
    s = once(s, token, '''    // Same sharing rule as b562e9d, applied only to this generated copy.
    Scheduler* target = &schedulers[thief];
    observed_step = atomic_load_explicit(&target->serving, memory_order_relaxed) & 1;
    int point = sample_activity(thief);
    int idle = atomic_load_explicit(&target->idle_cycles, memory_order_relaxed) != 0;
    snapshot = ((point >> 2) << 3) | (idle << 2) | (point & 3);
    if (observed_step &&
        atomic_load_explicit(&target->actor_count, memory_order_relaxed) >=
        atomic_load_explicit(&sched->actor_count, memory_order_relaxed)) {
        atomic_fetch_add_explicit(&declines[sched->core_id], 1, memory_order_relaxed);
        return 0;
    }
    int busy = atomic_load_explicit(&schedulers[thief].runnable, memory_order_relaxed) >= 2;
    static const char *labels[4][2] = {
        {"ready_share_new", "ready_share_new_busy"},
        {"ready_share_empty", "ready_share_empty_busy"},
        {"ready_share_idle", "ready_share_idle_busy"},
        {"ready_share_both", "ready_share_both_busy"}
    };
''' + token)
    token = 'r = move_actor(sched, e.actor, thief, e.slot, 0);'
    return once(s, token, 'r = traced_move_actor(labels[old][busy], sched, e.actor, thief, e.slot, 0);')


def check_marks(s):
    # An ask that could not be served still consumes the observed marks.
    begin = s.index('static int ready_share(Scheduler* sched) {')
    end = s.index('static int ready_pass(Scheduler* sched) {',begin)
    assert s.count("trace_cores[sched->core_id].baseline, base,") == 1
    assert "sample_phase(dst));" in s
    order = ['memory_order_acquire', 'trace_base =', 'trace_decision = sample_phase(peer);',
             'atomic_exchange_explicit(&sched->steal_ask', 'int old = seen_empty + 2 * seen_idle;',
             'seen_empty = seen_idle = 0;', 'if (thief < 0',
             'observed_step = atomic_load_explicit(&target->serving, memory_order_relaxed) & 1;',
             'if (observed_step &&', 'atomic_load_explicit(&target->actor_count, memory_order_relaxed) >=',
             'atomic_load_explicit(&sched->actor_count, memory_order_relaxed)) {',
             'atomic_fetch_add_explicit(&declines[sched->core_id]', 'return 0;\n    }', 'int busy =', 'traced_move_actor(labels[old][busy]']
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
                  'if (observed_step &&', '&target->serving', '&target->actor_count', '>=\n        atomic_load_explicit(&sched->actor_count, memory_order_relaxed)) {',
                  'atomic_fetch_add_explicit(&declines[sched->core_id]', 'return 0;\n    }\n    int busy =',
                  'traced_move_actor(labels[old][busy]'):
        try:
            check_marks(once(s,token,''))
        except (AssertionError,ValueError):
            continue
        raise AssertionError('missed removed mark: ' + token)
    print('PASS request marks and fourteen mutations')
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


def decode(text, key, expected):
    header,*lines = text.splitlines()
    k,initial,final,total,n = map(int,header.split())
    assert k == key and total == expected and 0 <= n <= 8192 and n == len(lines)
    assert initial in (0,1)
    events = []
    core = initial
    previous = 0
    for line in lines:
        count,src,dst,reason = line.split()
        count,src,dst = map(int,(count,src,dst))
        assert previous <= count <= total and src == core and dst == 1-src
        assert reason.isidentifier() and reason.isascii()
        activity(reason)
        events.append([count,src,dst,reason])
        previous,core = count,dst
    assert core == final
    return dict(initial=initial,final=final,total=total,moves=events)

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
    assert placements(decode(text,3,4))[1:5] == [0,0,0,0]
    assert placements(decode('1 0 1 4 1\n2 0 1 ready_share_new_x0_i0_w0_s0_p0_d0_t0',1,4))[1:5] == [0,0,1,1]
    for old,new in [('3 1','4 1'),('0 4 3','1 4 3'),('0 4 3','0 5 3'),('0 4 3','0 4 2'),
                    ('0 1 0','0 1 1'),('0 1 0','0 0 1'),('2 0 1','3 0 1'),('2 1 0','5 1 0'),
                    ('ready_share','?'),('_s0_', '_s2_'),('_s0_', '_'), ('_x1_', '_x4_'),
                    ('_x1_', '_x0_'), ('_w1_', '_w2_'), ('_w1_', '_w3_'), ('_i0_', '_i2_')]:
        try:
            decode(text.replace(old,new),3,4)
        except (AssertionError,ValueError):
            continue
        raise AssertionError((old,new))
    print('PASS transfer sequence boundaries and sixteen corruptions')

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
                    declines = list(map(int, Path('declines.txt').read_text().split()))
                    assert len(declines) == 2 and min(declines) >= 0
                    histories=[decode(Path(f'moves-{k}.txt').read_text(),k,int(r[1].split(':')[0]))
                               for k,r in enumerate(record['totals'])]
                finally:
                    os.chdir(old)
            verify(record,histories,steps,waves)
            print(json.dumps(dict(n=n,steps=steps,record=record,history=histories,declines=declines),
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
