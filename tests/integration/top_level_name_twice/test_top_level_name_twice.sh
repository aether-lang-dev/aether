#!/bin/sh
# Regression (#3708, #4054): a name declared twice where the two cannot both
# stand must not compile.
#
# Nothing diagnosed it. In a module the merge kept the first declaration and
# dropped the second without a word, so every use read the value its author
# had replaced (ae3d's LIMP_FRICTION, 0.1 where 0.3 was meant). In a program
# both reached the generated C, and only the C compiler objected, naming a
# line of generated C. Two structs or two messages of one name compiled, the
# second replacing the first. A second `pick(x: int)` below a first was a
# clause no call reached (Paddock's driver card read the timing tower's
# `gap_text`), and two parameters, message fields or actor states of one
# name reached the C compiler.
#
# Each repeat is refused with one E0400 at the second declaration, naming
# the first. What stays legal, each of which compiled and ran before: one
# name per arm of a top-level `when`, the same name in two modules, the
# clauses of one function, an Aether function of an extern's name (#1366),
# a distinct type and the function that makes its values, a const beside a
# type, an `extern type` completed by a struct, and a header's struct
# (`@c_import`) beside a function.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"

if [ ! -x "$AETHERC" ] && [ ! -x "$AETHERC.exe" ]; then
    echo "  [SKIP] top_level_name_twice: aetherc not built"
    exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fail=0

# refuse DIR FILE WHERE MESSAGE: $TMP/DIR/main.ae is refused with one error,
# error[E0400] whose text contains MESSAGE, at FILE:WHERE (line:column).
refuse() {
    dir="$1"; file="$2"; where="$3"; msg="$4"
    out="$(cd "$TMP/$dir" && "$AETHERC" --check main.ae 2>&1)"
    rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "  [FAIL] $dir: compiled"
        fail=1
        return
    fi
    errors=$(printf '%s\n' "$out" | grep -c '^error')
    first=$(printf '%s\n' "$out" | grep -m1 '^error')
    at=$(printf '%s\n' "$out" | grep -m1 -- '-->' | sed 's/.*--> *//; s/.*[\\/]//')
    case "$first" in
        "error[E0400]: "*"$msg"*) ;;
        *)
            echo "  [FAIL] $dir: expected error[E0400] with \"$msg\", got: $first"
            printf '%s\n' "$out" | sed 's/^/        /' | head -10
            fail=1
            return
            ;;
    esac
    if [ "$at" != "$file:$where" ]; then
        echo "  [FAIL] $dir: reported at $at, expected $file:$where"
        fail=1
        return
    fi
    if [ "$errors" -ne 1 ]; then
        echo "  [FAIL] $dir: expected 1 error, got $errors"
        printf '%s\n' "$out" | sed 's/^/        /' | head -20
        fail=1
        return
    fi
    echo "  [PASS] $dir"
}

# accept DIR: $TMP/DIR/main.ae compiles.
accept() {
    dir="$1"
    out="$(cd "$TMP/$dir" && "$AETHERC" --check main.ae 2>&1)"
    if [ $? -ne 0 ]; then
        echo "  [FAIL] $dir: refused"
        printf '%s\n' "$out" | sed 's/^/        /' | head -10
        fail=1
        return
    fi
    echo "  [PASS] $dir"
}

prog() { mkdir -p "$TMP/$1"; printf "$2" > "$TMP/$1/main.ae"; }

prog two_consts 'const X = 1\nconst X = 2\nmain() {\n    println("${X}")\n}\n'
refuse two_consts main.ae 2:1 "'X' is declared twice at the top of this file: \`const X\` here, and \`const X\` at line 1"

prog two_vars 'var g = 1\nmain() {\n    println("${g}")\n}\nvar g = 2\n'
refuse two_vars main.ae 5:1 "\`var g\` here, and \`var g\` at line 1"

prog const_and_var 'const N = 4\nvar N = 5\nmain() {\n    println("${N}")\n}\n'
refuse const_and_var main.ae 2:1 "\`var N\` here, and \`const N\` at line 1"

prog same_value 'const K = 7\nconst K = 7\nmain() {\n    println("${K}")\n}\n'
refuse same_value main.ae 2:1 "'K' is declared twice"

# The module case from the report: the second declaration was dropped.
mkdir -p "$TMP/in_module/m"
printf 'const LIMP = 0.1\nshow() -> float {\n    return LIMP\n}\nconst LIMP = 0.3\n' > "$TMP/in_module/m/module.ae"
printf 'import m\nmain() {\n    println("${m.show()}")\n}\n' > "$TMP/in_module/main.ae"
refuse in_module module.ae 5:1 "\`const LIMP\` here, and \`const LIMP\` at line 1"

prog per_when_arm 'when target.os == "windows" {\n    const SEP = "w"\n} else {\n    const SEP = "u"\n}\nmain() {\n    println(SEP)\n}\n'
accept per_when_arm

mkdir -p "$TMP/two_modules/a" "$TMP/two_modules/b"
printf 'const V = 1\nget() -> int {\n    return V\n}\n' > "$TMP/two_modules/a/module.ae"
printf 'const V = 2\nget() -> int {\n    return V\n}\n' > "$TMP/two_modules/b/module.ae"
printf 'import a\nimport b\nmain() {\n    println("${a.get() + b.get()}")\n}\n' > "$TMP/two_modules/main.ae"
accept two_modules

# Kinds whose second declaration replaced the first, or that met in the C.
prog two_structs 'struct P {\n    x: int\n}\nstruct P {\n    y: int\n}\nmain() {\n    println("ok")\n}\n'
refuse two_structs main.ae 4:1 "\`struct P\` here, and \`struct P\` at line 1"

prog two_messages 'message Ping { a: int }\nmessage Ping { b: int }\nmain() {\n    println("ok")\n}\n'
refuse two_messages main.ae 2:1 "\`message Ping\` here, and \`message Ping\` at line 1"

prog two_actors 'actor A {\n    receive {\n        _ -> { }\n    }\n}\nactor A {\n    receive {\n        _ -> { }\n    }\n}\nmain() {\n    println("ok")\n}\n'
refuse two_actors main.ae 6:7 "\`actor A\` here, and \`actor A\` at line 1"

prog struct_and_function 'struct P {\n    x: int\n}\nP() -> int {\n    return 3\n}\nmain() {\n    println("${P()}")\n}\n'
refuse struct_and_function main.ae 4:1 "\`function P\` here, and \`struct P\` at line 1"

prog enum_and_var 'enum E { A, B }\nvar E = 4\nmain() {\n    println("ok")\n}\n'
refuse enum_and_var main.ae 2:1 "\`var E\` here, and \`enum E\` at line 1"

prog extern_struct_and_struct 'extern struct N {\n    a: int\n}\nstruct N {\n    x: int\n}\nmain() {\n    println("ok")\n}\n'
refuse extern_struct_and_struct main.ae 4:1 "\`struct N\` here, and \`extern struct N\` at line 1"

# A const stands beside the struct; the function cannot stand beside either.
prog three_kinds 'const N = 4\nstruct N {\n    x: int\n}\nN() -> int {\n    return 1\n}\nmain() {\n    println("ok")\n}\n'
refuse three_kinds main.ae 5:1 "\`function N\` here, and \`struct N\` at line 2"

# A clause after one that takes every call (#4054).
prog clause_never_runs 'pick(x: int) -> string {\n    return "first"\n}\npick(x: int) -> string {\n    return "second"\n}\nmain() {\n    println(pick(1))\n}\n'
refuse clause_never_runs main.ae 4:1 "this clause of 'pick' can never run: the clause of 'pick' at line 1 has no pattern or guard"

prog clause_after_catch_all 'f(x) -> 1\nf(x) when x > 0 -> 2\nmain() {\n    println("${f(3)}")\n}\n'
refuse clause_after_catch_all main.ae 2:1 "this clause of 'f' can never run"

# Two of a function's parameters, a message's fields, an actor's states.
prog two_params 'f(a: int, a: int) -> int {\n    return a\n}\nmain() {\n    println("${f(1, 2)}")\n}\n'
refuse two_params main.ae 1:11 "'a' is declared twice as a parameter of function 'f': here, and at line 1, column 3"

prog two_message_fields 'message M { a: int, a: int }\nmain() {\n    println("ok")\n}\n'
refuse two_message_fields main.ae 1:21 "'a' is declared twice as a field of message 'M'"

prog two_states 'message Ping {}\nactor A {\n    state n = 1\n    state n = 2\n    receive {\n        Ping() -> { }\n    }\n}\nmain() {\n    println("ok")\n}\n'
refuse two_states main.ae 4:11 "'n' is declared twice as a state of actor 'A'"

# What stands together.
prog clause_set 'factorial(0) -> 1\nfactorial(n) when n > 0 -> n * factorial(n - 1)\ngrade(s) when s >= 90 -> "A"\ngrade(s) -> "F"\nmain() {\n    println("${factorial(5)} ${grade(95)}")\n}\n'
accept clause_set

prog extern_and_function '@extern("puts") puts(s: string) -> int\nputs(v: int) -> int {\n    return v + 200\n}\nmain() {\n    println("${puts(1)}")\n}\n'
accept extern_and_function

prog distinct_and_maker 'type Meters = distinct int\nMeters(x: int) -> Meters {\n    return x as Meters\n}\nmain() {\n    m = Meters(3)\n    println("${m as int}")\n}\n'
accept distinct_and_maker

prog const_and_struct 'const N = 4\nstruct N {\n    x: int\n}\nmain() {\n    println("${N}")\n}\n'
accept const_and_struct

prog extern_type_completed 'extern type N\nstruct N {\n    x: int\n}\nmain() {\n    println("ok")\n}\n'
accept extern_type_completed

prog c_import_and_function 'extern struct N @c_import {\n    a: int\n}\nN(a: int) -> int {\n    return a\n}\nmain() {\n    println("ok")\n}\n'
accept c_import_and_function

[ "$fail" -eq 0 ] || exit 1
echo "  [PASS] top_level_name_twice: a name declared twice where the two cannot both stand is refused"
