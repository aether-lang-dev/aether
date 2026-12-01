#!/bin/sh
# #3917: a release is GitHub's "Latest" only when its version is the highest
# published one. The publish step passed make_latest: true, so a rerun of the
# 0.957.0 run, published after 0.958.0, took "Latest" from it, and get.sh
# installed 0.957.0.
#
# Pinned:
#   1. .github/scripts/release_is_latest.sh: 0.957.0 against a published
#      0.958.0 is not latest; 0.958.0 against 0.96.0 is (part by part as
#      numbers, which a text sort gets wrong), and 0.96.0 against 0.958.0 is
#      not; the same version, an empty list and a list of only other tags
#      make it latest; a missing list is an error that prints nothing, never
#      a guess;
#   2. release.yml's publish job reads the script from the workflow's own
#      commit (the job checks out the release's tag, which can predate it),
#      lists the published releases without drafts and pre-releases, and
#      passes the script's answer as make_latest, never a fixed true.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LATEST="$ROOT/.github/scripts/release_is_latest.sh"
WF="$ROOT/.github/workflows/release.yml"
NAME=release_latest_version

[ -f "$LATEST" ] || { echo "  [FAIL] $NAME: .github/scripts/release_is_latest.sh is missing"; exit 1; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fails=0

# case_ <name> <version> <want> <list lines...>: the script prints <want>.
case_() {
    name="$1"; version="$2"; want="$3"; shift 3
    : > "$TMP/list"
    for t in "$@"; do printf '%s\n' "$t" >> "$TMP/list"; done
    got=$(sh "$LATEST" "$version" "$TMP/list" 2>"$TMP/err"); rc=$?
    if [ "$rc" != 0 ] || [ "$got" != "$want" ]; then
        echo "  [FAIL] $NAME: $name: printed '$got' (exit $rc), expected '$want'"
        sed 's/^/        /' "$TMP/err"
        fails=$((fails + 1))
    fi
}

case_ "0.957.0 after 0.958.0"   0.957.0 false v0.958.0 v0.957.0 v0.955.0
case_ "0.958.0 over 0.96.0"     0.958.0 true  v0.96.0 v0.957.0
case_ "0.96.0 under 0.958.0"    0.96.0  false v0.958.0
case_ "a tag as the version"    v0.958.0 true v0.957.0
case_ "the same version again"  0.958.0 true  v0.958.0 v0.957.0
case_ "a newer major"           0.999.9 false v1.0.0
case_ "a newer patch"           0.958.0 false v0.958.1
case_ "no release yet"          0.1.0   true
case_ "only other tags"         0.958.0 true  nightly "  " v0.959.0-rc1
case_ "CRLF lines"              0.957.0 false "v0.958.0$(printf '\r')"

# A missing list is an error with no answer printed.
got=$(sh "$LATEST" 0.958.0 "$TMP/no-such-list" 2>"$TMP/err"); rc=$?
if [ "$rc" = 0 ] || [ -n "$got" ]; then
    echo "  [FAIL] $NAME: a missing list printed '$got' (exit $rc), expected an error and nothing"
    fails=$((fails + 1))
fi
got=$(sh "$LATEST" 0.958.0 2>"$TMP/err"); rc=$?
if [ "$rc" = 0 ] || [ -n "$got" ]; then
    echo "  [FAIL] $NAME: no list argument printed '$got' (exit $rc), expected an error and nothing"
    fails=$((fails + 1))
fi
got=$(sh "$LATEST" "main" "$TMP/list" 2>"$TMP/err"); rc=$?
if [ "$rc" = 0 ] || [ -n "$got" ]; then
    echo "  [FAIL] $NAME: a version 'main' printed '$got' (exit $rc), expected an error and nothing"
    fails=$((fails + 1))
fi

# The workflow: the publish job asks the script, read from its own commit.
if [ -f "$WF" ]; then
    PUBLISH="$(awk '
        $0 == "  publish:" { on = 1; print; next }
        on && /^  [A-Za-z0-9_-]+:[[:space:]]*$/ { exit }
        on { print }' "$WF")"
    if printf '%s\n' "$PUBLISH" | grep -q "make_latest: true"; then
        echo "  [FAIL] $NAME: the publish job still passes make_latest: true"
        fails=$((fails + 1))
    fi
    printf '%s\n' "$PUBLISH" | grep -q 'make_latest: \${{ steps.latest.outputs.latest }}' || {
        echo "  [FAIL] $NAME: the publish job does not pass the script's answer as make_latest"
        fails=$((fails + 1)); }
    printf '%s\n' "$PUBLISH" | grep -q 'git show "\$WF_SHA:.github/scripts/release_is_latest.sh"' || {
        echo "  [FAIL] $NAME: the publish job does not read release_is_latest.sh from the workflow's commit"
        fails=$((fails + 1)); }
    printf '%s\n' "$PUBLISH" | grep -q "gh release list --exclude-drafts --exclude-pre-releases" || {
        echo "  [FAIL] $NAME: the publish job does not list the published releases"
        fails=$((fails + 1)); }
    latest_at=$(printf '%s\n' "$PUBLISH" | grep -n "id: latest" | cut -d: -f1)
    create_at=$(printf '%s\n' "$PUBLISH" | grep -n "name: Create GitHub Release" | cut -d: -f1)
    if [ -z "$latest_at" ] || [ -z "$create_at" ] || [ "$latest_at" -gt "$create_at" ]; then
        echo "  [FAIL] $NAME: the publish job does not decide \"Latest\" before creating the release"
        fails=$((fails + 1))
    fi
fi

[ "$fails" = 0 ] || exit 1
echo "  [PASS] $NAME: a release is latest only when no published release is newer"
exit 0
