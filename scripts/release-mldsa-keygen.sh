#!/bin/sh
# Make the ML-DSA-87 key for Aether's second release signature, once:
#
#   sh scripts/release-mldsa-keygen.sh PRIVATE_KEY_OUT
#
# Writes the private key to PRIVATE_KEY_OUT (mode 600; keep it off the
# repository and out of shell history) and the public key to
# release-keys/aether-release-mldsa87.pub.pem. Then:
#
#   1. Put the private key's whole PEM text in the `release-signing`
#      environment's secret RELEASE_MLDSA87_KEY (Settings -> Environments;
#      allow only `main` to deploy to it), and delete PRIVATE_KEY_OUT, or
#      keep it offline as the one backup.
#   2. Commit the public key. release.yml signs every release from then on
#      and checks the signature against that file.
#
# Needs an openssl with ML-DSA (3.5 or later). Without one locally:
#   podman run --rm -v "$PWD":/w -w /w <an OpenSSL 3.5 image> sh scripts/release-mldsa-keygen.sh key.pem

set -eu
[ $# -eq 1 ] || { echo "usage: $0 PRIVATE_KEY_OUT" >&2; exit 2; }
out="$1"
root="$(cd "$(dirname "$0")/.." && pwd)"
pub="$root/release-keys/aether-release-mldsa87.pub.pem"
openssl list -signature-algorithms 2>/dev/null | grep -q 'ML-DSA-87' ||
    { echo "$(openssl version 2>/dev/null || echo openssl) has no ML-DSA-87: OpenSSL 3.5 or later is needed" >&2; exit 1; }
[ ! -e "$out" ] || { echo "$out exists; not overwriting a key" >&2; exit 1; }
[ ! -e "$pub" ] || { echo "$pub exists: a release key is already committed. Replacing it means every installer that pinned it stops trusting new releases; remove it by hand if that is meant." >&2; exit 1; }
umask 077
openssl genpkey -algorithm ML-DSA-87 -out "$out"
mkdir -p "$(dirname "$pub")"
umask 022
openssl pkey -in "$out" -pubout -out "$pub"
printf 'test\n' > "$out.probe"
openssl pkeyutl -sign -rawin -inkey "$out" -in "$out.probe" -out "$out.probe.sig"
openssl pkeyutl -verify -rawin -pubin -inkey "$pub" -in "$out.probe" -sigfile "$out.probe.sig" >/dev/null
rm -f "$out.probe" "$out.probe.sig"
echo "private key: $out (into the release-signing environment's RELEASE_MLDSA87_KEY, then delete or store offline)"
echo "public key:  $pub (commit it)"
