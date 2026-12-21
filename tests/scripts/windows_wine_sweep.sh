#!/usr/bin/env bash
#
# Windows RUNTIME coverage from a Linux runner (#1876).
#
# The split that makes this work, and the one #1593 got wrong:
#
#   .ae -> C -> .exe    on the LINUX HOST, native `ae` + `zig cc -target
#                       x86_64-windows-gnu`.  No toolchain inside Wine.
#   run the .exe        under Wine.  Wine never compiles anything.
#
# #1593 ran `ae` itself inside Wine. `ae` is a compile-and-run driver, so it
# went looking for a PE gcc.exe in the prefix and tried to download 250 MB of
# MinGW-w64 mid-job. That is the blocker this shape removes: Wine only ever
# executes finished binaries here.
#
# What this catches that nothing else does: Windows behaviour that COMPILES.
# The existing fast lane proves the toolchain cross-builds; the MSYS2 lane
# runs things but arrives ~25 minutes in. A test that builds for Windows and
# then behaves differently there had no earlier signal at all.
#
# Exclusions live in tests/windows_wine_exclude.txt, one path per line, each
# with a reason. A test that fails because WINDOWS differs is a finding, not
# an exclusion.
#
# Usage:  bash tests/scripts/windows_wine_sweep.sh [dir ...]
# Env:    WINE=wine    ZIG=zig    JOBS=$(nproc)    TMPDIR=<where the .exe go>
#
# No x86 Wine on the host (an arm64 Mac, say)? WINE=tests/scripts/wine_in_container.sh
# forwards each run into the container tests/scripts/winebox.sh starts, and
# TMPDIR must then sit inside the directory that container has mounted.
# docs/build-system.md, "Reproducing the Wine lane locally", has the recipe.

set -u
cd "$(dirname "$0")/../.." || exit 1
ROOT="$(pwd)"
AE="$ROOT/build/ae"
WINE="${WINE:-wine}"
JOBS="${JOBS:-$( (nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4) )}"
EXCLUDE_FILE="$ROOT/tests/windows_wine_exclude.txt"

DIRS=("$@")
if [ "${#DIRS[@]}" -eq 0 ]; then
    DIRS=(tests/regression tests/compiler tests/syntax)
fi

if [ ! -x "$AE" ]; then
    echo "SKIP: build/ae not found; run 'make ae stdlib' first."
    exit 0
fi
if ! command -v "$WINE" > /dev/null 2>&1; then
    echo "SKIP: $WINE not on PATH; this sweep needs Wine to execute the PE binaries."
    exit 0
fi

# A cross build needs zig; without it every single file would BUILDFAIL and the
# sweep would report a wall of red that says nothing about the code.
if ! command -v "${ZIG:-zig}" > /dev/null 2>&1; then
    echo "SKIP: zig not on PATH; ae build --target=x86_64-windows needs it."
    exit 0
fi

# Explicit template rather than bare `mktemp -d`: macOS mktemp ignores TMPDIR
# without one, and the arm64 recipe in docs/build-system.md depends on
# TMPDIR placing the .exe files where the Wine container can see them.
tmpdir="$(mktemp -d "${TMPDIR:-/tmp}/wine-sweep.XXXXXX")"
trap 'rm -rf "$tmpdir"' EXIT

# Wine writes to its prefix on first use; do that once, serially, rather than
# letting N parallel jobs race to create it.
export WINEPREFIX="${WINEPREFIX:-$tmpdir/wineprefix}"
export WINEDEBUG="${WINEDEBUG:--all}"
export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-mscoree=d;mshtml=d}"

"$WINE" wineboot --init > "$tmpdir/wineboot.log" 2>&1 || true

# One wineserver for the whole sweep (#4093). Started by a client, the server
# shuts down 3 s after its last process exits (master_socket_timeout in
# server/main.c), and a client that arrives while it shuts down is dropped:
# the program never runs and Wine prints "wine client error:0: recvmsg:
# Connection reset by peer". The sweep has such gaps all the time, when every
# job is compiling at once, so over a thousand programs the server cycles
# many times. `-p` makes it persistent (the timeout becomes infinite); it
# forks and returns once it listens, and `-k` at exit ends it. It starts
# after wineboot has made the prefix (the server does not make it) and after
# wineboot's own server has gone (`-w`): a second server for one prefix
# exits at once. Where it is installed differs with the packaging: on PATH,
# wineserver-stable (Debian's wine), /usr/lib/wine/wineserver64 (wine64), and
# Ubuntu's wine 10.0~repack-12ubuntu1 none of these, so a fixed list missed it
# and the sweep ran without one (#4141). The package database says where it
# is; the fixed names are for a system without dpkg. A $WINE that is a
# wrapper (the container recipe) keeps its own server; WINESERVER names one
# by hand.
if [ -z "${WINESERVER:-}" ] && [ "$WINE" = wine ]; then
    for c in wineserver wineserver-stable /usr/lib/wine/wineserver64 /usr/lib/wine/wineserver; do
        if command -v "$c" > /dev/null 2>&1; then WINESERVER="$(command -v "$c")"; break; fi
    done
    if [ -z "${WINESERVER:-}" ] && command -v dpkg-query > /dev/null 2>&1; then
        for c in $(dpkg-query -S wineserver 2> /dev/null | sed 's/^[^:]*: //'); do
            case "$(basename "$c")" in wineserver|wineserver[0-9]*|wineserver-*) ;; *) continue ;; esac
            if [ -f "$c" ] && [ -x "$c" ]; then WINESERVER="$c"; break; fi
        done
    fi
fi
if [ -n "${WINESERVER:-}" ]; then
    "$WINESERVER" -w
    if "$WINESERVER" -p; then
        echo "wineserver: $WINESERVER -p (persistent for the sweep)"
        trap '"$WINESERVER" -k > /dev/null 2>&1; rm -rf "$tmpdir"' EXIT
    else
        echo "wineserver: $WINESERVER -p did not start a server (one already runs for $WINEPREFIX?)"
    fi
else
    echo "wineserver: none found beside $WINE; each run starts its own, which can drop a client"
fi

# Build the candidate list, minus the exclusions.
: > "$tmpdir/all.txt"
for d in "${DIRS[@]}"; do
    [ -d "$d" ] && find "$d" -name '*.ae' -print >> "$tmpdir/all.txt"
done
# A library module has no main(), so `ae build` cannot produce a runnable
# binary from it and it would report BUILDFAIL as a harness artifact rather
# than a finding. The sweep is about programs that RUN, so drop them here.
: > "$tmpdir/runnable.txt"
while IFS= read -r f; do
    grep -qE '^[[:space:]]*main[[:space:]]*\(' "$f" && printf '%s\n' "$f" >> "$tmpdir/runnable.txt"
done < "$tmpdir/all.txt"
mv "$tmpdir/runnable.txt" "$tmpdir/all.txt"
sort -o "$tmpdir/all.txt" "$tmpdir/all.txt"

if [ -f "$EXCLUDE_FILE" ]; then
    sed 's/#.*//; s/[[:space:]]*$//; /^$/d' "$EXCLUDE_FILE" | sort -u > "$tmpdir/exclude.txt"
else
    : > "$tmpdir/exclude.txt"
fi
comm -23 "$tmpdir/all.txt" "$tmpdir/exclude.txt" > "$tmpdir/todo.txt"

total=$(wc -l < "$tmpdir/todo.txt" | tr -d ' ')
skipped=$(wc -l < "$tmpdir/exclude.txt" | tr -d ' ')
echo "Windows/Wine runtime sweep: $total files, $skipped excluded, $JOBS jobs"

# One file: cross-build on the host, then execute under Wine.
runner="$tmpdir/one.sh"
cat > "$runner" <<'ONE'
#!/bin/sh
f="$1"; tmpdir="$2"; root="$3"; ae="$4"; wine="$5"
name=$(printf '%s' "$f" | tr '/.' '__')
exe="$tmpdir/$name.exe"

if ! "$ae" build --target=x86_64-windows "$f" -o "$exe" > "$tmpdir/$name.build" 2>&1; then
    printf 'BUILDFAIL %s\n' "$f" >> "$tmpdir/results"
    exit 0
fi
# A cross build that quietly produced a host binary would make the run half
# meaningless, so require a PE before trusting the result.
if command -v file > /dev/null 2>&1; then
    if ! file "$exe" | grep -q 'PE32+'; then
        printf 'NOTPE %s\n' "$f" >> "$tmpdir/results"
        exit 0
    fi
fi
"$wine" "$exe" > "$tmpdir/$name.run" 2>&1
rc=$?
if [ "$rc" -eq 0 ]; then
    printf 'PASS %s\n' "$f" >> "$tmpdir/results"
else
    # Record the Wine exit code alongside the status: it is the fastest triage
    # signal. 1 = the program's own exit(1) (a real Windows-behaviour finding);
    # a large value (e.g. 3221225477 = 0xC0000005) is a crash; a DLL/loader
    # error shows up as its own code. Without it, RUNFAIL is undifferentiated.
    printf 'RUNFAIL %s (exit %s)\n' "$f" "$rc" >> "$tmpdir/results"
fi
ONE
chmod +x "$runner"

: > "$tmpdir/results"
# stdin rather than `xargs -a`: -a is GNU-only, and on BSD xargs (macOS) it is
# a usage error that processes nothing.
xargs -P "$JOBS" -I{} "$runner" "{}" "$tmpdir" "$ROOT" "$AE" "$WINE" < "$tmpdir/todo.txt"

# grep -c exits non-zero on a zero count, so `|| echo 0` used to APPEND a second
# "0" to the captured value (printing "0\n0"). Count with a pipe into `grep -c`
# whose exit status we ignore via the surrounding $(...) newline-collapsing, and
# guard with `|| true` on the whole pipe so a zero count is a clean "0".
pass=$( { grep -c '^PASS '      "$tmpdir/results" || true; } 2>/dev/null)
runf=$( { grep -c '^RUNFAIL '   "$tmpdir/results" || true; } 2>/dev/null)
bldf=$( { grep -c '^BUILDFAIL ' "$tmpdir/results" || true; } 2>/dev/null)
notpe=$({ grep -c '^NOTPE '    "$tmpdir/results" || true; } 2>/dev/null)

echo ""
echo "  PASS      $pass"
echo "  RUNFAIL   $runf"
echo "  BUILDFAIL $bldf"
echo "  NOT-PE    $notpe"

# CRITICAL: every file in todo.txt must have produced exactly one result line.
# A harness fault (xargs rejecting a flag, a runner that could not start) used
# to fall through to "All 0 files built ... and ran under Wine" with exit 0,
# which is a green report of a sweep that ran nothing.
seen=$((pass + runf + bldf + notpe))
if [ "$seen" -ne "$total" ]; then
    echo ""
    echo "HARNESS FAULT: $total files selected but $seen results recorded."
    echo "The sweep did not run; nothing above is evidence about Windows."
    exit 1
fi

if [ "$runf" -gt 0 ] || [ "$bldf" -gt 0 ] || [ "$notpe" -gt 0 ]; then
    echo ""
    echo "=== failures ==="
    # Line shape: "STATUS path" or "RUNFAIL path (exit N)". Print the whole
    # line (so the exit code is visible), then dump a generous tail of the
    # captured build/run log — enough to see an assertion FAIL and the lines
    # around it, since this canary is the only Windows-runtime signal before
    # the ~25-min MSYS2 lane, and its log is all a reviewer gets.
    grep -vE '^PASS ' "$tmpdir/results" | sort | while read -r status rest; do
        printf '  %-10s %s\n' "$status" "$rest"
        # strip a trailing " (exit N)" to recover the bare path for the log name
        f=${rest% (exit *)}
        name=$(printf '%s' "$f" | tr '/.' '__')
        case "$status" in
            BUILDFAIL) tail -20 "$tmpdir/$name.build" 2>/dev/null | sed 's/^/             /' ;;
            RUNFAIL)   tail -20 "$tmpdir/$name.run"   2>/dev/null | sed 's/^/             /' ;;
        esac
    done
    exit 1
fi

echo ""
echo "All $pass files built for Windows and ran under Wine."
