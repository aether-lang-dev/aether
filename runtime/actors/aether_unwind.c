// Allocation journal: deterministic heap cleanup on panic unwind.
// See aether_unwind.h for the invariant and the link-surface warning
// that keeps this out of aether_panic.c.

#include "aether_unwind.h"
#include "../utils/aether_fatal.h"   /* aether_fatal_flush (#3435) */
#include "../utils/aether_compiler.h"
#include "aether_frames.h"
#include "../utils/aether_thread.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* An entry is a value (`free_fn(ptr)` on a drain) or a place (#2923): `ptr`
 * is the address of a slot holding a value, `owned` the address of the flag
 * that says the slot owns it (NULL: it owns whatever it holds), and a drain
 * releases what the slot holds then, leaving it empty. A place of an owned
 * pointer type (#3406) has `drop_ptr`, a thunk of the type's drop function
 * that takes the pointer as `void*` (#3413), in place of `free_fn`. */
typedef struct AetherUnwindEntry {
    const void* ptr;
    const void* owned;
    AetherUnwindFree free_fn;
    AetherUnwindDropPtr drop_ptr;
    int depth;
    unsigned char place;     /* a place, not a value */
    unsigned char draining;  /* to be released by the drain running now */
} AetherUnwindEntry;


/* The per-thread frames block (aether_frames.h): the try and execution
 * frames, the executions' records, the journal, and the rest of a thread's
 * execution state. Owned by this file and read only here: every other file,
 * the runtime's included, reaches it through aether_frames_here() and never
 * names the thread-local (aether_frames.h says why). The paths every actor
 * step and every `try` take, the frames' push and pop and the journal, are
 * here so they read it directly.
 * AETHER_TLS_SHARED, not AETHER_TLS: this object is pulled into both
 * executables and --emit=lib shared objects (the emitted prologue
 * references the track/forget symbols from every program). Initial-Exec
 * TLS relocations do not work inside shared objects; Global-Dynamic works
 * in both contexts. Here rather than in aether_panic.c, so that journaling
 * pulls in no more than this file.
 *
 * A cooperative build (AETHER_NO_THREADING) has no thread-locals: the
 * block is the built-in context, one for the program, until a host installs
 * a task-context port (aether_context_port_install, libaether.h; docs/
 * design/task-execution-contexts.md). From then on each task reaches its own
 * context through the port, and a task with none stops the program rather
 * than share another's. `t_frames` names the calling task's block in both
 * builds, so the code below is the same in both. */
#if defined(AETHER_NO_THREADING)
#include "libaether.h"

struct AetherExecContext {
    AetherFrames frames;
};

static struct AetherExecContext g_builtin_ctx;

/* Set once, by aether_context_port_install (aether_exec.c), before any task
 * but the installing one enters Aether; never cleared. */
const AetherContextPort* aether_context_port = NULL;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn, noinline, cold))
#endif
static void context_missing(void) {
    aether_fatal_flush();
    fprintf(stderr,
            "aether: a task with no execution context entered the runtime; call "
            "aether_context_attach() on each task before it calls into Aether\n");
    abort();
}

static inline AetherFrames* coop_frames_here(void) {
    const AetherContextPort* p = aether_context_port;
    if (__builtin_expect(p == NULL, 1)) return &g_builtin_ctx.frames;
    AetherExecContext* c = p->current();
    if (__builtin_expect(c == NULL, 0)) context_missing();
    return &c->frames;
}
#define t_frames (*coop_frames_here())

AetherExecContext* aether_context_builtin(void) {
    return &g_builtin_ctx;
}

AetherFrames* aether_context_frames(AetherExecContext* ctx) {
    return &ctx->frames;
}

size_t aether_context_size(void) {
    return sizeof(struct AetherExecContext);
}

int aether_context_owns_actors(void) {
    const AetherContextPort* p = aether_context_port;
    return !p || p->current() == &g_builtin_ctx;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn, noinline, cold))
#endif
void aether_context_wrong_task(const char* what) {
    aether_fatal_flush();
    fprintf(stderr,
            "aether: %s on a task that does not own the actors; actors run only on the task "
            "that installed the task-context port\n",
            what);
    abort();
}

void aether_context_relax(void) {
    const AetherContextPort* p = aether_context_port;
    if (p && p->relax) p->relax();
    else AETHER_CPU_PAUSE();
}
#else
static AETHER_TLS_SHARED AetherFrames t_frames;
#endif

AetherFrames* aether_frames_here(void) {
    return &t_frames;
}

/* Context-local blocks (aether_frames.h). */
struct AetherCtxLocal {
    const void* key;
    void (*release)(void*);
    struct AetherCtxLocal* next;
    union { long long ll; long double ld; void* p; } block[];   /* aligned for any scalar */
};

void* aether_context_local(const void* key, size_t size, void (*release)(void*)) {
    AetherFrames* F = &t_frames;
    for (struct AetherCtxLocal* l = F->locals; l; l = l->next)
        if (l->key == key) return (void*)l->block;
    struct AetherCtxLocal* l = (struct AetherCtxLocal*)calloc(1, sizeof(struct AetherCtxLocal) + size);
    if (!l) return NULL;
    l->key = key;
    l->release = release;
    if (!F->locals) aether_frames_mark_thread();
    l->next = F->locals;
    F->locals = l;
    return (void*)l->block;
}

/* aether_try_push, a program's `try`, is aether_panic.c's: at the limit it
 * panics, and this file links none of that. */
AetherJmpFrame* aether_frame_push(void) {
    AetherFrames* F = &t_frames;
    if (F->depth >= AETHER_FRAMES_MAX) {
        aether_fatal_flush();   /* the program's lines first (#3435, aether_fatal.h) */
        fprintf(stderr, "aether: try/catch nesting exceeded %d, aborting\n",
                AETHER_FRAMES_MAX);
        abort();
    }
    AetherJmpFrame* f = &F->frames[F->depth++];
    f->reason = NULL;
    f->reason_release = NULL;
    f->exec_buf = NULL;
    f->exec_jump = NULL;
    return f;
}

/* aether_frames.h. NULL until a library call ran on some thread of this
 * runtime copy: until then no step can find an execution to put aside. NULL
 * as every object of static storage starts, with no `= NULL`: clang 14
 * refuses that for an _Atomic function pointer under -fsanitize=thread. */
void (*_Atomic aether_step_execs_hook)(AetherExecAside* s, int hide);

/* The executions an actor step runs inside are not its own (#3392): it is
 * code a library call reached, a send's inline step or a cooperative ask's
 * poll, not the call. Above the floor, the step's own: a loop head in its
 * handler sees no call's deadline or cancel, a try catches its ordinary
 * panics (no interruption is on its way), a failed allocation notes no stop
 * for the call, and its caller info is none. */
static void step_put_aside_execs(AetherFrames* F, AetherExecAside* s) {
    s->exec_floor = F->exec_floor;
    s->interrupting = F->interrupting;
    s->limit_floor = F->limit_floor;
    s->limit_count = F->limit_count;
    F->limit_floor = F->limit_count;
    F->exec_floor = F->exec_depth;
    F->interrupting = 0;
    void (*hook)(AetherExecAside*, int) = atomic_load_explicit(&aether_step_execs_hook,
                                                               memory_order_acquire);
    s->execs_part = hook != NULL;
    if (hook) hook(s, 1);
}

AetherJmpFrame* aether_step_push(AetherExecAside* s, int* hid) {
    AetherFrames* F = &t_frames;
    /* An execution above the floor, or an interruption on its way (its
     * unwind runs defers, which can send): the step puts them aside. */
    if (unlikely(F->exec_depth != F->exec_floor || F->interrupting ||
                 F->limit_count != F->limit_floor)) {
        step_put_aside_execs(F, s);
        *hid |= AETHER_STEP_HID_EXECS;
    }
    return aether_frame_push();
}

void aether_step_give_back_execs(const AetherExecAside* s) {
    AetherFrames* F = &t_frames;
    if (s->execs_part) {
        void (*hook)(AetherExecAside*, int) = atomic_load_explicit(&aether_step_execs_hook,
                                                                   memory_order_acquire);
        hook((AetherExecAside*)s, 0);
    }
    F->exec_floor = s->exec_floor;
    F->interrupting = s->interrupting;
    F->limit_floor = s->limit_floor;
    F->limit_count = s->limit_count;
    F->limit_left = 0;
}

void aether_try_pop(void) {
    AetherFrames* F = &t_frames;
    if (F->depth <= 0) {
        // Defensive: popping an empty stack means codegen/runtime mismatch.
        aether_fatal_flush();   /* the program's lines first (#3435, aether_fatal.h) */
        fprintf(stderr, "aether: aether_try_pop on empty stack\n");
        abort();
    }
    /* The journal's entries of this frame move to its parent (or go, at
     * depth zero): only when it has any. */
    if (F->journal_count) aether_unwind_exit_frame();
    F->depth--;
}

AetherJmpFrame* aether_current_frame(void) {
    AetherFrames* F = &t_frames;
    if (F->depth == 0) return NULL;
    return &F->frames[F->depth - 1];
}

int aether_try_depth(void) {
    AetherFrames* F = &t_frames;
    return F->depth;
}

/* A `try` caught an interruption of a library call (#2956, aether_exec.c):
 * it passes it on after its own cleanup (aether_exec_reraise). Here, where
 * every program links it, and not in aether_exec.c.
 *
 * A program's own deadline (std.deadline) is passed on the same way by every
 * `try` inside the code it limits, and ends at the one around that code: an
 * ordinary panic there, which it handles. An interruption that goes on past
 * the `try` of a deadline ends that deadline too. */
int aether_exec_interrupting(void) {
    AetherFrames* F = &t_frames;
    int why = F->interrupting;
    if (!why) return 0;
    if (why >= AETHER_LIMIT_STOP) {
        int i = why - AETHER_LIMIT_STOP;
        if (F->limits[i].frame_depth == F->depth) {
            F->interrupting = 0;
            F->limit_count = i;
            return 0;
        }
    }
    while (F->limit_count > F->limit_floor && F->limits[F->limit_count - 1].frame_depth >= F->depth)
        F->limit_count--;
    return 1;
}

/* aether_exec.h (#3404). The execution it targets is the innermost one
 * this code runs in (an interruption is raised only there); none left
 * running here (it already ended) takes nothing. */
void aether_exec_defer_interruption(void) {
    AetherFrames* F = &t_frames;
    int why = F->interrupting;
    F->interrupting = 0;
    /* A program's own deadline stays passed: its next safe point sees it. */
    if (why >= AETHER_LIMIT_STOP) {
        F->limit_left = 0;
        return;
    }
    if (!why || F->exec_depth <= F->exec_floor) return;
    AetherExecRecord* x = &F->exec[F->exec_depth - 1];
    if (!x->stop) x->stop = why;
}

/* The journal and the teardown queue are this thread's, and go back when it
 * ends (#3539). A scheduler thread gives them back itself
 * (aether_unwind_thread_cleanup), but any other thread that ran Aether code
 * has no such step: a host's thread calling into an --emit=lib library, a
 * std.worker thread, an HTTP server's pool thread. Each left both buffers
 * behind. So the first growth of either on a thread marks it, and the mark's
 * thread-exit hook gives them back. The hook reads the thread-locals, so it
 * is one that runs in the ending thread while they still stand:
 *   - Linux, the BSDs: a pthread key's destructor (the C library frees the
 *     thread's TLS block after the destructors);
 *   - Windows: an FLS callback, through the same key;
 *   - Apple: a TLV terminator (_tlv_atexit, what C++ thread_local
 *     destructors use). dyld keeps a thread's thread-locals in a block of
 *     its own that a pthread key's destructor frees, and that key, made when
 *     the image loaded, comes before ours, so a key's destructor read a
 *     fresh zeroed block and the journal was lost; the terminators run
 *     before the block goes. dyld never unloads an image with
 *     thread-locals, so a terminator never runs into code that is gone.
 * Elsewhere the key is made once per runtime copy, at its first use, and
 * deleted when the copy is unloaded, so no thread ends into code that is
 * gone. */
static void unwind_thread_ends(void* mark) {
    (void)mark;
    aether_unwind_thread_cleanup();
}

#if defined(AETHER_NO_THREADING)
/* No threads: the built-in context lives as long as the program, and a task
 * context's parts are given back by its detach or its task's end
 * (aether_exec.c), never by a thread-exit hook, which on a hosted build would
 * run in a task that has let go of its context. */
static void unwind_mark_thread(void) {
    (void)unwind_thread_ends;
}
#elif defined(__APPLE__)
void _tlv_atexit(void (*term)(void*), void* arg);   /* libdyld, in libSystem */

static AETHER_TLS_SHARED int t_unwind_marked;

static void unwind_mark_thread(void) {
    if (t_unwind_marked) return;
    t_unwind_marked = 1;
    _tlv_atexit(unwind_thread_ends, NULL);
}
#else
static pthread_key_t g_unwind_exit_key;
static _Atomic int g_unwind_exit_key_state;   /* 0 none, 1 being made, 2 made, 3 none to be had */

static void unwind_mark_thread(void) {
    int s = atomic_load_explicit(&g_unwind_exit_key_state, memory_order_acquire);
    if (s != 2) {
        int none = 0;
        if (s == 0 && atomic_compare_exchange_strong_explicit(&g_unwind_exit_key_state, &none, 1,
                                                              memory_order_acq_rel,
                                                              memory_order_acquire)) {
            s = pthread_key_create(&g_unwind_exit_key, unwind_thread_ends) == 0 ? 2 : 3;
            atomic_store_explicit(&g_unwind_exit_key_state, s, memory_order_release);
        } else {
            /* Another thread is making it: one pthread_key_create, so short. */
            while ((s = atomic_load_explicit(&g_unwind_exit_key_state, memory_order_acquire)) == 1) {
            }
        }
        if (s != 2) return;   /* no key: the buffers stay, the old leak at worst */
    }
    /* Any non-null value: the hook runs only for a thread that set one. */
    pthread_setspecific(g_unwind_exit_key, (const void*)&g_unwind_exit_key);
}

#if AETHER_GCC_COMPAT
AETHER_DESTRUCTOR static void unwind_exit_key_delete(void) {
    int made = 2;
    if (atomic_compare_exchange_strong_explicit(&g_unwind_exit_key_state, &made, 3,
                                                memory_order_acq_rel, memory_order_acquire))
        pthread_key_delete(g_unwind_exit_key);
}
#endif
#endif /* __APPLE__ */

/* ---- The journal's index ------------------------------------------------
 *
 * Tracking a value looks for the entry it may have, and a new value has
 * none, so a scan of the journal ran to its end: inside a `try`, a recursion
 * with an owned value a level took time that grew with the square of its
 * depth. Past JOURNAL_SCAN_MAX entries the search goes through a hash table
 * of the entries' positions (open addressing, linear probing, at most half
 * full). It is grown where an entry is added and nowhere else, so a drain
 * still allocates nothing; with no memory for it the scan is what is left. */
#define JOURNAL_SCAN_MAX 64
#define JOURNAL_INDEX_MIN 256   /* a power of two, over 2 * JOURNAL_SCAN_MAX */

static inline unsigned journal_hash(const AetherFrames* F, const void* p) {
    uint64_t h = (uint64_t)((uintptr_t)p >> 3) * UINT64_C(0x9E3779B97F4A7C15);
    return (unsigned)(h >> 32) & (unsigned)F->journal_mask;
}

static void journal_index_put(AetherFrames* F, int i) {
    unsigned s = journal_hash(F, F->journal[i].ptr);
    while (F->journal_index[s]) s = (s + 1) & (unsigned)F->journal_mask;
    F->journal_index[s] = i + 1;
}

/* The slot of entry `i`, which has one. */
static unsigned journal_index_slot(const AetherFrames* F, int i) {
    unsigned s = journal_hash(F, F->journal[i].ptr);
    while (F->journal_index[s] != i + 1) s = (s + 1) & (unsigned)F->journal_mask;
    return s;
}

/* Slot `s` emptied, and the slots its emptiness would hide moved back. */
static void journal_index_clear(AetherFrames* F, unsigned s) {
    unsigned mask = (unsigned)F->journal_mask;
    unsigned next = s;
    for (;;) {
        next = (next + 1) & mask;
        int v = F->journal_index[next];
        if (!v) break;
        unsigned home = journal_hash(F, F->journal[v - 1].ptr);
        if (((next - home) & mask) >= ((next - s) & mask)) {
            F->journal_index[s] = v;
            s = next;
        }
    }
    F->journal_index[s] = 0;
}

static void journal_index_build(AetherFrames* F, int size) {
    if (size > F->journal_index_size) {
        int* grown = (int*)realloc(F->journal_index, (size_t)size * sizeof(int));
        if (!grown) {
            F->journal_mask = 0;
            return;
        }
        F->journal_index = grown;
        F->journal_index_size = size;
    }
    memset(F->journal_index, 0, (size_t)size * sizeof(int));
    F->journal_mask = size - 1;
    for (int i = 0; i < F->journal_count; i++) journal_index_put(F, i);
}

/* The newest entry for `p`, or -1. */
static int journal_find(const AetherFrames* F, const void* p) {
    if (!F->journal_mask) {
        // Scan newest-first: frees are overwhelmingly LIFO.
        for (int i = F->journal_count - 1; i >= 0; i--) {
            if (F->journal[i].ptr == p) return i;
        }
        return -1;
    }
    int found = -1;
    for (unsigned s = journal_hash(F, p); F->journal_index[s]; s = (s + 1) & (unsigned)F->journal_mask) {
        int i = F->journal_index[s] - 1;
        if (i > found && F->journal[i].ptr == p) found = i;
    }
    return found;
}

/* A new entry for `p` and nothing else set, or NULL: no memory, so what it
 * would have released leaks at worst. */
static AetherUnwindEntry* journal_append(AetherFrames* F, const void* p) {
    if (F->journal_count == F->journal_capacity) {
        int cap = F->journal_capacity ? F->journal_capacity * 2 : 32;
        AetherUnwindEntry* grown =
            (AetherUnwindEntry*)realloc(F->journal, (size_t)cap * sizeof(AetherUnwindEntry));
        if (!grown) return NULL;
        if (!F->journal_capacity) unwind_mark_thread();
        F->journal = grown;
        F->journal_capacity = cap;
    }
    int i = F->journal_count++;
    AetherUnwindEntry* e = &F->journal[i];
    memset(e, 0, sizeof(*e));
    e->ptr = p;
    if (F->journal_count > JOURNAL_SCAN_MAX) {
        int size = F->journal_mask ? F->journal_mask + 1 : JOURNAL_INDEX_MIN;
        while (size / 2 < F->journal_count) size *= 2;
        if (size != F->journal_mask + 1) journal_index_build(F, size);
        else journal_index_put(F, i);
    } else if (F->journal_mask) {
        journal_index_put(F, i);
    }
    return e;
}

/* The journal is short again: scanned, until it grows. */
static void journal_shrunk(AetherFrames* F) {
    if (F->journal_count <= JOURNAL_SCAN_MAX / 4) F->journal_mask = 0;
}

/* Entry `i` out of the journal, the newest one into its place. */
static void journal_take(AetherFrames* F, int i) {
    int last = F->journal_count - 1;
    if (F->journal_mask) {
        journal_index_clear(F, journal_index_slot(F, i));
        if (i != last) F->journal_index[journal_index_slot(F, last)] = i + 1;
    }
    F->journal[i] = F->journal[last];
    F->journal_count = last;
    journal_shrunk(F);
}

/* The same, the entries after it moved down: a drain's order is theirs. */
static void journal_take_in_order(AetherFrames* F, int i) {
    if (F->journal_mask) {
        journal_index_clear(F, journal_index_slot(F, i));
        for (int j = i + 1; j < F->journal_count; j++)
            F->journal_index[journal_index_slot(F, j)] = j;
    }
    memmove(&F->journal[i], &F->journal[i + 1],
            (size_t)(F->journal_count - i - 1) * sizeof(AetherUnwindEntry));
    F->journal_count--;
    journal_shrunk(F);
}

/* The position plus 1 of the entry for `p`, or 0 when there is no memory for
 * one. Re-tracking an already-journaled pointer updates in place: the
 * ownership handoff shapes (callee returns, caller re-arms its own defer)
 * must never accumulate two entries for one allocation. */
static int journal_at(AetherFrames* F, const void* p, AetherUnwindFree free_fn, int depth) {
    int i = journal_find(F, p);
    if (i >= 0) {
        F->journal[i].free_fn = free_fn;
        F->journal[i].depth = depth;
        return i + 1;
    }
    AetherUnwindEntry* e = journal_append(F, p);
    if (!e) return 0;
    e->free_fn = free_fn;
    e->depth = depth;
    return F->journal_count;
}

/* 1 when `p` is in the journal, an entry of its own or the one it had
 * updated; 0 when nothing was journaled (no frame is live, or no room), so
 * the place's exit has nothing to forget (#3787). */
int aether_unwind_track(const void* p, AetherUnwindFree free_fn) {
    AetherFrames* F = &t_frames;
    if (F->depth == 0 || !p || !free_fn) return 0;
    return journal_at(F, p, free_fn, F->depth) != 0;
}

/* 1 when `place` is in the journal after the call, 0 when nothing was
 * journaled (no frame is live, or no room): a place told 0 has nothing for
 * its exit to forget (#3840, runtime ABI revision 8, the token #3787 gave
 * aether_unwind_track). */
int aether_unwind_track_place(const void* place, const void* owned, AetherUnwindFree release) {
    AetherFrames* F = &t_frames;
    if (F->depth == 0 || !place || !release) return 0;
    int at = journal_at(F, place, release, F->depth);
    if (!at) return 0;
    F->journal[at - 1].owned = owned;
    F->journal[at - 1].place = 1;
    return 1;
}

/* An owned place is journaled once, where its function or arm begins, at
 * a slot of the stack no live entry can name (every exit forgets its
 * place, and a drain takes what it runs), so it is appended without the
 * search a value's re-tracking needs: this runs on every call of a
 * function with an owned local inside a frame (#3406). */
int aether_unwind_track_owned_place(const void* place, AetherUnwindDropPtr drop) {
    AetherFrames* F = &t_frames;
    if (F->depth == 0 || !place || !drop) return 0;
    AetherUnwindEntry* e = journal_append(F, place);
    if (!e) return 0;
    e->drop_ptr = drop;
    e->depth = F->depth;
    e->place = 1;
    return 1;
}

void aether_unwind_forget(const void* p) {
    AetherFrames* F = &t_frames;
    if (F->journal_count == 0 || !p) return;
    int i = journal_find(F, p);
    if (i >= 0) journal_take(F, i);
}

int aether_unwind_journal_size(void) {
    AetherFrames* F = &t_frames;
    return F->journal_count;
}

// Free every entry tagged at the innermost depth and remove it. Runs
// from aether_panic() before the longjmp, while the allocations'
// owning stack frames are still intact (the entries themselves are
// TLS, so intactness only matters for the free functions, which take
// the raw pointer and touch nothing else).
//
// It allocates nothing (#2956): a panic may be the interruption of a call
// whose allocation just failed. The entries to release are marked first;
// then, newest first, each is taken out of the journal before its release
// runs, since a release may forget or track other entries. An entry a
// release forgets is not released again (it used to be, from a copy of the
// journal the drain had taken); one a release tracks is not marked, and
// stays in the journal for the frame that receives it.
void aether_unwind_drain_current(void) {
    AetherFrames* F = &t_frames;
    int n = 0;
    for (int i = 0; i < F->journal_count; i++) {
        if (F->journal[i].depth >= F->depth) {
            F->journal[i].draining = 1;
            n++;
        }
    }
    /* Newest first, as scope exits run: a deferred statement still sees the
     * locals declared before it. */
    while (n > 0) {
        int i = F->journal_count - 1;
        while (i >= 0 && !F->journal[i].draining) i--;
        if (i < 0) break;   /* the rest were forgotten by a release */
        AetherUnwindEntry e = F->journal[i];
        journal_take_in_order(F, i);
        n--;
        if (!e.place) {
            e.free_fn(e.ptr);
            continue;
        }
        const void* volatile* slot = (const void* volatile*)e.ptr;
        volatile int* owned = (volatile int*)e.owned;
        const void* v = *slot;
        if (!v || (owned && !*owned)) continue;
        if (owned) *owned = 0;
        *slot = NULL;
        if (e.drop_ptr) e.drop_ptr((void*)v);
        else e.free_fn(v);
    }
}

/* The innermost frame's entries out of the journal, with nothing released:
 * a fault that says nothing about the state of the heap (aether_panic.c's
 * signal handler) leaks what the frame held. They must not stay: the places
 * among them are slots of functions the jump leaves. Allocates nothing. */
void aether_unwind_discard_current(void) {
    AetherFrames* F = &t_frames;
    int kept = 0;
    for (int i = 0; i < F->journal_count; i++) {
        if (F->journal[i].depth < F->depth) F->journal[kept++] = F->journal[i];
    }
    F->journal_count = kept;
    if (F->journal_mask) journal_index_build(F, F->journal_mask + 1);
}

// Normal frame exit: surviving entries of the popped depth are owned by
// C locals that are still live, so they move under the parent frame's
// protection. With no parent frame nothing can unwind past them; their
// deferred frees run normally, so the entries just leave the journal.
void aether_unwind_exit_frame(void) {
    AetherFrames* F = &t_frames;
    if (F->depth <= 1) {
        F->journal_count = 0;
        F->journal_mask = 0;
        return;
    }
    for (int i = 0; i < F->journal_count; i++) {
        if (F->journal[i].depth >= F->depth) {
            F->journal[i].depth = F->depth - 1;
        }
    }
}

typedef void (*AetherTeardown)(void* obj);

void aether_teardown(void* obj) {
    AetherFrames* F = &t_frames;
    if (F->teardown_running) {
        if (F->teardown_count == F->teardown_capacity) {
            int cap = F->teardown_capacity ? F->teardown_capacity * 2 : 16;
            void** q = (void**)realloc(F->teardown_queue, (size_t)cap * sizeof(void*));
            if (!q) {
                /* No memory to queue it (#2956): torn down here instead, on
                 * the stack. The process used to stop, and a library call
                 * could not end with its outcome. */
                (*(AetherTeardown*)obj)(obj);
                return;
            }
            if (!F->teardown_capacity) unwind_mark_thread();
            F->teardown_queue = q;
            F->teardown_capacity = cap;
        }
        F->teardown_queue[F->teardown_count++] = obj;
        return;
    }
    F->teardown_running = 1;
    (*(AetherTeardown*)obj)(obj);
    /* The block again: a teardown runs Aether code (drops, death hooks),
     * which reaches the block as this frame did. */
    F = &t_frames;
    while (F->teardown_count > 0) {
        void* next = F->teardown_queue[--F->teardown_count];
        (*(AetherTeardown*)next)(next);
    }
    F->teardown_running = 0;
}

/* aether_frames.h. The caller info's views are none here: every execution
 * that made one has returned. */
void aether_frames_release(AetherFrames* F) {
    free(F->journal);
    F->journal = NULL;
    F->journal_count = 0;
    F->journal_capacity = 0;
    free(F->journal_index);
    F->journal_index = NULL;
    F->journal_index_size = 0;
    F->journal_mask = 0;
    free(F->teardown_queue);
    F->teardown_queue = NULL;
    F->teardown_count = 0;
    F->teardown_capacity = 0;
    free(F->timed_more);
    F->timed_more = NULL;
    F->timed_more_cap = 0;
    free(F->caller);
    F->caller = NULL;
    free(F->callback_reason);
    F->callback_reason = NULL;
    while (F->locals) {
        struct AetherCtxLocal* l = F->locals;
        F->locals = l->next;
        if (l->release) l->release((void*)l->block);
        free(l);
    }
}

void aether_unwind_thread_cleanup(void) {
    aether_frames_release(&t_frames);
}

void aether_frames_mark_thread(void) {
    unwind_mark_thread();
}
