# Proposal: libraries built from libraries

For Nic. From Paul (written up with Claude), 2026-12-12. A plan rather than a
report. It follows [PROPOSAL-qualified-names-in-libraries](PROPOSAL-qualified-names-in-libraries.md),
which #4038 carried out in 0.981.0: a package library names every struct by
its module path, so Ae3D builds as one library (`libae3d`) and its suites can
link against it. This note is about what happens when libraries depend on
other libraries, written as D = A + B + C, and how Java's long transitive
chains of JARs could be avoided.

## In three sentences

Within one repository, the layers of a library can be merged into one file,
and every meaningful combination published from one release. Across
repositories, libraries are linked, never merged: a dependency hidden inside a
library is that library's own private copy, and one whose types the library
exposes is linked once and checked. The compiler already knows which is which
from the catalog, so nobody has to declare it, and a mismatch becomes a build
error rather than a wrong read at run time.

## 1. Within a repository: merge, and publish every meaningful combination

Say a repository has a core A and two optional layers, B and C, each built on
A. Its release publishes A, A+B, A+C and A+B+C, all from one pipeline, so
every one of them contains the same A. A game that needs B and C depends on
A+B+C and gets exactly one A.

- **The layers are compiled once.** Each combination is only another link of
  archives that already exist. With link-time optimisation across the join, a
  combination runs as if it had been compiled as one unit.
- **The catalog of a combination** lists every module it holds, plus the
  repository and release they came from.
- **Combinations stay manageable.** A chain of layers is one artifact per
  layer. Only independent optional layers multiply: k of them give at most
  2^k − 1 combinations, and "meaningful" prunes that further.

## 2. Within one program: one artifact per repository

`ae` refuses a program that links two artifacts from the same repository. A+B
alongside A+C would mean two copies of A. The error names the combination
that covers both.

## 3. Across repositories: linked, private by default

foo-game imports microsoft-raft and apple.blockchain, and both use
mozilla.lowdash-ae.

- **Private:** lowdash's types appear nowhere in what raft exports. Then
  lowdash is raft's own business. raft carries its own hidden copy at its own
  version, blockchain does the same, and foo-game never sees either. Java
  could not do this because its classpath is one flat namespace, which is why
  the Maven shade plugin exists.
- **Exposed:** raft exports `apply(log: *lowdash.Seq)`. Now a value can pass
  from blockchain to raft, so there must be one lowdash. It is linked once,
  and each library that uses it is checked against the copy actually linked.
- **Single:** some libraries own process-wide state: the runtime, a signal
  handler, an actor registry. They declare themselves single and are treated
  as exposed even when none of their types are.

**The check.** When a library is built, its catalog records, for each module
it links against, a hash of the signatures and struct layouts it compiled
against. At link time, `ae` compares those hashes with whichever artifact
actually supplies the module. Comparing per module means D, built against
A+B, accepts A+B+C from the same release. If the interface changed, the build
fails and names the export or struct, and which library expected the old one.
In Java that failure surfaced at run time, if at all. In C it is worse: a
changed struct layout does not throw an error, it silently reads the wrong
memory.

**Exposed or private is worked out by the compiler, not declared.** If a
dependency's type appears in any export signature or struct field in the
catalog, it is exposed. Gradle makes the author declare `api` or
`implementation` and trusts them; Aether can look.

## What 0.981.0 already gives this

Full-path names make two separately built libraries safe to merge, since
their names cannot collide. They also make two private copies of lowdash
produce identical symbol names, so privacy has to come from symbol
visibility, not from names: macOS and Windows already keep each library's
symbols to itself; ELF (Linux, FreeBSD) needs hidden visibility or
`-Bsymbolic`, as the runtime already uses (#3481).

## Where Ae3D stands, measured

Ae3D's CI now builds `libae3d` once per shard and builds each suite it can
against it (ae3d#1456).

- **The exposed case, met for real.** `libae3d` compiles aephysics in as a
  private copy. A suite that also imports aephysics itself compiles a second
  copy and hands that copy's world to the library: the vehicle suites crashed
  in the library's `vehicle_step`. Under this proposal aephysics is exposed
  (Ae3D's exports carry `Body` and `Vec3[]`), so it would be one
  `libaephysics`, linked once and checked, and those suites would link
  instead of crashing. Until then Ae3D keeps every suite that imports
  aephysics on a source build.
- **What it costs not to have it.** On macOS (12 cores) the suites tier took
  2,646 s from source and 1,879 s with the library. On a four-core Linux
  runner it saved nothing: the library took 297 s to build, and the suites
  that stayed on source builds were the slow ones, the aephysics importers at
  185 to 226 s each. Ae3D now builds the library beside them; the real
  saving waits on aephysics as a library of its own.
- **What blocks `libaephysics`:** slices, tuples and distinct types crossing a
  library boundary (119 of `libae3d`'s functions are left out for them
  today), and quote parameters (the shader suites). That is the next Aether
  piece in any case.

## What the catalog would need

- the repository and release an artifact comes from, and the modules it
  absorbed;
- for each module it links against, the interface hash it compiled against;
- which dependencies are private and which exposed (derived, not declared);
- a way for a module to declare itself single;
- hidden symbols for private copies on ELF.

## Questions

1. **Hash granularity:** per module (proposed), or per export (finer, but
   larger catalogs)?
2. **Declaring "single":** a module-level marker in the source, or a field in
   `aether.toml`?
3. **Where repository and release identity comes from:** `aether.toml`'s
   `[package]` name and version, or the git remote and tag?
4. **Link-time optimisation across a merge:** on by default for release
   combinations, or opt-in?

There are no downstream users who need backward compatibility, so each step
here can be a clean break with a catalog schema bump, without aliases.
