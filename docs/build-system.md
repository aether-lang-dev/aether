# Build System

## Overview

Aether uses a multi-tier build system with different optimization profiles for development, testing, and release builds.

## Project Configuration (`aether.toml`)

Every Aether project has an `aether.toml` at its root. `ae run` and `ae build` read it automatically.

### Minimal project

```toml
[package]
name = "myapp"
version = "0.1.0"

[[bin]]
name = "myapp"
path = "src/main.ae"
```

### Full configuration reference

```toml
[package]
name = "myapp"
version = "1.0.0"
description = "What this program does"

[build]
# Extra C compiler flags appended to the gcc invocation on every build path,
# including `ae run`. They come after the optimisation level, so a cflag like
# `-O3` overrides the `-O0` that `ae run` and `ae build --quick` use by default.
cflags = "-O3 -march=native"

# Platform-specific linker flags (e.g. for third-party C libraries).
# macOS/Linux: link_flags = "-lraylib"
# Windows:     link_flags = "-Ldeps/raylib/lib -lraylib -lopengl32 -lgdi32 -lwinmm"
link_flags = ""

[[bin]]
name = "myapp"
path = "src/main.ae"

# Extra C source files compiled alongside the Aether output.
# Useful for C FFI helpers, renderer backends, or any C code your program needs.
# Merged additively with any --extra flags passed on the command line.
extra_sources = ["src/ffi_helpers.c", "src/renderer.c"]
```

### Link flags you do not have to write

`link_flags` is for libraries *your* program needs. A library that a *module*
needs is declared by that module, with `@link` at the top of its `module.ae`:

```aether,fragment
@link("-laether_sqlite -lsqlite3 -lm")
```

Codegen unions those declarations across the resolved import closure into a
`// aether-link:` comment on the generated C, and `ae build` puts them on the
link command (#1549). So `import contrib.sqlite` links SQLite without any
`aether.toml` entry, and it works transitively: a module three imports deep
contributes its own dependencies.

Two consequences worth knowing:

- **Your `link_flags` still win.** Module flags are placed before them on the
  command line, so anything you specify takes precedence.
- **A `-D`-dropped import drops its libraries too.** Because the flags come
  from the AST, an `import` inside a losing `when defined(...)` region never
  contributes them: the library is absent from the binary, not merely
  unused. Restating it in `link_flags` defeats this, since that is static and
  applies to every build. Prefer `@link` for a module's own dependencies.

Flags whose argument is the next word stay with it: `@link("-framework AppKit
-framework Foundation")` keeps both `-framework`s, as do `-Xlinker`,
`-include`, `-isystem`, `-arch` and the rest of the two-word flags.

A cross build (`--target`) links a module's `@link` flags too. Before, it took
only the libraries the toolchain stages itself, so a `-framework UIKit` or a
`-lws2_32` a module declared for its target never reached the link.

`-L` search paths remain yours to supply; they are site-specific. The one
exception is `<lib_dir>/contrib`, added automatically so the veneer archives
`make contrib` builds resolve without configuration.

The `// aether-link:` comment also lists libraries for std modules backed by
native code (`std.http` names `-lssl -lcrypto -lnghttp2`). Those are there for
downstream C builds; `ae build` skips them, because it already passes the same
libraries from its own pkg-config detection, and passes *nothing* when the
library was not found, so `std.http` still links on a box without libnghttp2
and the h2 surface falls back to its "unavailable" stub. A module's `@link` is
for dependencies the toolchain does not probe for.

### C sources a module ships (`@source`)

The same reasoning applies to a C file a *module* owns: a SIMD kernel, an
FFI shim written against the module's own externs. It is declared beside
`@link`, at the top of the module's `module.ae`, relative to that directory:

```aether,fragment
@source("lanes.c")
@link("-lm")
```

The compiler resolves the path against the module's directory, checks the
file exists (a missing one is reported at the directive, not as the C
compiler's "No such file"), and lists it on `// aether-source:` lines after
the link header; `ae run` and `ae build` compile every listed file into the
program, after `--extra` and `extra_sources`, with the build's cflags. It is
transitive and `-D`-sensitive exactly like `@link`: a module three imports
deep contributes its kernel, and an `import` in a losing `when defined(...)`
region contributes nothing. The file is a dependency of the build, so a
cached `ae run` rebuilds when it changes (#2125).

Before this, every program importing such a module had to name the file
itself, once per `[[bin]]` (twenty tests and benches, twenty entries), and
the file was compiled whether or not the import survived.

### A header a module needs in the translation unit (`@c_include`)

A module whose externs resolve to `static inline` helpers needs that header
*in the generated C*, not merely on the include path: an out-of-line
declaration is a call the C compiler cannot see through.

```aether,fragment
@c_include("aether_arr_inline.h")
extern floatarr_get_unchecked(arr: ptr, i: int) -> float @c_import
```

Codegen emits `#include "aether_arr_inline.h"` before anything it declares
itself, once per header however many modules ask for it, and `@c_import`
keeps Aether from writing a competing prototype (see
[`docs/c-interop.md`](c-interop.md#letting-the-header-own-the-prototype-extern--c_import)).
Like `@link` and `@source` it is AST-derived, so an import inside a losing
`when defined(...)` region takes its include with it. The include path is
the build's: the stdlib's directories are on it already, and a project adds
its own with `[build] cflags`.

That is what `std.intarr` / `std.floatarr` / `std.longarr` do with their
unchecked accessors: the same 256x256 double matmul runs 19.6 ms when each
element access is an out-of-line call and 3.7 ms when the definition is
visible (#1986).

### Compiler flags and pkg-config packages a module needs (`@cflags`, `@pkg_config`)

A module whose C needs more than a library declares the rest the same way:

```aether,fragment
@cflags("-fobjc-arc")
@pkg_config("gtk4 epoxy")
@pkg_config("libnotify", optional, define: "AEUI_HAVE_LIBNOTIFY")
```

- **`@cflags("...")`** adds flags to the program's C compile, which takes the
  generated C and every `@source` file on one line. Words are separated by
  spaces; quotes and shell characters are refused at the directive.
- **`@pkg_config("a b")`** runs `pkg-config --cflags` and `--libs` for the
  packages and adds both, so the include flags reach the compile and the
  libraries the link. Package names only: no version constraints. A package
  pkg-config cannot find fails the build at once, naming it, instead of as
  undefined symbols at the link.
- **`optional`** adds a package's flags only when pkg-config finds it, and
  does nothing otherwise. **`define: "NAME"`** adds `-DNAME` along with them,
  so the C can test for the package.

The compiler writes them as header lines beside `// aether-link:`:
`// aether-cflags:`, `// aether-pkg-config:` and one
`// aether-pkg-config-optional: <packages> [-D<NAME>]` line per optional
directive. `ae` resolves them for every compile and link of the program, and
aeb reads the same lines. pkg-config is `$PKG_CONFIG` when set, else
`pkg-config`. A cross build runs it only when `$PKG_CONFIG` is set, normally
to one configured for the target (`PKG_CONFIG_SYSROOT_DIR`,
`PKG_CONFIG_LIBDIR`), because the host's would describe the host's
libraries. Without it a required package fails the cross build, and an
optional one is treated as absent.

The answer is part of the build cache's key: a cached program is rebuilt when
a package it uses appears, disappears or changes its flags, or when
`PKG_CONFIG_PATH` points elsewhere.

#### Per target

All of these directives, `@link` and `@source` included, can sit in a
top-level `when` arm, and only the selected arm's count. `when` follows
`--target` in a cross build, and `target.platform` tells apart the platforms
that share a kernel (see [when-static-if.md](when-static-if.md)):

```aether,fragment
when target.platform == "macos" {
    @source("../backend/aether_ui_macos.m")
    @cflags("-fobjc-arc")
    @link("-framework AppKit -framework Foundation")
} else when target.platform == "ios" {
    @source("../backend/aether_ui_uikit.m")
    @cflags("-fobjc-arc")
    @link("-framework UIKit")
} else when target.platform == "linux" || target.platform == "freebsd" {
    @source("../backend/aether_ui_gtk4.c")
    @pkg_config("gtk4 epoxy")
    @pkg_config("libnotify", optional, define: "AEUI_HAVE_LIBNOTIFY")
} else when target.platform == "windows" {
    @source("../backend/aether_ui_win32.c")
    @link("-luser32 -lgdi32 -lgdiplus")
}
```

A file named `.m` is compiled as Objective-C by the C compiler, from
`@source` as from `--extra`.

A module's `@cflags`, and its `@pkg_config` packages' `--cflags` and
defines, reach **its own `@source` files** and the program's generated C,
which compiles every module's `@c_include` headers. They do not reach
another module's `@source` files: the `-fobjc-arc` above compiles
aether-ui's `.m` with ARC and leaves a manual retain/release `.m` of another
module as it was written. When any module declares such flags, each
module's `@source` files compile apart, with their own module's flags, and
the link takes the objects; a program whose modules declare none compiles
on one command as before. `--extra` and `extra_sources` files are the
program's own: they compile with the program's flags, every module's
included.

### `extra_sources` vs `--extra`

Both add C files to the build, they are additive when both are present. A
path may contain spaces (`--extra "my dir/shim.c"`).

| | `extra_sources` in `aether.toml` | `--extra file.c` CLI flag |
|---|---|---|
| **Scope** | Always included for this binary | Per-invocation |
| **Good for** | C helpers your program always needs | Renderer backends, platform variants |
| **Works with** | `ae build` and `ae run` | `ae build` and `ae run` |

### `ae build --help`

`ae build --help` (or `-h`) prints every option below and builds nothing,
inside a project too; every other command answers `--help` the same way. An
option `ae build` does not know is an error rather than ignored, so a typo
never builds something other than what was asked for.

### `--quick` for fast iteration

By default, `ae build` runs the C compiler with `-O2` to match release-quality codegen. For tight edit/build/test loops where binary speed isn't critical, pass `--quick` to drop to `-O0 -g`:

```sh
ae build src/main.ae           # release-shape, -O2 (default)
ae build src/main.ae --quick   # iteration-shape, -O0 -g
```

`--quick` typically halves the gcc step on small programs, at the cost of unoptimised codegen. `ae run` already uses `-O0` regardless, since cache hits dominate over a single optimised compile.

A program should behave the same at both levels. `make test-ae-opt-diff` checks that for the whole `.ae` test corpus: it builds every program `make test-ae` builds with `ae build` and with `ae build --quick`, runs both, and fails on any difference in stdout or exit code. See [differential-testing.md](differential-testing.md#optimisation-levels--o0-against--o2). `make test-ubsan` runs the same corpus, and the C unit tests, with everything under UBSan ([differential-testing.md](differential-testing.md#undefined-behaviour-the-corpus-under-ubsan)).

### `--units=<n>` for large programs and libraries

The generated C is one file, and a C compiler works on one file with one
core. In a large library that is most of the build. `--units=<n>` compiles
the C as `n` units at the same time and links them (#4174):

```sh
ae build --emit=lib --package engine --lib src --units=4 -o libengine.so
ae build --units=auto src/main.ae      # a unit for each processor, at most 8
```

Every unit reads the whole file, and the body of each larger function is
compiled in one of them. Small functions, inline functions and constants are
in every unit, so they are inlined as before. What changes is that the C
compiler no longer inlines a larger function into a caller in another unit:
measure a program whose speed matters both ways.

- Each unit is a C compiler process of its own, with its own memory, and less
  of it than the whole program takes. `--jobs=<n>` says how many C compilers
  run at once (one a processor if not given): `--units=4 --jobs=1` compiles
  one unit after the other, which is the build for a machine with little
  memory (#4302). Measured on a program of 44 MB of C, GCC 16 at `-O1`: 2.0 GB
  and 133 s as one unit; as four, 0.7 to 1.2 GB and about 29 s for a unit.
- A small program builds no faster: reading the file is most of its compile.
- The library exports the same names, and the program behaves the same.
- If the C has a form the compiler cannot divide, it says so in a note and
  builds one unit.
- Not with `--target`, `--emit=obj`, `--emit=csrc` or `--coverage`.

By hand, `aetherc --units=<n> app.ae app.c` writes C to compile `n` times,
with `-DAETHER_UNIT=0` to `-DAETHER_UNIT=<n-1>`. Compiled without
`AETHER_UNIT`, that file is the whole program.

### `--profile` for sampling profilers

`--profile` compiles with `-O2 -g -fno-omit-frame-pointer`:

```sh
ae build src/main.ae --profile   # -O2 -g -fno-omit-frame-pointer
perf record -g ./main            # attributable frames
perf report --stdio
```

Neither other mode serves this. The default `-O2` build carries no DWARF and
omits frame pointers, so a sampling profiler cannot unwind it: profiling
`std.http.server.lb` under load, gdb resolved 239 of 240 sampled frames as
`??`. And `--quick`'s `-O0` inlines nothing and keeps every temporary live, so
the hot spots it reports are not the ones the shipped binary has.

`--profile` keeps `-O2` precisely so the profile describes the code you ship,
and adds only what the profiler needs to attribute it. It works under
`--target` as well, for profiling a cross-built binary on the target machine.

`--coverage` takes precedence if both are passed: gcov's line attribution
needs `-O0`, which is a correctness requirement rather than a preference.

### `--stack-check` for recursion without end

`ae build --stack-check`, and `ae run --stack-check`, makes running out of stack a panic, which `try`
catches, where it would end the program with a segmentation fault. It costs a
comparison at the entry of each function that calls another; see
[actor-concurrency.md](actor-concurrency.md#limits-nesting-faults-and-the-stack).

### `--null-check` for null pointers

`ae build --null-check`, and `ae run --null-check`, makes a field or an element reached through a null
pointer a panic, which `try` catches, naming the field and the source
position. See
[actor-concurrency.md](actor-concurrency.md#limits-nesting-faults-and-the-stack)
for what it does not cover.

### `--size` for shipped artifacts

`--size` compiles with `-Os -g0` (`-Oz` under `--target`) and strips at link
time: `-Wl,--strip-all -Wl,--gc-sections` with GNU ld and LLD,
`-Wl,-x -Wl,-dead_strip` on Apple targets, whose linker rejects the GNU
spellings as unknown options:

```sh
ae build --target=wasm32-wasi --emit=lib mylib.ae -o lib.wasm          # 956,573 bytes
ae build --target=wasm32-wasi --emit=lib --size mylib.ae -o lib.wasm   #  24,942 bytes
```

Every other mode points at debugging (`--quick` is `-O0 -g`, `--profile` is
`-O2 -g -fno-omit-frame-pointer`, `--coverage` is `-O0 -g --coverage`), and the
default `-O2` sits between them. `--size` is the one that points at shipping.

**It matters most under `--target`.** `zig cc` emits DWARF **by default**, even
at `-O2`, and the cross backend passed no `-g0`, so a cross-compiled
`--emit=lib` artifact was overwhelmingly debug information. Measured on a
two-function wasi library, 97.4% of the module was `.debug*`/`name` sections;
code and data were the remaining 2.6%. The equivalent native `.so` has **zero**
`.debug*` sections, so this was a cross-path problem rather than something
every target shipped. Native builds still benefit, just far less: about 14% on
the same library, from `-Oz` and the symbol table.

Stripping is behaviour-preserving. The 24 KB module above still instantiates,
still exports every symbol, and still runs identically, including the
fail-stop panic path WASI has.

`-Os` rather than `-Oz` on the native path: gcc only gained `-Oz` in GCC 12,
and Ubuntu 22.04 (the CI baseline) ships GCC 11, where it is a hard error.
`-Os` is supported everywhere and gives nearly the same result. Cross builds do
use `-Oz`, because zig bundles its own clang and the version is not the host's
to vary.

Two things `--size` deliberately does not do:

- **It is not the default.** A 38× difference is discoverable; anyone shipping
  to a browser will find the flag. Stripping every build by default would make
  the first "why can't I get a stack trace from my wasm module" report
  genuinely hard to diagnose.
- **It does not strip `--emit=obj` or `--emit=csrc`.** Neither links, and an
  object file's symbols are exactly what whoever links it next needs. Those
  modes still get `-Oz -g0` for the compile, but no link-time stripping.

`--profile` takes precedence if both are passed: asking for a small artifact
and a profileable one is contradictory, and the debug-oriented reading is the
safer one.

### Resolving the build target

`ae build` accepts either a path to a `.ae` file or a `[[bin]]` name from `aether.toml`. The two are equivalent:

```sh
ae build src/main.ae   # explicit path
ae build myapp         # [[bin]] name = "myapp"
```

When the positional argument doesn't exist as a file, `ae` checks `aether.toml`'s `[[bin]]` entries for a matching `name = "..."` and uses that bin's `path` field. Cargo and similar build systems work the same way.

If you run `ae build` from a subdirectory and there's no `aether.toml` in the current directory, `ae` walks up the directory tree looking for one. When it finds an ancestor `aether.toml`, it switches to that directory before resolving paths, so `cd src && ae build main.ae` works as if you had run `ae build src/main.ae` from the project root, and `extra_sources`, `[build] defines`, `cflags` and `link_flags` declared in the toml are still applied. The paths *you* typed keep meaning what they meant where you typed them: a relative `--extra shim.c` and a relative `-o app` resolve against the directory you ran the command from, as `cc -o` does. Walk-up only happens when there's no toml in the current directory; a project with a local `aether.toml` always wins, and the walk stops at a repository boundary (a `.git`), so a checkout with no manifest never adopts an unrelated ancestor's.

`ae run` and `ae check` walk up the same way and compile from the project root too (#3181), so `import greet` finds the project's `lib/greet` from any of its directories. `ae run` goes back before the program starts: the process cwd is also the cwd the program starts in (#2148), so a script reading `./data.txt` from `src/` keeps reading `src/data.txt`. A relative `--lib` you typed is re-based like `--extra` and `-o`. `ae test` and `ae inspect` find the manifest the same way but do **not** change directory: they read it where it is, and a path the manifest states relative to itself (a `[[bin]] path`, an `extra_sources` entry, the project-mode `src/main.ae`) is resolved from the directory you ran the command in. `cflags` and `link_flags` are passed verbatim, so a relative `-I` in them is relative to wherever the compile runs (`ae build`, `ae run` and `ae check` run it from the project root).

A project can also be named: `ae run app/` and `ae build app/` build `app/src/main.ae` from `app/`, exactly as the same command typed in `app/` does, its `lib/`, `src/` and `aether.toml` included, while the paths you typed (`-o`, `--extra`, `--lib`) and, for `ae run`, the program's working directory stay where you are.

---

## Integer semantics (`-fwrapv`)

Aether's `int` is 32 bits and **wraps**: `2147483647 + 1` is `-2147483648`, and
the compiler's constant folder says so out loud
([W1003](language-reference.md#constant-expression-overflow-w1003)). The code
generator emits it as a C `int`, and C leaves signed overflow *undefined*, so
the flag that makes the two agree has to be on every command line that compiles
generated C:

| flag | what it buys | where |
|---|---|---|
| `-fwrapv` | signed overflow wraps in two's complement, as the language reference specifies | every compile of generated C: `ae run`, `ae build`, `--profile`, `--size`, `--coverage`, `ae build --target=<triple>`, the wasm/emcc backend, and `ae cflags` |
| `-ffp-contract=off` | each float operation rounded on its own ([below](#float-semantics--ffp-contractoff)) | the same command lines |

Without it the guarantee held only up to `-O1`. At `-O2` GCC 15.2 folded

```c
g_seed = (g_seed * 1103515245 + 12345) & 0x7FFFFFFF;
```

down to a three-value cycle: the mask proves `g_seed >= 0`, "a signed multiply
does not overflow" then proves `g_seed <= 2^31 / 1103515245`, and value-range
propagation finishes the job. `ae run` compiles at `-O0` and was unaffected, so
the disagreement appeared only in shipped binaries.

`ae cflags` emits `-fwrapv` too, ahead of the include flags, so a build system
that compiles `aetherc` output itself gets the same language:

```bash
aetherc app.ae app.c
gcc app.c $(ae cflags) -o app        # -fwrapv arrives with the -I flags
```

The hand-written runtime and compiler are built by the Makefile rather than
through `ae`, and are deliberately left out: signed overflow in that C is a bug
to fix, not an operation with a defined result.

## Float semantics (`-ffp-contract=off`)

Each float operation is rounded on its own (#4092). C lets a compiler contract
`a * b + c`, written as one expression, into a fused multiply-add with a single
rounding, and the defaults differ: Clang's `-ffp-contract=on` emits
`llvm.fmuladd`, which `-O2` folds fused on known values even on a CPU without
FMA, and GCC's GNU modes fuse wherever the target has FMA. One program printed
`0` for `0.1 * 10.0 + -1.0` under `ae run` (`-O0`) and `5.55e-17` under
`ae build` (`-O2`) with Clang.

Every command line that compiles generated C carries `-ffp-contract=off`, the
same ones as `-fwrapv`, `ae cflags` included. The generated C also opens with
`#pragma STDC FP_CONTRACT OFF` under Clang (`#pragma fp_contract(off)` under
MSVC), so a build that compiles `aetherc` output without `ae`'s flags gets the
same rounding there. GCC has no such pragma, so with GCC take the flags from
`ae cflags`. The Makefile compiles the runtime and std C with the flag as well.

A program that wants one rounding asks for it where it is wanted:
`math.fma(a, b, c)` is one instruction on a target with FMA, and libm's exact
software fma elsewhere. A build that wants the compiler to fuse wherever it can
asks for that instead: `[build] cflags = "-ffp-contract=fast"` comes after
`ae`'s flag, and Clang ignores the pragma under `fast`. Its results then depend
on the compiler and the `-O` level again.

## Nesting depth and C compilers

Some C compilers refuse C nested past a fixed depth. The C an expression
generates nests by a constant however deep or long the expression is: every 24
levels a part of it is evaluated ahead of its statement, operator chains and
`else if` chains are written flat. Blocks are different: `if`, `while`, `for`,
`match` arms and plain blocks nest in the C as deep as in the source, one to
three brackets a level, and the parser takes them up to 512 levels deep
(`AETHER_MAX_PARSE_DEPTH`; 508 nested `match` arms are 1018 brackets of C).

| C compiler | fixed limit | what `ae` does |
|---|---|---|
| GCC | none | nothing to do |
| Clang (Apple's, emcc and zig cc included) | 256 brackets, parentheses and braces nested, unless `-fbracket-depth=N` raises it | passes `-fbracket-depth=2048` (`AETHER_C_BRACKET_DEPTH`, four a level of the parser's limit) on every compile of generated C: `ae run`, `ae build`, `ae build --target=<triple>` and the wasm backend. A native compiler is asked once per run whether it takes the option, so `$AE_CC` / `$CC` naming Clang anywhere gets it too |
| MSVC (`cl.exe`) | compound statements, loops and selections nested about 100 to 110 deep (C1061, "blocks nested too deeply"); no option raises it | nothing it can do: a program nesting blocks deeper does not build with MSVC |

`ae cflags` prints the option too when the compiler `ae` drives (`$AE_CC`,
`$CC`, else `gcc`, else `cc`) takes it, so a build that compiles `aetherc`
output itself with that compiler gets it with the include flags. A build that
uses another compiler names it with `--cc`, and that one is asked instead:

```bash
aetherc app.ae app.c
cc app.c $(ae cflags) -o app                  # -fbracket-depth=2048 where cc is Clang
clang app.c $(ae cflags --cc clang) -o app    # asked of clang, whatever ae drives
```

## The inlining budget and GCC

`aetherc` emits a whole program, its modules and the std modules it imports, as
one C translation unit. GCC caps how far inlining may grow one unit:
`--param inline-unit-growth`, 40 percent of the unit by default, a limit sized
for a C file of ordinary length. Once a large program's inlining has used it,
GCC refuses every later candidate in the unit, hot or not, with
`--param inline-unit-growth limit reached` (`-fopt-info-inline-missed` shows
it). In aephysics' joint grid that left the small maths of the solvers (a
rotation, a quaternion product, a 3x3 solve), each emitted `static inline`, as
real calls on 2,671 call sites (#3779).

So `ae` gives GCC `--param inline-unit-growth=100` on the optimising builds of
generated C: `ae build` (the executable, `--emit=lib` and `--emit=obj`, `--profile`
included) and `ae examples`. It does not on `-O0` builds (`ae run`, `ae test`,
`--quick`, `--coverage`), which inline
nothing, nor with `--size`, which asks for bytes. When the project names a
budget of its own, in `[build] cflags`, `AETHER_CFLAGS_EXTRA` or the
`$AE_CC` / `$CC` command (`AE_CC="gcc --param inline-unit-growth=50"`), `ae`
gives none, so that one is the one GCC uses. Clang
has no such cap and gets nothing; neither does the wasm backend (emcc). A
cross build asks its own compiler the same question (`zig cc` and
`xcrun clang` are Clang, so they get nothing). Whether the compiler is
GCC is asked once, by compiling a probe, and the answer is kept in the cache
directory by the compiler's identity. libaether.a and the std's C in it are
built by the Makefile and keep its flags. A runtime `ae` compiles from source
instead (a compiler on another C runtime, or `--trace`, see below) is compiled
with the program's own flags, the budget among them.

100 is measured. aephysics at `-O3 -ffp-contract=off`, its own budget
parameters removed, MinGW GCC 16.2, least of 10 alternated runs:

| budget | joint grid, ms a step | large pyramid | ragdoll rain | physics_world executable | its build |
|---|---|---|---|---|---|
| 40 (GCC's default) | 15.18 | 7.06 | 5.62 | 1.23 MB | 13.6 s |
| 100 | 11.02 | 6.37 | 4.67 | 1.41 MB | 17.0 s |
| 200 (400 emits the same code) | 11.15 | 6.36 | 4.72 | 1.55 MB | 18.9 s |
| aephysics' own `max-inline-insns-auto=400 inline-unit-growth=400` | 11.11 | 6.20 | 4.67 | 1.59 MB | 19.7 s |

At 100 the three scenes step as fast as with aephysics' own parameters, in
less code and build time than any larger budget. Raising
`early-inlining-insns` as well measured within the noise, so `ae` leaves it.

## Float comparisons and GCC's relations

GCC 12 and later record the false edge of a float comparison `a > n` as the
relation `a <= n`, which a NaN breaks, and chain such relations: from `a > n`
and `n > b` both false, with `n` a NaN, GCC folds `a > b` to false for
`a = 1`, `b = 0` (#3848). From `-O1` up a program's float comparisons could
answer wrong; std.lanes' `pick_max` returned the min.

`--param relation-block-limit=0` records no relation in any block, so there is
nothing to chain. `ae` gives it to every GCC compile it makes: the program at
every `-O` level, `-O0` included (where it changes nothing, but a project's
`[build] cflags`, `AETHER_CFLAGS_EXTRA` or the `$AE_CC` / `$CC` command can say
`-O2` on a `--quick` build or `ae run`), a runtime compiled from source, the
vendored SQLite, and every compile of a cross build whose compiler is a GCC
that takes it (`ae build --target=<triple>` asks its compiler as the native
build asks its own). The Makefile builds libaether.a with it. `ae cflags`
prints it when the compiler `ae` drives is a GCC that takes it, so C built by
hand from generated C gets it too; `ae cflags --cc <compiler>` asks the
compiler the build uses instead, for a build that drives another one (a
Makefile's own `CC`, say):

```bash
aetherc app.ae app.c
gcc -O2 app.c $(ae cflags) -o app                 # --param relation-block-limit=0 arrives with the -I flags
clang -O2 app.c $(ae cflags --cc clang) -o app     # asked of clang, which gets no GCC parameter
```

It measured within noise on bench-core. The backward jump threader records
relations along a path whatever the limit says, but it does not chain them,
and GCC folds a single relation only once NaN is ruled out: with the limit,
the reduction and a variant whose comparisons meet only along a threaded path
answer right at `-O3` (tests/integration/gcc_relation_limit). Clang folds no
such chain, and a GCC without the parameter (before 12) predates the
optimiser that does.

## Clamped arguments and GCC's bit propagation

GCC 15 and 16 at `-O2` and `-Os` can give a function the wrong argument
(#4111). When a value goes through a clamp (`if s < 1 { s = 1 }`) and is then
passed on, and the callers of the clamping function pass different constants,
GCC merges the bits it knows of the argument wrongly and replaces it with one
caller's constant. A mesh asked for with 2 segments and one asked for with 1
both came out with 1.

`-fno-ipa-bit-cp` turns that one propagation off. `ae`, `ae cflags` and the
Makefile give it wherever they give `--param relation-block-limit=0`. If you
compile generated C with GCC yourself and do not use `ae cflags`, add it.
Clang refuses the flag (`unknown argument: '-fno-ipa-bit-cp'`), where it let
the `--param` pass, so a build that compiles with Clang on a machine where `ae`
drives GCC has to ask for Clang's flags: `ae cflags --cc clang`.

## Binary Hardening

`ae build` asks the C toolchain for the mitigations whose cost is a rounding
error next to what they catch, rather than inheriting whatever the platform
defaults to:

| flag | what it buys | where |
|---|---|---|
| `-fstack-protector-strong` | a canary on functions with buffers or address-taken locals | everywhere |
| `-D_FORTIFY_SOURCE=2` | bounds-checked `memcpy` / `sprintf` / `printf` wrappers | everywhere, on optimised builds only, since it needs `-O1` or better and warns without it |
| `-Wl,-z,relro -Wl,-z,now` | full RELRO: the GOT is read-only before `main` | ELF |
| `-Wl,-z,noexecstack` | a non-executable stack even when a dependency forgets | ELF |
| `-fPIE -pie` | a position-independent executable, so ASLR applies to the program image | ELF executables (macOS and Windows produce relocatable images already) |
| `-Wl,--dynamicbase -Wl,--nxcompat` | ASLR and NX | PE |

`--emit=lib` and `--emit=obj` skip `-pie` (it contradicts `-shared`, and an
object file is linked by someone else). A project that wants a different
posture overrides it through `aether.toml`'s `[build] cflags`, which append
after these.

### `ae checksec` reads the artifact, not the intent

The flags above say what was asked for. What a binary ended up with is a
separate question, and the only honest answer comes from the file itself:

```text
$ ae checksec build/myprog
build/myprog (ELF)
  PIE          yes
  NX           yes
  RELRO        yes
  canary       yes
  FORTIFY      yes
  stripped     no
```

It reads ELF program and dynamic headers, Mach-O load commands, and PE
`DllCharacteristics` directly, so it needs no `checksec(1)`, `readelf` or
`otool` on the machine. A property the format has no concept of reports `n/a`
rather than a failure: RELRO is an ELF idea, and Mach-O keeps its dyld info
read-only by construction.

A property reporting `n/a` satisfies `--require`, so one gate line works on
every format: `ae checksec --require pie,nx,relro-full,canary,fortify` passes
on a hardened Mach-O, where RELRO does not exist, and holds an ELF to full
RELRO. `relro` without `-full` accepts partial RELRO; `relro-full` requires
`BIND_NOW`.

`n/a` also covers what a file genuinely cannot answer. Canary and FORTIFY are
read from names, and a PE need not carry any: the COFF symbol table is
optional, and mingw-w64 fortifies in its own headers, so the bound check is
inlined and the only name it can leave behind is the handler on the failing
branch. Where there are no names to read, `checksec` says `n/a` instead of
reporting an absence it did not observe. The protection is still there, and
the test suite proves it the way the file cannot: it builds a program that
copies 32 bytes into a 16-byte object and requires the process to die rather
than complete. That check runs on every platform, and the same overflow
completes normally when the flag is taken away.

`--require` turns the report into a gate, which is the part that keeps a
mitigation from disappearing in a flag change nobody notices:

```text
$ ae checksec --require pie,nx,relro-full,canary,fortify build/myprog
$ echo $?
0
```

A missing property prints a `FAIL` row and exits 1. `relro-full` demands
BIND_NOW; plain `relro` accepts partial.

Whether a `FORTIFY` call appears at all is the libc's decision, not the
flag's: glibc's headers redirect the printf family, Apple's do not for the
same source. The flag is passed on both; only the artifact knows.

### Hardening the toolchain itself

`make HARDEN=1` builds the compiler and runtime with
`-fstack-protector-all -D_FORTIFY_SOURCE=2 -Wformat -Wformat-security`, and CI
pins a leg that does so.

Object files carry no record of the flags that built them, so changing
`HARDEN` used to recompile nothing: `make HARDEN=1` after an ordinary build
relinked the same unhardened objects and reported success. The build now keeps
a digest of everything that changes code generation, and any change to it
forces the rebuild.

## Build Cache

Both `ae run` and `ae build` cache compiled binaries in `~/.aether/cache/`. The cache key is an FNV64 hash of:

- The source file's content
- The content of the `aetherc` and `ae` binaries (a toolchain that changed invalidates everything)
- `libaether.a`'s content (a stdlib rebuild that changed it invalidates everything)
- Every `--extra` C file's *content* (editing an FFI shim invalidates the cache, not just touching it)
- The dependencies of the source, once a build has listed them: the content of every file `aetherc` read and every C file and header the modules name, and whether a file it looked for in vain exists now. The list is a depfile in the cache directory, one for each source and set of lib-search directories.
- With no such list yet, every lib module's *content*: the `.ae`/`.c`/`.h` files under each lib-search directory, walked recursively. This covers both an explicit `--lib`/`$AETHER_LIB_DIR` directory and the **default `lib/`** the compiler searches when neither is set (the `src/main.ae` + `lib/<name>/module.ae` package layout). Because entries are content-hashed rather than keyed on mtime+size, a same-second, same-size edit (a one-character constant flip in an editor-save loop) still invalidates the cache, and a bare `touch` does not. The walk runs on Windows too (`FindFirstFileA`, #1235), with the same depth and entry caps, so a lib-module edit invalidates the cache on every platform.
- The optimisation level (`-O0` for `ae run` and `ae build --quick`, `-O2` for default `ae build`)
- The C compiler: `$AE_CC` / `$CC` as written, each program it names (its path and content), and the first line of the command's `--version`, asked of the command as written (`zig cc --version`, zig's clang, where `zig --version` is refused alike by every zig, #3814). A `--version` run that cannot be started, dies on a signal or prints nothing is tried again, up to three times, and how it ended is part of the key, so a compiler that never answers `--version` (tcc) keys the same every time (#3707). One that still has not answered after three tries leaves the build uncached; `ae build -v` prints each run's outcome on its `[cache] ccid:` line.
- `libaether.crt` beside the archive, the C runtime it was built against, which with the compiler decides whether the archive is linked or the runtime is compiled from source (#3813)

A program is stored only under a key that names what it was built from. Each build keys on the list its own `aetherc` wrote, so two builds of one source at once do not store under each other's dependencies. A build during which one of its files is edited gives its program and stores nothing (`ae build -v` says so), and the next build compiles again (#4269).

`ae run` and `ae build` use separate cache slots so toggling between them doesn't churn one entry back and forth.

**Cost breakdown of a build:**
- Cache hit (`ae build`): copy the cached binary to the requested output path. Sub-millisecond on local disk.
- Cache hit (`ae run`): fork + exec the cached binary directly.
- Cache miss: full `aetherc` front-end + gcc compile + link. Dominant cost is gcc; `aetherc` is a small fraction.
- First macOS run: an extra one-time pause while the OS performs its Gatekeeper check on the newly compiled binary. Subsequent runs of the same cached binary are hit-path.

```bash
ae cache          # Show cache location, entry count, size and limit
ae cache gc       # Evict least-recently-used builds down to the limit, now
ae cache clear    # Delete all cached builds
ae cache ccid     # Print the identity of the C compiler a build would use
```

**The cache is bounded.** `AETHER_CACHE_MAX_MB` caps it (default 5120; `0`
means unlimited). A hit touches its slot, so eviction is by *least recently
used*, not least recently built: when a publish takes the cache over the cap,
the oldest-used builds are removed until it is under 90% of it. The scan runs
at most once per ten minutes per cache directory (a `gc.stamp` file), and
the build just published is never evicted, so one binary larger than the cap
still runs. Depfiles (`*.deps`) are small and keyed by source path and
lib-search directories; they are not counted against the cap, and one not
rewritten for 30 days (its source is no longer being built) is removed by the
same scan. Before this bound existed
a machine that ran the test sweep accumulated 26,000 builds and 12.7 GB.

Wasm builds, `--emit=lib`, and `--namespace` SDK generation skip the cache (different artefact shapes; each will get its own cache layout when measurement justifies it).

---

## Build Tiers

All builds go through the Makefile, which handles the full source list across subdirectories (`compiler/parser/`, `compiler/analysis/`, `compiler/codegen/`, `runtime/scheduler/`, `runtime/memory/`, etc.).

### Development Build

```bash
make compiler CFLAGS="-O0 -g -Icompiler -Iruntime -Iruntime/actors -Iruntime/scheduler -Wall -Wextra -Wno-unused-parameter"
```

**Purpose**: Fast compilation with debug symbols for active development.

### Testing Build

```bash
make compiler    # Uses -O2 by default
```

**Purpose**: Moderate optimization for CI and testing.

### Release Build

```bash
make compiler CFLAGS="-O3 -march=native -flto -Icompiler -Iruntime -Iruntime/actors -Iruntime/scheduler -Wall -Wextra -Wno-unused-parameter"
```

**Purpose**: Full optimization for production use and benchmarking.

**Flags:**
- `-O3`: Aggressive inlining, loop unrolling, auto-vectorization
- `-march=native`: CPU-specific instruction selection
- `-flto`: Link-time optimization for cross-translation-unit inlining

### Profile-Guided Optimization

```bash
# Stage 1: Instrument
gcc -O3 -march=native -fprofile-generate -o aetherc_pgo ...

# Stage 2: Profile (run representative workload)
./aetherc_pgo <typical_usage>

# Stage 3: Optimize with profile data
gcc -O3 -march=native -fprofile-use -o aetherc ...
```

PGO uses runtime profiling data to improve branch prediction, function inlining decisions, and code layout. It is used by major projects including Chrome, Firefox, CPython, and LLVM for their release builds.

## Incremental Compilation

**Dependency Tracking:**
```makefile
CFLAGS += -MMD -MP
-include $(DEPS)

build/%.o: %.c
    $(CC) $(CFLAGS) -c $< -o $@
```

The `-MMD` flag generates `.d` dependency files listing all headers included by each source file. Make uses these to rebuild only modified files and their dependents.

## Parallel Compilation

```bash
make -j8    # 8 parallel jobs
```

Limited by dependency ordering: some files must build before others.

## Cross-Compilation (PLATFORM variable)

The `PLATFORM` Makefile variable selects the scheduler backend and sets platform-specific flags:

```bash
# Native (default), multi-core scheduler, pthreads
make stdlib PLATFORM=native

# WebAssembly, cooperative scheduler, no pthreads/fs/net
make stdlib PLATFORM=wasm    # CC=emcc, -DAETHER_NO_THREADING/FILESYSTEM/NETWORKING

# Or use the ae CLI directly:
ae build --target wasm hello.ae    # Produces hello.js + hello.wasm
node hello.js                       # Run with Node.js

# Embedded, cooperative scheduler, no pthreads/fs/net/getenv
make stdlib PLATFORM=embedded    # -DAETHER_NO_THREADING/FILESYSTEM/NETWORKING/GETENV

# Override individual features on native
make stdlib EXTRA_CFLAGS="-DAETHER_NO_THREADING"    # Auto-selects cooperative scheduler
make stdlib EXTRA_CFLAGS="-DAETHER_NO_FILESYSTEM -DAETHER_NO_NETWORKING"
```

The Makefile auto-detects `AETHER_NO_THREADING` in `EXTRA_CFLAGS` and switches to the cooperative scheduler automatically. It also omits `-pthread` from linker flags.

### Cross-building the toolchain itself (`FREEBSD=1` / `WINDOWS=1`)

`PLATFORM` above selects a scheduler/feature profile. Two separate knobs
cross-build the **`ae`/`aetherc` toolchain itself** for another OS, both via
`zig cc`:

```bash
# FreeBSD x86_64 (needs a base sysroot: zig bundles no FreeBSD libc)
make compiler ae stdlib FREEBSD=1 ZIG=/path/to/zig AETHER_SYSROOT=/path/to/base

# Windows x86_64, no sysroot needed: zig bundles the mingw-w64 headers + CRT
make compiler ae stdlib WINDOWS=1 ZIG=/path/to/zig
file build/ae.exe    # PE32+ executable (console) x86-64, for MS Windows
```

Provision `zig` with the [aether-crossbuild](https://github.com/aether-lang-dev/aether-crossbuild)
repo's `scripts/get-zig.sh` (the same source CI uses).

Both cross builds are **capability-lean**: OpenSSL, zlib, nghttp2 and YAML are
forced off, because the host's `pkg-config` would resolve the *host's* Linux
libraries and poison the target binary. Those std features ship as their
"unavailable" stubs, exactly as in any build without the libraries. Vendored
PCRE2 needs no host library, so `std.regex` survives.

Objects and archives of different targets are not interchangeable (ELF vs
PE), so each target has its own tree. The native build stays flat in `build/`,
where the tests, `ae` and the release packaging look for it; a cross build goes
to `build/.alien/<target>/` (`build/.alien/windows-x86_64/ae.exe`,
`build/.alien/freebsd-x86_64/libaether.a`). A warm native build and a warm
cross build coexist, and switching between them rebuilds nothing (#2321).
`make clean` removes `build/`, cross trees included. Each tree carries a
`.build-target` stamp; a tree filled before the split (a flat `build/` that
held a cross build) stops the next mismatching build with an actionable error,
and `make clean` once resolves it.

The cross build also carries no **application manifest**: a native MSYS2
build compiles `runtime/windows/aether.manifest` with `windres` into
`build/aether_manifest.o`, links it into `ae.exe`, `aetherc.exe` and
`aether-lsp.exe`, and `ae build`/`ae run` link it (from beside
`libaether.a`, where `install.sh` also ships it) into every executable they
produce. The manifest declares the UTF-8 process code page, so the C
runtime and every narrow Win32 call (`fopen`, `_stat`, `FindFirstFileA`,
`argv`, the environment) read Aether's UTF-8 strings as UTF-8 (Windows 10
1903+; older kernels ignore it). Without it a program that writes
`café.txt` creates `cafÃ©.txt`. An external build that links `libaether.a`
by hand should add that object too.

**Testing a cross-built toolchain**: see `AE_TEST_RUNNER` in the next
section.

### Testing with a runner (`AE_TEST_RUNNER`)

`ae run` and `ae test` normally exec the binary they just built. Setting
`AE_TEST_RUNNER` makes them prefix it with a wrapper instead: the same idea as
cargo's `CARGO_TARGET_<triple>_RUNNER`:

```bash
# Run the cross-built Windows toolchain's output under Wine
AE_TEST_RUNNER=wine make test-ae WINDOWS=1 ZIG=/path/to/zig

# Any wrapper works: qemu-user, a tracer, a timing harness
AE_TEST_RUNNER="qemu-aarch64 -L /sysroot" ae test
```

Unset or empty means "exec directly", so it is inert by default. The value may
carry its own arguments. Because the hook sits at the *edge*, nothing in
`std.spec` or in your test sources needs to know it is running under an
emulator: the same `describe`/`it` blocks run either way, and the
`AE_SPEC_FORMAT`/`AE_SPEC_REPORT` structured-report contract is inherited
straight through the wrapper.

Layer an extra exclusion list onto a sweep with
`make test-ae AE_SWEEP_EXTRA_PRUNE=<file>` (applies to both the `.ae` and
`.sh` sweeps, to `make test-ae-opt-diff`, which reads the same list of
`.ae` programs from `tests/scripts/ae_sweep_list.sh`, and to `make
test-ubsan`, whose sweep is `test-ae` itself). `make test-ae
AE_SWEEP_SELECT=<file>` goes the other way and keeps only the tests a select
file picks, by path or by what their source does
(`tests/scripts/sweep_select.sh`); `make test-tsan` runs the actor, scheduler
and std.net tests that way, from `tests/tsan_sweep_select.txt`.

The sweep ends with its timings, just above the `Aether Tests:` line: the
build and run time summed over the `.ae` tests, the shell tests' time, and
the slowest of each (`AE_SWEEP_TIMING_TOP`, default 10). The sums add up
wall time across the parallel jobs, so they measure work rather than the
sweep's elapsed time, and a test or a toolchain step that got slower shows
in the log of the run that made it slower (#2673).

The sweep passes only on a complete tally. It writes the tally to
`build/test-ae.verdict` with the number of tests it listed, and a last step
of its own (`tests/scripts/sweep_verdict.sh`) passes it only with no failure
and a report from every listed test. A listed test that left no PASS, FAIL
or SKIP marker is named under `=== TESTS THAT NEVER REPORTED ===` and in
`build/test-ae.unreported`, and fails the sweep. On a Windows machine that
stopped starting processes mid-sweep, most of the shell tests never ran,
the sweep's `xargs` still returned 0, and the sweep counted only what had
reported; an earlier sweep stopped before its tally and `make` still
exited 0 (#3111).

**Wine and the Windows lanes.** `.github/workflows/windows.yml` has two
shapes of Windows coverage from a Linux runner. `windows-cross` cross-builds
only. `windows-wine` ("Windows / runtime under Wine (x86_64)") goes one step
further: it cross-builds each test to a PE on the Linux host with `ae build
--target=x86_64-windows` (zig), then *executes* the PE under Wine. Wine never
compiles anything, which is what an earlier attempt got wrong: `ae` is a
compile-and-run driver, so `ae run` inside a Wine prefix goes looking for a
Windows C toolchain and tries to fetch MinGW-w64. Keeping the compile on the
host and handing Wine only finished binaries is the split that makes the lane
work. The sweep is `tests/scripts/windows_wine_sweep.sh`; exclusions live in
`tests/windows_wine_exclude.txt`, one path per line, each with a reason.

What the lane catches that nothing else does: Windows behaviour that
*compiles*. A stub on the wrong side of `#ifndef _WIN32`, or `fs.write`
opening in text mode so `"hello world\n"` lands as 13 bytes on disk, is
invisible on Linux and macOS and only runs wrong on Windows.

### Reproducing the Wine lane locally

CI takes about ten minutes to answer. The same loop runs on a workstation in
seconds per file, and prints the actual bytes rather than PASS/FAIL, which is
how the two bugs above were found. Two ingredients: a native `ae` plus `zig`
for the cross-build (any zig `ae build --target` accepts; CI pins one, a
developer's Homebrew zig works), and an x86_64 Wine for the run.

**x86_64 Linux host.** Install `wine` and `file` from the distro, then:

```bash
make compiler ae stdlib
bash tests/scripts/windows_wine_sweep.sh              # tests/regression, compiler, syntax
bash tests/scripts/windows_wine_sweep.sh tests/regression
```

**arm64 host (Apple Silicon Mac, arm64 Linux).** The PE is x86_64 and so is the
Wine that runs it, so the run half goes through an emulated x86_64 container;
the cross-build stays native and is the slow part anyway. Docker Desktop or
Podman machine with Rosetta enabled is enough. Two scripts do the plumbing:
`winebox.sh` starts an Ubuntu 24.04 container with the distro Wine (the same
Wine CI installs) and mounts a scratch directory at the same absolute path on
both sides; `wine_in_container.sh` is a `wine` that forwards every call into
it.

```bash
make compiler ae stdlib
SP=/private/tmp/wine-scratch                  # any dir; the container sees it at this path
tests/scripts/winebox.sh up "$SP"

# one file, by hand:
ae build --target=x86_64-windows tests/regression/test_fs_command_alikes.ae -o "$SP/t.exe"
tests/scripts/wine_in_container.sh "$SP/t.exe"

# the CI sweep, verbatim:
TMPDIR="$SP" WINE=tests/scripts/wine_in_container.sh \
    bash tests/scripts/windows_wine_sweep.sh tests/regression

tests/scripts/winebox.sh down
```

`TMPDIR` must point inside the mounted directory: the sweep writes every
`.exe` under `mktemp -d`, and a path the container cannot see fails as a
loader error, not a finding. On macOS use `/private/tmp/...` rather than
`/tmp/...`: `/tmp` is a symlink there, `pwd -P` resolves it, and the two
sides of the mount have to agree on the string.

Measured on an M1 with Docker Desktop: `winebox.sh up` provisions the
container from nothing in about 85 seconds, a single PE runs in about half a
second through the wrapper, and `tests/regression` (323 files) completes in
13 minutes at `JOBS=6`, almost all of it the native cross-build. That run was
323/323, the same result CI reports.

Without a container engine, Podman on Linux is the same recipe with
`CONTAINER_ENGINE=podman`. Wine on arm64 executing x86 PEs through box64 is
not something this document has validated.

### Docker-Based Cross-Compilation

For cross-compilation without installing toolchains locally:

```bash
make docker-ci-wasm        # Emscripten SDK → compile + run with Node.js
make docker-ci-embedded    # arm-none-eabi-gcc → syntax-check
make ci-portability        # All: native coop + WASM + embedded
```

### RISC-V 64-bit (`ci-riscv64`)

Cross-compile + run-under-qemu portability check:

```bash
# Install host toolchain (Ubuntu 22.04+):
sudo apt-get install -y gcc-riscv64-linux-gnu \
    libc6-dev-riscv64-cross qemu-user-static

# Cross-compile compiler/ae/stdlib for riscv64; verify the binaries
# are riscv64 ELF; smoke-run them under qemu-user-static.
make ci-riscv64
```

Useful for catching pointer-width, struct-padding, and atomic-
instruction-availability bugs that an x86_64-only matrix can't
surface. Optional libs (OpenSSL, zlib, nghttp2, GTK4) are disabled
in the riscv64 build because the host runner's pkg-config returns
x86_64 lib paths, the std.* feature-detection wrappers fall into
their "unavailable" stubs cleanly.

Docker images: `docker/Dockerfile.wasm` (Emscripten), `docker/Dockerfile.embedded` (ARM Cortex-M4).

### `ae build` with an alternate or cross C compiler (`$CC` / `$AE_CC`)

`ae build`, `ae run`, and `ae build --emit=lib` select their C-backend
compiler the way the Makefile does: they honor `$AE_CC` first, then `$CC`,
falling back to `gcc` (the WinLibs-bundled gcc on Windows) when neither is
set. This affects only the C backend that turns Aether's generated C into the
final binary; it never changes `aetherc`, the Aether-to-C front end.

**The archive and the compiler's C runtime.** A prebuilt `libaether.a` is
linked only when its C runtime is the one the build's compiler targets. The
archive is compiled against one C runtime's headers and imports that runtime's
symbols: MinGW GCC's msvcrt headers declare `_setjmp` as an msvcrt import, so
an msvcrt archive linked by a UCRT compiler (`AE_CC="zig cc"`) failed on
`undefined symbol: __declspec(dllimport) _setjmp` as soon as a program used
`try` (#3813), and two C runtimes in one program disagree on `FILE`, `errno`
and the heap besides. On Windows the mingw-w64 major counts too: the same C
runtime by name comes with other import libraries (an archive MSYS2's
mingw-w64 15 built imported `_strtof_l`, which WinLibs GCC 14.2's mingw-w64 12
does not provide, until the runtime stopped calling it on msvcrt, #3818).
`make` writes the archive's runtime to `libaether.crt`
beside it, from `runtime/aether_crt_id.h`: the name on the first line (msvcrt
or ucrt on Windows, glibc, musl, bionic or uclibc on Linux; nothing where a
platform has one C runtime) and, on Windows, `mingw-w64 <major>` on the
second. An `ae` that reads only the first line compares the runtime alone, as
it did. `ae` asks the build compiler, through the same header, whether it
targets that runtime and mingw-w64; the answer is kept in the cache directory
by the compiler's identity. When it does not, `ae` does not link the archive
and compiles the runtime from source with that compiler, as `--trace` does,
and `ae build -v` says why:

```
[toolchain] libaether.a is msvcrt mingw-w64 15; zig cc targets ucrt mingw-w64 13: the runtime is compiled from source
```

The record also names the compiler that built the archive, `cc <id>`, its
identity as the build cache has it (`ae cache ccid` prints it for the compiler
a build would use), written only when that compiler given no flags targets the
recorded runtime. A build by the same compiler with no cflags is not asked: the
archive is its own, and `ae build -v` says `"gcc" built it: the archive is
linked`. That saves one compiler start on every cold cache (8 commands to 7
for `benchmarks/core/compile_heavy.ae`, about 25 ms on Windows). Any other
compiler, and any cflags, are asked as before; the probe is compiled with the
project's cflags, and so is its control.

An archive with no record (one an older tree built) is linked as before. The
runtime compiled from source is kept in the build cache as an archive, one per
compiler (its identity, #3814), flags (`--trace` has its own) and runtime and
std sources (their content, so an edit or another tree is another archive),
and every later program with that compiler links it: `ae build -v` names it,
`[cache] runtime: <path> (built)` the first time and `(hit)` after. Measured
on Windows, a try and catch program and then a second, different one, each a
first build in a fresh build cache except for the runtime:

| compiler | first program | second program |
|---|---|---|
| GCC (MSYS2), linking libaether.a | 0.43 to 0.46 s | 0.43 to 0.46 s |
| `AE_CC="zig cc"` (UCRT), runtime from source | 2.1 s, with zig's own object cache warm (about 20 s cold) | 0.67 s |
| WinLibs GCC 14.2 UCRT, runtime from source | 29.3 s | 0.43 s |
| GCC (MSYS2) `--trace`, runtime from source | 28.1 s | 0.37 s |

Before the runtime was cached, every new program paid the first column. The
cache does not make the fallback free: it is paid once for each compiler, set
of flags and state of the sources. `ae run` (`-O0 -g`) and `ae build` (`-O2`)
each build one, so do `--emit=lib`, `--trace` and every other set of `[build]
cflags`; an edit to a runtime or std C source builds another (an edit to the
program does not, and neither do its imports: the runtime is compiled with the
toolchain's flags and the build's, never with a module's `@cflags`,
`@pkg_config` or `@c_include` directories, which reach only that module's
sources and the program's C, #4155), and a `--shared-runtime` build links
a shared runtime built from the same sources, kept beside the archive
(`emit-lib.md`, #4159), and in a source tree the program is built again too, as
its own key folds the runtime's sources when the runtime is compiled from
source; and the cache's size cap can evict one, which the next build makes
again. Editing and rebuilding a program is a hit after its first build.

The archive is made with the compiler's own archiver, and under `-flto` with
its LTO-aware one (`gcc-ar`, `llvm-ar`; `zig ar` for `zig cc`): plain `ar`
gives GCC's slim LTO objects no symbol index, and the link finds none of the
runtime's symbols. No archive without a symbol index is published; when no
archiver makes one, the build links the objects. An archive the cache does
not take is linked from where it was made and removed when the build is done.

The compilers this reaches on Windows are any not on the archive's C runtime
and mingw-w64: `zig cc`; MSYS2's UCRT64 GCC, MSYS2's default environment,
against the MINGW64 (msvcrt) archive the releases ship; and the WinLibs GCC
that `ae` downloads when no gcc is on PATH, GCC 14.2.0 on UCRT. Its zip is
checked against a pinned SHA-256 before it is unpacked.

**Archives for other C runtimes (#4013).** A toolchain can carry more than one
archive: each further one is a whole lib directory of its own, in a directory
under the first archive's, with its own `libaether.crt`, its contrib archives
and the libraries its link names. When the compiler refuses the first, `ae`
asks about the next, in name order, and links the first it accepts; only when
it accepts none is the runtime compiled from source. Everything taken from the
archive's directory follows the one chosen: `-L`, `contrib/`, the manifest
object and the remembered decision. A toolchain with none asks exactly as
before.

The Windows release carries `lib/ucrt/` for the compiler `ae` installs:
WinLibs refuses the MINGW64 archive's msvcrt, and ships no OpenSSL and no
zlib, so before it a program built with it compiled the runtime from source
without either (std.zlib answered "zlib unavailable", and TLS was only the
pure-Aether client and server). `lib/ucrt/` holds the runtime, the contrib
archives, OpenSSL 3.6.5 and zlib 1.3.2, all built by that compiler
(`scripts/build-windows-ucrt-deps.sh`, `scripts/stage-windows-ucrt.sh`), which
checks that the UCRT archive needs the same OpenSSL and zlib symbols as the
first. Measured on Windows with no gcc on PATH, a first build of a program
importing std.zlib and std.cryptography:

| release | first build | `zlib.available()` | OpenSSL (`hash_supported("sha3-256")`) |
|---|---|---|---|
| without `lib/ucrt/` | 20 s, runtime from source | 0 | 0 |
| with `lib/ucrt/` | 1 s, `lib/ucrt/libaether.a` linked | 1 | 1 |

`lib/ucrt/` is 37 MB unpacked and 10.4 MB of the zip. The `Windows / release
zip with ae's own compiler` CI leg stages the release, installs the compiler
the way a newcomer gets it and checks all of this on every PR.

`ae cflags --libs` names the archive as it is and asks no compiler anything,
except in a toolchain that carries an archive for another C runtime: there it
names the one `ae build` links with the compiler (`--cc`, else the one `ae`
drives), and the first when none is accepted. A build that links
`libaether.a` with a compiler of its own reads `libaether.crt` and compares it
with what that compiler targets (install-layout.md), as `ae` does.

The same-OS, cross-arch cell is then a one-liner. On an x86_64 Linux host with
a cross-gcc installed:

```bash
CC=aarch64-linux-gnu-gcc ae build --emit=lib core/embed.ae -o libfoo.so
file libfoo.so          # => ELF 64-bit LSB shared object, ARM aarch64
qemu-aarch64 ./probe    # load/run the emitted lib under an emulator
```

That produces an arm64 `.so` on a cheap x86_64 runner with no arm64 hardware
and no new codegen. A compiler that cannot be found fails fast with
`C compiler '<name>' (from $CC) not found` rather than a later link error.
Cross-**OS** targets (for example Linux to macOS) need a matching C toolchain
plus that OS's headers, which a stock cross-gcc does not carry: for those, use
the `zig cc` backend below.

### Extra C and link flags for one build (`$AETHER_CFLAGS_EXTRA` / `$AETHER_LDFLAGS_EXTRA`)

`ae build`, `ae run` and `ae test` add `$AETHER_CFLAGS_EXTRA` to every compile
of the generated C and `$AETHER_LDFLAGS_EXTRA` to the link, after
`aether.toml`'s `[build] cflags` and `link_flags`, so a one-off build can add
flags without editing the manifest. They are part of the build cache's key, as
the manifest's flags are. With `--target` they reach the target's compiles and
link as well, where the manifest's `link_flags`, which name this machine's
libraries, do not. A sanitizer run is the usual use:

```bash
AETHER_CFLAGS_EXTRA="-fsanitize=address -g" AETHER_LDFLAGS_EXTRA="-fsanitize=address" \
    ae build probe.ae -o probe
```

### `ae build --target=<triple>` (cross-OS via a `zig cc` backend)

`ae build --target=<triple>` cross-compiles a foreign-OS/arch binary using
[zig](https://ziglang.org) as a self-contained cross toolchain. zig bundles
each target's libc, system headers, and linker, so the Aether runtime and
standard library compile straight from source for the target: no cross-gcc, no
target sysroot, no per-host file juggling. The platform backend (`epoll` vs
`kqueue`, `spawn_sandboxed_linux` vs the BSD/stub path) is selected by the
`__linux__` / `__APPLE__` macros zig predefines for the target, so one source
set serves every target.

```bash
ae build --target=x86_64-linux      hello.ae -o hello  # ELF x86-64, glibc
ae build --target=x86_64-linux-musl hello.ae -o hello  # ELF x86-64, static
ae build --target=aarch64-macos     hello.ae -o hello  # Mach-O arm64
```

**RISC-V 64 and LoongArch 64** are musl-only for now: static binaries that run
on any Linux of that architecture, or on any Linux under `qemu-riscv64` /
`qemu-loongarch64` user emulation. LoongArch needs QEMU 8.1 or newer: older
versions (Debian 12 ships 7.2) stop on an illegal instruction even for a plain
C program.

**glibc or musl on Linux.** The `-linux` triples link against glibc
dynamically, so the artifact carries the GLIBC symbol version of whatever
built it and will not start on an older distro. The `-linux-musl` triples
link musl statically instead: no dynamic libc dependency, no version floor,
and the same binary runs on any Linux of that architecture, including Alpine
and other musl distros. Prefer musl for anything you publish; see
**[release-glibc-portability.md](release-glibc-portability.md)**.

Supported triples: `aarch64-macos`, `x86_64-macos`, `aarch64-linux`,
`x86_64-linux`, `aarch64-linux-musl`, `x86_64-linux-musl`,
`riscv64-linux-musl`, `loongarch64-linux-musl` (the `arm64-`/`amd64-`/
`loong64-` spellings are accepted too). Zig 0.16.0
or newer must be on `PATH` (`ae toolchain zig` below, `brew install zig`, or
the checksum-pinned `scripts/get-zig.sh`); the build fails fast with an
install hint otherwise.

### `ae toolchain zig`: the pinned Zig, verified

```bash
ae toolchain zig            # install if missing, verify, print the zig path
ae toolchain zig --check    # verify only; exit 1 if absent, wrong version or not the pinned archive
export PATH="$(dirname "$(ae toolchain zig)"):$PATH"
```

`ae toolchain zig` installs the Zig release Aether pins (0.16.0) for the host
it runs on: x86_64 or aarch64 Linux, macOS, Windows and FreeBSD. The version
and the sha256 of each host's archive are compiled into `ae` from
`tools/ae_zig_pin.h`, copied from ziglang.org's `index.json`; nothing about
what to trust is fetched at run time.

- **Where:** `$AETHER_HOME/toolchains/zig-<version>/` when `AETHER_HOME` is
  set, else `~/.aether/toolchains/zig-<version>/`. Every Aether version that
  pins the same Zig shares it.
- **Already installed:** when `zig version` there reports the pinned version
  and the install's stamp names this host's pinned archive, its path is
  printed and nothing is downloaded.
- **Otherwise:** the archive is downloaded from
  `https://ziglang.org/download/<version>/` into a staging directory created
  fresh inside the toolchains directory, and its sha256 is checked before
  anything reads it. On a mismatch the file is deleted, both hashes are
  printed, and the command exits 1. Every entry of the archive must lie under
  its one top directory (no absolute path, no `..`). It is unpacked in the
  staging directory and the finished tree is renamed into place, so an
  interrupted run never leaves a half-unpacked tree where an install is
  looked for. Then `zig version` is checked.
- **Output:** the last line on stdout is the absolute path of `zig`
  (`zig.exe` on Windows), so `ZIG="$(ae toolchain zig)"` works in scripts.
  Progress goes to stderr.
- **Mirror:** `AE_ZIG_BASE_URL` replaces `https://ziglang.org/download`; the
  archive is fetched from `<url>/<version>/<archive>` and checked against the
  same compiled-in hash.

`scripts/get-zig.sh` hands its work to `ae toolchain zig` when the checkout
has a built `build/ae` or an `ae` is on `PATH`, installing under
`<dest>/toolchains/`, and keeps its own x86_64 Linux fetch as the fallback.
Both read the pin from `tools/ae_zig_pin.h`.

### iOS: `--target=aarch64-ios` (Xcode backend)

iOS is the one cross target that does **not** go through zig: the Apple SDKs are
Xcode-licensed and not redistributable, so `aarch64-ios`,
`aarch64-ios-simulator`, `x86_64-ios-simulator` and the Mac Catalyst triples
(`aarch64-ios-macabi`, `x86_64-ios-macabi`) shell to `xcrun clang`
instead and require a macOS host with Xcode. `--emit=staticlib` produces a
single `.a` holding the program plus the Aether runtime and stdlib (the shape
an App Store build needs, since iOS forbids third-party dynamic libraries),
and `--emit=lib` produces an `@rpath`-installed Mach-O dylib for local
development. Either way an iOS app is built by Xcode, and what it wants from
Aether is a library, not a standalone binary. Full details, including the sandbox restrictions that apply
at runtime, are in **[cross-ios.md](cross-ios.md)**.

**How it links.** The full runtime and standard library are compiled from
source for the target and archived, then the program links against that
archive, so the linker pulls only the objects it references, exactly as a
native `-laether` link against the complete `libaether.a` does. The first build
recompiles the runtime from source (a few seconds); caching the per-target
archive is a planned optimization.

**Scope.** Cross binaries are built without OpenSSL / zlib / nghttp2
(zig ships none of those), so standard-library features that need them
(HTTPS/TLS, hashing, base64, compression, HTTP/2) report errors at
runtime, exactly like a native build on a host that lacks those libraries;
plain sockets and pure helpers keep working. `ae build` prints a note when a
program uses such a module (`std.http`, `std.net`, `std.cryptography`,
`std.zlib`, `std.encoding`), then builds it anyway. Cross-building
those libraries is the documented follow-up; staging them via
`CROSSBUILD_SYSROOT` (provisioned by aether-crossbuild) links them for real
today. **`std.regex` is the exception: it always works on cross builds, with
no sysroot**, because its engine is vendored in-tree (`std/regex/pcre2/`, pinned
upstream PCRE2 compiled by `std/regex/aether_pcre2_vendored.c`; #1389), so a
regex-using program cross-builds self-contained for every target. A
CROSSBUILD_SYSROOT that stages a real libpcre2-8 takes precedence over the
vendored copy. Executables, **`--emit=csrc`, `--emit=obj` and `--emit=lib`**
are supported, and the host must be POSIX (Linux/macOS). The generated
artifact targets another platform, so it is not runnable on the build host;
copy it to a matching machine (or an emulator).

`--emit=csrc` is allowed under `--target` because it never links: it writes
the portable C, its catalog header and the JSON catalog, and stops (#1648).

**`--emit=lib` under `--target`** produces a real shared library for the
target (#1648): an ELF `.so`, a PE `.dll`, or a Mach-O `.dylib`, chosen by the
*target* rather than the host. zig links a shared object for a target as
readily as an executable, and the runtime and stdlib are already compiled from
source for that target on the executable path, so `-shared -fPIC` instead of
an executable link is the whole increment.

| target | artifact | extra link flags |
|---|---|---|
| `*-linux`, other ELF | `.so` | `-shared -fPIC -Wl,-Bsymbolic` (the library keeps the runtime it carries, #3481) `-Wl,-soname,<leaf>` |
| `*-windows` | `.dll` | `-shared -fPIC -Wl,--export-all-symbols` |
| `*-macos`, `*-ios` | `.dylib` | `-dynamiclib -install_name @rpath/<leaf>` |
| `wasm32-*` | `.wasm` | `--no-entry --gc-sections` + `--export=` per symbol |

A macOS dylib gets the same identity on every host: its `LC_ID_DYLIB` is
`@rpath/<leaf>`, as the native macOS build sets it, so a program linked
against it finds it through its own rpath. Every macOS cross build (library or
executable) is stamped with an explicit deployment minimum, **macOS 13.0** by
default rather than zig's own default (15.0); set `AETHER_MACOS_MIN` to choose
another, as `AETHER_IOS_MIN` does for iOS:

```bash
AETHER_MACOS_MIN=14.0 ae build --target=aarch64-macos --emit=lib mylib.ae -o libmylib.dylib
```

An ELF `.so` names itself by its file name (`DT_SONAME`), on the native path
too: a program linked against `/work/out/libmylib.so` records `libmylib.so`, and
finds it wherever the loader looks. Before, it recorded the full path and did
not start once the library was anywhere else. So give the library the name it
is used under with `-o`: renamed afterwards, it is still looked for by the name
it was built with, which `ae build` warns of when a program imports it.

**A program that imports a compiled library** builds for a target as it does
for this machine, given the library built for that target:

```bash
ae build --target=aarch64-linux --emit=lib engine.ae -o arm/libengine.so
ae build --target=aarch64-linux app.ae --lib arm -o arm/app
```

`ae` reads the library's interface from its file, without loading it, so the
library has to be one built by an Aether that writes the readable copy (0.1063.0
or newer); an older one is refused with a message to rebuild it. The program
looks for the library beside itself (`$ORIGIN`, `@loader_path` on macOS). For
Windows the build links the import library `--emit=lib` writes beside the DLL
(`libengine.lib`), and the DLL goes next to the `.exe`. A
`--shared-runtime` library cannot be imported this way: a target has no shared
runtime.

Windows needs `--export-all-symbols` for the reason the native path documents
(#993): GCC's auto-export heuristic switches off as soon as any symbol carries
an explicit `__declspec(dllexport)`, and the `aether_<name>` catalog exports
then vanish from the DLL. A Windows `--emit=lib` is named `.dll`, not `.exe`:
the executable suffix is applied only to executables.

**`--emit=both` is still rejected under `--target`**: it wants an executable
*and* a library from one invocation, and the cross path links once. Run it
twice with different `--emit` modes.
That makes it the route to a **cross-compiled linkable library without
cross-link support**: emit the C here, and let the consumer compile it for
their target into the `.so` / `.a` / `.wasm` they need.

The emitted C is **target-neutral**, not target-parameterised: platform
selection stays in `#if __linux__` / `__APPLE__` / `__wasi__` and is resolved
by the consumer's compiler, which defines those macros for whatever target it
builds. `--target` therefore does not change the bytes emitted (asserted by
`tests/integration/emit_csrc_cross/`); it is accepted so one command line
works for both native and cross consumers. For the same reason csrc under
`--target` does **not** require `zig` on PATH: nothing is compiled or linked.

`--emit=obj` is the other non-linking mode, and is allowed under `--target` for
the same reason: it stops at `zig cc -target <triple> -c`. Unlike csrc it emits
a **target-format object** (real machine code for the triple), so it *does*
need `zig`:

```
$ ae build --target=aarch64-linux  --emit=obj lib.ae -o lib.o && file lib.o
lib.o: ELF 64-bit LSB relocatable, ARM aarch64
$ ae build --target=x86_64-windows --emit=obj lib.ae -o lib.o && file lib.o
lib.o: Intel amd64 COFF object file
$ ae build --target=x86_64-macos   --emit=obj lib.ae -o lib.o && file lib.o
lib.o: Mach-O 64-bit x86_64 object
```

`--emit=obj` with **`--export=<name>`** (repeatable) gives the object a
deliberate interface: the named top-level functions keep external linkage
with default visibility; **every other function is `static`**, and the
library ABI a `--emit=lib` carries (the `aether_<name>` stubs, the
`aether_lib_meta` catalog, the `aether_<lib>_check` and outcome hooks) is
left out. So any number of such objects link into one program, each with
helpers of its own of the same names. Without `--export`, `--emit=obj` is as
before: every top-level function is a linkable symbol, and the library ABI is
there. An `--export` that names no top-level function of the entry file is
an error. (`tests/integration/emit_obj_export_scope/`.)

```
$ ae build --emit=obj --export=alpha a.ae -o a.o
$ ae build --emit=obj --export=beta  b.ae -o b.o     # b.ae has a helper named like a.ae's
$ cc main.c a.o b.o build/libaether.a ...            # links: only alpha and beta are global
```

`AE_CC`/`CC` are deliberately **not** consulted on the cross object path: they
name a host compiler, and honouring them would silently produce a host object
for a command that asked for a cross one. The consumer links the object with
their own `libaether.a` and system libraries for the target, exactly as they do
for a native `--emit=obj`.

### WebAssembly: two backends, selected by target name

There are **two** wasm paths, and they are not interchangeable:

| Target | Backend | Produces | Supported modes |
|---|---|---|---|
| `--target=wasm` | Emscripten (`emcc`) | `.js` + `.wasm` bundle | executables |
| `--target=wasm32-wasi` | `zig cc` | a self-contained wasm module | executables, `--emit=csrc`, `--emit=obj` |

Emscripten supplies a JS host, a DOM/filesystem shim and its own pthread
emulation; the zig path produces a plain object a WASI runtime (or someone
else's wasm link) consumes. Neither supersedes the other, so they are chosen by
different target names rather than one silently switching backend.

`wasm32-wasi` goes through the same cross machinery as every other triple, so
`--emit=obj` yields a real module:

```
$ ae build --target=wasm32-wasi --emit=obj lib.ae -o lib.o && file lib.o
lib.o: WebAssembly (wasm) binary module version 0x1 (MVP)
```

**The two WASI defines are injected automatically.** WASI's `setjmp.h` refuses
to compile without `-D__wasm_exception_handling__=1` (*"Setjmp/longjmp support
requires Exception handling support"*), and WASI has no POSIX signal API
without `-D_WASI_EMULATED_SIGNAL`. `ae build` adds both when the target
resolves to a WASI triple, so nothing needs passing by hand.

**A full executable link works** as of #1655, including actor programs:

```
$ ae build --target=wasm32-wasi hello.ae -o hello.wasm
$ wasmtime hello.wasm
hello from wasi
```

Four things had to change for that, and they are worth knowing because each
was a place where WASI had been forgotten beside Emscripten:

- **The scheduler.** WASI has no usable threads, but zig's wasi-libc ships
  pthread *stubs* whose `pthread_create` returns `EAGAIN`, so the threaded
  runtime linked, started, printed "Failed to create scheduler thread", and
  then span forever on `scheduler_start()`'s readiness barrier. A wasi exe now
  selects the cooperative scheduler, the same substitution the Emscripten
  backend has always made.
- **`AETHER_HAS_PROCESS`** (new). `std/os/aether_os.c` was guarded entirely by
  `!AETHER_HAS_FILESYSTEM`, so the only way to compile out `fork` was to
  compile out the filesystem with it. Emscripten accepts that trade; WASI must
  not, because a capability-based filesystem is the point of WASI. The two
  capabilities are now separate.
- **Computed-goto dispatch.** Actor codegen emits a table of label addresses,
  which wasm rejects ("relocations for function or section offsets are only
  supported in metadata sections"). The guard excluded `__EMSCRIPTEN__` but
  not `__wasi__`.
- **`setjmp`/`longjmp` selection.** `aether_panic.c` guarded its crash handler
  with `!defined(__wasi__)`, but `aether_panic.h`'s macro selection did not.
  WASI is hosted and does not define `__EMSCRIPTEN__`, so it fell into the
  POSIX arm and got `_setjmp`/`_longjmp`, which wasi-libc declares but never
  implements. A **link** error, so it surfaced only at the end of a cross
  build (`undefined symbol: _longjmp`). See the caveat below.

### `panic` / `try` / `catch` are fail-stop on WASI

There is no working `setjmp` on `wasm32-wasi` in either spelling. `_setjmp` is
declared but unimplemented; plain `setjmp` is a hard `#error` in wasi-libc
directing you to `-mllvm -wasm-enable-sjlj` and an engine implementing the
exception-handling proposal (measured on zig 0.16.0, that flag does not help:
the `#error` fires first). Real support needs the WebAssembly
exception-handling proposal in both toolchain and engine.

So on WASI the runtime **does not unwind**: `AETHER_SIGSETJMP` always takes the
first-return arm and `AETHER_SIGLONGJMP` calls `abort()`. A `panic()` traps the
instance instead of unwinding to the nearest `catch`, and a `catch` block
therefore never runs:

```
$ node --experimental-wasi call.mjs module.wasm
aether: panic outside any try/catch or actor: negative
safe(-1) -> trapped: RuntimeError
```

That message says "outside any try/catch" even when there *is* one, because the
frame never registers. This is a real semantic reduction, and the alternative
is that WASI cannot link at all. Nothing silently mis-executes: `abort()` is a
trap the host observes, not a fallthrough into a half-unwound stack. Code
targeting WASI should treat `panic` as fatal and use `(value, err)` returns for
anything it expects to recover from.

`--target=wasm` remains the route to a runnable **browser** bundle with JS
glue; `wasm32-wasi` produces a self-contained module for a WASI runtime. The
runtime `--target=wasm` compiles beside the program is the cooperative one
`runtime/coop_runtime_sources.txt` lists (installed as
`share/aether/runtime/coop_runtime_sources.txt`), the list ci-wasm and the
ESP32 build read too (#3383).

A cooperative runtime has no thread-locals, so by default every task that
enters it shares one block of execution state. An ESP-IDF host that runs
Aether on more than one FreeRTOS task installs the FreeRTOS task-context
port (`aether_freertos_contexts_install`, `runtime/aether_context_freertos.c`)
and attaches a context to each such task; actors stay on the installing
task. The contract and the supported pattern for a native network task
beside an Aether task are in
[design/task-execution-contexts.md](design/task-execution-contexts.md).

`wasm32-freestanding` is deliberately **not** offered: it ships no libc, so the
generated C's `#include <stdio.h>` cannot resolve and `--emit=obj` fails
outright. Its only working mode would be `--emit=csrc`, which emits the same
target-neutral bytes as every other target anyway.

The same vendored engine backs two native cases: a build box with no system
libpcre2-8 (`make` compiles the vendored copy instead of stubbing
`std.regex` out: `PCRE2=0` restores the stub, `PCRE2=vendored` forces the
vendored engine even when a system library exists), and `ae`'s
no-`libaether.a` source fallback, which always compiles the vendored engine
so an installed toolchain never ships a silently-stubbed regex.

## Build Recommendations

| Use Case | Flags | Notes |
|----------|-------|-------|
| Development | `-O0 -g` | Fast iteration, debug symbols |
| Testing/CI | `-O2` | Balanced optimization |
| Release | `-O3 -march=native -flto` | Full optimization |
| Profiling | PGO pipeline | Based on representative workload |
| Hardened | `HARDEN=1` | See "Hardening" section below |
| WASM | `PLATFORM=wasm` | Cooperative scheduler, Emscripten |
| Embedded | `PLATFORM=embedded` | Cooperative scheduler, no OS |
| Cross-OS/arch | `ae build --target=<triple>` | `zig cc` backend, POSIX host, executables + `--emit=csrc`/`--emit=obj` |
| iOS arm64 | `ae build --target=aarch64-ios` | Xcode/`xcrun` backend, macOS host, `--emit=staticlib` (App Store) / `--emit=lib`: see [cross-ios.md](cross-ios.md), and [swiftui-ios-app.md](swiftui-ios-app.md) to call it from a SwiftUI app |
| Mac Catalyst | `ae build --target=aarch64-ios-macabi` | Xcode/`xcrun` backend on the macOS SDK, platform `MACCATALYST`, min 13.1 (x86_64) / 14.0 (arm64): see [cross-ios.md](cross-ios.md) |
| Cross-wasm | `ae build --target=wasm32-wasi` | `zig cc` backend; executables + `--emit=csrc`/`--emit=obj` |

## Hardening (`HARDEN=1`)

Opt-in hardening flags add stack canaries, fortified libc-call wrappers, and format-string-injection diagnostics. Enabled with the `HARDEN=1` environment variable; disabled by default in release builds because the runtime overhead is non-zero (~3-5% on micro-benchmarks) and macOS Clang has historically been finicky with `_FORTIFY_SOURCE` on a few setups.

```bash
# Local hardened build, recommended before submitting a PR that
# touches C in compiler/, runtime/, or std/.
HARDEN=1 make compiler ae stdlib

# Hardened CI: run the full suite end-to-end under hardening.
HARDEN=1 make ci
```

Flags enabled:

| Flag | Purpose |
|------|---------|
| `-fstack-protector-all` | Stack canaries on every function (not just gcc-strong heuristic candidates), catches the smashing class of bugs that escape the default heuristic. |
| `-D_FORTIFY_SOURCE=2` | Runtime checks on `read`/`write`/`memcpy`/`strncpy`/`printf`-family calls. Linux `gcc` also emits compile-time warnings when it can prove a buffer overflow, those should be fixed at the source, never blanket-suppressed. Requires at least `-O1`; the default `-O2` satisfies that. |
| `-Wformat -Wformat-security` | Diagnose `printf`-family format strings sourced from non-literals (the `%s`-format-injection class). Default in modern Linux distros; we standardise on it explicitly. |

The flags are added to `CFLAGS` only when `HARDEN=1` is set; the default build path is byte-identical to the unhardened release. The Linux/Hardened (gcc) CI matrix entry pins this so a regression that introduces an unchecked `memcpy`-over-fixed-buffer trips a red check before merge.

## LLM diagnostics (`AETHER_ENABLE_LLM=1`)

`ae help <script> --llm <weights.gguf>` is an opt-in offline local-LLM escalation
path for the [config-IS-code diagnostic flow](cic-help.md). Default
builds omit the LLM module entirely so the binary stays small and the link line
stays dependency-light; embedders enable it explicitly at build time.

```bash
# Default build, `ae help --llm <path>` returns a clear "rebuild with
# AETHER_ENABLE_LLM=1" message; no llama.cpp dependency.
make ae

# LLM-enabled build, requires llama.cpp built and linkable. The shim
# in `tools/llm_shim.c` targets the stable `llama.h` C API.
make ae AETHER_ENABLE_LLM=1 \
    LLM_LDFLAGS="-L/path/to/llama.cpp/build -lllama -lggml -lstdc++ -lm" \
    LLM_CFLAGS="-I/path/to/llama.cpp"
```

Hard privacy invariants (enforced by code structure + a Linux CI `strace -e network` guard):

- **No network calls.** The shim opens exactly the weights file the user names.
  No download, no fetch, no telemetry, no "anonymised usage stats." Same offline
  as online.
- **No bundled weights.** We ship no `.gguf`. You bring your own (3-7B range
  works on a laptop CPU; larger models also fine but slower).
- **No model marketplace integration.** No `ae help --download-model`. Path
  argument only; a missing path is a clean error, not a "would you like to fetch
  it?" prompt.
- **Stripped builds (default) omit the entire module.** A binary built without
  `AETHER_ENABLE_LLM=1` cannot run inference even if someone passes `--llm
  <path>`, they get the documented "rebuild with the flag" message instead.

The shim's surface is a single C function (`int ae_llm_run(const char* weights_path,
const char* prompt, FILE* out)`); upstream API rotations in llama.cpp need
touching only that one TU. See [`docs/cic-help.md`](cic-help.md) for the full
design.

## References

- GCC Optimization Options: https://gcc.gnu.org/onlinedocs/gcc/Optimize-Options.html
- LLVM PGO Guide: https://llvm.org/docs/HowToBuildWithPGO.html
- llama.cpp (C API used by the LLM shim): https://github.com/ggerganov/llama.cpp
