#!/bin/sh
# #3537: the checker's lookups by name of a file's own externs, of the
# program's own top-level vars and of what a module declares are probes of
# an index, not walks of the program, so checking a program grows with its
# size, not with the square of it.
#
# A module of N externs, N vars and N functions, each function calling four
# of the externs and reading four of the vars, beside a program of N vars of
# its own: every call in a merged body that resolved to an extern walked the
# module's top level for the file's own declaration (and searched a list of
# the symbols made for them), and every read of a var walked the program's
# vars. The check (aetherc --time-phases, its typecheck phase) is timed at
# 2000 and at 16000: one program of 16000 must cost less than 4.5 times what
# eight of 2000 do. The compiler runs 8.0 times the instructions, but the
# time is not exactly linear: the larger program's data no longer fits the
# processor's caches. Idle, one against eight reads 1.2; with the walks put
# back, 6.9 to 7.8.
#
# The sizes were 1000 and 8000 and the bound 3. That read 1.5 idle and 5.1
# with the walks, and 3.2 to 3.4 on GitHub's Windows runners for a compiler
# that was linear, which held up two releases.
#
# The time is the CPU time aetherc spent, the least of three rounds, taken in turn (a run a busy runner stalled counts for nothing,
# where a sum carried it: 35x on a macOS x86_64 runner, linear on its rerun),
# not the wall clock: the sweep runs this beside other
# tests, many of them running a scheduler on every core, and the wall clock
# of the longer compile counted the time it waited for a core.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"
[ -x "$AETHERC" ] || [ ! -x "$AETHERC.exe" ] || AETHERC="$AETHERC.exe"
NAME=lookup_index_scaling

if [ ! -x "$AETHERC" ]; then
    echo "  [SKIP] $NAME: aetherc not built"
    exit 0
fi

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

# program <n>: the program and its module in $TMPDIR/p<n>.
program() {
    d="$TMPDIR/p$1"
    mkdir -p "$d/lib/big"
    awk -v n="$1" 'BEGIN {
        for (i = 0; i < n; i++) print "extern big_ext" i "(x: int) -> int"
        for (i = 0; i < n; i++) print "var mv" i " = " i
        for (i = 0; i < n; i++) {
            a = (i + 1) % n; b = (i + 2) % n; c = (i + 3) % n
            print ""
            print "fn" i "(x: int) -> int {"
            print "    return big_ext" i "(x) + big_ext" a "(x) + big_ext" b "(x) + big_ext" c "(x) + mv" i " + mv" a " + mv" b " + mv" c
            print "}"
        }
    }' > "$d/lib/big/module.ae"
    awk -v n="$1" 'BEGIN {
        print "import big"
        print ""
        for (i = 0; i < n; i++) print "var pv" i " = " i
        print ""
        print "main() {"
        print "    println(\"${big.fn0(1)} ${pv0}\")"
        print "}"
    }' > "$d/main.ae"
}

# check_ms <n>: compile the program of n; its typecheck phase's CPU time in
# whole ms in $MS.
check_ms() {
    d="$TMPDIR/p$1"
    (cd "$d" && "$AETHERC" --time-phases main.ae out.c) > "$d/aetherc.log" 2>&1
    rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "  [FAIL] $NAME: aetherc failed (exit $rc) on the program of $1"
        tail -5 "$d/aetherc.log" | sed 's/^/    /'
        exit 1
    fi
    MS=$(sed -n 's/^phase typecheck [0-9.]* \([0-9]*\)\.[0-9]*$/\1/p' "$d/aetherc.log")
    if [ -z "$MS" ]; then
        echo "  [FAIL] $NAME: no typecheck phase in aetherc's --time-phases output"
        exit 1
    fi
}

program 2000
program 16000
small=
large=
# Eight compiles of the small program are timed against one of the large, the
# same work, three times over, and the least of each taken: one small compile
# is short enough for a stray interrupt to show.
for round in 1 2 3; do
    sum=0
    for run in 1 2 3 4 5 6 7 8; do
        check_ms 2000
        sum=$((sum + MS))
    done
    { [ -z "$small" ] || [ "$sum" -lt "$small" ]; } && small=$sum
    check_ms 16000
    { [ -z "$large" ] || [ "$MS" -lt "$large" ]; } && large=$MS
done

if [ "$large" -ge $(( small * 9 / 2 )) ]; then
    echo "  [FAIL] $NAME: checked eight programs of 2000 declarations in ${small} ms of CPU, one of 16000 in ${large} ms (the least of three rounds): $(( large * 10 / small )) tenths of the time (linear is 10, the bound 45)"
    exit 1
fi
echo "  [PASS] $NAME: checked eight programs of 2000 declarations in ${small} ms of CPU, one of 16000 in ${large} ms"
exit 0
