/* The library's stack check on a thread with a small stack of its own. */
#include <pthread.h>
#include <stdio.h>
#include "libaether.h"

extern int aether_run_wordy(void);

static void* call(void* arg) {
    (void)arg;
    aether_run_wordy();
    printf("outcome %d\n", aether_last_outcome() == AETHER_PANICKED);
    return NULL;
}

int main(void) {
    for (int i = 0; i < 2; i++) {
        pthread_attr_t a;
        pthread_t t;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 512 * 1024);
        if (pthread_create(&t, &a, call, NULL) != 0) return 1;
        pthread_join(t, NULL);
    }
    call(NULL);
    return 0;
}
