#!/bin/sh
# Build the emitted-C corpus that aether-lang-dev/aether-emitted-c holds for
# a release (#3890):
#
#   sh scripts/emit-c-corpus.sh AETHERC OUT
#
# Run it in a checkout of the release's tag with that release's aetherc (its
# linux-x86_64 archive's bin/aetherc, verified with
# scripts/verify-release-asset.sh). OUT must not exist yet. It gets:
#
#   emitted/stdlib.c, .h, .catalog.json
#                     every std module as one package library (--emit=csrc
#                     --lib-package=std, so no module's functions are pruned),
#                     with its header and catalog;
#   emitted/examples/<path>.c
#                     the C of each example that compiles on its own;
#   runtime/ include/ std/ examples/
#                     the C (and the Aether source) those are made from and
#                     run on, as in the tree, without tests: a `#line` in the
#                     generated C names its source by its path from here;
#   build/emitted-c/stdlib.ae
#                     the program the stdlib library is compiled from;
#   LICENSE           Aether's;
#   PROVENANCE        the source commit, the compiler's version and sha256,
#                     the exact commands, and the examples left out.
#
# The output depends only on the tag's source and the compiler: every path
# under the checkout is written relative to it (--file-prefix-map), the
# stdlib is the checkout's (AETHER_HOME), and the target is named, though the
# C is the same for every target (make check-emitted-c). Two runs, in two
# directories, give byte-identical trees; the release job checks that before
# it publishes one.

set -eu

[ $# -eq 2 ] || { echo "usage: $0 AETHERC OUT" >&2; exit 2; }
aetherc="$1"; out="$2"
die() { printf 'emit-c-corpus: %s\n' "$*" >&2; exit 1; }

root="$(cd "$(dirname "$0")/.." && pwd)"
case "$aetherc" in /*) ;; *) aetherc="$(pwd)/$aetherc" ;; esac
[ -x "$aetherc" ] || die "no compiler at $aetherc"
[ -e "$out" ] && die "$out already exists"
mkdir -p "$out"
out="$(cd "$out" && pwd)"
case "$out/" in "$root"/*) die "OUT must be outside the checkout ($root)" ;; esac

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'
    else shasum -a 256 "$1" | awk '{print $1}'
    fi
}

target="--target-os=linux --target-arch=x86_64"
map="--file-prefix-map=$root/="
stdlib_flags="--emit=csrc --with=fs,net,os,extern --lib-package=std"
# shellcheck disable=SC2086 # the flag lists are word lists on purpose
compile() { AETHER_HOME="$root" "$aetherc" $target "$map" "$@"; }

cd "$root"

# The stdlib, as one package library.
mkdir -p build/emitted-c "$out/emitted" "$out/build/emitted-c"
{
    echo "// Every std module, for scripts/emit-c-corpus.sh (#3890)."
    find std -name module.ae -not -path '*/tests/*' | sed 's|/module\.ae$||; s|/|.|g; s|^|import |' | LC_ALL=C sort
    echo
    echo "aether_stdlib_probe() -> int { return 1 }"
} > build/emitted-c/stdlib.ae
cp build/emitted-c/stdlib.ae "$out/build/emitted-c/stdlib.ae"
# shellcheck disable=SC2086
compile $stdlib_flags "--emit-catalog-header=$out/emitted/stdlib.h" \
    "--emit-catalog-json=$out/emitted/stdlib.catalog.json" \
    "$root/build/emitted-c/stdlib.ae" "$out/emitted/stdlib.c" > "$out/stdlib.log" 2>&1 ||
    { cat "$out/stdlib.log" >&2; die "the stdlib does not compile as one package library"; }
rm -f "$out/stdlib.log"

# The examples, each on its own; one that needs its directory's build is
# listed in PROVENANCE instead. A dot-file is no example: it is a tool's
# scratch copy (the fmt_gate test formats `._fmt_gate_tmp_<pid>.ae` beside
# each file it samples), and read here it made two runs differ.
skipped=""
for src in $(find examples -name '*.ae' -not -name '.*' | LC_ALL=C sort); do
    dst="$out/emitted/$(dirname "$src")"
    mkdir -p "$dst"
    if ! compile "$root/$src" "$dst/$(basename "$src" .ae).c" > /dev/null 2>&1; then
        rm -f "$dst/$(basename "$src" .ae).c"
        skipped="$skipped $src"
    fi
done
find "$out/emitted" -type d -empty -delete

# runtime/aether_version.h is generated (and gitignored), and the generated
# C includes it. Made by the Makefile's own rule, from the tag's VERSION file
# rather than from whichever git tags the checkout has.
make -s runtime/aether_version.h VERSION="$(tr -d '[:space:]' < VERSION)" > /dev/null 2>&1 ||
    die "could not generate runtime/aether_version.h"

# The sources, as laid out in the tree, without tests.
find runtime include std examples -type f \
    \( -name '*.c' -o -name '*.h' -o -name '*.ae' -o -iname 'LICENSE*' -o -iname 'COPYING*' \) \
    -not -path '*/tests/*' -not -name '.*' | LC_ALL=C sort | while read -r f; do
    mkdir -p "$out/$(dirname "$f")"
    cp "$f" "$out/$f"
done
cp LICENSE "$out/LICENSE"

# The directories holding headers, for building the C here with a C compiler.
incs="$(cd "$out" && find include runtime std -name '*.h' -not -path '*/tests/*' -exec dirname {} \; |
    LC_ALL=C sort -u | sed 's|^|-I|' | tr '\n' ' ')"

commit="$(git rev-parse HEAD 2>/dev/null || echo unknown)"
dirty=""
git diff --quiet HEAD -- runtime include std examples 2>/dev/null || dirty=" (with uncommitted changes)"
{
    echo "Aether emitted C"
    echo
    echo "source:    https://github.com/aether-lang-dev/aether at $commit$dirty"
    echo "compiler:  $("$aetherc" --version 2>&1 | head -n 1)"
    echo "sha256:    $(sha256_of "$aetherc")  aetherc"
    echo
    echo "Made by scripts/emit-c-corpus.sh in that checkout, which ran:"
    echo
    echo "  AETHER_HOME=<checkout> aetherc $target --file-prefix-map=<checkout>/= \\"
    echo "      $stdlib_flags \\"
    echo "      --emit-catalog-header=emitted/stdlib.h --emit-catalog-json=emitted/stdlib.catalog.json \\"
    echo "      build/emitted-c/stdlib.ae emitted/stdlib.c"
    echo "  AETHER_HOME=<checkout> aetherc $target --file-prefix-map=<checkout>/= \\"
    echo "      examples/<path>.ae emitted/examples/<path>.c        (each example)"
    echo
    echo "To regenerate: check out the tag, download that release's aetherc, and run"
    echo "  sh scripts/emit-c-corpus.sh <aetherc> <new directory>"
    echo "then compare the tree with this one, which should be byte-identical."
    echo
    echo "To compile the generated C here (gcc or clang):"
    echo
    echo "  cc -c -fwrapv $incs \\"
    echo "      emitted/stdlib.c"
    echo
    echo "Examples left out (they need their directory's own build):"
    if [ -n "$skipped" ]; then
        for s in $skipped; do echo "  $s"; done
    else
        echo "  none"
    fi
} > "$out/PROVENANCE"

echo "emit-c-corpus: $out ($(find "$out/emitted" -name '*.c' | wc -l | tr -d ' ') C files emitted, $(echo $skipped | wc -w | tr -d ' ') examples left out)"
