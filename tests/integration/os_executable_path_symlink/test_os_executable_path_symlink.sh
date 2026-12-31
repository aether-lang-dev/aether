#!/bin/sh
# os.executable_path() resolves symlinks: a program copied into one
# directory and started through a symlink in another reports the copy's
# real path, not the link's, and not the path it was built at. Also run
# through a symlinked directory, so a resolved directory part is checked
# too. Skips on Windows, where making a symlink needs a privilege.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=os_executable_path_symlink
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) echo "  [SKIP] $NAME: symlinks need a privilege on Windows"; exit 0 ;;
esac
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
"$AE" build "$SCRIPT_DIR/whoami.ae" -o "$WORK/built" > "$WORK/build.log" 2>&1 \
    || { echo "  [FAIL] $NAME: build failed"; sed 's/^/    /' "$WORK/build.log" | head -20; exit 1; }
mkdir -p "$WORK/real/bin" "$WORK/links"
cp "$WORK/built" "$WORK/real/bin/whoami"
ln -s "$WORK/real/bin/whoami" "$WORK/links/via-link"
ln -s "$WORK/real" "$WORK/realdir-link"
want="$(cd "$WORK/real/bin" && pwd -P)/whoami"

got="$("$WORK/links/via-link")"
[ "$got" = "$want" ] || { echo "  [FAIL] $NAME: through a file symlink got [$got], want [$want]"; exit 1; }
got="$("$WORK/realdir-link/bin/whoami")"
[ "$got" = "$want" ] || { echo "  [FAIL] $NAME: through a directory symlink got [$got], want [$want]"; exit 1; }
# Started by bare name from PATH, as a shell would.
got="$(PATH="$WORK/links:$PATH" via-link)"
[ "$got" = "$want" ] || { echo "  [FAIL] $NAME: found on PATH got [$got], want [$want]"; exit 1; }
echo "  [PASS] $NAME: the copy's real path, through file and directory symlinks and from PATH"
exit 0
