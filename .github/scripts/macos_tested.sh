#!/bin/sh
# Has a pull request's run already passed the macOS jobs on these files?
#
#   macos_tested.sh key          a name for the files checked out
#   macos_tested.sh check <key>  prints the run that passed them, or nothing
#
# Why (#3598): the org has 5 macOS runners and a push asks for 8 jobs, about
# 100 minutes. A squash merge of a branch that is up to date is, file for
# file, what the pull request's run tested, and main asked for all of it
# again. Of 22 merges before 2026-12-30, 9 were that; 8 of their 9 runs on
# main ended red, 7 of them only for macOS jobs no runner ever took.
#
# The key is a hash of every file's path, mode and content, but for the three
# paths ci.yml's `paths-ignore` names: a release's version bump, merged
# meanwhile, tests nothing new. ci.yml's `macos-passed` job uploads an
# artifact of the key's name once every macOS job of a pull request's run has
# passed. Only that counts: a run of this workflow, for a pull request, from
# a branch of this repository (a fork's run can upload any name it likes).
#
# When the question cannot be answered the answer is nothing, and the jobs
# run.
set -u

case "${1:-}" in
    key)
        git ls-tree -r HEAD |
            awk -F'\t' '$2 != "VERSION" && $2 != "CHANGELOG.md" && $2 !~ /^new_changelogs\//' |
            git hash-object --stdin
        ;;
    check)
        [ -n "${2:-}" ] || exit 2
        repo="repos/${GITHUB_REPOSITORY:?}"
        runs=$(gh api "$repo/actions/artifacts?name=macos-passed-$2&per_page=20" --jq \
            '.artifacts[] | select(.expired | not) | .workflow_run
             | select(.head_repository_id == .repository_id) | .id') || exit 0
        for id in $runs; do
            gh api "$repo/actions/runs/$id" --jq \
                'select(.event == "pull_request" and .path == ".github/workflows/ci.yml") | .html_url' \
                2>/dev/null
        done | head -1
        ;;
    *)
        echo "usage: macos_tested.sh key | check <key>" >&2
        exit 2
        ;;
esac
