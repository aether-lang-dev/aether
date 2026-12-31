/* The host's deadline is not the script's to catch, whatever deadline the
 * script put on its own code, and that one ends with the code it limits. */
#include <stdio.h>
#include "libaether.h"
int aether_own(int64_t ms); int aether_swallow(void); int aether_later(void); int aether_slow(void);
int main(void){ int r;
 r=aether_own(20); printf("own %d outcome %d\n", r, aether_last_outcome());
 aether_set_call_deadline(30); r=aether_own(60000); printf("host first %d outcome %d\n", r, aether_last_outcome());
 aether_set_call_deadline(30); r=aether_swallow(); printf("swallow %d outcome %d\n", r, aether_last_outcome());
 aether_set_call_deadline(5000); r=aether_own(20); printf("own under host %d outcome %d\n", r, aether_last_outcome());
 aether_set_call_deadline(0); r=aether_later(); printf("later %d outcome %d\n", r, aether_last_outcome());
 aether_set_call_deadline(20); r=aether_slow(); printf("slow %d outcome %d\n", r, aether_last_outcome());
 return 0; }
