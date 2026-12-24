/* std.worker — see aether_worker.h.
 *
 * A job is: run `work` on its own OS thread; on return, hand the job either to
 * the host's installed poster (which marshals it to the loop thread and calls
 * aether_worker_deliver there) or, if no poster is installed, onto a
 * mutex-guarded ready-list that aether_worker_drain() pops on the caller's
 * thread. Either way `done(result)` runs on a thread the CALLER controls, never
 * on the worker — that is the whole point.
 *
 * The `work` and `done` closures are declared `@retain`, so each job holds a
 * reference to their environments, released when the job is reclaimed
 * (free_job_envs); the poster's is kept for the program's life.
 * The `void*` result is owned by the `done` closure — we never touch it. */
#include "aether_worker.h"
#include "../../runtime/utils/aether_thread.h"
#include "../../runtime/utils/aether_cpu_available.h"

#include <stdio.h>   /* the wait() poster diagnostic */
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#if !defined(_WIN32)
#  include <unistd.h>
#endif

/* Threads are the whole point of this module — but the cooperative /
 * AETHER_NO_THREADING build has no scheduler threads and deliberately leaves
 * pthread_create unstubbed (aether_thread.h: "calling them on a threadless
 * platform is a logic error and should fail at link time"). So when threading
 * is off we do NOT spawn: `work` runs synchronously on the caller's thread at
 * launch, and its result is delivered through the normal loop path (poster or
 * drain). No parallelism — but the contract (work runs; done fires on the loop
 * thread) still holds, which is exactly the cooperative model. This mirrors the
 * h2 server's "sequential fallback" when its pool is unavailable. */
#if defined(AETHER_NO_THREADING)
#  define AETHER_WORKER_HAS_THREADS 0
#else
#  define AETHER_WORKER_HAS_THREADS 1
#endif

/* ---- job ---------------------------------------------------------------- */

typedef struct WorkerJob {
    AetherWorkerClosure work;
    AetherWorkerClosure done;
    void*               result;
    int                 detached;   /* no done, no post-back */
    int                 raw;        /* run work only: no delivery, caller owns env (aether_worker_submit) */
    struct WorkerJob*   next;       /* ready-list link (drain path) */
} WorkerJob;

/* ---- module state ------------------------------------------------------- */

/* g_lock guards the ready-list and the poster slot. It is initialised lazily:
 * the Win32 threading shim maps pthread_mutex_t to a CRITICAL_SECTION, which
 * has no static initialiser (PTHREAD_MUTEX_INITIALIZER is POSIX-only), so we
 * cannot init it at file scope. ensure_init() runs pthread_mutex_init exactly
 * once, gated by an atomic CAS; first entry is a plain call before any worker
 * thread exists, so there is effectively no contention. */
static pthread_mutex_t g_lock;
static atomic_int g_init_state = 0;   /* 0 = uninit, 1 = initialising, 2 = ready */

#if AETHER_WORKER_HAS_THREADS
static pthread_cond_t g_pend_cv;   /* signalled on enqueue / shutdown */
/* Signalled whenever a job finishes: either it lands on the ready-list
 * for delivery, or a detached/raw job retires without one. This is what
 * aether_worker_wait() blocks on, so waiting costs no polling. */
static pthread_cond_t g_done_cv;
#endif

static void ensure_init(void) {
    int expected = 0;
    if (atomic_compare_exchange_strong(&g_init_state, &expected, 1)) {
        pthread_mutex_init(&g_lock, NULL);
#if AETHER_WORKER_HAS_THREADS
        pthread_cond_init(&g_pend_cv, NULL);
        pthread_cond_init(&g_done_cv, NULL);
#endif
        atomic_store(&g_init_state, 2);
        return;
    }
    /* Another thread is initialising (or already did): wait until ready. */
    while (atomic_load(&g_init_state) != 2) { /* spin — bounded, one-shot */ }
}

/* Ready-list of completed jobs awaiting aether_worker_drain() (poster-less
 * path). Singly-linked FIFO: head popped, tail pushed. */
static WorkerJob* g_ready_head = NULL;
static WorkerJob* g_ready_tail = NULL;

/* Host-installed "post to the loop thread" trampoline. fn == NULL means none. */
static AetherWorkerClosure g_poster = { NULL, NULL };

/* Jobs launched but not yet delivered. */
static atomic_int g_pending = 0;

#if AETHER_WORKER_HAS_THREADS
/* Bounded pool (#1205). run() submits here instead of spawning a thread per
 * job; run_detached() still spawns a fresh thread. All fields under g_lock;
 * g_pend_cv wakes a worker when a job is queued or on shutdown. Reuses the
 * WorkerJob.next link (a job is on the pending queue OR the ready-list, never
 * both). */
static WorkerJob* g_pend_head = NULL;
static WorkerJob* g_pend_tail = NULL;
static pthread_t* g_pool = NULL;
static int        g_pool_n = 0;        /* threads actually running */
static int        g_pool_want = 0;     /* configured size; 0 = derive from cores */
static int        g_pool_started = 0;
static int        g_pool_shutdown = 0;
#endif

/* ---- closure invocation ------------------------------------------------- */
/* The compiler emits closure calls as fn(env, args...); we recover the real
 * signature with a cast (the fn pointer is type-erased to void(*)(void)). */

static void* call_work(AetherWorkerClosure c) {
    return ((void* (*)(void*))c.fn)(c.env);
}

static void call_done(AetherWorkerClosure c, void* result) {
    ((void (*)(void*, void*))c.fn)(c.env, result);
}

static void call_poster(AetherWorkerClosure c, void* job) {
    ((void (*)(void*, void*))c.fn)(c.env, job);
}

/* ---- ready-list (under g_lock) ----------------------------------------- */

/* Caller holds g_lock. */
static void ready_push(WorkerJob* job) {
    job->next = NULL;
    if (g_ready_tail) g_ready_tail->next = job;
    else              g_ready_head = job;
    g_ready_tail = job;
#if AETHER_WORKER_HAS_THREADS
    pthread_cond_broadcast(&g_done_cv);
#endif
}

/* A job retired without reaching the ready-list (detached, or a raw
 * submit): the pending count dropped, so a waiter must re-evaluate. */
static void note_job_retired(void) {
#if AETHER_WORKER_HAS_THREADS
    pthread_mutex_lock(&g_lock);
    pthread_cond_broadcast(&g_done_cv);
    pthread_mutex_unlock(&g_lock);
#endif
}

static WorkerJob* ready_pop(void) {
    WorkerJob* job = g_ready_head;
    if (job) {
        g_ready_head = job->next;
        if (!g_ready_head) g_ready_tail = NULL;
        job->next = NULL;
    }
    return job;
}

/* ---- job execution ----------------------------------------------------- */

/* Give back the job's references to its closures' environments: the call
 * handed them over (`@retain`), so they are the job's once the closures have
 * fired.
 *
 * Goes through the env's own destructor (#1398), so the references its string
 * captures own are released too. A plain free reclaimed the struct and leaked
 * every captured string, which is what `worker.run` capturing a path did.
 * The poster env is host-owned (installed once) and is never touched here. */
extern void aether_closure_env_free(void* env);

static void free_job_envs(WorkerJob* job) {
    if (job->work.env) aether_closure_env_free(job->work.env);
    if (job->done.env) aether_closure_env_free(job->done.env);
}

/* Run the work closure, then route the completion. Called on a worker thread
 * (threaded build) or inline on the caller's thread (AETHER_NO_THREADING). */
static void run_job(WorkerJob* job) {
    if (job->raw) {
        ((void (*)(void*))job->work.fn)(job->work.env);
        free(job);
        return;
    }

    job->result = call_work(job->work);

    if (job->detached) {
        /* No post-back, no delivery: the result is the work closure's own
         * business (it either returns something disposable or NULL). */
        free_job_envs(job);
        atomic_fetch_sub(&g_pending, 1);
        free(job);
        note_job_retired();
        return;
    }

    /* Snapshot the poster under the lock; if one is installed, hand the job to
     * it so the host can marshal to the loop thread. Otherwise queue for drain. */
    pthread_mutex_lock(&g_lock);
    AetherWorkerClosure poster = g_poster;
    int have_poster = (poster.fn != NULL);
    if (!have_poster) ready_push(job);
    pthread_mutex_unlock(&g_lock);

    if (have_poster) {
        call_poster(poster, job);   /* host marshals -> aether_worker_deliver */
    }
}

#if AETHER_WORKER_HAS_THREADS
/* ---- own threads: reaped, never left exiting --------------------------- */

/* A job that runs on a thread of its own (run_detached, and run/submit when
 * the pool cannot start) used to be pthread_detach'ed at launch. Its job
 * retires (g_pending drops) while the thread still has work left: freeing
 * the job, a lock round to wake waiters, the return through the thread
 * trampoline and the thread's exit. A program that waits for pending() == 0
 * and returns from main therefore exits while that thread is still exiting,
 * and Wine crashes on that overlap (SIGSEGV in the Wine process after the
 * program's last output, about 1 run in 1000 of
 * tests/regression/test_worker_pool.ae). POSIX allows it, Windows' ExitProcess
 * allows it, but no runtime should depend on how a platform settles a thread
 * caught half way out.
 *
 * So each such thread is kept joinable and listed here. Its last act is to
 * set `done`; a thread marked done has nothing left but to return, so a join
 * on it is immediate. Finished threads are joined at the next launch (the
 * list stays as long as the number of own threads still running) and at
 * process exit, from an atexit handler. A thread still inside its job at exit
 * is detached then, not waited on: a detached job may block for good, and
 * waiting on it would hang the exit, so it ends with the process, as before.
 * Under g_lock. */
typedef struct OwnThread {
    pthread_t         th;
    atomic_int        done;
    WorkerJob*        job;
    struct OwnThread* next;
} OwnThread;

static OwnThread* g_own = NULL;
static int        g_own_atexit = 0;

/* Threads detached at exit, or listed in a parent before a fork, keep their
 * nodes here (#3989). A detached thread may still finish its job and write
 * `done` into its node, so the node and the job it holds cannot be freed;
 * kept on this list they stay referenced, where clearing them from g_own
 * left them to a leak checker as a root leak from own_spawn's calloc. Under
 * g_lock. */
static OwnThread* g_own_detached = NULL;

static void* worker_entry(void* arg) {
    OwnThread* t = (OwnThread*)arg;
    run_job(t->job);
    /* Last touch: t belongs to the reaper now. Under g_lock, so a fork
     * (which holds it) sees each thread either still in its job or done. */
    pthread_mutex_lock(&g_lock);
    atomic_store(&t->done, 1);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* Unlink every finished thread under the lock, then join and free them
 * outside it. */
static void own_reap(void) {
    OwnThread* finished = NULL;
    pthread_mutex_lock(&g_lock);
    OwnThread** pp = &g_own;
    while (*pp) {
        OwnThread* t = *pp;
        if (atomic_load(&t->done)) {
            *pp = t->next;
            t->next = finished;
            finished = t;
        } else {
            pp = &t->next;
        }
    }
    pthread_mutex_unlock(&g_lock);
    while (finished) {
        OwnThread* t = finished;
        finished = t->next;
        pthread_join(t->th, NULL);
        free(t);
    }
}

/* Move every node still on g_own to g_own_detached. Under g_lock. */
static void own_keep_listed(void) {
    while (g_own) {
        OwnThread* t = g_own;
        g_own = t->next;
        t->next = g_own_detached;
        g_own_detached = t;
    }
}

/* At exit: join what has finished, and detach what is still inside its
 * job, which ends with the process. Its OwnThread stays allocated, and
 * held on g_own_detached: the thread still writes `done` into it. */
static void own_reap_at_exit(void) {
    own_reap();
    pthread_mutex_lock(&g_lock);
    for (OwnThread* t = g_own; t; t = t->next) pthread_detach(t->th);
    own_keep_listed();
    pthread_mutex_unlock(&g_lock);
}

/* Across a fork: a thread that has finished but is not yet joined would
 * come into the child as a joinable thread nobody joins, which a child that
 * exits without exec (one whose exec failed) is left holding. So the fork is
 * made under g_lock with every done thread joined first; a done thread has
 * only its return left, so each join is immediate, and since a thread marks
 * itself done under g_lock, none can finish between the joins and the fork.
 * The child has none of the threads still in their jobs, only the list's
 * copy, which it forgets: they are not its to join or detach. */
#if !defined(_WIN32)
static void own_fork_prepare(void) {
    pthread_mutex_lock(&g_lock);
    OwnThread** pp = &g_own;
    while (*pp) {
        OwnThread* t = *pp;
        if (atomic_load(&t->done)) {
            *pp = t->next;
            pthread_join(t->th, NULL);
            free(t);
        } else {
            pp = &t->next;
        }
    }
}
static void own_fork_parent(void) { pthread_mutex_unlock(&g_lock); }
static void own_fork_child(void) {
    /* The parent's threads, not here to join or detach; their nodes are
     * this child's copies, held rather than freed (free is not for a
     * forked child of a threaded process before it execs). */
    own_keep_listed();
    pthread_mutex_unlock(&g_lock);
}
#endif

int aether_worker_detached_threads(void) {
    int n = 0;
    pthread_mutex_lock(&g_lock);
    for (OwnThread* t = g_own_detached; t; t = t->next) n++;
    pthread_mutex_unlock(&g_lock);
    return n;
}

/* Start `job` on a thread of its own. 0 on success, else the job is still
 * the caller's. */
static int own_spawn(WorkerJob* job) {
    own_reap();
    OwnThread* t = (OwnThread*)calloc(1, sizeof(OwnThread));
    if (!t) return -1;
    t->job = job;
    atomic_init(&t->done, 0);
    pthread_mutex_lock(&g_lock);
    if (!g_own_atexit) {
        g_own_atexit = 1;
        atexit(own_reap_at_exit);
#if !defined(_WIN32)
        pthread_atfork(own_fork_prepare, own_fork_parent, own_fork_child);
#endif
    }
    /* Listed before it starts, so the reaper never misses it; the thread
     * reads only t->job until it sets done, and t->th is written here,
     * under the lock the reaper takes. */
    if (pthread_create(&t->th, NULL, worker_entry, t) != 0) {
        pthread_mutex_unlock(&g_lock);
        free(t);
        return -1;
    }
    t->next = g_own;
    g_own = t;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* ---- bounded pool (#1205) ---------------------------------------------- */

static int default_pool_size(void) {
    int n = aether_cpu_available();
    if (n < 2)  n = 2;
    if (n > 32) n = 32;
    return (int)n;
}

static void pend_push(WorkerJob* job) {   /* under g_lock */
    job->next = NULL;
    if (g_pend_tail) g_pend_tail->next = job;
    else             g_pend_head = job;
    g_pend_tail = job;
}
static WorkerJob* pend_pop(void) {        /* under g_lock */
    WorkerJob* job = g_pend_head;
    if (job) {
        g_pend_head = job->next;
        if (!g_pend_head) g_pend_tail = NULL;
        job->next = NULL;
    }
    return job;
}

static void* pool_worker(void* arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (!g_pend_head && !g_pool_shutdown)
            pthread_cond_wait(&g_pend_cv, &g_lock);
        if (!g_pend_head && g_pool_shutdown) {
            pthread_mutex_unlock(&g_lock);
            return NULL;
        }
        WorkerJob* job = pend_pop();
        pthread_mutex_unlock(&g_lock);
        if (job) run_job(job);
    }
}

/* Caller holds g_lock. Returns the running worker count; 0 means the pool
 * could not start and the caller should fall back to a fresh thread. */
static int pool_ensure_started(void) {
    if (g_pool_started) return g_pool_n;
    g_pool_started = 1;
    int want = g_pool_want > 0 ? g_pool_want : default_pool_size();
    g_pool = (pthread_t*)calloc((size_t)want, sizeof(pthread_t));
    if (!g_pool) return 0;
    int made = 0;
    for (int i = 0; i < want; i++) {
        if (pthread_create(&g_pool[made], NULL, pool_worker, NULL) == 0) made++;
    }
    g_pool_n = made;
    if (made == 0) { free(g_pool); g_pool = NULL; }
    return made;
}

/* Caller must NOT hold g_lock. Returns 1 if queued, 0 if the pool is
 * unavailable. */
static int pool_submit(WorkerJob* job) {
    pthread_mutex_lock(&g_lock);
    int n = pool_ensure_started();
    if (n == 0) { pthread_mutex_unlock(&g_lock); return 0; }
    pend_push(job);
    pthread_cond_signal(&g_pend_cv);
    pthread_mutex_unlock(&g_lock);
    return 1;
}
#endif

/* ---- launch ------------------------------------------------------------- */

static int launch(AetherWorkerClosure work, AetherWorkerClosure done, int detached) {
    if (!work.fn) return 0;
    ensure_init();   /* runs on the caller's thread, before the worker starts */

    WorkerJob* job = (WorkerJob*)calloc(1, sizeof(WorkerJob));
    if (!job) return 0;
    job->work = work;
    job->done = done;
    job->detached = detached;

    atomic_fetch_add(&g_pending, 1);

#if AETHER_WORKER_HAS_THREADS
    /* run() submits to the bounded pool; run_detached() (and a pool that
     * failed to start) gets a thread of its own, so a truly long-blocking
     * job never starves the pool. own_spawn joins it once it is done. */
    if (!detached && pool_submit(job)) {
        return 1;
    }
    if (own_spawn(job) != 0) {
        atomic_fetch_sub(&g_pending, 1);
        free(job);
        return 0;
    }
#else
    /* Cooperative / threadless build: no off-thread execution. Run the work
     * synchronously here; the completion still flows through the poster/drain
     * path, so `done` fires on the loop thread on the next deliver/drain. */
    run_job(job);
#endif
    return 1;
}

int aether_worker_run(AetherWorkerClosure work, AetherWorkerClosure done) {
    return launch(work, done, 0);
}

int aether_worker_run_detached(AetherWorkerClosure work) {
    AetherWorkerClosure none = { NULL, NULL };
    return launch(work, none, 1);
}

/* Run `work.fn(work.env)` on the pool with no completion delivery and no env
 * ownership: the caller keeps and frees the env and does its own completion
 * (used by the h2 server, whose task carries per-session ready-queue + wake
 * plumbing). Returns 1 if it ran off-thread (pool or, if the pool can't
 * start, a fresh thread), 0 on a threadless build so the caller runs it
 * inline. */
int aether_worker_submit(AetherWorkerClosure work) {
    if (!work.fn) return 0;
    ensure_init();
#if AETHER_WORKER_HAS_THREADS
    WorkerJob* job = (WorkerJob*)calloc(1, sizeof(WorkerJob));
    if (!job) return 0;
    job->work = work;
    job->raw = 1;
    if (pool_submit(job)) return 1;
    if (own_spawn(job) == 0) return 1;
    free(job);
    return 0;
#else
    return 0;
#endif
}

/* ---- shares: one loop split across the pool, joined -------------------- */

/* aether_worker_shares(n, part) runs part(i) for every i in 0..n-1 and returns
 * once all n have finished. It delivers nothing, so it joins with a main-thread
 * poster installed as well, where wait() cannot. The calling thread takes
 * shares too, and helpers on the pool take the rest by an atomic counter, so a
 * call from inside a pool job does not deadlock waiting for itself: with every
 * helper queued behind it, the caller runs every share. A helper that starts
 * after the last share was taken finds nothing and leaves. The group is
 * reference counted, so a late helper never touches freed memory; `part` is
 * only called before the caller returns. */
typedef struct {
    AetherWorkerClosure part;
    int                 n;
    atomic_int          next;
    atomic_int          done;
    atomic_int          refs;
#if AETHER_WORKER_HAS_THREADS
    pthread_mutex_t     m;
    pthread_cond_t      cv;
#endif
} ShareGroup;

static void share_release(ShareGroup* g) {
    if (atomic_fetch_sub(&g->refs, 1) != 1) return;
#if AETHER_WORKER_HAS_THREADS
    pthread_cond_destroy(&g->cv);
    pthread_mutex_destroy(&g->m);
#endif
    free(g);
}

static void share_loop(ShareGroup* g) {
    for (;;) {
        int i = atomic_fetch_add(&g->next, 1);
        if (i >= g->n) return;
        ((void (*)(void*, int))g->part.fn)(g->part.env, i);
        if (atomic_fetch_add(&g->done, 1) + 1 == g->n) {
#if AETHER_WORKER_HAS_THREADS
            pthread_mutex_lock(&g->m);
            pthread_cond_broadcast(&g->cv);
            pthread_mutex_unlock(&g->m);
#endif
        }
    }
}

#if AETHER_WORKER_HAS_THREADS
static void share_helper(void* env) {
    ShareGroup* g = (ShareGroup*)env;
    share_loop(g);
    share_release(g);
}
#endif

int aether_worker_shares(int n, AetherWorkerClosure part) {
    if (n < 0 || !part.fn) return -1;
    if (n == 0) return 0;
    ensure_init();
    ShareGroup* g = (ShareGroup*)calloc(1, sizeof(ShareGroup));
    if (!g) return -1;
    g->part = part;
    g->n = n;
    atomic_store(&g->refs, 1);
#if AETHER_WORKER_HAS_THREADS
    pthread_mutex_init(&g->m, NULL);
    pthread_cond_init(&g->cv, NULL);
    pthread_mutex_lock(&g_lock);
    int width = g_pool_started ? g_pool_n : (g_pool_want > 0 ? g_pool_want : default_pool_size());
    pthread_mutex_unlock(&g_lock);
    int helpers = n - 1 < width ? n - 1 : width;
    for (int h = 0; h < helpers; h++) {
        atomic_fetch_add(&g->refs, 1);
        AetherWorkerClosure c = { (void (*)(void))share_helper, g };
        if (!aether_worker_submit(c)) { atomic_fetch_sub(&g->refs, 1); break; }
    }
#endif
    share_loop(g);
#if AETHER_WORKER_HAS_THREADS
    pthread_mutex_lock(&g->m);
    while (atomic_load(&g->done) < n) pthread_cond_wait(&g->cv, &g->m);
    pthread_mutex_unlock(&g->m);
#endif
    share_release(g);
    return n;
}

/* ---- poster / delivery / drain ----------------------------------------- */

void aether_worker_set_main_poster(AetherWorkerClosure poster) {
    ensure_init();
    pthread_mutex_lock(&g_lock);
    g_poster = poster;
    pthread_mutex_unlock(&g_lock);
}

void aether_worker_deliver(void* arg) {
    if (!arg) return;
    WorkerJob* job = (WorkerJob*)arg;
    if (job->done.fn) call_done(job->done, job->result);
    free_job_envs(job);   /* work + done envs are ours now that both have fired */
    atomic_fetch_sub(&g_pending, 1);
    free(job);
}

int aether_worker_drain(int max) {
    ensure_init();
    int ran = 0;
    for (;;) {
        if (max > 0 && ran >= max) break;
        pthread_mutex_lock(&g_lock);
        WorkerJob* job = ready_pop();
        pthread_mutex_unlock(&g_lock);
        if (!job) break;
        /* deliver() runs done + frees + decrements pending, all on this
         * (the caller's) thread. */
        aether_worker_deliver(job);
        ran++;
    }
    return ran;
}

int aether_worker_pending(void) {
    return atomic_load(&g_pending);
}

/* Block until every submitted job has completed AND had its completion
 * delivered, running those completions on THIS thread. The pool is left
 * running and reusable, so a reusable batch helper can call this once
 * per batch (pool_shutdown, the only previous way to join, tears down
 * the process-global pool and makes a second batch return nothing).
 *
 * Returns the number of completions delivered, or -1 when a main-thread
 * poster is installed: there, completions are routed to the host to
 * marshal onto the loop thread, so a wait on that same thread would
 * block the very thread that has to deliver them. Failing fast with an
 * error beats an unexplained hang; GUI hosts already have their
 * loop and do not need this call.
 *
 * No polling: the wait blocks on a condition variable signalled when a
 * job lands on the ready-list or retires detached. On a threadless
 * build, work already ran synchronously at submit time, so this reduces
 * to draining whatever queued. */
int aether_worker_wait(void) {
    ensure_init();

    pthread_mutex_lock(&g_lock);
    int have_poster = (g_poster.fn != NULL);
    pthread_mutex_unlock(&g_lock);
    if (have_poster) return -1;   /* worker.wait() names the reason (#3131) */

    int ran = 0;
    for (;;) {
        /* Deliver everything ready right now, on the caller's thread. */
        for (;;) {
            pthread_mutex_lock(&g_lock);
            WorkerJob* job = ready_pop();
            pthread_mutex_unlock(&g_lock);
            if (!job) break;
            aether_worker_deliver(job);
            ran++;
        }
        if (atomic_load(&g_pending) == 0) break;
#if AETHER_WORKER_HAS_THREADS
        /* Jobs are still in flight but nothing is deliverable yet. Block
         * until a worker signals. The pending re-check inside the lock
         * closes the race where the last job completes between the
         * drain above and the wait. */
        pthread_mutex_lock(&g_lock);
        if (!g_ready_head && atomic_load(&g_pending) > 0) {
            pthread_cond_wait(&g_done_cv, &g_lock);
        }
        pthread_mutex_unlock(&g_lock);
#else
        /* Threadless: work ran inline at submit, so a non-zero pending
         * with an empty ready-list cannot resolve itself. Bail rather
         * than spin. */
        break;
#endif
    }
    return ran;
}

/* ---- pool control (#1205) ---------------------------------------------- */

void aether_worker_pool_configure(int n) {
#if AETHER_WORKER_HAS_THREADS
    ensure_init();
    pthread_mutex_lock(&g_lock);
    if (!g_pool_started && n > 0) g_pool_want = n;
    pthread_mutex_unlock(&g_lock);
#else
    (void)n;
#endif
}

void aether_worker_pool_shutdown(void) {
#if AETHER_WORKER_HAS_THREADS
    pthread_mutex_lock(&g_lock);
    if (!g_pool_started || g_pool_n == 0) { pthread_mutex_unlock(&g_lock); return; }
    g_pool_shutdown = 1;
    pthread_cond_broadcast(&g_pend_cv);
    pthread_t* threads = g_pool;
    int n = g_pool_n;
    g_pool = NULL;
    g_pool_n = 0;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < n; i++) pthread_join(threads[i], NULL);
    free(threads);
#endif
}
