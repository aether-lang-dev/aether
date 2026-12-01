#!/bin/sh
# Whether a release about to be published is GitHub's "Latest" (#3917):
# prints `true` when its version is at least every published one, `false`
# otherwise.
#
# The publish step used to pass make_latest: true, so the release published
# last took "Latest" whatever its version: a rerun of the 0.957.0 run,
# published after 0.958.0, made 0.957.0 latest, and get.sh, which follows
# /releases/latest, installed it.
#
#   release_is_latest.sh <version> <list>
#
# <version> is the release's version (0.958.0, or a tag, v0.958.0). <list>
# is a file of the published releases' tags, one per line, drafts and
# pre-releases left out (gh release list --exclude-drafts
# --exclude-pre-releases). A line that is no version (x.y.z, with or
# without a leading v) is not a release this workflow made, and is skipped.
# An empty list (no release yet) makes the release latest.
#
# Versions compare part by part as numbers: 0.958.0 is newer than 0.96.0,
# which a text sort orders the other way.
#
# A list that cannot be read is an error (exit 2), never a guess: `true`
# could move "Latest" back to an older release, and `false` could leave the
# newest one unmarked. The publish step fails before it creates the release.
set -u

version="${1:-}"
list="${2:-}"
if [ -z "$version" ] || [ -z "$list" ]; then
    echo "usage: release_is_latest.sh <version> <list>" >&2
    exit 2
fi
if [ ! -f "$list" ] || [ ! -r "$list" ]; then
    echo "release_is_latest.sh: cannot read the list of published releases, $list" >&2
    exit 2
fi
version="${version#v}"
case "$version" in
    *[!0-9.]* | .* | *. | *..* | "")
        echo "release_is_latest.sh: '$1' is not a version (x.y.z)" >&2
        exit 2 ;;
esac

awk -v v="$version" '
    # cmp(a, b): -1, 0 or 1 as version a is older than, the same as, or
    # newer than b, part by part as numbers; a missing part is 0.
    function cmp(a, b,   pa, pb, na, nb, n, i, x, y) {
        na = split(a, pa, "."); nb = split(b, pb, ".")
        n = na > nb ? na : nb
        for (i = 1; i <= n; i++) {
            x = (i <= na) ? pa[i] + 0 : 0
            y = (i <= nb) ? pb[i] + 0 : 0
            if (x != y) return x < y ? -1 : 1
        }
        return 0
    }
    {
        t = $0
        sub(/^[ \t]+/, "", t); sub(/[ \t\r]+$/, "", t); sub(/^v/, "", t)
        if (t !~ /^[0-9]+(\.[0-9]+)*$/) next
        if (cmp(v, t) < 0) { newer = 1 }
    }
    END { print newer ? "false" : "true" }' "$list"
