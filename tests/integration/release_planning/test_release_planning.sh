#!/usr/bin/env bash
# Exercise the actual release steps against local repositories. No API or network.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
wf="$root/.github/workflows/release.yml"
mirror="$root/.github/workflows/emitted-c-mirror.yml"

fail() { echo "[FAIL] release planning: $*" >&2; exit 1; }
# A whole-workflow lock serialized all subsequent merges behind packaging.
if grep -q '^concurrency:' "$wf"; then fail 'packaging still blocks new bumps'; fi
for group in release-plan release; do
    grep -A2 "^      group: $group\$" "$wf" | grep -q '^      queue: max$' ||
        fail "pushes can still replace each other in $group"
done
grep -q "success() && steps.latest.outputs.latest == 'true'" "$wf" ||
    fail 'a late build could roll back the website'
[ "$(grep -c "needs.tag.result != 'cancelled' && needs.tag.outputs.tag != ''" "$wf")" = 4 ] ||
    fail 'a bump error after tagging would strand the pushed tag'
# The FreeBSD leg is off. A job that waits for it would never run.
if grep -A3 '^  build-freebsd:' "$wf" | grep -q '^    if: false$' &&
    grep -E '^    needs: .*build-freebsd|needs\.build-freebsd' "$wf"; then
    fail 'a release waits for the FreeBSD leg, which is off'
fi

# Intel reached the 45-minute limit in two consecutive releases. Allow
# another 15 minutes for slow runners, including ABI checks and packaging.
awk '
    /^  [a-zA-Z0-9_-]+:/ { build = ($1 == "build:") }
    build && $1 == "timeout-minutes:" && $3 == "matrix.timeout" { uses_matrix = 1 }
    build && $1 == "target:" { intel = ($2 == "macos-x86_64") }
    build && intel && $1 == "timeout:" { minutes = $2; intel = 0 }
    END { exit !(uses_matrix && minutes ~ /^[0-9]+$/ && minutes + 0 >= 60) }
' "$wf" || fail 'Intel macOS needs a full hour for the release build and tests'

# The actual release job runs on Ubuntu and uses GNU sed.
if ! sed --version 2>/dev/null | grep -q GNU || ! command -v git >/dev/null ||
   ! python3 --version >/dev/null 2>&1; then
    echo '[SKIP] local release simulation needs git, GNU sed and python3'
    exit 0
fi
tmp=$(mktemp -d)
tmp=$(cd "$tmp" && pwd)
trap 'rm -rf "$tmp"' EXIT
export RUNNER_TEMP="$tmp" GITHUB_STEP_SUMMARY="$tmp/summary" GITHUB_WORKSPACE="$tmp"
export GIT_ALLOW_PROTOCOL=file GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null
export GIT_AUTHOR_NAME=fixture GIT_AUTHOR_EMAIL=test@example.invalid
export GIT_COMMITTER_NAME="$GIT_AUTHOR_NAME" GIT_COMMITTER_EMAIL="$GIT_AUTHOR_EMAIL"

extract() {
    awk -v name="$2" '
        $0=="    - name: " name {step=1}
        step && /^      run: \|$/ {body=1; next}
        body && NF && substr($0,1,8)!="        " {exit}
        body {print substr($0,9)}
    ' "$1" > "$3"
    [ -s "$3" ] || fail "missing step $2"
}
extract "$wf" 'Tag the release commit if needed' "$tmp/tag"
extract "$wf" 'Decide whether to open or refresh a bump' "$tmp/decide"
extract "$wf" 'Create release PR' "$tmp/bump"
extract "$mirror" 'Commit and tag the corpus in the mirror' "$tmp/publish"
# Redirect the mirror clone to a second file-only repository.
sed -i 's|^url=.*|url="$RUNNER_TEMP/emitted.git"|' "$tmp/publish"

cd "$tmp"
mkdir -p bin wf/.github/scripts
cp "$root/.github/scripts/release_is_latest.sh" wf/.github/scripts/
cat >bin/gh <<'SH'
#!/bin/sh
case "$*" in
    "pr list "*)
        [ -z "$FAIL_LOOKUP" ] || exit 7
        case "$*" in *"--state all"*) echo "${PR_STATE:-OPEN}";; esac ;;
    "pr create "*) printf '%s\n' "$*" | head -1 >> "$RUNNER_TEMP/prs" ;;
    *) exit 2 ;;
esac
SH
chmod +x bin/gh
export PATH="$tmp/bin:$PATH"
git init -q --bare -b main origin.git
git init -q -b main source
cd source
git remote add origin "$tmp/origin.git"
mkdir -p tests/scripts new_changelogs
cp "$root/tests/scripts/collect_changelogs.py" tests/scripts/
echo 0.9.0 > VERSION
printf '## [current]\n\n## [0.8.0]\n' > CHANGELOG.md
git add .
git commit -qm 'chore: release 0.9.0'
release=$(git rev-parse HEAD)
echo '- First change' > new_changelogs/20261224T120000Z-added-first.md
git add .
git commit -qm first
first=$(git rev-parse HEAD)
git push -q origin main

step() {
    export GITHUB_OUTPUT="$tmp/$1.out"
    : > "$GITHUB_OUTPUT"
    bash -e "$tmp/$1"
}
# A newer event may start first. Its tag must point at the version commit.
step tag
[ "$(git rev-parse v0.9.0)" = "$release" ] || fail 'tagged a later change'
grep -qx 'tag=v0.9.0' "$tmp/tag.out" || fail 'missing build output'
if (export FAIL_LOOKUP=yes; step decide); then fail 'ignored a PR lookup failure'; fi
step decide
grep -qx action=bump "$tmp/decide.out" || fail 'lost the first bump'
export VERSION=0.10.0 ACTION=bump
step bump
grep -q 'chore: release 0.10.0' "$tmp/prs" || fail 'no bump PR'
git checkout -q main
git branch -D release/v0.10.0 >/dev/null
echo '- Second change' > new_changelogs/20261224T120001Z-added-second.md
git add .
git commit -qm second
git push -q origin main
step tag
[ ! -s "$tmp/tag.out" ] || fail 'rebuilt the same tag'
step decide
grep -qx action=refresh "$tmp/decide.out" || fail 'lost the second merge'
export ACTION=refresh
step bump
[ "$(wc -l < "$tmp/prs")" -eq 1 ] || fail 'duplicate PR'
git show origin/release/v0.10.0:CHANGELOG.md > "$tmp/changes"
grep -q 'First change' "$tmp/changes" && grep -q 'Second change' "$tmp/changes" ||
    fail 'refresh lost changelog entries'
git checkout -q --detach "$first"
step decide
grep -qx action=skip "$tmp/decide.out" || fail 'stale event would undo refresh'
# Recover an abandoned branch without deleting it before validation.
export PR_STATE=CLOSED
step decide
lease=$(git rev-parse origin/release/v0.10.0)
grep -qx "stale=$lease" "$tmp/decide.out" || fail 'missing lease'
git ls-remote --exit-code origin refs/heads/release/v0.10.0 >/dev/null ||
    fail 'deleted a branch during planning'
unset PR_STATE
git checkout -q --detach "$release"
step decide
[ ! -s "$tmp/decide.out" ] || fail 'recursive bump'
git push -q origin origin/release/v0.10.0:main
git checkout -q --detach "$first"
step decide
[ ! -s "$tmp/decide.out" ] || fail 'started a bump for an obsolete version'

# A backfilled mirror tag must never replace a newer corpus on main.
cd "$tmp"
git init -q --bare -b main emitted.git
mkdir corpus
export TOKEN=unused
for v in v0.10.0 v0.9.0; do
    echo "source: https://github.com/aether-lang-dev/aether at abc123 $v" > corpus/PROVENANCE
    TAG="$v" bash -e publish
    mv mirror "mirror-$v"
done
git --git-dir=emitted.git rev-parse --verify refs/tags/v0.9.0 >/dev/null
[ "$(git --git-dir=emitted.git rev-parse main)" = "$(git --git-dir=emitted.git rev-parse 'v0.10.0^{}')" ] ||
    fail 'older mirror replaced newer main'
echo '[PASS] release planning, refresh, tag selection and mirror order'
