"""Separate instrumented builds. Never use these for throughput comparisons."""
from pathlib import Path
import sys

C = r'''
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
typedef struct {
    long long entry, before, after, ready;
    int key, kind, status;
} Event;

static Event events[8192];
static _Atomic unsigned allocated, completed, reads;
static _Thread_local Event *current_event;

static long long stamp(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (long long)t.tv_sec * 1000000000 + t.tv_nsec;
}
static void trace_enter(void) {
    unsigned i = atomic_fetch_add(&allocated, 1);
    if (i >= 8192 || current_event) abort();
    current_event = &events[i];
    current_event->entry = stamp();
}
void trace_before(void) { current_event->before = stamp(); }
void trace_after(void) { current_event->after = stamp(); }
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
    FILE *f = fopen("events.txt", "wb");
    if (!f) abort();
    for (unsigned i=0; i<n; ++i) {
        e = &events[i];
        fprintf(f, "%d %d %d %lld %lld %lld %lld\n", e->key, e->kind,
                e->status, e->entry, e->before, e->after, e->ready);
    }
    if (fclose(f)) abort();
}
'''

GO = r'''
type event struct {
    entry, before, after, ready int64
    key, kind, status int
}
var events [8192]event
var allocated, completed, reads atomic.Uint32
var start = time.Now()
func stamp() int64 { return time.Since(start).Nanoseconds() }
func (e *event) finish(key, kind, status int) {
    e.ready = stamp()
    e.key, e.kind, e.status = key, kind, status
    completed.Add(1)
    if kind != 0 || reads.Add(1) != 24 { return }
    n := completed.Load()
    if n != allocated.Load() { panic("unsettled") }
    f, err := os.Create("events.txt")
    if err != nil { panic(err) }
    for i := uint32(0); i<n; i++ {
        r := &events[i]
        if _,err := fmt.Fprintln(f, r.key,r.kind,r.status,r.entry,r.before,r.after,r.ready); err != nil { panic(err) }
    }
    if err := f.Close(); err != nil { panic(err) }
}
'''

def once(source, token, replacement):
    if source.count(token) != 1:
        raise ValueError(token)
    return source.replace(token, replacement)

def instrument(dest):
    scheduler = Path('runtime/scheduler/multicore_scheduler.c').read_text(encoding='utf8')
    token = '    aether_send_built(target, ask_msg);'
    scheduler = once(scheduler,token,'    extern void trace_before(void), trace_after(void);\n    trace_before();\n'+token+'\n    trace_after();')
    (dest/'scheduler.c').write_text(scheduler, encoding='utf8')
    for variant in ('stock','trial'):
        source=(dest/(variant+'.c')).read_text(encoding='utf8')
        assert source.count('value = _ae_serial_mod_i32(')==int(variant=='trial')
        token='void handle(void* req, void* res, void* ud) {'
        source=once(source,token,C+'\n'+token+'\n    trace_enter();')
        token='    _tuple_string_string _tup1 = { _ask_v1,'
        source=once(source,token,'    trace_finish(key, add, _ask_st1 == AETHER_ASK_REPLIED ? 200 : _ask_st1 == AETHER_ASK_FULL ? 429 : 503);\n'+token)
        (dest/(variant+'-trace.c')).write_text(source,encoding='utf8')
    go=Path('benchmarks/http/overload/counter.go').read_text()
    go=once(go,'import (','import (\n    "os"\n    "sync/atomic"')
    go=once(go,'func main() {',GO+'\nfunc main() {')
    token='handle := func(w http.ResponseWriter, r *http.Request) {'
    go=once(go,token,token+'\n        e := &events[allocated.Add(1)-1]\n        e.entry = stamp()')
    token='select {\n\t\tcase workers[key] <- update{add, reply}:'
    go=once(go,token,'e.before = stamp()\n        '+token+'\n            e.after = stamp()')
    go=once(go,'case s := <-reply:', 'case s := <-reply:\n                e.finish(key, add, 200)')
    go=once(go,'w.WriteHeader(429)','e.after = stamp()\n            e.finish(key, add, 429)\n            w.WriteHeader(429)')
    (dest/'go-trace.go').write_text(go)

if __name__=='__main__':
    assert __debug__
    instrument(Path(sys.argv[1]))
