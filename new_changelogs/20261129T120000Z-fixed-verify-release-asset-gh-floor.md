- **`scripts/verify-release-asset.sh` refuses a gh too old to check a
  release, and says so.** It needs gh 2.74.0, the first that reports an
  asset's sha256 digest. With an older one, such as Debian's 2.23, the
  digest came back empty and the script said the release "lists no" asset,
  blaming the release for the tool. It now names gh's version and the floor
  before checking anything. `docs/release-signing.md` gives the same minimum
  for verifying by hand, where it was missing.
