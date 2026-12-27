#!/bin/sh
# A C local the code generator writes is named `_ae_...`. One named `_p` or
# `_tup0` is a name a program can pick for a variable of its own, which then
# did not compile or, worse, read the generated local in its place
# (tests/regression/test_generated_names_free.ae).
#
# So no string the generator writes statements from (codegen_expr.c,
# codegen_stmt.c, codegen_func.c, codegen_actor.c) holds an identifier that
# starts with `_` and a lower-case letter other than `_ae_` and `_aether_`,
# save those below, which the runtime, the checker or the C library name.

NAME=generated_names_prefixed
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"

# names FILE...: each such identifier with its file and line. An identifier
# glued to a conversion before it (`%s_len`) is the tail of a longer name,
# unless a number follows it too: `%s_arg%d` writes a separator, then a name.
names() {
    awk '
    function report(s,    t) {
        gsub(/\\./, " ", s)
        while (match(s, /%s_[a-z][a-z_]*%d/)) {
            t = substr(s, RSTART + 2, RLENGTH - 4)
            s = substr(s, 1, RSTART - 1) " " t " " substr(s, RSTART + RLENGTH)
        }
        gsub(/%-?[0-9.*]*(ll|l|z)?[a-z][A-Za-z0-9_]*/, " ", s)
        while (match(s, /[A-Za-z0-9_]+/)) {
            t = substr(s, RSTART, RLENGTH)
            s = substr(s, RSTART + RLENGTH)
            if (t !~ /^_[a-z]/ || t ~ /^_(ae|aether)_/ || t ~ /^_(ae|aether)$/) continue
            if (t ~ /^_(ctx|builder|tuple|tuple_unknown|closure_env_|closure_fn_|quote_build_|message_id|reply_slot|param_|w|len|aeo_|new|unchecked|exit|dummy|sum|enum)$/) continue
            print FILENAME ":" FNR ": " t
        }
    }
    FNR == 1 { comment = 0 }
    {
        n = length($0); str = 0; buf = ""
        for (i = 1; i <= n; i++) {
            c = substr($0, i, 1); two = substr($0, i, 2)
            if (comment) { if (two == "*/") { comment = 0; i++ } }
            else if (str) {
                if (c == "\\") { buf = buf two; i++ }
                else if (c == "\"") { str = 0; report(buf); buf = "" }
                else buf = buf c
            }
            else if (two == "/*") { comment = 1; i++ }
            else if (two == "//") break
            else if (c == "\047") { i++; if (substr($0, i, 1) == "\\") i++; i++ }
            else if (c == "\"") str = 1
        }
    }' "$@"
}

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# The scan sees what it is for, and only that.
cat > "$TMP/probe.c" <<'C'
/* "_comment" */ f(out, "{ int _bad = 1;\n_worse%d", n); // "_late"
f(out, "%s_len _ae_ok _aether_ok a_b _ctx", '"', "_Upper");
f(out, "%s_glued%d", sep, i);
C
got=$(names "$TMP/probe.c" | sed 's/.*: //' | tr '\n' ' ')
if [ "$got" != "_bad _worse _glued " ]; then
    echo "  [FAIL] $NAME: the scan of the probe found '$got', not '_bad _worse _glued '"
    exit 1
fi

cd "$ROOT/compiler/codegen" || exit 1
names codegen_expr.c codegen_stmt.c codegen_func.c codegen_actor.c > "$TMP/found"
if [ -s "$TMP/found" ]; then
    echo "  [FAIL] $NAME: name these _ae_..., so no variable of a program has their name:"
    sed 's/^/    /' "$TMP/found" | head -20
    exit 1
fi
echo "  [PASS] $NAME"
