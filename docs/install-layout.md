# Aether install layout

When you install Aether (`make install` or `./install.sh`), the
toolchain + headers + sources + module descriptors land under a
single `$PREFIX` (default `~/.aether`):

```
$PREFIX/
├── bin/                          # toolchain binaries
│   ├── ae                        # the user-facing CLI (`ae build`, `ae run`, …)
│   ├── aetherc                   # the compiler (lower-level; ae usually wraps)
│   └── aether-lsp                # language server (install.sh only, if built;
│                                  # `make install` does not install it)
│
├── lib/aether/
│   ├── libaether.a               # prebuilt static archive, link target for downstream
│   │                              # programs / libraries that compile against the runtime
│   ├── libaether.crt             # the C runtime libaether.a was built against (msvcrt,
│   │                              # ucrt, glibc, musl, ...; empty where a platform has
│   │                              # one): `ae` links the archive only with a compiler that
│   │                              # targets the same one (build-system.md, #3813)
│   ├── ucrt/                     # Windows release: another C runtime's lib directory,
│   │                              # libaether.a and libaether.crt for UCRT with the contrib
│   │                              # archives, libssl.a, libcrypto.a and libz.a, built by the
│   │                              # compiler `ae` installs; linked when it refuses the
│   │                              # first archive (build-system.md, #4013)
│   ├── VERSION                   # the version libaether.a was built at
│   ├── libaether_sandbox.so      # Linux and FreeBSD: the LD_PRELOAD library
│   │                              # spawn_sandboxed starts a child with; it looks
│   │                              # here under AETHER_HOME (containment-sandbox.md)
│   └── modules/std/…/*.aea       # compiled module artifacts: each std module already
│                                  # parsed, so importers skip the parse (see
│                                  # compiled-module-artifacts.md)
│
├── include/aether/               # public headers, mirrors source-tree layout
│   ├── runtime/
│   └── std/
│
└── share/aether/
    ├── MANIFEST                  # authoritative list of link-suitable .c files
    ├── runtime/                  # runtime C sources (the actor scheduler, memory,
    │                              # panic/try-catch, sandbox, etc.)
    ├── std/                      # stdlib sources + module.ae descriptors
    ├── tools/ae-fetch/main.ae    # the package fetcher's source: `ae add` builds it
    │                              # with this toolchain on first use, into
    │                              # ~/.aether/tools (docs/package-fetching.md)
    └── contrib/                  # contrib module.ae descriptors + headers
                                   # (matching libaether_<x>.a archives come from
                                   # `make install-contrib`; this dir alone gives
                                   # downstream `import contrib.X` resolution
                                   # without the .a archive)
```

## How downstream tools should consume the install

Two consumption shapes, in priority order:

1. **Link against `libaether.a`** (recommended). Every Aether
   runtime + stdlib `.c` file that ships compiles into this single
   archive. The canonical recipe for the include + link flags is:

   ```sh
   gcc your.c $(ae cflags) -o your-program
   ```

   `ae cflags` resolves to the right `-I<prefix>/include/aether/...`
   plus `-L<prefix>/lib/aether -laether` plus the OS-level deps
   (`-pthread -lm`, plus `-lssl -lcrypto -lz -lnghttp2 -ldl` if
   the build picked them up at install time). It works identically
   for in-tree dev builds, `~/.aether` user installs, and `/usr/local`
   system installs.

   **Do not hand-craft `-L` / `-l`:** `libaether.a` lives at
   `<prefix>/lib/aether/libaether.a` (under the `aether/` subdir, not
   flat under `<prefix>/lib/`), so a bare `-laether` will fail to
   resolve without the explicit `-L<prefix>/lib/aether`. `tools/ae.c`
   itself uses this same path, see `cmd_cflags` for the
   construction.

   `ae build` is tolerant of a package that ships the archive **flat** at
   `<prefix>/lib/libaether.a` instead: it tries the canonical nested path
   first and falls back to the flat one before resorting to the
   compile-from-source path below. The nested layout is still the
   canonical one `install.sh` and `make install` produce.

2. **Compile from source**, falling through to the `.c` files in
   `share/aether/`. This is what `ae build` does when
   `libaether.a` isn't found, and what `ae build --target=` does
   for a cross build. Any downstream tool that compiles the runtime
   from source can do the same.

   In this mode, **read `share/aether/MANIFEST`** to discover which
   `.c` files to compile. The MANIFEST is the authoritative list,
   one path per non-comment, non-empty line, paths relative to
   `share/aether/`. Naive `find runtime -name '*.c'` walks would
   pull in benchmarks, orphaned poller hubs, and other source that
   isn't link-suitable.

   ```sh
   # Read MANIFEST + build the link command:
   cd $PREFIX/share/aether
   src=$(grep -v -E '^(#|$)' MANIFEST)
   gcc your.c $src -I $PREFIX/include/aether/runtime -I $PREFIX/include/aether/std \
       -pthread -lm -lssl -lcrypto -lz -lnghttp2 \
       -o your-program
   ```

## MANIFEST format

```
# Aether MANIFEST, link-suitable C source files for
# downstream consumers compiling against the runtime/std
# source tree (e.g. ae's cross builds). Generated by
# the Makefile; do not edit by hand. Regenerated on every
# `make stdlib`.
#
# Format: one path per non-comment, non-empty line. Paths
# are relative to this install root (share/aether/ on a
# system install; the repo root in the source tree).
# Lines starting with '#' are comments.

# Runtime sources:
runtime/scheduler/multicore_scheduler.c
runtime/scheduler/scheduler_optimizations.c
runtime/aether_runtime.c
…

# Standard library sources:
std/string/aether_string.c
std/http/server/h2/aether_h2.c
…
```

The MANIFEST is generated from `RUNTIME_SRC` + `STD_SRC` in the
Makefile so it always matches what we actually link into
`libaether.a`. The build target is `build/MANIFEST`; both
`make install` and `install.sh` copy it into
`$PREFIX/share/aether/MANIFEST`.

## What does NOT ship to the install

`make install` and `install.sh` deliberately trim a few directories
that aren't link-suitable:

- `runtime/examples/` standalone benches with their own `main()`.
  Compiling these into a downstream link would produce duplicate-
  `main` link errors.
- `contrib/<X>/{tests,benchmarks,example_*.ae,test_*.sh,build.sh,
  ci.sh,*.m}`, contrib source-tree noise. `.c` files are also
  dropped EXCEPT the host-language bridges at
  `contrib/host/<lang>/aether_host_<lang>.c` (today `stunt` and
  `aether`; the language bridges moved to aether-guest-languages).
  The bridges ship as source because `make install` does NOT also
  build/install `libaether_host_<lang>.a`; only `make install-contrib`
  does that, as a separate opt-in step. Downstream apps that `import contrib.host.<lang>` from a
  plain `make install` tree compile the bridge as source into
  their own build. The matching `libaether_<X>.a` archives carry
  the C side for everything else; only `module.ae` descriptors +
  public headers ship under `share/aether/contrib/`.

### Building against an installed Aether: required defines

Apps that #include runtime/std headers and link against
`libaether.a` from a plain `make install` tree must compile with
the **same preprocessor defines** the install was built with,
otherwise the header-side macros and the library-side symbols
disagree. The flag that matters:

- **`-DAETHER_HAS_SANDBOX`**, gates `aether_sandbox_check()`.
  When defined, `runtime/aether_sandbox.h` provides a `static
  inline aether_sandbox_check()` that reads the count of threads
  with a grant level in force and, when there is one, checks the
  calling thread's levels (`aether_sandbox_check_slow`, defined in
  `libaether.a`); when undefined, the header replaces it with a
  no-op macro that always returns 1. There's no linker error on
  skew, the macro branch links nothing, so a build that compiles
  the header without the flag silently loses sandbox enforcement
  even when linked against a sandbox-enabled library. The shipped
  `libaether.a` is always built with this flag (see `CFLAGS` in
  the Makefile, which carries `-DAETHER_HAS_SANDBOX`), so
  downstream consumers should compile with it too. `ae cflags
  --cflags` prints it, so a build that takes its flags from there
  (`gcc your.c $(ae cflags)`, or one compiling the runtime from the
  MANIFEST) has it.

- Any future `AETHER_HAS_*` flags introduced for optional
  runtime subsystems will follow the same pattern.

The version stamp at `lib/aether/VERSION` catches the
ae-vs-libaether version skew separately; the define skew is its
own thing and silent unless a symbol is actually missing.

`lib/aether/libaether.crt` (in a release archive, `lib/libaether.crt`,
beside `lib/libaether.a`) names the C runtime the archive was built
against, one word on the first line. Lines after it may follow:
`mingw-w64 <major>` on Windows, and `cc <id>`, the identity of the
compiler that built the archive (as `ae cache ccid` prints it). A build
tool that links the archive with a compiler of its own can compare the
first line with what that compiler targets (`runtime/aether_crt_id.h`
names it); `ae` does, and compiles the runtime from source when they
differ, and does not ask the compiler `cc <id>` names when the build
gives no cflags. The MANIFEST's format does
not change: the record is a file of its own.

A directory under the archive's that holds a `libaether.a` and a
`libaether.crt` of its own is another C runtime's lib directory (#4013;
the Windows release's `lib/ucrt/`). When the compiler refuses the first
archive, `ae` takes the next of them it accepts, in name order, with
everything else of its directory (`-L`, `contrib/`), and `ae cflags
--libs` names that directory. A build tool of its own can do the same:
read each record and link the directory whose record its compiler
targets.

The MANIFEST never references trimmed paths, the regression test
at `tests/integration/install_manifest/` verifies this on every
build.

## Option C alternative (status quo + docs)

Three options were considered for cleaning up the install
layout:

- **(A) Drop runtime/std sources entirely.** Header-only
  `include/` + prebuilt `libaether.a` + `module.ae` resolver
  descriptors. Cleanest, but breaks the source-fallback path
  in `tools/ae.c` that runs when `libaether.a` is missing
  (e.g. cross-built / partial installs).

- **(B) Ship `MANIFEST`** (the shipped choice). Conservative, keeps the
  source-fallback path working as a backstop, gives downstream
  tools an authoritative list, no breakage.

- **(C) Status quo + docs only.** Low-touch, but doesn't help
  consumers who write naive `find` walks and trip on
  `runtime/examples/` / `runtime/io/`.

**Chose B**. If a future downstream consumer needs the static-only
shape, Option A can land additively (the MANIFEST stays useful
either way).
