#!/bin/sh
# W1012: a statement in an actor's body, beside its states and its `receive`.
#
# Nothing runs there, so it was dropped without a word: `println("ready")`
# printed nothing, and `step = 5` left a handler that read `step` to fail in
# the C compiler as an undeclared name. The statement is warned about, the
# program still compiles, and the handler's use is an Aether error.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

[ -x "$AE" ] || { echo "  [SKIP] actor_body_statement_warning: ae not built"; exit 0; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fails=0

# checked <name> <exit> <text>...: `ae check` ends so, saying each text.
checked() {
    name="$1"; want="$2"; shift 2
    out=$(cd "$TMP" && "$AE" check "$name.ae" 2>&1)
    rc=$?
    [ "$rc" -ne 0 ] && rc=1
    bad=""
    [ "$rc" -eq "$want" ] || bad="exit $rc, expected $want"
    for text in "$@"; do
        case "$out" in *"$text"*) ;; *) bad="$bad; no \"$text\"" ;; esac
    done
    if [ -n "$bad" ]; then
        echo "  [FAIL] $name: $bad"
        echo "$out" | sed 's/^/        /'
        fails=$((fails + 1))
    fi
}

cat > "$TMP/dropped.ae" <<'AE'
message Tick { n: int }
actor Counter {
    state total = 1
    step = 5
    println("ready")
    total = 9
    hide secret
    receive { Tick(n) -> { println("${total + n}") } }
}
main() {
    secret = 1
    c = spawn(Counter())
    c ! Tick { n: secret }
    wait_for_idle()
}
AE
checked dropped 0 \
    "warning[W1012]: 'step' in the body of actor 'Counter' is never set, and no handler sees it" \
    "dropped.ae:4:5" "state step = ..." \
    "warning[W1012]: this statement in the body of actor 'Counter' never runs" \
    "dropped.ae:5:5" "dropped.ae:6:5" "give the state its value where it is declared"
count=$(cd "$TMP" && "$AE" check dropped.ae 2>&1 | grep -c 'W1012')
if [ "$count" -ne 3 ]; then
    echo "  [FAIL] dropped: $count W1012 warnings, expected 3"
    fails=$((fails + 1))
fi

cat > "$TMP/read.ae" <<'AE'
message Tick { n: int }
actor Counter {
    const STEP = 5
    receive { Tick(n) -> { println("${n + STEP}") } }
}
main() {
    c = spawn(Counter())
    c ! Tick { n: 1 }
    wait_for_idle()
}
AE
checked read 1 "warning[W1012]: 'STEP' in the body" "error[E0300]: Undefined variable 'STEP'"

# A store into a module's `var` binds no name of the actor's: the handlers see
# the var, and `state shared` would hide it.
cat > "$TMP/shared.ae" <<'AE'
message Tick { n: int }
var shared = 1
actor Counter {
    shared = 4
    receive { Tick(n) -> { println("${n + shared}") } }
}
main() {
    c = spawn(Counter())
    c ! Tick { n: 1 }
    wait_for_idle()
}
AE
checked shared 0 "warning[W1012]: this statement in the body of actor 'Counter' never runs" \
    "shared.ae:4:5"
if (cd "$TMP" && "$AE" check shared.ae 2>&1) | grep -q "state shared"; then
    echo "  [FAIL] shared: a state that hides the var is suggested"
    fails=$((fails + 1))
fi

if [ "$fails" -ne 0 ]; then
    echo "  [FAIL] actor_body_statement_warning: $fails failure(s)"
    exit 1
fi
echo "  [PASS] actor_body_statement_warning: a statement in an actor's body is warned about"
