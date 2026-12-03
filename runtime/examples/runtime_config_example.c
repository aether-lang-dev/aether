// Example: the runtime configuration record
//
// aether_runtime_init() detects the CPU and records a core count and flags;
// aether_runtime_get_config() and aether_runtime_has_feature() read the
// record back. No scheduler, compiler or standard library path reads it, so
// the flags change nothing about how actors run (docs/runtime-config.md).

#include <stdio.h>
#include "../aether_runtime.h"
#include "../utils/aether_cpu_detect.h"

int main(void) {
    printf("aether_runtime_init(0, AETHER_FLAG_AUTO_DETECT | AETHER_FLAG_VERBOSE):\n");
    aether_runtime_init(0, AETHER_FLAG_AUTO_DETECT | AETHER_FLAG_VERBOSE);

    const AetherRuntimeInitConfig* config = aether_runtime_get_config();
    printf("Recorded: %d cores, flags 0x%02x\n\n", config->num_cores, config->flags);

    printf("Flags (recorded and printed; the scheduler reads none of them):\n");
    printf("  AETHER_FLAG_AUTO_DETECT      (0x%02x) - also record SIMD and MWAIT when the CPU has them, and LOCKFREE_MAILBOX\n", AETHER_FLAG_AUTO_DETECT);
    printf("  AETHER_FLAG_LOCKFREE_MAILBOX (0x%02x) - recorded only\n", AETHER_FLAG_LOCKFREE_MAILBOX);
    printf("  AETHER_FLAG_LOCKFREE_POOLS   (0x%02x) - deprecated, accepted and ignored (no message pool)\n", AETHER_FLAG_LOCKFREE_POOLS);
    printf("  AETHER_FLAG_ENABLE_SIMD      (0x%02x) - recorded only\n", AETHER_FLAG_ENABLE_SIMD);
    printf("  AETHER_FLAG_ENABLE_MWAIT     (0x%02x) - recorded only\n", AETHER_FLAG_ENABLE_MWAIT);
    printf("  AETHER_FLAG_VERBOSE          (0x%02x) - print the record on init\n", AETHER_FLAG_VERBOSE);

    aether_runtime_shutdown();
    return 0;
}
