/* Reproduce two overlapping attempts to add a worker without relying on
 * scheduling. Let the second finish while the first is in pthread_create,
 * then fail the first. Never send an uninitialised handle to pthread_join. */
#include "../../../std/net/aether_http_pool.h"
#include "../../../runtime/utils/aether_thread.h"
#include <stdio.h>
#include <errno.h>

static int start_worker(pthread_t* id, void* (*start)(void*), void* arg);
static int join_worker(pthread_t id);
#define pthread_create(id, attr, start, arg) start_worker(id, start, arg)
#define pthread_join(id, out) join_worker(id)
#include "../../../std/net/aether_http_pool.c"
#undef pthread_create
#undef pthread_join

/* No connections are queued in this test. */
void http_server_thread_enter(HttpServer* s) { (void)s; }
void http_server_thread_leave(HttpServer* s) { (void)s; }
void http_server_drain_connection(HttpServer* s, int fd) { (void)s; (void)fd; abort(); }
void http_server_resume_connection(HttpServer* s, HttpConn* c) { (void)s; (void)c; abort(); }
void http_conn_close_owned(HttpConn* c) { (void)c; abort(); }

static int calls, started, joined, fill;

static int start_worker(pthread_t* id, void* (*start)(void*), void* arg) {
    if (fill) {
        /* Each nested grow reserves another slot. Limit the recursion even
         * if the pool forgets to count pending starts against the cap. */
        if (++fill <= HTTP_POOL_MAX_WORKERS) http_pool_grow(arg);
        return EAGAIN;
    }
    switch (++calls) {
    case 2: return EAGAIN;  /* Stop initial creation after one worker. */
    case 3:
        http_pool_grow(arg);
        return EAGAIN;
    default: {
        int rc = pthread_create(id, NULL, start, arg);
        if (rc == 0) started++;
        return rc;
    }
    }
}

static int join_worker(pthread_t id) {
    int rc = pthread_join(id, NULL);
    if (rc == 0) joined++;
    return rc;
}

int main(void) {
    static HttpServer server;
    HttpConnectionPool* pool = http_pool_create(&server);
    if (!pool || calls != 2 || started != 1) return 1;
    http_pool_grow(pool);
    if (calls != 4 || started != 2 || pool->worker_count != started) {
        fprintf(stderr, "overlapping growth counted %d workers but started %d\n",
                pool->worker_count, started);
        return 1;
    }
    http_pool_grow(pool);
    if (started != 3 || pool->worker_count != started ||
        atomic_load(&http_pool_total_workers) != started) return 1;
    fill = 1;
    http_pool_grow(pool);
    if (fill - 1 != HTTP_POOL_MAX_WORKERS - started) return 1;
    fill = 0;
    http_pool_grow(pool);
    if (started != 4 || pool->worker_count != started) return 1;
    http_pool_destroy(pool);
    if (joined != started || atomic_load(&http_pool_total_workers) != 0) return 1;
    puts("PASS: overlapping growth joins only started workers");
    return 0;
}
