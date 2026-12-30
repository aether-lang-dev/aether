#!/bin/sh
# .github/scripts/macos_tested.sh decides whether main skips its macOS jobs
# (#3598), so a wrong yes would leave a commit untested there. The key moves
# with any file but the release's, and only a pull request's run of ci.yml
# from this repository counts.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
ask="$ROOT/.github/scripts/macos_tested.sh"
command -v git >/dev/null 2>&1 || { echo "  [SKIP] macos_tested_key: git not found"; exit 0; }

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
fail=0
want() {  # got, wanted, what
    [ "$1" = "$2" ] && return 0
    echo "  [FAIL] macos_tested_key: $3 (got '$1', want '$2')"
    fail=1
}

mkdir -p "$tmp/repo/new_changelogs" "$tmp/bin"
cd "$tmp/repo" || exit 1
git init -q . && git config user.email t@example.com && git config user.name t &&
    git config commit.gpgsign false && git config core.autocrlf false && git config core.hooksPath /dev/null
key() { git add -A && git commit -q -m step && sh "$ask" key; }
echo 1 > VERSION; echo a > CHANGELOG.md; echo f > new_changelogs/a.md; echo code > a.c; echo v > SUBVERSION
one=$(key)
[ "${#one}" = 40 ] || { echo "  [FAIL] macos_tested_key: no key ('$one')"; exit 1; }
echo 2 > VERSION; echo b > CHANGELOG.md; rm new_changelogs/a.md
want "$(key)" "$one" "a release's version bump moved the key"
echo w > SUBVERSION
two=$(key)
[ "$two" != "$one" ] || { echo "  [FAIL] macos_tested_key: a changed file did not move the key"; fail=1; }
git mv a.c b.c
three=$(key)
[ "$three" != "$two" ] || { echo "  [FAIL] macos_tested_key: a renamed file did not move the key"; fail=1; }

# A gh that answers for one artifact and one run, from the environment, through
# the script's own filters.
if ! command -v jq >/dev/null 2>&1; then
    [ "$fail" = 0 ] && echo "  [PASS] macos_tested_key: the key follows the files (no jq: the lookup is not checked)"
    exit $fail
fi
cat > "$tmp/bin/gh" <<'GH'
#!/bin/sh
[ -z "$GH_DOWN" ] || exit 1
case "$2" in
    */artifacts*) doc="{\"artifacts\":[{\"expired\":$EXPIRED,\"workflow_run\":{\"id\":7,\"repository_id\":1,\"head_repository_id\":$HEAD}}]}" ;;
    *) doc="{\"event\":\"$EVENT\",\"path\":\"$WF\",\"html_url\":\"the-run\"}" ;;
esac
printf '%s' "$doc" | jq -r "$4"
GH
chmod +x "$tmp/bin/gh"
check() {  # expired, head repository, event, workflow
    EXPIRED=$1 HEAD=$2 EVENT=$3 WF=$4 GH_DOWN=${5:-} GITHUB_REPOSITORY=o/r PATH="$tmp/bin:$PATH" \
        sh "$ask" check "$one" | tr -d '\r'
}
ci=.github/workflows/ci.yml
want "$(check false 1 pull_request $ci)" the-run "a passed pull request's run was not found"
want "$(check true 1 pull_request $ci)" "" "an expired artifact counted"
want "$(check false 2 pull_request $ci)" "" "a fork's run counted"
want "$(check false 1 push $ci)" "" "a push's run counted"
want "$(check false 1 pull_request .github/workflows/other.yml)" "" "another workflow's run counted"
want "$(check false 1 pull_request $ci down 2>/dev/null)" "" "an API that does not answer counted as a yes"

[ "$fail" = 0 ] && echo "  [PASS] macos_tested_key: only this repository's pull request run of the same files lets main skip macOS"
exit $fail
