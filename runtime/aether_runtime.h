#ifndef AETHER_RUNTIME_H
#define AETHER_RUNTIME_H

#include "utils/aether_thread.h"
#include <stdint.h>

// Error codes
#define AETHER_SUCCESS 0
#define AETHER_ERROR_OUT_OF_MEMORY -1
#define AETHER_ERROR_INVALID_ARGUMENT -2
#define AETHER_ERROR_NOT_INITIALIZED -3

// Runtime configuration flags
#define AETHER_FLAG_AUTO_DETECT      (1 << 0)  // Record the CPU features detected
#define AETHER_FLAG_LOCKFREE_MAILBOX (1 << 1)  // Recorded only: no runtime path reads it
// Deprecated (#3374): accepted and ignored. There is no message pool; the
// flag stays defined so code that passes it still builds, and its bit is
// never given another meaning. aether_runtime_has_feature() reports it off.
// Removed at host ABI level 2 (docs/abi-policy.md, "Deprecated names").
#define AETHER_FLAG_LOCKFREE_POOLS   (1 << 2)
#define AETHER_FLAG_ENABLE_SIMD      (1 << 3)  // Recorded only: no runtime path uses AVX2
#define AETHER_FLAG_ENABLE_MWAIT     (1 << 4)  // Recorded only: no runtime path runs MWAIT
#define AETHER_FLAG_VERBOSE          (1 << 5)  // Print configuration on init

// Runtime configuration structure
typedef struct {
    int num_cores;
    int flags;
    int use_lockfree_mailbox;
    int use_lockfree_pools;     // deprecated (#3374): always 0, kept so the fields after it stay put
    int use_mwait;
    int use_simd;
} AetherRuntimeInitConfig;

// Runtime initialization
void aether_runtime_init(int num_cores, int flags);
void aether_runtime_shutdown(void);

// Command-line arguments (set by main, accessible from anywhere)
extern int aether_argc;
extern char** aether_argv;
void aether_args_init(int argc, char** argv);
int aether_args_count(void);

// The process's exit status when main() returns 0: a failure noted with
// aether_note_failure (std.spec's run_summary, for a failing suite) is not
// lost because main() dropped the verdict. A non-zero rc is kept as it is.
void aether_note_failure(int status);
int aether_main_status(int rc);
const char* aether_args_get(int index);

#ifdef _WIN32
// What a program's generated C calls instead of including <windows.h>
// (#2673): console setup at the start of main, the monotonic clock, and the
// cooperative-preemption yield.
void aether_console_init(void);
int64_t aether_clock_ns(void);
void aether_thread_yield(void);
#endif

// Reclaim a closure environment through the destructor stored in its first
// field. Safe on NULL and on an env with no destructor. #1398
void aether_closure_env_free(void* env);

// Return argv[0] — the path the OS launched the current process with.
// Borrowed pointer into the OS argv storage; do not free. Returns NULL
// when aether_args_init has not been called.
const char* aether_argv0(void);

// Return the raw argv vector captured by aether_args_init. Borrowed pointer
// into the OS argv storage; do not free or retain beyond process lifetime.
char** aether_argv_raw(void);

/* One-shot runtime seal of the argv accessors. After this returns,
 * aether_args_count() / aether_args_get() / aether_argv0() /
 * aether_argv_raw() behave as if argv had never been initialised
 * (returning 0 / NULL respectively); the internal pointer is cleared
 * so a later peek can't recover it. Idempotent — calling it twice is
 * a no-op. There is no unseal.
 *
 * Intended use: after main() has finished consuming command-line
 * arguments (parsing flags into config, etc.), call os.args_seal()
 * to prevent any later code — including imported libraries, plugin
 * callbacks, or untrusted Aether modules running inside the same
 * process — from peeking at the original argv. Complements the
 * compile-time `hide` / `seal except` scope directives, which deny
 * lexical access; this denies runtime access.
 *
 * Caveat: this is a co-operative Aether-side gate, not a kernel
 * boundary. The OS still has the original argv in process memory
 * (/proc/self/cmdline on Linux, sysctl on macOS) and code that
 * goes around the Aether accessors can still read it. The seal
 * defends against accidental late-stage Aether code touching argv,
 * not against an attacker with arbitrary execution. Pair with the
 * LD_PRELOAD libc sandbox if the threat model requires true
 * inaccessibility. */
void aether_args_seal(void);
int  aether_args_sealed(void);

// Configuration queries
const AetherRuntimeInitConfig* aether_runtime_get_config(void);
int aether_runtime_has_feature(int feature_flag);
void aether_runtime_print_config(void);

// Aether built-in `sleep(ms)` lowers to a call to this — a stable,
// prefixed symbol that won't collide with libc's `sleep` if user code
// declares `extern sleep(...)` for some other purpose. See issue #233.
void aether_sleep_ms(int ms);

// Legacy compatibility
static inline void aether_init(void) {
    aether_runtime_init(0, AETHER_FLAG_AUTO_DETECT);
}

static inline void aether_cleanup(void) {
    aether_runtime_shutdown();
}

#endif
