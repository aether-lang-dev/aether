#!/bin/sh
# Regression (#4269): a program is stored in the build cache only under a key
# that names what it was built from.
#
# 1. Two builds of one source at once, with other AETHER_LIB_DIRs, wrote one
#    dependency manifest between them. One stored its program under the
#    other's dependencies, and an edit to its own module was then a cache hit
#    on the program from before the edit.
# 2. A module edited after aetherc read it: the key was made from the edited
#    file and the program from the one before.
# 3. A C file edited after the key was made and before the C compiler read
#    it: the program holds the edit and the key does not.
# 4. Module flags of a package removed since stopped a source from ever being
#    cached again.
# 5. Windows: another process with the new list open when it is moved to its
#    slot, as a virus scanner has it for a moment, lost the list, and the
#    next build missed.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then
    echo "  [SKIP] cache_own_manifest: ae not built"
    exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
# A toolchain of its own: an archive that another test builds in build/contrib
# moves the key (tests/lib/own_toolchain.sh).
. "$ROOT/tests/lib/own_toolchain.sh"
own_toolchain "$TMP/tree" || { echo "  [FAIL] cache_own_manifest: could not copy the toolchain"; exit 1; }
fail=0
AETHER_CACHE_DIR="$TMP/cache"
export AETHER_CACHE_DIR
unset AETHER_LIB_DIR

bad() { echo "  [FAIL] cache_own_manifest: $1"; fail=1; }
ok() { echo "  [PASS] cache_own_manifest: $1"; }
out() { "$1" 2>&1 | tr -d '\r'; }
value_is() { printf 'exports ( value )\nvalue() -> int { return %s }\n' "$2" > "$1"; }

# --- 1. two builds at once ---
mkdir -p "$TMP/p1/a/thing" "$TMP/p1/b/thing"
cd "$TMP/p1" || exit 1
value_is b/thing/module.ae 100
stale=0
for k in 1 2 3 4 5 6; do
    value_is a/thing/module.ae 1
    printf 'import thing\n// round %s\nmain() { println("${thing.value()}") }\n' "$k" > "r$k.ae"
    AETHER_LIB_DIR="$TMP/p1/a" "$AE" build "r$k.ae" -o "./a$k" >a.log 2>&1 &
    AETHER_LIB_DIR="$TMP/p1/b" "$AE" build "r$k.ae" -o "./b$k" >b.log 2>&1 &
    wait
    if [ "$(out "./a$k") $(out "./b$k")" != "1 100" ]; then
        bad "two builds at once printed '$(out "./a$k")' and '$(out "./b$k")', expected 1 and 100"
        cat a.log b.log | sed 's/^/        /' | head -10
        break
    fi
    value_is a/thing/module.ae 2
    AETHER_LIB_DIR="$TMP/p1/a" "$AE" build "r$k.ae" -o "./c$k" >c.log 2>&1
    [ "$(out "./c$k")" = "2" ] || stale=$((stale + 1))
done
if [ "$stale" -ne 0 ]; then
    bad "after two builds at once, an edited module was served from the cache in $stale of 6 rounds"
else
    ok "two builds of one source at once keep their dependencies apart"
fi

# Each has its own list, so building one does not make the other miss.
for d in a b; do AETHER_LIB_DIR="$TMP/p1/$d" "$AE" build r6.ae -o ./d6 >/dev/null 2>&1; done
hits=0
for d in a b a b; do
    AETHER_LIB_DIR="$TMP/p1/$d" "$AE" build r6.ae -o ./d6 2>&1 | grep -q "cache hit" && hits=$((hits + 1))
done
if [ "$hits" -ne 4 ]; then
    bad "taking turns between two AETHER_LIB_DIRs hit the cache $hits times of 4"
else
    ok "taking turns between two AETHER_LIB_DIRs hits the cache"
fi

# --- 2. a module edited while aetherc runs ---
# The module is long enough for aetherc to be at work when an edit lands, and
# the edits land at several moments. One that lands before or after aetherc's
# part of the build says nothing, and passes.
mkdir -p "$TMP/p2/big"
cd "$TMP/p2" || exit 1
long_module() {
    value_is "$1" "$2"
    awk 'BEGIN { for (i = 0; i < 9000; i++)
        printf "f%d(a: int) -> int {\n    b = a * %d\n    return b - a\n}\n", i, i }' >> "$1"
}
long_module one.txt 1
long_module two.txt 2
stale=0
for w in 0.2 0.35 0.5 0.7; do
    cp one.txt big/module.ae
    printf 'import big\n// wait %s\nmain() { println("${big.value()}") }\n' "$w" > main.ae
    "$AE" build main.ae -o ./x1 >/dev/null 2>&1 &
    sleep "$w" 2>/dev/null || sleep 1
    cp two.txt big/module.ae
    wait
    "$AE" build main.ae -o ./x2 >/dev/null 2>&1
    [ "$(out ./x2)" = "2" ] || stale=$((stale + 1))
done
if [ "$stale" -ne 0 ]; then
    bad "a module edited during a build was served as it had been, $stale times of 4"
else
    ok "a module edited during a build is built again"
fi

# --- 3. a C file edited before the C compiler reads it ---
# The C compiler is a script that makes the edit itself, once.
mkdir -p "$TMP/p3"
cd "$TMP/p3" || exit 1
real_cc=""
for c in gcc clang cc; do command -v "$c" >/dev/null 2>&1 && { real_cc=$c; break; }; done
if [ -z "$real_cc" ]; then
    echo "  [SKIP] cache_own_manifest: no C compiler on PATH for the C file edit"
else
    printf 'extern part() -> int\nmain() { println("${part()}") }\n' > main.ae
    echo 'int part(void) { return 1; }' > part.c
    cat > cc.sh <<EOF
#!/bin/sh
case "\$*" in
    *part.c*) if [ -f edit ]; then rm -f edit; echo 'int part(void) { return 2; }' > part.c; fi ;;
esac
exec $real_cc "\$@"
EOF
    chmod +x cc.sh
    : > edit
    AE_CC="sh cc.sh" "$AE" build main.ae --extra part.c -o ./y1 >y1.log 2>&1
    first=$(out ./y1)
    echo 'int part(void) { return 1; }' > part.c
    AE_CC="sh cc.sh" "$AE" build main.ae --extra part.c -o ./y2 >y2.log 2>&1
    second=$(out ./y2)
    AE_CC="sh cc.sh" "$AE" build main.ae --extra part.c -o ./y3 >y3.log 2>&1
    if [ "$first" != "2" ] || [ -f edit ]; then
        bad "the C compiler script did not make its edit (printed '$first')"
        sed 's/^/        /' y1.log | head -10
    elif [ "$second" != "1" ]; then
        bad "a C file put back after an edit during the build was served as edited ('$second')"
    elif ! grep -q "cache hit" y3.log; then
        bad "the build after it was not cached"
    else
        ok "a C file edited during a build is not stored under its old key"
    fi
fi

# --- 4. flags of a package that is gone ---
# Not on Windows, where an MSYS2 pkg-config does not take this package's
# directory from a native ae (as in module_build_flags).
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) have_pkg=0 ;;
    *) have_pkg=1; command -v pkg-config >/dev/null 2>&1 || have_pkg=0 ;;
esac
if [ "$have_pkg" = 1 ]; then
    mkdir -p "$TMP/p4/pc" "$TMP/p4/lib/pk"
    cd "$TMP/p4" || exit 1
    printf 'Name: aecachepk\nDescription: x\nVersion: 1\nCflags: -DAECACHEPK\nLibs:\n' > pc/aecachepk.pc
    printf '@pkg_config("aecachepk")\nexports ( v )\nv() -> int { return 5 }\n' > lib/pk/module.ae
    printf 'import pk\nmain() { println("${pk.v()}") }\n' > main.ae
    PKG_CONFIG_PATH="$TMP/p4/pc" "$AE" build main.ae -o ./z1 >z1.log 2>&1
    if [ "$(out ./z1)" != "5" ]; then
        bad "the program with a @pkg_config module did not build"
        sed 's/^/        /' z1.log | head -10
    else
        rm -f pc/aecachepk.pc
        printf 'exports ( v )\nv() -> int { return 6 }\n' > lib/pk/module.ae
        "$AE" build main.ae -o ./z2 >z2.log 2>&1
        "$AE" build main.ae -o ./z3 >z3.log 2>&1
        if [ "$(out ./z3)" != "6" ] || ! grep -q "cache hit" z3.log; then
            bad "a source whose @pkg_config is gone is not cached again (printed '$(out ./z3)')"
        else
            ok "a source whose @pkg_config is gone is cached again"
        fi
    fi
else
    echo "  [SKIP] cache_own_manifest: no pkg-config to ask here, the removed package is not tried"
fi

# --- 5. the new list held open while it is moved (Windows) ---
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) windows=1 ;;
    *) windows=0 ;;
esac
if [ "$windows" = 1 ] && [ -n "$real_cc" ]; then
    mkdir -p "$TMP/p5"
    cd "$TMP/p5" || exit 1
    # hold <dir> <program>: opens the list aetherc writes in <dir>, sharing
    # reads and writes but not deletes, until 300 ms after <program> is there.
    cat > hold.c <<'EOF'
#include <windows.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char** argv) {
    char at[1024];
    HANDLE list = INVALID_HANDLE_VALUE;
    DWORD start = GetTickCount();
    if (argc < 3) return 2;
    while (list == INVALID_HANDLE_VALUE && GetTickCount() - start < 60000) {
        WIN32_FIND_DATAA d;
        snprintf(at, sizeof at, "%s/*.deps.tmp.*", argv[1]);
        HANDLE f = FindFirstFileA(at, &d);
        if (f == INVALID_HANDLE_VALUE) { Sleep(1); continue; }
        do {
            if (strstr(d.cFileName, ".flags")) continue;
            snprintf(at, sizeof at, "%s/%s", argv[1], d.cFileName);
            list = CreateFileA(at, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, 0, NULL);
        } while (list == INVALID_HANDLE_VALUE && FindNextFileA(f, &d));
        FindClose(f);
    }
    if (list == INVALID_HANDLE_VALUE) return 1;
    while (GetFileAttributesA(argv[2]) == INVALID_FILE_ATTRIBUTES &&
           GetTickCount() - start < 120000) Sleep(1);
    Sleep(300);
    CloseHandle(list);
    return 0;
}
EOF
    printf 'main() { println("held") }\n' > main.ae
    if ! "$real_cc" hold.c -o hold.exe >hold.log 2>&1; then
        bad "the program that holds the list did not compile"
        head -5 hold.log | sed 's/^/        /'
    else
        AETHER_CACHE_DIR="$(cygpath -m "$TMP/p5")/cache"
        mkdir -p cache
        ./hold.exe "$AETHER_CACHE_DIR" h1.exe &
        holder=$!
        "$AE" build -v main.ae -o ./h1 >h1.log 2>&1
        wait "$holder" && held=1 || held=0
        "$AE" build -v main.ae -o ./h2 >h2.log 2>&1
        if [ "$held" = 0 ]; then
            bad "the list of the first build was never held"
        elif ! grep -q "cache hit" h2.log; then
            bad "a list held open while it was moved was lost: the next build missed"
            grep -E '^\[cache\]|^warning' h1.log h2.log | sed 's/^/        /'
        else
            ok "a list another process has open for a moment still reaches its slot"
        fi
        AETHER_CACHE_DIR="$TMP/cache"
    fi
fi

# A build leaves no manifest of its own behind, whether it worked or not.
cd "$TMP/p3" || exit 1
printf 'main() { nothing_here() }\n' > broken.ae
"$AE" build broken.ae -o ./no >/dev/null 2>&1
left=$(ls "$AETHER_CACHE_DIR" | grep '\.deps\.tmp\.' | head -3)
if [ -n "$left" ]; then
    bad "builds left manifests behind: $left"
else
    ok "no build leaves its manifest behind"
fi

exit $fail
