- **`ae add` takes a full commit id as the version**, for a package whose
  repository has no tags: `ae add github.com/acme/widget@<40 hex digits>`.
  The commit's archive is fetched, and the tree's hash is pinned as a tag's is
  (`docs/package-fetching.md`).
