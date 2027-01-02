#!/bin/sh
# W1013: an arm that gives no value to the name its `match` first binds, or to
# the function that returns the `match` (#4306).
#
# An `if` statement at the end of an arm's block gives none when a branch ends
# in a statement, and nothing said so: the name read what the stack had. It
# starts at its type's zero value now, the program still compiles, and the arm
# is warned about. A name bound before keeps its value, an arm that leaves
# needs none, and a `match` used in place is refused as before.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

[ -x "$AE" ] || { echo "  [SKIP] match_arm_no_value: ae not built"; exit 0; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fails=0

fail() {
    echo "  [FAIL] $1: $2"
    [ -n "$3" ] && echo "$3" | sed 's/^/        /'
    fails=$((fails + 1))
}

cat > "$TMP/warned.ae" <<'AE'
var shared = 3
given(n: int) -> int {
    return match n {
        1 -> 5
        _ -> { shared = 4 }
    }
}
main() {
    for x in 0..3 {
        let w: int = match x {
            2 -> { if x == 2 { 1 } else { shared = 3 } }
            _ -> { x + 7 }
        }
        println("w ${w}")
    }
    let deep = match shared {
        1 -> 5
        _ -> { match shared { 3 -> { shared = 5 } _ -> 6 } }
    }
    println("deep ${deep} given ${given(2)}")
}
AE
out=$(cd "$TMP" && "$AE" run warned.ae 2>&1) || fail warned "exit $?" "$out"
for text in \
    "warning[W1013]: this arm of the \`match\` gives 'w' no value: 'w' is first bound here, and starts at its type's zero value" \
    "warned.ae:11:20" \
    "warning[W1013]: this arm of the \`match\` gives 'deep' no value" "warned.ae:18:38" \
    "warning[W1013]: this arm of the returned \`match\` gives no value, so the function returns its result type's zero value" \
    "warned.ae:5:16" "end the arm with a value, or leave with \`return\`" \
    "w 7" "w 8" "w 0" "deep 0 given 0"; do
    case "$out" in *"$text"*) ;; *) fail warned "no \"$text\"" "$out" ;; esac
done
count=$(echo "$out" | grep -c 'W1013')
[ "$count" -eq 3 ] || fail warned "$count W1013 warnings, expected 3" "$out"

cat > "$TMP/quiet.ae" <<'AE'
var shared = 3
early(n: int) -> int {
    let a = match n {
        1 -> 5
        2 -> { return 6 }
        _ -> { panic("no") }
    }
    return a
}
main() {
    var kept = 7
    kept = match shared { 1 -> 5 _ -> { shared = 4 } }
    shared = match shared { 1 -> 5 _ -> { kept = 8 } }
    match shared { 1 -> println("one") _ -> { kept = 9 } }
    let c = match shared { 1 -> 5 _ -> { if kept == 9 { return } 6 } }
    println("${kept} ${shared} ${early(1)} ${c}")
}
AE
out=$(cd "$TMP" && "$AE" check quiet.ae 2>&1) || fail quiet "exit $?" "$out"
case "$out" in *W1013*) fail quiet "a W1013 that should not be there" "$out" ;; esac

cat > "$TMP/refused.ae" <<'AE'
main() {
    var n = 2
    println("${1 + match n { 1 -> 5 _ -> { n = 3 } }}")
}
AE
if out=$(cd "$TMP" && "$AE" check refused.ae 2>&1); then fail refused "it compiles" "$out"; fi
case "$out" in *"this arm gives the \`match\` no value"*) ;; *) fail refused "the wrong message" "$out" ;; esac

if [ "$fails" -ne 0 ]; then
    echo "  [FAIL] match_arm_no_value: $fails failure(s)"
    exit 1
fi
echo "  [PASS] match_arm_no_value: an arm without a value is warned about, and the name is zero"
