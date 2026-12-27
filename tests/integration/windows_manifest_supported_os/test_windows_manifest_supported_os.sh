#!/bin/sh
# The manifest linked into every Windows program Aether builds
# (runtime/windows/aether.manifest) names the Windows versions it supports.
# It takes the place of MinGW's default one, which does; ours did not, and
# Windows runs a program that names none as for Vista: a layered child window
# never shows, so aether-ui's overlays and toasts were invisible. It is also
# to ask for no elevation (asInvoker) and to keep the UTF-8 code page.
#
# The file is well-formed (where there is an XML reader) and holds each id
# inside the elements Windows looks in; and, with a MinGW toolchain, a program
# linked with the resource carries it, and carries only it.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
MF="$ROOT/runtime/windows/aether.manifest"
fail() { echo "  [FAIL] windows_manifest_supported_os: $1"; exit 1; }

IDS="e2011457-1546-43c5-a5fe-008deee3d3f0 35138b9a-5d96-4fbd-8e2d-a2440225f93a
4a2f28e3-53b9-4441-ba9c-d69d4a4a6e38 1f676c76-80e1-4239-95bb-83d0f6d0da78
8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a"

# has_all <file> <what>
has_all() {
    for id in $IDS; do
        LC_ALL=C grep -a -q "<supportedOS Id=\"{$id}\"/>" "$1" || fail "$2 has no supportedOS {$id}"
    done
    LC_ALL=C grep -a -q 'level="asInvoker"' "$1" || fail "$2 does not ask to run asInvoker"
    LC_ALL=C grep -a -q '>UTF-8</activeCodePage>' "$1" || fail "$2 lost the UTF-8 code page"
}
has_all "$MF" "aether.manifest"

how="the text"
if command -v python3 >/dev/null 2>&1; then
    python3 -I - "$MF" <<'PY' || fail "aether.manifest is not the XML Windows reads"
import sys
import xml.etree.ElementTree as ET
root = ET.parse(sys.argv[1]).getroot()
c = "{urn:schemas-microsoft-com:compatibility.v1}"
assert root.tag == "{urn:schemas-microsoft-com:asm.v1}assembly", root.tag
assert len(root.findall(c + "compatibility/" + c + "application/" + c + "supportedOS")) == 5
t = "{urn:schemas-microsoft-com:asm.v3}"
assert len(root.findall("/".join(t + n for n in
    ("trustInfo", "security", "requestedPrivileges", "requestedExecutionLevel")))) == 1
PY
    how="$how, the XML"
fi

cc=""; rc=""
if command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 && command -v x86_64-w64-mingw32-windres >/dev/null 2>&1; then
    cc=x86_64-w64-mingw32-gcc; rc=x86_64-w64-mingw32-windres
elif [ -n "$MSYSTEM" ] && command -v gcc >/dev/null 2>&1 && command -v windres >/dev/null 2>&1; then
    cc=gcc; rc=windres
fi
if [ -n "$cc" ]; then
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT INT TERM
    "$rc" -I "$ROOT/runtime/windows" "$ROOT/runtime/windows/aether.rc" -O coff -o "$tmp/m.o" ||
        fail "windres did not compile aether.rc"
    printf 'int main(void) { return 0; }\n' > "$tmp/p.c"
    "$cc" "$tmp/p.c" "$tmp/m.o" -o "$tmp/p.exe" || fail "a program did not link with the manifest"
    has_all "$tmp/p.exe" "a linked program"
    n="$(LC_ALL=C grep -a -o '<assembly ' "$tmp/p.exe" | wc -l | tr -d ' ')"
    [ "$n" = 1 ] || fail "a linked program carries $n manifests"
    how="$how and a linked program"
fi
echo "  [PASS] windows_manifest_supported_os: five Windows versions and asInvoker ($how)"
