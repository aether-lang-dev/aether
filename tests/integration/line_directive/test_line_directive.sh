#!/bin/sh
# `#line N "file"` in Aether source (docs/line-directive.md): a tool that
# generates Aether (aeb rewrites each build file into target/_aeb/) says
# which file and line the text after the directive came from, and every
# diagnostic, and the generated C's own `#line`, names that file and line.
# What the compiler READ is still the generated file: the excerpt under a
# diagnostic is its text, and --emit-deps records it, not the mapped name.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"
. "$ROOT/tests/lib/same_bytes.sh"
AE_TMP="$(mktemp -d)"
trap 'rm -rf "$AE_TMP"' EXIT
cd "$AE_TMP" || exit 1

pass=0
fail=0
ok()  { echo "  [PASS] $1"; pass=$((pass + 1)); }
bad() { echo "  [FAIL] $1"; fail=$((fail + 1)); }

compile() { AETHER_HOME="$ROOT" "$AETHERC" "$@" > log 2>&1; }

# Holds when the log has the line, exactly.
has() {
    if grep -qxF -- "$2" log; then ok "$1"; else
        bad "$1: no line '$2' in:"; sed 's/^/      /' log | head -20
    fi
}

# A generated file as aeb makes one: imports prepended, then the user's
# lines from 1, an inserted line that takes no number of its own, and a
# second file's lines after a third directive.
cat > gen.ae << 'EOF'
import std.string
// imports the generator added
#line 1 "app/.build.ae"
main() {
    x = string.no_such_fn("a")
    // an inserted line
#line 3 "app/.build.ae"
    y = 1
    println("${undefined_thing}")
#line 20 "other.ae"
    unused_here = 5
#line 40
    also_unused = 6
}
EOF
compile gen.ae gen.c
has "an error in the first region names the user's file and line" "  --> app/.build.ae:2:15"
has "the excerpt's gutter carries the mapped line, its text the line read" "2 |     x = string.no_such_fn(\"a\")"
has "a second directive re-maps the lines after it" "  --> app/.build.ae:4:16"
has "a warning is mapped as an error is" "  --> app/.build.ae:3:5"
has "a directive naming another file maps to that file" "  --> other.ae:20:5"
has "a directive without a file keeps the file the last one named" "  --> other.ae:40:5"
if grep -q "gen\.ae:" log; then
    bad "no diagnostic names the generated file:"; grep "gen\.ae:" log | sed 's/^/      /'
else
    ok "no diagnostic names the generated file"
fi

# The generated C's `#line` follows the map, and --file-prefix-map applies
# on top of the mapped name.
cat > run.ae << 'EOF'
// imports the generator added
#line 10 "app/.build.ae"
main() {
    a = 1
    println("${a}")
#line 30 "app/.build.ae"
    println("done")
}
EOF
if compile --file-prefix-map=app/=user/ --emit-deps=deps.txt run.ae run.c; then
    lines="$(grep -o '#line [0-9]* "[^"]*build\.ae"' run.c | sort -u | tr '\n' ' ')"
    case "$lines" in
        *'#line 11 "user/.build.ae"'*'#line 30 "user/.build.ae"'*|*'#line 30 "user/.build.ae"'*'#line 11 "user/.build.ae"'*)
            ok "the C's #line names the mapped file and line, prefix-mapped" ;;
        *) bad "the C's #line does not follow the map: $lines" ;;
    esac
    if grep -q '#line [0-9]* "[^"]*run\.ae"' run.c; then
        bad "the C still names the generated file in a #line"
    else
        ok "the C names the generated file in no #line"
    fi
    if grep -qx "read run.ae" deps.txt && ! grep -q "build\.ae" deps.txt; then
        ok "--emit-deps records the file read, not the mapped name"
    else
        bad "--emit-deps:"; sed 's/^/      /' deps.txt | head -10
    fi
    if cc -c -fwrapv -w $(AETHER_HOME="$ROOT" "$ROOT/build/ae" cflags 2>/dev/null) run.c -o run.o 2> cc.log; then
        ok "the C with mapped #line compiles"
    else
        bad "the C with mapped #line does not compile:"; head -5 cc.log | sed 's/^/      /'
    fi
else
    bad "run.ae should compile:"; sed 's/^/      /' log | head -10
fi

# __LINE__ and __FILE__ give the mapped line and file, written in place and
# as a default argument, which takes the call's.
cat > intr.ae << 'EOF'
// imports the generator added
#line 1 "app/.build.ae"
where(line: int = __LINE__, file: string = __FILE__) -> string {
    return "${file}:${line}"
}
main() {
    f = __FILE__
    l = __LINE__
    println("${f}:${l}")
#line 20 "app/.build.ae"
    println(where())
}
EOF
if AETHER_HOME="$ROOT" "$ROOT/build/ae" build intr.ae -o intr > log 2>&1; then
    got="$(./intr | tr '\n' ' ')"
    if [ "$got" = "app/.build.ae:6 app/.build.ae:20 " ]; then
        ok "__LINE__ and __FILE__ give the mapped line and file, a default the call's"
    else
        bad "__LINE__ / __FILE__ gave '$got'"
    fi
else
    bad "intr.ae should build:"; head -10 log | sed 's/^/      /'
fi

# A directive that maps each line to itself changes nothing in the C: the
# same program with a comment where the directive was is byte-identical.
printf '#line 2 "same.ae"\nmain() {\n    println("x")\n}\n' > same.ae
compile same.ae same_mapped.c
printf '// no directive\nmain() {\n    println("x")\n}\n' > same.ae
compile same.ae same_plain.c
if same_bytes same_mapped.c same_plain.c; then
    ok "an identity map gives the C an unmapped file gives"
else
    bad "an identity map changed the C"
fi

# `#line` inside a string, a comment, a heredoc or an interpolation is text.
cat > text.ae << 'EOF'
main() {
    s = "#line 99 \"string.ae\""
    // #line 77 "comment.ae"
    /*
#line 66 "block.ae"
    */
    t = <<EOT
#line 55 "heredoc.ae"
EOT
    println(s)
    println(t)
    nope_here = 1
}
EOF
compile text.ae text.c
has "a #line in a string, comment or heredoc is not a directive" "  --> text.ae:12:5"
if grep -qE '#line [0-9]+ "(string|comment|block|heredoc)\.ae"' text.c; then
    bad "a #line in text reached the C"
else
    ok "a #line in text does not reach the C"
fi

# A module the program imports maps its own lines.
mkdir -p mod/lib
cat > mod/lib/module.ae << 'EOF'
exports (twice)
// generated
#line 7 "src/lib.ae"
twice(x: int) -> int {
    return x * nope
}
EOF
printf 'import lib\nmain() { println("${lib.twice(2)}") }\n' > mod/main.ae
(cd mod && AETHER_HOME="$ROOT" "$AETHERC" main.ae main.c) > log 2>&1
has "an imported module's directive maps its diagnostics" "  --> src/lib.ae:8:16"

# A malformed directive is an error at it, not a stray `#`.
for d in '#line' '#line x' '#line 0' '#line 3 "' '#line 3 ""' '#line 3 "a.ae" junk'; do
    printf '%s\nmain() { }\n' "$d" > malformed.ae
    compile malformed.ae malformed.c
    if grep -q "error\[E0100\]: malformed #line directive" log; then
        ok "malformed: $d"
    else
        bad "malformed '$d' was not refused as one:"; head -3 log | sed 's/^/      /'
    fi
done

# `ae fmt` keeps a directive as written, at column 0.
cp run.ae fmt.ae
AETHER_HOME="$ROOT" "$ROOT/build/ae" fmt fmt.ae > /dev/null 2>&1
if same_bytes run.ae fmt.ae; then ok "ae fmt keeps #line directives"; else
    bad "ae fmt changed the directives:"; grep -n "line" fmt.ae | sed "s/^/      /" | head
fi

echo ""
echo "#line directive tests: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
