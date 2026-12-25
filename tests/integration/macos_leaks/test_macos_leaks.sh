#!/bin/sh
# Exercise the real parent and --one workers without requiring a macOS host.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/tests/scripts" "$tmp/tests/regression" "$tmp/build"
cp "$(command -v sh)" "$tmp/build/ae"
for t in a b c d; do : > "$tmp/tests/regression/test_$t.ae"; done
echo test_c > "$tmp/tests/leaks_exclude.txt"
export LEAKS_JOBS=1 AE_SWEEP_SHARD=1/2 AE_SWEEP_WEIGHTS= LOG="$tmp/discovery"

# Capture every use of the shard selector, including from child shells.
echo 'echo select >> "$LOG"' > "$tmp/tests/scripts/sweep_shard.sh"
cat "$root/tests/scripts/sweep_shard.sh" >> "$tmp/tests/scripts/sweep_shard.sh"
gate="$tmp/tests/run_macos_leaks.sh"
cat > "$gate" <<'STUBS'
uname() { echo Darwin; }
perl() {
    shift 3  # -e, bounded runner, timeout
    case "$1" in
        */build/ae) return 0 ;;
        leaks)
            case "$CASE" in
                double) printf 'Process 7: 0 leaks for 0 total leaked bytes.\n%.0s' a b ;;
                empty) return 0 ;;
                error) echo 'Process 7: 0 leaks for 0 total leaked bytes.'; return 2 ;;
                leak) echo 'Process 7: 1 leak for 16 total leaked bytes.'; return 1 ;;
                *) echo 'Process 7: 0 leaks for 0 total leaked bytes.' ;;
            esac ;;
        *) return 1 ;;
    esac
}
xargs() {
    case "$CASE" in
        lost) cat >/dev/null ;;
        *) command xargs "$@" ;;
    esac
}
STUBS
cat "$root/tests/run_macos_leaks.sh" >> "$gate"
failed=0
fail() { echo "[FAIL] macOS leak gate: $1" >&2; failed=1; }
CASE=clean sh "$gate" > "$tmp/out" || fail 'clean run failed'
grep -q 'covered 1 programs, 1 excluded' "$tmp/out" || fail 'wrong shard or exclusion'
grep -q '\[PASS\] test_a:' "$tmp/out" || fail 'missing verdict'
[ "$(wc -l < "$LOG")" -eq 1 ] || fail "selected shard $(wc -l < "$LOG") times"
for scenario in empty error leak lost double; do
    if CASE="$scenario" sh "$gate" > "$tmp/out" 2>&1; then
        fail "accepted $scenario"
    fi
done
if CASE=clean AE_SWEEP_SHARD=3/2 sh "$gate" > "$tmp/out" 2>&1; then
    fail 'accepted invalid shard'
fi

# Fail temporary storage safely. A failing mktemp can print a path before
# returning an error. Only a disposable directory is exposed to this test.
export SCRATCH="$tmp/scratch"
for f in "$gate" "$root/tests/scripts/sweep_shard.sh" \
         "$root/tests/integration/sweep_shard/test_sweep_shard.sh"; do
    mkdir -p "$SCRATCH"
    echo 'mktemp() { echo "$SCRATCH"; return 1; }' > "$tmp/fault"
    cat "$f" >> "$tmp/fault"
    echo '1 test_a' > "$tmp/weights"
    cp "$tmp/fault" "$tmp/tests/fault.sh"
    if CASE=clean AE_SWEEP_WEIGHTS="$tmp/weights" sh "$tmp/tests/fault.sh" </dev/null > "$tmp/out" 2>&1; then
        fail "ignored mktemp failure in $f"
    fi
    [ -d "$SCRATCH" ] || fail 'removed unowned directory'
done

# The 471-program shard on job 160124484931 finished after 1,504 seconds.
awk '
    /^  [a-zA-Z0-9_-]+:/ { job = ($1 == "ci-macos-leaks:") }
    job && $1 == "-" && $2 == "name:" { gate = ($3 == "macOS" && $4 == "leaks") }
    job && gate && $1 == "timeout-minutes:" { cap = $2 }
    END { exit !(cap ~ /^[0-9]+$/ && cap * 60 > 1504) }
' "$root/.github/workflows/ci.yml" || fail 'step cap cuts off the observed clean run'
[ "$failed" -eq 0 ] || exit 1
echo '[PASS] macOS leak gate selects once and requires complete, successful results'
