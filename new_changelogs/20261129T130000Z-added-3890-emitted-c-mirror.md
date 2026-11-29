- **Each release's emitted C is published to
  [aether-lang-dev/aether-emitted-c](https://github.com/aether-lang-dev/aether-emitted-c)**
  (#3890), for review and analysis by people who know C but not Aether.
  - **`scripts/emit-c-corpus.sh`** builds what a mirror tag holds, in a
    checkout of the release's tag with that release's `aetherc`:
    - the stdlib as C, with its header and catalog;
    - every example's C;
    - the sources the `#line` directives name;
    - `PROVENANCE`, recording the source commit, the compiler's sha256, the
      commands, and how to compile the C.

    Anyone can run it and compare their tree with the mirror's.
  - **`.github/workflows/emitted-c-mirror.yml`** publishes it after each
    release, and can be run by hand for an older tag. It verifies the
    release's `aetherc`, builds the corpus twice from two directories, and
    publishes only if the trees are identical and the C compiles. It never
    rewrites a tag. Until the mirror's credential (a GitHub App) is
    configured, it builds and checks the corpus and skips only the push.
