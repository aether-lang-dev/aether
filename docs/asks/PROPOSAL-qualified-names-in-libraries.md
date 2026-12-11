# Proposal: every name a library exports carries its full module path

For Nic. From Paul (written up with Claude), 2026-12-11. A plan rather than
a report. Ae3D is the worked case, and the goal is CI that builds Ae3D once
and runs only the suites a change can reach.

## In three sentences

Aether programs already import a prebuilt package library as if it were
source (`--emit=lib --package`, #2297), but an Ae3D library build stops
early: a struct a module exports keeps its plain C name, so 12 struct names
that two modules each define become one C type. This proposes the rule Java
has had since 1996: every exported member is named by its full path, as
`ae3d.core.Model` to an Aether importer and `ae3d_core__Model` in C, for
structs as it already is for functions. That changes the C names of
existing libraries' exported structs, so it needs your call on the spelling
and on how existing consumers move over.

## The case

Ae3D's CI builds 377 suites, plus its examples and tools. Each is a
whole-program compile of the engine: aetherc compiles every module a suite
imports into that suite's C, and the median suite reaches 92 of the
engine's 160 modules. On one shard of a recent PR (aether-lang-dev/ae3d#1448,
linux-2), building 112 suites took 26 minutes of wall time, against 18 for
running them. That is 35 CPU-minutes of aetherc and 64 of the C compiler,
almost all of it the same engine again. On macos-2 the build was 33 minutes
and running the suites 3. The cost grows with suites times modules, and
both grow with every 3D and GPU feature.

Compiling the engine once fixes that, and it is what #2297 asked for and
built in October (0.758). Ae3D never took it up: its CI plan,
aether-lang-dev/ae3d#517, still waits for "#2297's library when it lands".
Once the engine is one library:

- a suite compiles its own file and links `libae3d`, so the build grows
  with suites plus modules;
- the library is built optimised once, so suites need not choose between
  a fast build and a fast run (today some 41 are marked `// ci: optimised`);
- aeb's `--since` (ae3d#517) can choose suites by what a change reaches,
  and the library's catalog says which module each export belongs to, a
  test-impact map for free.

### What stops it

```sh
cd ae3d && ae build --emit=lib --package ae3d --shared-runtime --lib src -o libae3d.dylib
```

fails in 2 seconds on 0.977.0 with 16 E0200 errors, 12 struct names:

| Struct | Defined in |
|---|---|
| `Body` | `aephysics.dynamics`, `ae3d.ikrig` |
| `Recording` | `aephysics.dynamics`, `ae3d.enginevoice` |
| `TyreModel` | `aephysics.tyre`, `ae3d.tyre` |
| `Ints` | `aephysics.basics`, `ae3d.shaderlib` |
| `Bank` | `ae3d.enginevoice`, `ae3d.animlod` |
| `Capture` | `ae3d.component`, `ae3d.bvh` |
| `Kind` | `ae3d.usable`, `ae3d.items` |
| `LitVaryings` | `ae3d.shaders.lit`, `ae3d.batchmaterials` |
| `Palette` | `ae3d.voxel`, `ae3d.scatter` |
| `SkyVaryings` | `ae3d.shaders.skydome`, `ae3d.batchmaterials` |
| `Vehicle` | `ae3d.vehicle`, `ae3d.physics` |
| `Weather` | `ae3d.weather`, `ae3d.shaders.frame` |

Four are between Ae3D and the physics package it builds with, and eight
between two of Ae3D's own modules.

Each builds today as an executable: since 0.820 (module-scoped structs,
from the quote questions) a module's struct is emitted as `<ns>_<Name>`.
`emit-lib.md` keeps the plain name for an exported struct in a library
build, because that name is the library's ABI. That exception is all that
stops Ae3D. Renaming the 12 would get this build past it, but the names
are right where they are (`ae3d.weather`'s `Weather`), and the next package
that builds with aephysics or Ae3D hits the same wall, which neither side
can fix alone.

What comes after the struct names is not known yet: the C a module pulls
in with `@source`, quoted shaders, `when` and `-D` per program. Those are
Ae3D's to find once this is past.

## What is named how today

| Member | In an executable | In an `--emit=lib --package` library |
|---|---|---|
| function | `core_model_new` (depends on what else the build loads) | `aether_ae3d_core__model_new`, stable |
| struct, exported | `core_Model` | `Model`, the plain name |
| struct, not exported | `core_Model` | `core_Model` |
| constant | — | catalog record, with `constant_modules` |
| message, actor | one namespace | one namespace |
| `extern struct` | the C name | the C name |

Functions already have the Java shape. Structs, messages and actors don't.

## The proposal

**One rule: an exported member's identity is its full path,** package,
module, member, as a class's is in a jar.

- **To an Aether importer**, nothing new to write. `import ae3d.core` then
  `core.Model`, `*core.Model` and `core.model_new(...)`, or the full path
  where two imports clash, as executables resolve them since 0.820. The
  interface stub ae synthesises from the catalog declares each struct under
  its module, not at top level.
- **In C, one mangling for every member kind:** the path's segments joined
  by `_`, then `__` before the member: `ae3d_core__Model`,
  `ae3d_shaders_frame__Weather`, `aephysics_tyre__TyreModel`, and for
  functions the existing `aether_ae3d_core__model_new`. The catalog records
  each struct's C name next to its Aether name, so nothing derives it.
- **The same names in an executable** as in a library, so a program and the
  library it links agree on a struct's C type, and `core_Model`'s "depends
  on what the build loads" goes away for structs too.
- **Messages and actors** follow the same rule, or are said to be out of
  scope for now. Your call; Ae3D does not need them first.
- **`extern struct`** keeps its C name: it describes a C type, not an
  Aether one.

### Is `_` the right separator?

Not on its own. With only `_`, module `ae3d.gl_util` and module `ae3d.gl`
with a member `util_x` can produce the same symbol. The options:

- **A. `__` before the member (recommended).** What package functions use
  today. Unambiguous unless a module segment itself contains `__`, which
  the compiler could forbid. Readable in a debugger and a crash trace.
- **B. JNI's escaping.** `Java_pkg_Class_method`, with `_1` for a literal
  `_` and `_0xxxx` for other characters. Fully reversible, but unreadable
  for names that are mostly snake_case, as Aether's are.
- **C. A character C allows in symbols but not in names.** `$` works in
  GCC and Clang but not in every assembler or toolchain, and a WASM or
  ESP-IDF build would have to check it. Not worth the risk.

## What changes for everyone

- **Aether importers of a binary library:** nothing. Their stub comes from
  the catalog, so a library rebuilt with the new names is read correctly.
- **C hosts that name an exported struct** (a header from `--emit=csrc`,
  SWIG bindings, anything that includes a library's `.h`): the struct's
  C name changes. Proposed: for one release the header also declares the
  plain name as a `typedef` alias wherever it is unambiguous, and the
  catalog's schema version rises so a host can tell. Downstream projects
  that ship `--emit=lib` today (aether-guest-languages, Selaenium's shared
  library, and possibly others) would want a note.
- **Executables:** a struct's C name changes from `core_Model` to
  `ae3d_core__Model`. Only `#line`-reading tools and anything that greps
  generated C would notice.
- **AGENTS.md's ABI note** ("exported names stay stable") would say how
  the rename was made, and when the aliases go.

## What this PR does, and does not

Built, with the PR that carries this proposal:

- **Package libraries name their structs by module path.** Only
  `--emit=lib --package`: `ae3d_core__Model`, `gamekit_math__Vec2`. The
  catalog goes to schema 1.12 with `struct_modules` and `struct_names`, a
  `module_structs` duty so an older `ae` refuses the library, and the JSON
  catalog's struct records gain `module` and `aether_name`. A single-module
  library and every executable keep the names they had: the proposal's
  rename of executables' `core_Model` to `ae3d_core__Model` is left for
  your answer to question 1, as is the header alias of question 2 (no
  header spells a struct by value today, so nothing needs one yet).
- **Stubs declare a struct in its own module.** The stub of `ae3d.world`
  that uses `ae3d.sky`'s `Weather` imports `ae3d.sky as aebi_ae3d_sky` and
  writes `aebi_ae3d_sky.Weather`; `ae` writes `ae3d.sky`'s stub if the
  program does not import it.
- **Four older gaps Ae3D met next,** each with a test:
  - two modules binding one name with `@extern("sym")` called the first
    binding from both (a source build too, not only a library);
  - a parameter named with a keyword (`` `state` ``) lost its backticks in
    the catalog, so the stub did not parse;
  - a negative constant was recorded as `""`;
  - defaults were not recorded, so `physics.box_collider(o, half, m)` was
    three arguments of five.
- **Ae3D as one library.** `ae build --emit=lib --package ae3d
  --shared-runtime --with=fs,net,os,extern` builds it, in 55 seconds on an
  M-series Mac: 6,126 functions, 1,423 constants, 599 structs. Suites then
  link it (results below).

Not built, and found on the way:

- **Slices and tuples across a library.** 118 of Ae3D's exports and 59 of
  aephysics's are left out of the library ABI with a warning: 76 return a
  tuple, and most of the rest take or return an unsized `T[]`. A slice is an
  `AetherSlice` by value inside Aether, but an `@extern` takes a `T[]` as a
  C pointer, so a stub's extern and the library disagree. The fix is a stub
  extern the compiler knows speaks Aether's ABI (the stub directory already
  tells it which files are stubs), so a slice and a tuple cross by value.
  Until then Ae3D cannot link aephysics as a library of its own: two of
  its calls (`hull.hull_points`, `dynamics.body_get_contact_data`) are
  slices.

### Measured, on an M-series Mac, Ae3D at main with this branch's `ae`

`libae3d.dylib` (Ae3D with aephysics compiled in): 55 s, 16 MB. Then each
of Ae3D's 377 suites built against it, with `ae`'s cache cleared:

| Suite | From source | Against libae3d | Checks, both builds |
|---|---|---|---|
| test_jump | 32.2 s | 0.4 s | 35 passed, run 1.5 s |
| test_arrive | 32.2 s | 0.4 s | 3 passed, run 0.7 s |
| test_engine_view | 21.8 s | 0.3 s | built only |
| test_ecs_render | 14.2 s | 0.2 s | built only |

230 of the 377 built against the library, all of them in 125 s; one heavy
suite from source takes about 30. The 147 that did not:

- about 45 import aephysics themselves (`human.BONE_PELVIS`,
  `dynamics.body_get_position`), which is compiled privately into this
  libae3d: they want aephysics as a library of its own, which waits on
  slices (above);
- 12 call `ikrig.feet_soles`, which returns a tuple;
- about 25 use `shaderlib`'s distinct types (`type vec3 = distinct f32x4`),
  which a catalog does not carry, nor a struct with such a field;
- about 10 import Ae3D's `tests/lib` helpers, which the sweep did not copy:
  the sweep's fault, not the library's;
- the rest, a few each: exports the library leaves out for a slice
  parameter, and two `calloc` calls that a source build reached through a
  module's bare extern.

## Later: libraries built from libraries

From the same conversation, a design, not yet built:

1. **Within one repository, layers merge.** A repository's release
   pipeline may build `libae3d` from aephysics's archive and its own code
   as one library, with link-time optimisation across the join, and it
   publishes every meaningful combination (A, A+B, A+C, A+B+C). The
   catalog of a merged library lists every module it holds and the
   repository and release they came from.
2. **Within one program, one artifact per repository.** `ae` refuses two
   artifacts of one repository (A+B and A+C would be two copies of A) and
   names the combination that holds both.
3. **Across repositories, private by default.** A dependency whose types
   appear nowhere in a library's exports (its catalog says so) is that
   library's own copy, hidden (`-Bsymbolic` on ELF, as the runtime already
   is, #3481): two libraries may each carry their own lowdash-ae, at their
   own versions, without meeting. One whose types are in the exports, or
   that declares itself single (its state is the process's: a runtime, a
   signal handler), is linked once, and each library that uses it is
   checked against the copy that is linked: a hash of the signatures and
   struct layouts it compiled against, module by module, so a mismatch is
   a build error naming the export or struct, not a wrong read at run
   time. Java's classpath caught that at run time, if at all.

## What happens next

If you agree:

1. Aether: full-path C names for structs in executables and libraries,
   the catalog's C-name field, a one-release alias in headers, and a
   test where two modules of one package and two packages each define
   `struct Recording`.
2. Ae3D: `libae3d` built once per CI run, then suites linking it, with
   before and after runner minutes for a change to one module and for a
   change to `core` (ae3d#517, step 4).
3. Ae3D: aeb `--since` over the suites, using the catalog's module of each
   export.

Questions for you:

1. The separator: A, B or something else?
2. Aliases for one release, or a clean break with the schema bump?
3. Messages and actors now, or later?
