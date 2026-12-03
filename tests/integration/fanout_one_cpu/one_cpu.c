/* #3931 fixture: put every thread of this process on one CPU, so the
 * program's cores (one per CPU it found) and its main thread share it.
 * Returns 1 when done, 0 where the platform has no such call (macOS). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* sched_setaffinity and the CPU_* macros, before any header */
#endif
#ifdef _WIN32
#include <windows.h>
int fanout_one_cpu(void) {
    DWORD_PTR proc = 0, sys = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) || proc == 0) return 0;
    DWORD_PTR first = proc & (~proc + 1);   /* the lowest CPU it may use */
    return SetProcessAffinityMask(GetCurrentProcess(), first) ? 1 : 0;
}
#elif defined(__linux__)
#include <dirent.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
int fanout_one_cpu(void) {
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) return 0;
    int cpu = -1;
    for (int c = 0; c < CPU_SETSIZE && cpu < 0; c++)
        if (CPU_ISSET(c, &allowed)) cpu = c;
    if (cpu < 0) return 0;
    cpu_set_t one;
    CPU_ZERO(&one);
    CPU_SET(cpu, &one);
    /* Every thread: the scheduler's cores are running already. */
    DIR* d = opendir("/proc/self/task");
    if (!d) return 0;
    int ok = 1;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        pid_t tid = (pid_t)atoi(e->d_name);
        if (sched_setaffinity(tid, sizeof(one), &one) != 0) ok = 0;
    }
    closedir(d);
    return ok;
}
#else
int fanout_one_cpu(void) { return 0; }
#endif
