- **A release takes GitHub's "Latest" only when it is the highest published
  version.** The release workflow marked every release it published latest,
  so a rerun of an older release's run that finished after a newer release
  went out took "Latest" back: v0.957.0 was marked latest over v0.958.0, and
  `get.sh`, which follows `/releases/latest`, installed 0.957.0. The publish
  step now compares the version with every published release, part by part
  as numbers (0.958.0 is newer than 0.96.0), and passes
  `make_latest: false` when a newer one is out; a list it cannot read fails
  the step before the release is created (#3917).
