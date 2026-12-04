# Release checksums, signatures and provenance

Every release since #3752 publishes, beside its archives:

- **`SHA256SUMS`**: the sha256 of every asset, one line each, in the format
  `sha256sum` writes (`<64 hex digits>  <name>`).
- **`SHA256SUMS.sigstore.json`**: a keyless [cosign](https://docs.sigstore.dev/)
  signature of `SHA256SUMS`. The release workflow signs with its GitHub OIDC
  token: Fulcio issues a short-lived certificate naming the workflow
  (`https://github.com/aether-lang-dev/aether/.github/workflows/release.yml@refs/heads/main`,
  or `@refs/tags/vX.Y.Z` for a tag pushed by hand), and the signature is
  recorded in the Rekor transparency log. No signing key exists, so none can
  leak; the bundle holds the certificate and the log entry.
- **A build provenance attestation** for every asset
  ([actions/attest-build-provenance](https://github.com/actions/attest-build-provenance)),
  stored by GitHub and checked with `gh attestation verify`. It records the
  workflow, commit and run that built the file (SLSA provenance).

The `sign` job in `.github/workflows/release.yml` writes and signs
`SHA256SUMS` from the artifacts the build jobs made, and attests each file it
lists. It alone holds `id-token: write` and `attestations: write`, and cannot
write the repository; the `publish` job, which can, holds no OIDC token. Before
uploading, `publish` checks every asset against `SHA256SUMS` and that the file
lists every asset, so what is published is what was signed. A release is
published with all three or not at all.

## The second signature: ML-DSA-87

cosign's certificate is ECDSA P-256, a 256-bit elliptic curve. A second,
independent signature rests on no curve at all: **`SHA256SUMS.mldsa87.sig`**,
ML-DSA-87 (FIPS 204, the signature CNSA 2.0 names) over the same
`SHA256SUMS`, made by the `sign` job with OpenSSL 3.5. A forger would have to
break both.

Unlike cosign's, this one has a key. Its private half is the
`release-signing` environment's secret `RELEASE_MLDSA87_KEY`, which only
`main` may deploy to; its public half is committed at
`release-keys/aether-release-mldsa87.pub.pem`. The `sign` job checks every
signature it makes against that file, so a secret that is not its other half
fails the release rather than publishing a signature nothing can verify.

Until the key exists the job signs with cosign alone and says so in the run
summary. To make it, once, with an OpenSSL 3.5 or later:

```sh
sh scripts/release-mldsa-keygen.sh /path/outside/the/repo/mldsa87.pem
```

then put that PEM's text in `RELEASE_MLDSA87_KEY`, commit the public key it
wrote, and keep the private file offline or delete it. The script will not
replace a committed public key: every installer that pins it would stop
trusting new releases.

`scripts/verify-release-asset.sh` checks the signature when a release has one
and the local openssl has ML-DSA, says so when it cannot, and refuses one that
does not verify. get.sh and `ae version install` do not check it yet; until
they do, and until a release carries it, there is no floor for it as there is
for `SHA256SUMS` (`signed_since`).

## What the installers check

`get.sh`, `ae version install`, `ae install` and `ae upgrade` verify a release
archive before anything in it is unpacked:

1. **`SHA256SUMS`**: the archive must match its line, and the sha256 digest
   GitHub's API lists for the asset when the API can be read. `SHA256SUMS` is
   fetched from the release URL, or through the API when that fails, so the
   check still works when the API's rate limit is spent.
2. **The signature**, when `cosign` is installed (2.4 or later): it must verify
   as made by this repository's release workflow, under GitHub's token issuer
   (`https://token.actions.githubusercontent.com`).
3. **The provenance**, when `gh` is installed and logged in (`gh auth status`):
   `gh attestation verify` must accept the archive as built by
   `aether-lang-dev/aether/.github/workflows/release.yml`.

The signature and the provenance are both checked against one identity,
anchored at both ends: the release workflow run from `refs/heads/main` or from
the release's own tag, and no other ref
(`^https://github\.com/aether-lang-dev/aether/\.github/workflows/release\.yml@refs/(heads/main|tags/vX\.Y\.Z)$`).
`gh attestation verify --signer-workflow` is not used: it matches a prefix, and
so takes the workflow run from any branch or tag.

A check that fails refuses the archive, and nothing is installed (`get.sh` does
not fall back to a source build after a refusal). A tool that is missing is
said, not passed over in silence:

```
Verified aether-0.930.0-linux-x86_64.tar.gz against SHA256SUMS and the sha256 digest GitHub lists.
  The signature of SHA256SUMS was not checked: cosign is not installed.
  Its build provenance was not checked: gh is not installed.
```

Releases from before #3752 have no `SHA256SUMS`. Their archives are checked
against the sha256 digest GitHub's API lists (#3748), as before, and the
installer says that the release predates signed checksums. Every older version
still installs.

Which releases those are is fixed by the **signing floor**, 0.927.0, the first
release published by a `release.yml` with the `sign` job. A release at or above
it without `SHA256SUMS` is refused, and so is one without
`SHA256SUMS.sigstore.json` when `cosign` is installed: whether a release is
signed is never read from the release itself, so someone who can edit a release
cannot delete both files and have its archive taken on the digest, which they
can change too. The floor is written once per language, as `SIGNED_SINCE` in
`get.sh`, `AE_SIGNED_SINCE` in `tools/ae_version.c` and `signed_since` in
`scripts/verify-release-asset.sh`; `make check-tests` fails when they differ
(`tests/scripts/check_signing_floor.sh`). The `publish` job reads it from the
workflow's own commit and fails, before anything is published, a release at or
above it that the `sign` job left without either file, and a release below it,
since this workflow signs every release: a floor set too high is caught at the
next release.

The release workflow verifies the previous release the same way before its ABI
matrix runs it (`scripts/verify-release-asset.sh`, taken from the workflow's
own commit, since the release's tag can predate it), since that release runs
inside the job that builds the next one.

## Verifying by hand

You need **gh 2.74.0 or newer**: it's the first that reports an asset's
sha256 digest, and `gh attestation verify` arrived in 2.49.0. You also need
cosign for the signature. Check `gh --version` first: distribution packages
lag well behind (Debian's gh is 2.23), so install gh from
https://github.com/cli/cli#installation when yours is older.
`scripts/verify-release-asset.sh` refuses an older gh up front.

```sh
tag=v0.930.0
gh release download "$tag" --repo aether-lang-dev/aether \
    --pattern 'aether-*-linux-x86_64.tar.gz' --pattern 'SHA256SUMS*'

# The identity both must carry: the release workflow, from main or this tag
id="^https://github\\.com/aether-lang-dev/aether/\\.github/workflows/release\\.yml@refs/(heads/main|tags/$(printf '%s' "$tag" | sed 's/[.]/\\./g'))\$"

# The checksums
sha256sum -c --ignore-missing SHA256SUMS

# Their signature
cosign verify-blob --bundle SHA256SUMS.sigstore.json \
    --certificate-identity-regexp "$id" \
    --certificate-oidc-issuer https://token.actions.githubusercontent.com \
    SHA256SUMS

# The second signature, when the release has one (OpenSSL 3.5 or later)
sh scripts/verify-mldsa-signature.sh release-keys/aether-release-mldsa87.pub.pem \
    SHA256SUMS SHA256SUMS.mldsa87.sig

# The archive's build provenance
gh attestation verify aether-*-linux-x86_64.tar.gz --repo aether-lang-dev/aether \
    --cert-identity-regex "$id" \
    --cert-oidc-issuer https://token.actions.githubusercontent.com
```

Or, with gh (2.74.0 or newer) alone: `sh scripts/verify-release-asset.sh aether-lang-dev/aether
"$tag" aether-*-linux-x86_64.tar.gz`.
