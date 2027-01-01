#include <stdio.h>
#include "libaether.h"

extern int aether_spin_tail(void);
extern int aether_spin_either(void);
extern void aether_spin_last(void);
extern int aether_fib_20(void);

static void ended(const char* what) {
    printf("%s %d\n", what, aether_last_outcome() == AETHER_DEADLINE);
    fflush(stdout);
}

int main(void) {
    aether_set_call_deadline(20);
    aether_spin_tail();
    ended("tail");
    aether_set_call_deadline(20);
    aether_spin_either();
    ended("either");
    aether_set_call_deadline(20);
    aether_spin_last();
    ended("last");
    aether_set_call_deadline(0);
    printf("fib %d\n", aether_fib_20());
    return 0;
}
