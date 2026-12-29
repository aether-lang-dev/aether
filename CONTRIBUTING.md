# Contributing to Aether

Thank you for your interest in Aether. This page starts with the path from
a fresh clone to an opened pull request, then says how changes are judged
here, then gives the map of the source. Everything after
[Reference](#reference) is detail you look up when a change needs it.

Questions go to [Discussions](https://github.com/aether-lang-dev/aether/discussions)
(Q&A). Tasks that need no deep knowledge of the compiler carry the
[`good first issue`](https://github.com/aether-lang-dev/aether/issues?q=is%3Aissue+is%3Aopen+label%3A%22good+first+issue%22)
label, each with the files to read and how to test it.

## Your first contribution

**1. Get the tools.** A C compiler (gcc or clang) and GNU make. On Windows,
use the MSYS2 MinGW 64-bit shell ([Building from source on Windows](docs/getting-started.md#building-from-source-on-windows)).
Aether compiles to C, so nothing else is needed for the compiler and the
standard library. The checks in step 6 also need Python 3 (`python3`,
`python` or `py -3`): without it,
`make check-docs` and `make check-tests` print a skip line instead of
checking, which is easy to mistake for a pass.

**2. Clone and build.**

```bash
git clone https://github.com/aether-lang-dev/aether.git
cd aether
make ae                      # the compiler (build/aetherc) and the ae tool (build/ae)
./build/ae run examples/01-language/01-hello.ae
```

The build of the compiler, `ae` and the standard library takes about a
minute and a half on GitHub's Linux and macOS ARM64 runners, two minutes
on macOS x86_64 and three and a half on Windows under MSYS2 (release run
[46720338079](https://github.com/aether-lang-dev/aether/actions/runs/46720338079)).

**3. Run the tests near your change.** One file or one directory:

```bash
./build/ae test tests/regression/base64_padded_tail_no_overflow.ae
./build/ae test tests/syntax
make test                    # the C unit tests of the compiler and runtime
```

One test file takes seconds. `make test-ae` runs every `.ae` test (the
sweep CI runs) and is the long step: CI splits it over two machines on
macOS and Windows, and each CI machine's `make ci` takes 11 to 22 minutes (CI run
[46719363119](https://github.com/aether-lang-dev/aether/actions/runs/46719363119)).
Run it before you open the PR rather than after each edit.

**4. Make the change, with a test that fails without it.** A fixed bug
gets a regression test in `tests/regression/` (its top comment says what
failed and why the test catches it; see [tests/regression/README.md](tests/regression/README.md)).
A program the compiler must refuse goes in a `tests/integration/<name>_reject/`
directory with a shell script that checks the error. Run the test on the
code before your change and watch it fail: a test that cannot fail tests
nothing ([Prove the test can fail](#prove-the-test-can-fail)).

**5. Record the change.**

```bash
make add-changelog SECTION=fixed SLUG=1234-short-name   # or added, changed
```

Write one bullet in the file it creates, as a user should read it
([Changelog convention](#changelog-convention-a-fragment-of-your-own)). If
the change alters what a program can write or what it does, update
[docs/language-reference.md](docs/language-reference.md) or the module's
README in the same PR.

**6. Check what CI checks.**

```bash
./build/ae fmt std examples tests     # the formatter CI enforces
make check-docs check-tests           # the docs' code compiles; tests follow the suite's rules
make test-ae                          # the whole .ae sweep
```

`make ci` runs the full suite for your platform; CI runs Linux, macOS,
Windows and FreeBSD on every pull request, so you do not need all of them
locally.

**7. Open the pull request.** The template asks what changed, which issues
it closes (`Closes #N`, one keyword per issue), the test that failed first,
and what you ran. A maintainer reviews it; CI must be green to merge.

## How changes are judged here

- **Root cause, not the symptom.** A fix goes where the cause is. A change
  that makes one program pass while the same bug stays reachable another
  way is sent back. If the real fix is larger than the issue suggested, say
  so in the PR.
- **One ownership model.** Strings, closures and the values built from them
  are reference counted by the compiler under four rules, R1 to R4, in
  [docs/design/ownership-model.md](docs/design/ownership-model.md). A change
  to the compiler, runtime or std that creates, stores, passes or frees such
  a value follows them, with no special case for one shape. Read that page
  before your first change in `compiler/codegen/` or `runtime/`.
- **Nothing that worked stops working.** When a fix has to refuse a program
  that used to compile, it gives that program a correct way to say the same
  thing, and the error message names it.
- **Measured, not guessed.** A change made for speed shows numbers from
  `make bench-core` against `main`; a change that might cost speed shows
  that it does not.
- **Tests are the contract.** A regression test is not deleted when the
  feature is rewritten; the bug it holds stays a bug.
- **Changes written with an AI agent** follow [AGENTS.md](AGENTS.md), which
  gives agents the same rules in the form they need.

## Where things are

| Path | What it holds |
|---|---|
| `compiler/parser/` | Lexer and parser: source to AST |
| `compiler/aether_module.c` | Imports: finds modules and merges them into one program |
| `compiler/analysis/` | Type checker, inference, effect and purity checks |
| `compiler/codegen/` | C generation (`codegen_expr.c`, `codegen_stmt.c`, `codegen_actor.c`) |
| `runtime/` | Actors, mailboxes, the multi-core scheduler, memory, panics |
| `std/<module>/` | The standard library: `module.ae`, its C, its README and tests |
| `contrib/` | Optional modules outside std (sqlite, quickjs, vulkan, ...) |
| `tools/` | `ae` (`ae.c` and `ae_*.c`), the formatter, the cache, bindgen |
| `tests/` | `regression/`, `integration/`, `syntax/`, `compiler/` and `runtime/` (C unit tests), `ownership_grid/` |
| `examples/` | The learning path, `01-language` to `08-rosetta`, each checked by CI |
| `docs/` | Guides and reference: [the map](docs/README.md); [the compiler tour](docs/compiler-tour.md) follows one program through every stage, for a first change in the compiler |

## Reference

The rest of this page is reference: the code style, how tests are built,
what CI runs, portability, review heuristics and releases.

## Code Style

### General Guidelines

- Use 4-space indentation (no tabs), match the surrounding C, which is
  4-space throughout `compiler/`, `runtime/`, `std/`, and `tools/`
- Keep lines to a readable width; wrap long comments rather than long code
- Use descriptive variable and function names
- Comment the non-obvious (why, not what); the codebase leans heavily on
  explanatory comments at tricky codegen / ownership sites

### Naming Conventions

```c
// Types: PascalCase
typedef struct AetherModule { ... } AetherModule;

// Functions: snake_case
void parse_expression(Parser* parser);
ASTNode* create_ast_node(ASTNodeType type);

// Variables: snake_case
int token_count = 0;
const char* module_name = "std.io";

// Constants: UPPER_SNAKE_CASE
#define MAX_TOKENS 1000
#define DEFAULT_BUFFER_SIZE 4096

// Private functions: static with leading underscore (optional)
static void _internal_helper(void);
```

### File Organization

```c
// 1. Includes (system headers first, then local)
#include <stdio.h>
#include <stdlib.h>
#include "aether_types.h"
#include "aether_parser.h"

// 2. Constants and macros
#define MAX_BUFFER 256

// 3. Type definitions
typedef struct { ... } MyStruct;

// 4. Forward declarations
static void helper_function(void);

// 5. Global variables (avoid when possible)
static int global_counter = 0;

// 6. Function implementations
void public_function(void) {
    // Implementation
}

static void helper_function(void) {
    // Implementation
}
```

### Memory Management

- Always check for `NULL` returns from allocation functions
- Free all allocated memory
- Use `defer` statement when available for automatic cleanup
- Run Valgrind to verify no memory leaks

```c
// Good
char* buffer = malloc(256);
if (!buffer) {
    return NULL;
}
// ... use buffer ...
free(buffer);

// Keep the acquire and its free visually paired, and free on every
// return path. `goto cleanup;` is the idiomatic C escape for functions
// with several early exits.
```

(The `defer` statement is an *Aether*-language feature that lowers to a
scope-exit free; it is not available in the runtime's C code, C
contributions free explicitly.)

## Stdlib modules

When adding a new module, decide first whether it belongs in `std/`
(stability commitment, shipped with every Aether build) or `contrib/`
(opt-in, can evolve without stability constraint). The rubric is in
[docs/stdlib-vs-contrib.md](docs/stdlib-vs-contrib.md).

Once you know the placement, follow the canonical module pattern in
[docs/stdlib-module-pattern.md](docs/stdlib-module-pattern.md).

The short version: fallible C functions get a `_raw` suffix and a
Go-style `(value, err)` Aether wrapper; pure/infallible functions stay
raw without a suffix; intentionally void fire-and-forget APIs (like
`log.write`) and DSL builders (like the `std.host` manifest builders)
don't get wrappers. See [std/fs/module.ae](std/fs/module.ae) for the
reference implementation.

### Changing a stdlib parameter's TYPE, grep all callers first

When a PR widens or replaces a parameter's type in a stdlib wrapper,
the canonical case is `int` → a tagged-int type like `Duration`, but
also `string` → an enum-like, or a positional arg → a struct, the old
call shape can still parse where the new type isn't yet enforced. The
`Duration` case in particular is now checked: passing a bare `int` /
`long` / `float` where a `Duration` is expected is rejected at compile
time ("Cannot pass … where Duration expected", `compiler/analysis/
typechecker.c`), for both extern and user-defined callees. But not every
type-widening has that guard, and a value that *does* slip through is
reinterpreted in the new unit (5 nanoseconds instead of 5 seconds, say)
a silent bug: green build, locally-passing test, CI failure on the
platform where the value matters.

So before merging a parameter-type change, grep the whole tree for
callers and update them rather than assuming the typechecker will catch
every stale call site:

```bash
# Callers of the wrapper you just changed
grep -rn "client\.set_timeout(" tests/ examples/ std/
grep -rn "server_set_keepalive(" tests/ examples/ std/

# Or, more generally, anything that compiles your wrapper-internal
# extern symbol, externs may surface in unexpected places.
grep -rn "http_request_set_timeout" tests/ examples/ std/
```

Bare integers at call sites that should now be a domain-typed value are
the most common miss; check `examples/` too, not just `tests/`.

## Adding a language feature

A new keyword, operator or checker rule touches code nobody on the PR is
looking at: every program that already uses the word as a name, and every
construct the new rule has to see through. Before writing the parser change,
settle these, and write them into the feature's doc section first (the
`move` section of `docs/isolated.md` is the worked example):

- **Contextual, not reserved.** A new word is recognised only where nothing
  else can stand (before a name on the same line, at the head of a
  declaration), and stays an ordinary identifier everywhere else. `state`,
  `quote`, `enum`/`type`/`fn` and `move` work this way; see the notes under
  *Keywords* in `docs/language-reference.md`. Grep `std/`, `contrib/`,
  `tests/` and `examples/` for the word used as a function, variable or field
  (`mem.move(dst, src, n)` and `fs.move(a, b)` both predate the operator), and
  add a test that those still compile.
- **The types it accepts, and a message for the rest.** Say which operand
  types the feature applies to and refuse every other one with an error of
  its own, rather than letting it through to do nothing (`move` on an `int`
  would claim a transfer the runtime never makes). Each refusal gets a
  negative test.
- **Every construct a flow-sensitive check must see through.** `if`/`else`,
  loops (a value consumed in one iteration is gone in the next), `match` and
  `switch` arms, closures (a capture, and a use inside the closure body),
  early `return`, `try`/`catch`, and `defer`. A `defer` runs where its block
  ends, newest first, not where it is written, so a checker evaluates it at
  the block's exit: `defer bytes.free(b)` followed by `r ! Chunk { data: move b }`
  is a use after the move, reported against the `defer`.
- **What is not done yet.** Say so in the doc section, with the issue that
  tracks it, so the next reader does not take the gap for a bug or build on
  it.

## Adding Tests

### Test Structure

Tests are located in the `tests/` directory and use the test harness framework.

```c
#include "test_harness.h"

// Simple test
TEST(my_feature) {
    ASSERT_EQ(add(2, 3), 5);
    ASSERT_TRUE(is_valid("test"));
}

// Test with category
TEST_CATEGORY(hashmap_string_to_int, TEST_CATEGORY_COLLECTIONS) {
    // The plain hashmap_create takes an initial capacity plus the six
    // key/value function pointers; the string→int helper is the
    // one-argument convenience used across the collections tests.
    HashMap* map = hashmap_create_string_to_int(16);
    ASSERT_NOT_NULL(map);
    hashmap_free(map);
}
```

### Test Categories

- `TEST_CATEGORY_COMPILER` - Lexer, parser, type checker, code generator
- `TEST_CATEGORY_RUNTIME` - Actor system, scheduler, message passing
- `TEST_CATEGORY_COLLECTIONS` - HashMap, Set, Vector, PriorityQueue
- `TEST_CATEGORY_NETWORK` - HTTP, TCP, networking utilities
- `TEST_CATEGORY_MEMORY` - Arena allocators, memory pools, leak detection
- `TEST_CATEGORY_STDLIB` - Standard library functions
- `TEST_CATEGORY_PARSER` - Parser-specific tests
- `TEST_CATEGORY_OTHER` - Miscellaneous tests

### Assertion Macros

```c
ASSERT_TRUE(condition)          // Assert condition is true
ASSERT_FALSE(condition)         // Assert condition is false
ASSERT_EQ(expected, actual)     // Assert equality (integers)
ASSERT_NE(expected, actual)     // Assert inequality
ASSERT_STREQ(expected, actual)  // Assert string equality
ASSERT_STRNE(expected, actual)  // Assert string inequality
ASSERT_NULL(ptr)                // Assert pointer is NULL
ASSERT_NOT_NULL(ptr)            // Assert pointer is not NULL
```

### Running Tests

```bash
# Type-check without compiling (skips codegen + link, much faster on iteration)
ae check file.ae

# The C unit tests of the compiler and runtime
make test

# Every .ae test (the sweep), and both together
make test-ae
make test-all

# Build and run every example, checking what it prints
make examples

# Every C source with its own main() that no target links (runtime examples,
# micro-benchmarks, demos). They rot silently otherwise; this compiles each.
make check-standalone

# One category (compiler, runtime, network, memory, ...); --list names every
# test and its category without running any
./build/test_runner --category=collections

# With Valgrind
make test-valgrind

# With AddressSanitizer
make test-asan

# The C unit tests and the whole .ae corpus with everything under UBSan
# (Linux, macOS); fails on any report, listed in build/ubsan/reports
make test-ubsan

# The C unit tests and the actor, scheduler and std.net .ae tests under
# ThreadSanitizer, with clang (Linux, macOS, not under ulimit -v); fails on any
# report, listed in build/tsan/reports
make test-tsan
```

### Prove the test can fail

A test that has never failed has not been shown to work. A green run proves
the test ran, not that it would notice the bug.

- **A bug-fix test must fail against the unfixed code.** Revert the fix
  locally (copy the changed file aside and restore it afterwards, rather than
  `git stash`, which can drop staged changes or pop someone else's stash),
  rebuild, run the new test, and watch it fail with the symptom from the
  issue. Then restore the fix. Say so
  in one line of the PR description: "fails on main with ..., passes with the
  fix."
- **Logic changes in a std module: run the mutation tester on it.**
  `ae run examples/06-tooling/02-mutation/mutate.ae -- <sut.ae> <test.ae>` makes
  small semantic changes to the subject (`>=` to `<`, `==` to `!=`, a string
  literal to empty) and reruns the suite; see `docs/mutation-testing.md`.
  Add tests that kill the survivors on the lines you changed, or say in the
  PR why a survivor is acceptable (an equivalent mutant, a cosmetic path).
- **Safety properties get this deliberately.** In crypto, TLS,
  authentication and the sandbox, remove the guard and confirm a test
  notices. `docs/writing-security-sensitive-code.md` has the review
  checklist for crypto, TLS and authentication changes.

### Aether-level tests (`std.spec` + `ae test`)

The `TEST(...)` macros above are the C unit layer. Tests written *in
Aether* use the `std.spec` BDD framework (`describe` / `it` /
`before_each` / `after_each`, plus flat and fluent assertions) and are
run by the `ae test` discovery runner. A test file is a standalone
program whose exit code is the verdict — `0` all-passed, non-zero
failed:

```aether
import std.spec

main() {
    fw = spec.init()
    spec.describe(fw, "calculator") {
        spec.it("adds") callback {
            spec.assert_eq(add(2, 3), 5, "2 + 3")
        }
        spec.it("prefers the fluent style") callback {
            spec.expect_int(abs(-7)).to_equal(7)
        }
    }
    return spec.run_summary(fw)
}
```

```bash
ae test                    # every test_*.ae / *_test.ae under tests/
ae test path/to/file.ae    # one file
ae test --format=tap       # aggregated TAP v13 (or --format=aeocha-v1)
```

Name files `test_*.ae` or `*_test.ae` so `ae test` discovers them.
Assertions are soft (a failure records and continues), so prefer several
small checks over one compound condition. See
[docs/testing.md](docs/testing.md) for the full assertion surface, the
fluent chain, custom matchers, and structured reporting.

The in-tree `.ae` regression suite (`tests/regression/*.ae`, run by
`make test-ae`) predates `std.spec` and mostly uses hand-rolled
`fail()` + `exit(1)`; that idiom still works and `ae test` reads its exit
code the same way. New Aether-level tests should prefer `std.spec`.

### Where a std module's tests live (#1584)

A stdlib module owns its unit tests: `std/<mod>/test_*.ae`, beside the
`module.ae` they cover, written against `std.spec` (the older hand-rolled
`fails = fails + ck(...)` shape still works). `make test-ae` sweeps them
with the rest of the suite, and the PR that changes `std/<mod>` shows its
tests in the adjacent hunk rather than three directories away.

- **They are tests, not payload.** Every copy site that ships `std/` —
  `make install`, `install.sh`, the three `release.yml` arms and
  `make test-release-archive` — strips `std/**/test_*.ae` again, and
  `test-release-archive` / `test-install` fail if one survives. Add a new
  copy site and you add the strip.
- **They are not modules.** The resolver only ever looks for
  `<path>/module.ae`, so `import std.deque.test_deque` cannot resolve
  (`tests/integration/std_spec_not_importable/` proves it). Never put a
  `module.ae` in a test directory.
- **Census or waiver.** `make check-tests` runs
  `tests/scripts/check_module_specs.py`: every `module.ae` under `std/`
  has a co-located spec, or a test under `tests/` that imports it, or a
  one-line waiver in that script saying where it is covered. A new module
  with none of the three fails the build. The waiver list only shrinks:
  a waiver for a module that gained a spec is itself a failure.
- **Adoption, not migration.** `tests/integration/` keeps everything
  cross-module or harness-shaped (shell drivers, server/client fixtures,
  ports), and the central regression files stay where they are — moving
  them breaks `git log --follow` and doc links. A module you are touching
  gains a co-located spec; `AE_SPECS_VERBOSE=1` on the census prints the
  remaining backlog.

### Two marker files a shell-test directory can carry

`make test-ae` hands each `tests/integration/<name>/` directory to a worker
and runs its `test_*.sh` drivers one after another, because two drivers in
one directory may share fixed ports or build outputs. Three markers change
that:

- **`DRIVERS_INDEPENDENT`** — the directory's drivers share nothing, so each
  becomes its own scheduling unit (the wycheproof suites, which otherwise
  serialise ~6 minutes onto one worker).
- **`NEEDS_EXTERNAL_TOOLCHAIN`** — the directory cannot run without software
  this repository does not provision, so the default sweep leaves it out and
  `make test-optional` runs exactly those. The file's first line says what is
  needed and is printed when the target runs. A test that can only "pass" by
  skipping does not belong in a gate (#2132 §3); `AE_SWEEP_OPTIONAL=1 make
  test-ae` puts them back in for a run that has the toolchain.
- **`RUN_ALONE`**: the directory's test asserts on its own timing (one size's
  CPU time within a multiple of another's), which a machine with every core
  busy distorts: the larger case loses more to the shared caches, and a linear
  check read 8x (#3604). It runs after the parallel phase, one at a time,
  still in its shard and in the verdict. The marker is for that kind of
  assertion only: anything else that fails under load is a bug in the test.

### Files a test writes

Two sweeps on one machine (two checkouts, or parallel agents) run the same
tests at once, so a test that writes `"${os.temp_dir()}/my_test"` or
`/tmp/my_test` has the other run delete or overwrite it mid-test (#2770,
#2771). A test program names what it writes under the temp directory with
its process id, `"${os.temp_dir()}/my_test_${os.getpid()}"`, or writes
inside a directory from `fs.make_temp_dir`, and removes it when done. A
shell test makes a directory of its own, `TMP="$(mktemp -d)"` removed by
`trap 'rm -rf "$TMP"' EXIT`, and writes there. `make check-tests` runs
`tests/scripts/check_ae_tmp.py`, which rejects a fixed name under
`os.temp_dir()` or `/tmp` that a test `.ae` writes, and
`tests/scripts/check_shell_tmp.py`, which rejects a fixed `/tmp/<name>` in a
shell test's code. A write that must fail (and so cannot collide), or a path
in a container of the test's own, is marked `tmp-ok: <why>`.

### Ending what a shell test starts

A driver that starts a server or client with `prog &` ends it through
`tests/lib/server_jobs.sh` (`kill_server`, `stop_server`, `signal_server`),
never with `kill "$pid"`. On Windows a signal sent to the MSYS2 stand-in of a
native program makes the MSYS2 runtime signal unrelated processes found
through recycled parent pids, the CI step's own shell among them (#2479); the
helpers end the program itself there, and send a signal to a job elsewhere.
`make check-tests` runs `tests/scripts/check_shell_kills.py`, which rejects a
`kill` of a pid held in a variable or of a job (`kill %1`: on Windows the
job's process is the same stand-in), `pkill`, `killall`, and `timeout(1)` or
`gtimeout` (as a command, or held in a variable as a command prefix) in
`tests/**/*.sh`; a test bounds a command of its own with the sweep's limit,
below (#3154). `kill -0 "$pid"` (a liveness probe) is fine; a POSIX-only test
whose subject is a signal to a process that is no job of the script, or a
script that never runs under MSYS2, marks that line `kill-ok: <why>`.

### Tests of the build cache

A test that asserts a build was, or was not, served from the cache runs a
toolchain of its own: `own_toolchain "$TMP/tree"` from
`tests/lib/own_toolchain.sh`, which sets `AE`, `AETHERC` and `AETHER_HOME`, and
a cache of its own in `AETHER_CACHE_DIR`. The key covers every archive under
`build/` and `build/contrib/`, and other tests of the sweep build archives
there. A build during which one appears is rightly not stored, and a test on
the shared tree then fails with nothing wrong.

### Test time limits

Every test the sweep runs has a time limit: 120 s for a `.ae` test
(`AE_TEST_TIMEOUT`) and 600 s for its build (`AE_TEST_BUILD_TIMEOUT`), 420 s
for a shell driver (`AE_SH_TEST_TIMEOUT`), and each `make ci` stage its own
(tests/scripts/run_stage.sh). A shell driver whose own work is long by nature
raises its limit with a `# sweep-timeout: SECONDS` line in its first 40 lines
(never lowering it below the default; see cross_ios, which builds the runtime
three times), sized for the slowest runner and not the typical one. A test past its limit is ended with everything
it started and fails as `[TIMEOUT]`. The runners take the limit from
`tests/lib/sweep_timeout.sh`: `timeout(1)` (or `gtimeout`) on Linux and macOS,
and on Windows a job object around the test, which a native watchdog
(`tests/lib/sweep_watchdog.c`, compiled into `build/` on first use) ends with
TerminateJobObject. Windows never gets `timeout(1)`: its signal to a hung
test's native programs would make the MSYS2 runtime signal unrelated
processes, as above (#2758). A runner script of your own, or a test that
bounds a client or a compile of its own, does the same (#3154):

```sh
. "$root/tests/lib/sweep_timeout.sh"
sweep_timeout_bound TO "$root" 60
$TO ./build/my_check   # exits 124 when the limit ends it
```

## Pull Request Requirements

### Docs-only PRs: skip CI with `[skip actions]`

If a PR (or its commits) changes **only** Markdown / prose, `*.md`,
`docs/`, `CHANGELOG.md`, the README, comments-as-prose, and touches no
code, tests, build, or workflow files (`.c`, `.h`, `.ae`, `Makefile`,
`tools/`, `.github/`, `install.sh`), put **`[skip actions]`** in the
commit message. GitHub reads that token (also `[skip ci]` / `[ci skip]`)
from the branch's **HEAD commit** and skips the entire workflow run, so
a one-line doc fix doesn't spin up the dozen-runner build matrix.

```
docs: fix typo in getting-started [skip actions]
```

This conserves GitHub Actions minutes. Two cautions: it must be the HEAD
commit that carries the token (a docs-only PR with a later code commit
should NOT skip), and only use it when the change genuinely cannot
affect a build, anything under `.c` / `.ae` / `Makefile` / `tools/` /
`.github/` must run the full suite below. Skipping CI means the PR shows
no status checks, so a maintainer merges it on review alone.

### Before Submitting

Keep checked-in Aether source canonically formatted; CI enforces this
(`tests/integration/fmt_gate/`):

```bash
./build/ae fmt std examples tests
```

Run the full CI suite locally, this is the same suite that GitHub Actions runs:

```bash
make ci          # Full 9-step suite with -Werror (compiler, tests, examples, smoke tests)
HARDEN=1 make ci # Hardened-build sweep (-fstack-protector-all + _FORTIFY_SOURCE=2);
                 # required for any PR that touches C in compiler/, runtime/, or std/.
                 # Catches unchecked memcpy / printf-format-injection bugs early.
                 # See docs/build-system.md "Hardening" for the full flag rationale.
```

This covers your current platform. To verify cross-platform compatibility:

```bash
# Cooperative scheduler (all platforms, no Docker)
make ci-coop

# Windows cross-compilation (requires Docker or mingw-w64)
make docker-ci-windows       # Docker (recommended)
make ci-windows              # or: brew install mingw-w64 (macOS) / apt install mingw-w64 (Linux)

# WebAssembly (requires Docker)
make docker-ci-wasm

# ARM embedded (requires Docker)
make docker-ci-embedded

# All portability checks at once
make ci-portability
```

**Platform coverage:**

| Your platform | `make ci` covers | Cross-platform via Docker |
|--------------|-----------------|--------------------------|
| macOS | macOS Clang | `docker-ci-windows`, `docker-ci-wasm`, `docker-ci-embedded` |
| Linux | Linux GCC | `docker-ci-windows`, `docker-ci-wasm`, `docker-ci-embedded` |
| Windows (MSYS2) | Windows MinGW | `docker-ci-wasm`, `docker-ci-embedded` (Docker on WSL2) |

**No OS can locally test another OS natively.** macOS cannot be virtualized on Linux/Windows. Windows build+run requires MSYS2. The Docker targets above provide cross-compilation syntax checking only. The one exception is Windows *runtime* behaviour: `tests/scripts/windows_wine_sweep.sh` cross-builds each test to a PE and executes it under Wine, which is exactly what CI's "Windows / runtime under Wine" lane does, and it runs on any workstation, arm64 Macs included, in seconds per file instead of a ten-minute CI round trip. See [Reproducing the Wine lane locally](docs/build-system.md#reproducing-the-wine-lane-locally). If your changes touch platform-specific code (`_WIN32`, `__APPLE__`, `system()`, file paths, symlinks, PATH lookup, process spawning, sockets), run that sweep, and still wait for the MSYS2 CI results before merging.

> **Gotcha, new runtime C symbols and the WASM build.** The `ci-wasm` target compiles a *hand-curated minimal* runtime source list (`RUNTIME_FILES` in the Makefile), **not** the main `RUNTIME_SRC`. If you add a `runtime/`/`std/` C file whose symbol the compiler *emits a call to* (e.g. a codegen startup hook), you must also add that file to the WASM list, or `wasm-ld` fails with `undefined symbol: …` even though every native platform links fine. Keep such symbols self-guarded so the WASM object is a portable no-op. Run `make docker-ci-wasm` whenever you add a runtime symbol that codegen references unconditionally.

### CI permutations run on every PR

GitHub Actions runs a matrix of builds on every pull request. Every target
must be green before a PR can be merged. Plan your code changes with this
matrix in mind:

(Exact runner labels move with GitHub's images and the workflow files;
treat `.github/workflows/` as authoritative and this as the shape.)

| Target | Compiler | What trips up PRs |
|---|---|---|
| **Linux GCC** | `gcc` | `-Werror` strictness; pedantic `-Wall -Wextra` |
| **Linux Clang** | `clang` | Different warning surface than GCC |
| **Linux Hardened** | `gcc`, `HARDEN=1` | `-fstack-protector` / `_FORTIFY_SOURCE` / format-security promoted to errors |
| **macOS ARM64 + x86_64** | Apple Clang | BSD-style tools; no `/proc`; different `stat(2)` fields; Gatekeeper on fresh binaries; intel-specific codegen corners |
| **Windows MSYS2** | MinGW-w64 GCC | `#ifdef _WIN32` branches actually execute; POSIX syscalls (`symlink`, `readlink`, `fork`, `execvp`, `pipe`) are absent or stubbed; `/bin/sh` / `rm` / `ln` not guaranteed; path separators; `_mkdir`/`_unlink` instead of `mkdir`/`unlink`; `$PATH` uses `;` not `:` |
| **`ci-coop`** | `gcc`, `AETHER_NO_THREADING` | Cooperative scheduler only, tests that assume pthreads / `spawn` semantics may behave differently |
| **AddressSanitizer** | Clang/GCC | Any use-after-free / leak in your new C code (runs on Linux and macOS) |
| **UBSan** (`ubsan.yml`) | `gcc`, `make test-ubsan` | Undefined behaviour in the C you add or the C a program compiles to: signed shifts that overflow, misaligned loads, null stores. Runs on PRs touching compiler/, runtime/, std/, tools/ or the Makefile, and nightly |
| **TSan** (`tsan.yml`) | `clang`, `make test-tsan` | A data race, a lock-order inversion or a thread never joined in the actors, the scheduler or std.net, in the C you add or the C a program compiles to. Runs on PRs touching compiler/, runtime/, std/, tools/ or the Makefile, and nightly |
| **Valgrind** | Linux | Same, slower, catches a slightly different set |

(A local `make ci-windows` cross-builds with `x86_64-w64-mingw32-gcc`;
the PR-gating Windows job is the native MSYS2 build above.)

The Windows targets are where most new-feature PRs fail first, because
the existing stdlib has `_WIN32` stubs for anything POSIX-specific
(symlinks, `fork`/`exec`, `readlink`, `/proc`, signals, dotfiles-by-default,
`:` as PATH separator). If your feature adds a new stdlib function, you
should assume Windows gets a stub that returns failure until a proper
Win32 backend lands, and your tests should **detect the stub and skip
gracefully** rather than assert success and crash the matrix.

### Coding for portability

Anticipate the CI permutations while writing the feature, not after the
first red build. A few patterns the stdlib and existing tests use:

**1. Detect the platform at the top of a test and skip the parts that
don't apply.** Ask the build, never the environment: an Aether program
compares `os.platform()` (compiled into the binary, `"windows"` on Windows),
and a shell test cases on `uname -s` (`MINGW*|MSYS*|CYGWIN*` on Windows).
The `OS=Windows_NT` variable is not a test of the platform: a shell started
without the user's environment, such as an MSYS2 login shell run from Git
Bash, does not carry it, and the test then takes its POSIX branch on Windows
and fails (#3119, #3160). `make check-tests` rejects a `getenv("OS")` in a
program and a read of `$OS` in a shell script that never sets it. This is
cleaner than probing a stub function because the SKIP message self-documents
*why*:

```aether
import std.os
main() {
    if os.platform() == "windows" {
        println("SKIP os_which: Windows backend not yet implemented")
        return
    }
    // …POSIX-only assertions below…
}
```

**2. Alternatively, probe a call that's known to fail on the platforms
you haven't implemented.** Existing example:
`tests/syntax/test_await_io.ae` calls `net.pipe_open()` and prints
`SKIP: pipe() unavailable (non-POSIX platform)` if the return is
negative. This is useful when the platform boundary is narrower than
"all of Windows", e.g. a stub that happens to fail, or a feature that
depends on a capability you can't name directly.

**3. Split a test that has both portable and non-portable sub-cases.**
In `tests/syntax/test_fs_stdlib_bundle.ae`, `fs_mkdir_p` and `fs_unlink`
work on Windows (they wrap `_mkdir` / `_unlink`), but `fs_symlink`,
`fs_readlink`, and `fs_is_symlink` are stubbed. The test runs mkdir_p
and unlink on every platform, and wraps the symlink sub-cases in
`if is_windows == 0 { … }`. Each platform gets the coverage it can
actually provide.

**4. On the C side, stub don't fake.** When you add a POSIX function
to a stdlib `.c` file, wrap the real implementation in `#ifndef _WIN32`
and provide a Windows branch that returns 0 / NULL / -1 following
whatever convention the rest of the file uses. Do NOT try to emulate
the POSIX behavior using the closest Win32 API unless you've actually
tested it, the CI will catch it, but so will your users, and a stub
that fails loudly is better than a half-broken fake. File a follow-up
issue for the real Windows backend at the same time so it doesn't
rot.

**5. On the C side, use `<errno.h>` after every POSIX syscall, not
`system()` of an equivalent shell command.** `system("ln -s …")` doesn't
exist on Windows (no `/bin/sh`, no `ln`). Direct `symlink(2)` at least
has a clean `#ifndef _WIN32` boundary.

**5a. Aether `long` lowers to `int64_t` on every platform; on the C
side, use `int64_t` (or `long long`), never C `long`.** On Windows
(LLP64) C `long` is 32-bit; on LP64 Linux/macOS it's 64-bit. If a
stdlib C function whose return is exposed as Aether `long` declares the
return type as C `long`, the function writes 4 bytes into Aether's
8-byte slot on Windows and either truncates large values or sign-extends
garbage into the upper 32 bits. Same hazard for out-parameters
(`long*` → `long long*` / `int64_t*`) and parsers (`strtol` →
`strtoll`). PR #562 (`fix(std.string): to_long 64-bit on Windows
too`, commit `8df0c4c`) is the canonical instance, Linux CI was happy,
Windows CI surfaced the truncation. Default to `int64_t` from
`<stdint.h>` for explicit width; reach for `long long` only when an
older library API forces your hand.

**5b. POSIX typedefs that MinGW doesn't have, cast through `long` or
`int64_t` at the assignment site.** Some typedefs are POSIX-only and
silently absent on MinGW, where the underlying struct fields are
plain integer types instead. Writing a literal cast through the POSIX
typedef name builds fine on Linux/macOS and fails compilation on the
Windows matrix runners with `error: 'X' undeclared`. The portable
play is to cast through the underlying type (which both sides accept
without warning), not the typedef.

| POSIX typedef | POSIX target type | MinGW field type | Portable cast |
|---|---|---|---|
| `suseconds_t` | `struct timeval.tv_usec` | `long` | `(long)` |
| `ssize_t` | `read`/`write` return | `intptr_t` / `int` | `(long long)` or `(intptr_t)` |
| `off_t` | `lseek` / `fseeko` | `long` (32-bit on MinGW unless `_FILE_OFFSET_BITS=64`) | `(int64_t)` and use `_lseeki64` on Windows |

The general rule: if a cast names a typedef, check whether MinGW's
`<sys/types.h>` actually defines it. When in doubt, cast through the
explicit-width type from `<stdint.h>` or the plain integer type the
struct field declares it as.

**5c. In shell tests, BSD `sed -i` needs an explicit backup suffix;
GNU `sed -i` does not.** Linux ships GNU sed, macOS ships BSD sed.
`sed -i 's/a/b/' file.txt` works fine on Linux and **fails on
macOS** with `sed: 1: "…": invalid command code f` BSD sed reads
the next argument as the backup-suffix and parses the s-expression
as the file path. The portable shapes:

```bash
# BAD, Linux-only
sed -i 's/v1/v2/' "$file"

# GOOD, works on both BSD and GNU sed (the '' is the empty
# backup-suffix BSD sed wants; GNU sed treats it as a no-op file)
sed -i '' 's/v1/v2/' "$file"   # NB: only correct on BSD!

# BETTER, works everywhere because both seds accept -i<suffix>
sed -i.bak 's/v1/v2/' "$file" && rm "$file.bak"

# BEST when you don't actually need a regex, just rewrite the file
cat > "$file" <<'EOF'
new content
EOF
```

`sed -i ''` is BSD-only; GNU sed treats the empty string as a file
argument and errors. There is no single `sed -i` invocation that
parses identically under both. When the test only needs to swap a
literal value (the common shape in regression tests), prefer
rewriting the file with `cat > file <<EOF` fewer moving parts,
no backup file to clean up, and identical behaviour on every
platform.

**6. Prefer existing portable helpers over re-rolling your own path
handling.** `std/fs/aether_fs.c` provides `path_join`, `path_dirname`,
`path_basename`, `path_extension`, `path_clean`, `path_is_absolute`, and
`path_rel`. These already handle the cases where `/` and `\` both count as
separators (Windows C stdlib accepts either). Concatenating with `"/"` is
portable by accident; using the helpers is portable by design.

**7. When in doubt, run the tests under a forced `OS=Windows_NT` env
var locally.** It won't exercise actual `_WIN32` C branches (you need
mingw-w64 or Docker for that), but it will exercise the Aether-level
skip guards you wrote, which is where most per-test PR breakage lives:

```bash
OS=Windows_NT build/test_syntax_test_my_new_test
```

**8. `aether.toml` `[build] cflags` / `link_flags` support `${VAR}`
expansion, NOT `$(shell substitution)`.** The values are copied
verbatim into the gcc argv via `posix_spawnp` no shell runs over
them. `link_flags = "$(python3-config --ldflags --embed)"` reaches
gcc as literal text and fails. `link_flags = "${AETHER_X}"` is
expanded against the process environment by `ae` itself.

The env-var name is restricted to the `AETHER_*` allowlist for
security (so an attacker who can write env vars on CI can't hijack
the link line via `${LD_PRELOAD}` etc.). Unset names and
non-allowlisted names both warn to stderr and expand to empty.
`\$` is a literal `$`. Bare `$VAR` without braces is NOT expanded.

Practical contributor implication: when you add a new contrib bridge
that **link-binds** its host library at compile time (e.g. sqlite,
`libsqlite3` linked directly into the produced binary), name its env
contract `AETHER_<LANG>_LDFLAGS` / `AETHER_<LANG>_CFLAGS` so the
existing `${VAR}` allowlist accepts it without code changes here.

For bridges that **dlopen** their host library at runtime, users
should NOT need to set `${AETHER_<LANG>_LDFLAGS}` at all: `ae build`
adds nothing of the hosted language's to the link line, and the bridge
dlopens its library at first call. `contrib/host/stunt` is the pattern
in this tree (it dlopens libstunt, found through `AETHER_STUNT_LIB`).
The language bridges (Tcl, Perl, Ruby and the rest) live in
[aether-guest-languages](https://github.com/aether-lang-dev/aether-guest-languages), where the optional
`${AETHER_<LANG>_SONAME}` env var lets the orchestrator supply a
host-probed exact soname as a fallback when the unversioned symlink
isn't present (e.g. Debian).

**9. `contrib/host/<lang>` bridges are auto-linked by `ae build`
when imported, do NOT ask users to repeat themselves.** (A new
language bridge belongs in
[aether-guest-languages](https://github.com/aether-lang-dev/aether-guest-languages), held to stunt's catalogue,
not here; what follows is how the two bridges left here, stunt and
aether, are linked.) `ae build`
scans the entry .ae for `import contrib.host.<lang>` and queues
`libaether_host_<lang>.a` onto the link line automatically (the .a
is built by `tests/scripts/contrib_build.sh`; install paths handled
by `make install-contrib`). Users only need to supply the host
language's own runtime link flags (for real-link bridges via
`${AETHER_<LANG>_LDFLAGS}` see §8 above) or nothing at all (for
dlopen bridges), never the bridge .a itself.

For a bridge in this tree, the only step on the `ae` side is to
verify the .a name matches `libaether_host_<lang>.a` and lives next
to `libaether.a` (install) or in `build/contrib/` (dev). The scan
loop in `tools/ae.c` keys on the `<lang>` token after
`import contrib.host.` and needs no per-language code.

Prefer the **dlopen** shape for any new interpreter bridge:
- No `DT_NEEDED libfoo.so` in the produced binary → ABI-agnostic
  across deploy-host minor versions.
- No build-environment dependency on a `-dev` package at end-user
  `ae build` time.
- See `contrib/host/stunt/aether_host_stunt.c` for the
  `dlopen` + `dlsym` table + env-var override pattern.

### Additional Checks

1. **No memory leaks**
   ```bash
   make docker-ci              # Includes Valgrind + ASan in Docker
   # Or locally if valgrind is installed:
   valgrind ./build/test_runner
   ```

2. **Add tests for new features**
   - New feature = new test
   - Bug fix = regression test

3. **Update documentation**
   - Add/update comments in code
   - Update README.md if adding user-facing features
   - Update docs/ if changing language behavior
   - Update CHANGELOG.md under `[current]`

   Every ```aether block in `docs/` and the README says what it is, and
   `make check-docs` holds it to that:

   | fence | meaning |
   |---|---|
   | ```` ```aether ```` | a complete program. **Compiled by CI**, so it cannot rot. |
   | ```` ```aether,fragment ```` | an excerpt: no `main`, or it uses names an earlier block introduced, or it contains a literal `...`. Not compiled. |
   | ```` ```aether,fails ```` | a deliberate counter-example. CI asserts it still does **not** compile. |

   `fragment` is not a way to park a broken example. If a block has a `main()`
   and is meant to work, leave the fence bare so it gets compiled.

### PR Template

GitHub fills a new pull request from
[.github/pull_request_template.md](.github/pull_request_template.md).

### Review Process

1. Automated CI checks must pass, Linux (GCC, Clang, and a hardened GCC
   build), macOS, Windows (MSYS2 + MinGW-w64), the AddressSanitizer /
   Valgrind memory-safety jobs, and UBSan where the PR touches what it checks
2. Code review by maintainer
3. Address feedback
4. Merge when approved

## Code review heuristics

The patterns below come up often in review. Each example contrasts a
weak form (BAD), an acceptable form (GOOD), and where applicable a
stronger form (BETTER). Use them as a checklist before sending a PR.

### Memory Management

```c
// BAD: Memory leak
char* create_string(void) {
    char* str = malloc(100);
    strcpy(str, "test");
    return str;  // Caller must remember to free
}

// GOOD: Document ownership
// Returns: Newly allocated string (caller must free)
char* create_string(void) {
    char* str = malloc(100);
    strcpy(str, "test");
    return str;
}

// BETTER: Use arena allocation
char* create_string(Arena* arena) {
    char* str = arena_alloc(arena, 100);
    strcpy(str, "test");
    return str;  // Freed when arena is freed
}
```

### Error Handling

```c
// BAD: Ignoring errors
FILE* f = fopen("file.txt", "r");
fread(buffer, 1, 100, f);  // Crashes if f is NULL

// GOOD: Check for errors, and return the reason
FILE* f = fopen(path, "rb");
if (!f) return "cannot open file";  // the caller decides whether anyone sees it
size_t n = fread(buffer, 1, 100, f);
fclose(f);
if (n == 0) return "file is empty";
return "";
```

Library code reports through its return value and never prints: the program
calling it decides what reaches stdout or stderr, and a library loaded by a JVM
or Python host must not write into the host's output. See "std is silent" in
[docs/stdlib-module-pattern.md](docs/stdlib-module-pattern.md).

### Platform-Specific Code

```c
// BAD: Linux-specific
#include <unistd.h>
usleep(1000);

// GOOD: Cross-platform
#ifdef _WIN32
    #include <windows.h>
    Sleep(1);  // milliseconds
#else
    #include <unistd.h>
    usleep(1000);  // microseconds
#endif
```

## Versioning and Release Process

Aether uses [Semantic Versioning](https://semver.org/). Releases are fully automated.

### How it works

1. **Source of truth**: Git tags (`v*.*.*`). The `VERSION` file is kept in sync for non-git contexts (release tarballs, binary installs).

2. **A release pull request**: each push to `main` runs `.github/workflows/release.yml`. When the version in `VERSION` is already tagged, it computes the next one and opens a pull request `chore: release X.Y.Z` that sets `VERSION`; while that pull request is open, each later push to `main` rebuilds it from the new head, so the release carries every change merged before it.

3. **The release**: merging the release pull request tags its commit `vX.Y.Z`. The tag builds the archives for Linux, macOS (arm64 and x86_64), Windows and Android (the FreeBSD job is off); a signing job writes `SHA256SUMS`, signs it with cosign and records build provenance ([release signing](docs/release-signing.md)); and the publish job creates the GitHub release with all of them. Nothing is published unless every build and the signing succeed.

4. **Version bump rules**:
   - Commit message starts with `major` → bumps MAJOR (e.g., 0.17.0 → 1.0.0)
   - Anything else → bumps MINOR (e.g., 0.17.0 → 0.18.0)

5. **Race prevention**: the workflow uses a `concurrency` group, so when two pull requests merge in quick succession the second run queues until the first completes.

### Where the version appears

| Component | How it gets the version |
|-----------|------------------------|
| `make ae` / `make compiler` | Makefile reads `git tag -l`, falls back to `VERSION` file |
| `ae version` | Compiled-in via `-DAETHER_VERSION` from Makefile |
| `aetherc --version` | Compiled-in via `-DAETHER_VERSION` from Makefile |
| `install.sh` | Reads `VERSION` file |
| Release tarballs | `VERSION` file baked into the archive |
| Windows native builds | Reads `VERSION` file (no git dependency) |

### For contributors

- **Never edit the `VERSION` file manually**, it's updated automatically by the release workflow
- **Never create `v*.*.*` tags manually**, let the workflow handle it
- **Always record what you changed** when adding features or fixes (see below)

### Changelog convention: a fragment of your own

Write your entry into a **file of its own** under `new_changelogs/`:

```bash
make add-changelog SECTION=fixed SLUG=2162-struct-collision
$EDITOR new_changelogs/20260922T174500Z-fixed-2162-struct-collision.md
```

Put the bullet in that file exactly as it should read under the version
heading. That is the whole obligation — a daily job folds settled fragments
into `CHANGELOG.md`, and a release folds everything pending.

**Why not edit `CHANGELOG.md` directly?** Because every PR that does is
editing the same lines: `## [current]` at the top. Those lines are what a
release *renames* (`[current]` → `[0.708.0]`), so when a release is cut
while your branch is open, merging the new `main` folds your entry **into
the released section** — and git reports no conflict, because the headings
merge cleanly and only your bullets end up in the wrong place. That has hit
four PRs in a row across 0.661–0.664 and several since. With a file per
change, two PRs cannot touch the same line.

Editing `## [current]` directly is still accepted (for a correction to a
released section's wording, say), and `make check-changelog` still catches
the fold. But a fragment cannot be folded in the first place.

**Do not invent a version number.**

When your PR merges to `main`, the release pipeline automatically:
1. Computes the next version from the highest existing git tag
2. Replaces `## [current]` with `## [X.Y.Z]` (the new version number)
3. Commits the updated `CHANGELOG.md` and `VERSION` file
4. Tags, builds, and publishes the release

**Example workflow:**

```markdown
## [current]

### Added
- My new feature description

### Fixed
- Bug fix description
```

After merge, the pipeline transforms this into:

```markdown
## [0.22.0]

### Added
- My new feature description

### Fixed
- Bug fix description
```

**Rules:**
- Use [Keep a Changelog](https://keepachangelog.com/) categories: `Added`, `Fixed`, `Changed`, `Removed`, `Deprecated`
- One `[current]` section at a time, if it already exists, add your entries to it
- If `[current]` is missing, create it at the top (below the header)
- Keep entries concise but specific, mention what changed and why

**Run `make check-changelog` before you push.** If a release is cut while your
branch is open, merging main renames `## [current]` into that version and folds
your entry into the released section, with no git conflict to warn you. CI reds
on it, but only after a full matrix run. `make check-changelog` is the identical
check (`tests/scripts/check_changelog_fold.sh`, which the CI job calls), so it
gives the same answer in under a second:

```bash
make check-changelog
```

It fails if the released sections no longer match `origin/main`, or if there is
not exactly one `## [current]`.

### `### Upgrade notes` for memory-fix releases

When a PR touches `compiler/codegen/codegen_stmt.c` (the heap-string-tracker wrapper), `std/string/aether_string.c` (the refcount allocator), or anything else that changes when the runtime frees a heap-allocated value, add an `### Upgrade notes` block to the same `[current]` entry. The block names the alias / ownership patterns whose downstream behaviour the change can break, and gives a recommended pre-upgrade play.

The hazard the section guards against: a memory-fix release that closes a leak can flip latent UAFs in downstream code from "harmless slow leak" to "hard crash". The leak was kindly keeping the dangling pointer alive; once the leak is fixed, the alias dangles for real. If the CHANGELOG doesn't call this out, downstreams hit "rebuilt under new aetherc, my server crashes" and run a manual debugging ladder to figure out what changed semantically.

**Template:**

```markdown
### Upgrade notes

This release tightens <ownership behaviour>: <one-sentence statement of the new
runtime guarantee>. The previous version <one-sentence statement of what was
loose / broken before>.

If your project <names the aliasing pattern that's now dangerous, e.g. stores
a heap-string in a long-lived structure and also keeps a local pointer that's
later reassigned>, the previous compiler tolerated this as <a leak / a no-op>;
this release will <name the new visible behaviour, free the alias / panic
on the use / etc.>. This shape is a use-after-free / double-free / etc.

**Recommended pre-upgrade play:**

1. <First step, usually `aetherc --diagnose=ownership` or a similar audit>.
2. <Second step, what to look for in the audit output>.
3. <Third step, sanitiser run, integration test, etc.>
```

Only include the section when the change can plausibly break downstream code that compiled fine before. A pure leak fix that has no UAF surface (e.g. the wrapper is right and only the diagnostic is new) doesn't need one. When in doubt, write the section, the cost of an unneeded note is low; the cost of a surprised porter is a debugging day.

### Building locally

```bash
make ae          # Picks up version from git tags automatically
./build/ae version   # Verify: should show the latest tag
```

If you're building outside a git repo (e.g., from a release tarball):

```bash
make ae          # Falls back to VERSION file
```

## Getting Help

- [Issues](https://github.com/aether-lang-dev/aether/issues/new/choose): report a bug or propose a change (the forms ask for what a maintainer needs)
- [Discussions](https://github.com/aether-lang-dev/aether/discussions): ask questions and share ideas
- Code Comments: Explain complex implementations
- Documentation: Check docs/ folder for language details

## Complex PRs and malware protection

To protect our project from trojan horse compromises, we may reverse your PR back to an intention and do the same change 
from scratch without using your source. We will still credit you as much as we can. That may cause you some rebase pain 
when you get the change back again - sorry. This also allows us to worry less about whether your employer allows you to 
donate open source to projects.

## License and Provenance

By contributing to Aether, you agree that your contributions will be licensed under the MIT License. We're not requiring
a grant of copyright to a legal entity, but are requiring you to say you are free to work on open source and not under
contract of exclusivity to some company/org, nor handing us source that cannot be MIT licensed for copyright reasons.
