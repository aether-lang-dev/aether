#!/bin/sh
# scripts/emit-c-corpus.sh, which builds what aether-emitted-c holds for a
# release (#3890), run with this tree's aetherc:
#
#   1. two runs give byte-identical trees (the release job compares two runs
#      from two directories before it publishes; this is the cheap half,
#      run on every change, so a nondeterminism shows here first);
#   2. the tree has the stdlib's C, header and catalog, the examples' C, the
#      sources they name, LICENSE, and a PROVENANCE that names the source
#      commit, the compiler and its sha256, and lists the examples left out;
#   3. no path of the checkout is in the generated C;
#   4. it refuses an OUT that exists or lies inside the checkout;
#   5. it leaves out dot-files: a tool's scratch copy beside an example (the
#      fmt_gate test's `._fmt_gate_tmp_<pid>.ae`, written while this test
#      ran beside it) made the two runs differ.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=emit_c_corpus
AETHERC="$ROOT/build/aetherc"
[ -x "$AETHERC" ] || { echo "  [SKIP] $NAME: $AETHERC not built"; exit 0; }
case "$(uname -s)" in
    # MSYS rewrites the --file-prefix-map path; the corpus is built on Linux.
    MINGW*|MSYS*|CYGWIN*) echo "  [SKIP] $NAME: the corpus is built on Linux"; exit 0 ;;
esac
command -v diff >/dev/null 2>&1 || { echo "  [SKIP] $NAME: no diff to compare two trees with"; exit 0; }
TMP="$(mktemp -d)"
# A scratch copy as fmt_gate leaves one beside an example, there for both runs.
PROBE="$ROOT/examples/01-language/._emit_c_corpus_probe_$$.ae"
trap 'rm -rf "$TMP"; rm -f "$PROBE"' EXIT
cp "$ROOT/examples/01-language/01-hello.ae" "$PROBE" 2>/dev/null ||
    printf 'main() {\n    println("probe")\n}\n' > "$PROBE"
fail() { echo "  [FAIL] $NAME: $1"; [ -n "${2:-}" ] && [ -f "$2" ] && sed -n '1,10s/^/        /p' "$2"; exit 1; }

sh "$ROOT/scripts/emit-c-corpus.sh" "$AETHERC" "$TMP/a" > "$TMP/a.log" 2>&1 || fail "the first run failed" "$TMP/a.log"
sh "$ROOT/scripts/emit-c-corpus.sh" "$AETHERC" "$TMP/b" > "$TMP/b.log" 2>&1 || fail "the second run failed" "$TMP/b.log"
diff -r "$TMP/a" "$TMP/b" > "$TMP/ab.diff" 2>&1 || fail "two runs gave different trees" "$TMP/ab.diff"
find "$TMP/a" -name '._emit_c_corpus_probe_*' > "$TMP/probe.txt"
[ -s "$TMP/probe.txt" ] && fail "the corpus holds a dot-file, a tool's scratch copy" "$TMP/probe.txt"
rm -f "$PROBE"

for f in emitted/stdlib.c emitted/stdlib.h emitted/stdlib.catalog.json build/emitted-c/stdlib.ae \
         LICENSE PROVENANCE runtime/aether_version.h std/string/module.ae; do
    [ -s "$TMP/a/$f" ] || fail "the corpus has no $f"
done
n="$(find "$TMP/a/emitted/examples" -name '*.c' | wc -l)"
[ "$n" -gt 50 ] || fail "only $n examples' C in the corpus"
find "$TMP/a" -path '*/tests/*' | grep -q . && fail "the corpus holds tests"
grep -q '^source: *https://github.com/aether-lang-dev/aether at [0-9a-f]\{40\}' "$TMP/a/PROVENANCE" ||
    fail "PROVENANCE names no source commit" "$TMP/a/PROVENANCE"
grep -q '^compiler: *Aether Compiler v' "$TMP/a/PROVENANCE" || fail "PROVENANCE names no compiler" "$TMP/a/PROVENANCE"
grep -q '^sha256: *[0-9a-f]\{64\}  aetherc$' "$TMP/a/PROVENANCE" || fail "PROVENANCE gives no compiler sha256" "$TMP/a/PROVENANCE"
grep -q '^Examples left out' "$TMP/a/PROVENANCE" || fail "PROVENANCE does not list the examples left out" "$TMP/a/PROVENANCE"

if grep -rl -- "$ROOT/" "$TMP/a/emitted" > "$TMP/paths.txt"; then
    fail "the generated C names the checkout's path ($ROOT/)" "$TMP/paths.txt"
fi

sh "$ROOT/scripts/emit-c-corpus.sh" "$AETHERC" "$TMP/a" > "$TMP/exists.log" 2>&1 && fail "an OUT that exists was accepted"
grep -q "already exists" "$TMP/exists.log" || fail "an existing OUT was refused without saying so" "$TMP/exists.log"
sh "$ROOT/scripts/emit-c-corpus.sh" "$AETHERC" "$ROOT/build/emit-c-corpus-inside" > "$TMP/inside.log" 2>&1 &&
    { rm -rf "$ROOT/build/emit-c-corpus-inside"; fail "an OUT inside the checkout was accepted"; }
rm -rf "$ROOT/build/emit-c-corpus-inside"
grep -q "outside the checkout" "$TMP/inside.log" || fail "an OUT inside the checkout was refused without saying so" "$TMP/inside.log"

echo "  [PASS] $NAME: the corpus is the same twice, complete, and names no path of the checkout"
exit 0
