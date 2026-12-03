#!/bin/sh
# Check that the C aetherc emits for the examples and the stdlib follows from
# the source alone (#3890), which is what a mirror of each release's
# generated C needs:
#
#   sh scripts/check-emitted-c.sh [AETHERC]
#
# The stdlib is compiled as one package library: a program importing every
# std module, built --emit=csrc --lib-package=std, so every module's
# functions are exported and none is pruned as unreachable. Its C, catalog
# header and JSON catalog are the stdlib part of the mirror.
#
# For the stdlib and for every examples/**/*.ae that compiles, from the repo
# root with a path relative to it (the reference):
#
#   - compiled again from another directory, by absolute path, with the
#     stdlib found through AETHER_HOME and --file-prefix-map=<root>/= , the
#     C must be byte-identical: no working directory or install prefix in it;
#   - compiled for every release target (--target-os / --target-arch), the
#     C must be byte-identical: the platform is the C compiler's business
#     (#if _WIN32 in the runtime), not aetherc's, in code we ship. A
#     downstream program's own `when target.os` is fine; this checks ours.
#
# Exits 0 when both hold for every example, 1 naming each file and how it
# differed. An example that does not compile on its own (one that needs
# flags its directory's build gives it) is listed and skipped.

set -eu

root="$(cd "$(dirname "$0")/.." && pwd)"
aetherc="${1:-$root/build/aetherc}"
case "$aetherc" in /*) ;; *) aetherc="$(pwd)/$aetherc" ;; esac
[ -x "$aetherc" ] || { echo "check-emitted-c: no compiler at $aetherc" >&2; exit 2; }

targets="linux:x86_64 linux:aarch64 windows:x86_64 windows:aarch64 darwin:x86_64 darwin:aarch64 freebsd:x86_64 freebsd:aarch64"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
mkdir "$work/elsewhere"

checked=0; skipped=0; failed=0
cd "$root"

# The stdlib program, written inside the tree so its own path maps like the
# modules' do. Removed on exit with the rest.
stdlib_dir="$root/build/check-emitted-c"
mkdir -p "$stdlib_dir"
trap 'rm -rf "$work" "$stdlib_dir"' EXIT
{
    echo "// Every std module, for scripts/check-emitted-c.sh (#3890)."
    find std -name module.ae | sed 's|/module\.ae$||; s|/|.|g; s|^|import |' | LC_ALL=C sort
    echo
    echo "aether_stdlib_probe() -> int { return 1 }"
} >"$stdlib_dir/stdlib.ae"
stdlib_flags="--emit=csrc --with=fs,net,os,extern --lib-package=std"

# compile_stdlib OUT_PREFIX [FLAG...] : the stdlib's C, header and catalog.
compile_stdlib() {
    o="$1"; shift
    "$aetherc" "$@" $stdlib_flags "--emit-catalog-header=$o.h" "--emit-catalog-json=$o.json" \
        build/check-emitted-c/stdlib.ae "$o.c" >/dev/null 2>&1
}

if ! compile_stdlib "$work/std-ref"; then
    echo "FAIL: the stdlib does not compile as one package library:"
    "$aetherc" $stdlib_flags build/check-emitted-c/stdlib.ae "$work/std-err.c" 2>&1 | grep -i error | sed -n '1,6s/^/    /p'
    failed=$((failed + 1))
else
    checked=$((checked + 1))
    (cd "$work/elsewhere" && AETHER_HOME="$root" "$aetherc" "--file-prefix-map=$root/=" $stdlib_flags \
        "--emit-catalog-header=$work/std-moved.h" "--emit-catalog-json=$work/std-moved.json" \
        "$root/build/check-emitted-c/stdlib.ae" "$work/std-moved.c" >/dev/null 2>&1) ||
        { echo "FAIL: the stdlib does not compile from another directory"; failed=$((failed + 1)); }
    for ext in c h json; do
        if [ -f "$work/std-moved.$ext" ] && ! cmp -s "$work/std-ref.$ext" "$work/std-moved.$ext"; then
            echo "FAIL: the stdlib's .$ext depends on the directory or install prefix:"
            diff "$work/std-ref.$ext" "$work/std-moved.$ext" | sed -n '1,6s/^/    /p'
            failed=$((failed + 1))
        fi
    done
    for t in $targets; do
        os="${t%%:*}"; arch="${t#*:}"
        if ! compile_stdlib "$work/std-target" "--target-os=$os" "--target-arch=$arch"; then
            echo "FAIL: the stdlib does not compile for $os/$arch"
            failed=$((failed + 1))
            continue
        fi
        for ext in c h json; do
            if ! cmp -s "$work/std-ref.$ext" "$work/std-target.$ext"; then
                echo "FAIL: the stdlib's .$ext for $os/$arch differs from the host's:"
                diff "$work/std-ref.$ext" "$work/std-target.$ext" | sed -n '1,6s/^/    /p'
                failed=$((failed + 1))
            fi
        done
    done
fi

# Not a dot-file: that is a tool's scratch copy, such as fmt_gate's.
for src in $(find examples -name '*.ae' -not -name '.*' | LC_ALL=C sort); do
    ref="$work/ref.c"
    if ! "$aetherc" "$src" "$ref" >/dev/null 2>&1; then
        skipped=$((skipped + 1))
        echo "skip: $src (does not compile on its own)"
        continue
    fi
    checked=$((checked + 1))

    out="$work/moved.c"
    (cd "$work/elsewhere" &&
        AETHER_HOME="$root" "$aetherc" "--file-prefix-map=$root/=" "$root/$src" "$out" >/dev/null 2>&1) ||
        { echo "FAIL: $src does not compile from another directory"; failed=$((failed + 1)); continue; }
    if ! cmp -s "$ref" "$out"; then
        echo "FAIL: $src: the C depends on the directory or install prefix:"
        diff "$ref" "$out" | sed -n '1,6s/^/    /p'
        failed=$((failed + 1))
    fi

    for t in $targets; do
        os="${t%%:*}"; arch="${t#*:}"
        out="$work/target.c"
        if ! "$aetherc" "--target-os=$os" "--target-arch=$arch" "$src" "$out" >/dev/null 2>&1; then
            echo "FAIL: $src does not compile for $os/$arch"
            failed=$((failed + 1))
            continue
        fi
        if ! cmp -s "$ref" "$out"; then
            echo "FAIL: $src: the C for $os/$arch differs from the host's:"
            diff "$ref" "$out" | sed -n '1,6s/^/    /p'
            failed=$((failed + 1))
        fi
    done
done

echo "check-emitted-c: the stdlib and $((checked - 1)) examples checked against $(echo $targets | wc -w) targets and a second directory, $skipped skipped, $failed failure(s)"
[ "$failed" = 0 ]
