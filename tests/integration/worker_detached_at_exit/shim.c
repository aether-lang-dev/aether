/* #3989: holds a run_detached job inside its job until the worker's exit
 * reaper has run, then lets it finish, and reports how many own-thread
 * nodes std.worker still references once that thread is gone.
 *
 * at_exit_check is registered before the probe's first run_detached, so it
 * runs after std.worker's own handler (atexit handlers run last registered
 * first). The job waits for it, so the reaper always finds the thread still
 * inside its job and detaches it; the job then returns, its thread marks
 * its node done and exits. Its node and the job it holds must still be
 * referenced by std.worker, or a leak checker reports them. */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
static void nap_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <time.h>
static void nap_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

int aether_worker_detached_threads(void);

static atomic_int g_exiting;
static atomic_int g_job_back;

static void at_exit_check(void) {
    atomic_store(&g_exiting, 1);
    for (int i = 0; i < 5000 && !atomic_load(&g_job_back); i++) nap_ms(1);
    /* The job has returned: its thread marks its node done and exits. */
    nap_ms(200);
    printf("job_back=%d detached=%d\n", atomic_load(&g_job_back),
           aether_worker_detached_threads());
    fflush(stdout);
}

void shim_install(void) { atexit(at_exit_check); }

void shim_hold_until_exit(void) {
    while (!atomic_load(&g_exiting)) nap_ms(1);
    atomic_store(&g_job_back, 1);
}
