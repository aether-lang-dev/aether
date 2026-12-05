#!/bin/sh
# Verify Aether's second release signature (release.yml's sign job):
#
#   sh scripts/verify-mldsa-signature.sh PUBKEY SHA256SUMS SHA256SUMS.mldsa87.sig
#
# PUBKEY is release-keys/aether-release-mldsa87.pub.pem. The signature is
# ML-DSA-87 (FIPS 204) over the SHA256SUMS file's bytes, independent of
# cosign's keyless one, whose certificate is ECDSA P-256. Needs an openssl
# with ML-DSA (3.5 or later). Exits 0 when it verifies; 1 when it does not;
# 3 when this openssl cannot check it (no ML-DSA), so a caller can tell "not
# checked" from "forged".

set -eu
[ $# -eq 3 ] || { echo "usage: $0 PUBKEY SHA256SUMS SIGNATURE" >&2; exit 2; }
pub="$1"; sums="$2"; sig="$3"
for f in "$pub" "$sums" "$sig"; do
    [ -s "$f" ] || { echo "verify-mldsa-signature: $f is missing or empty" >&2; exit 1; }
done
command -v openssl >/dev/null 2>&1 &&
    openssl list -signature-algorithms 2>/dev/null | grep -q 'ML-DSA-87' || {
    echo "verify-mldsa-signature: this openssl has no ML-DSA-87 (OpenSSL 3.5 or later); not checked" >&2
    exit 3
}
if openssl pkeyutl -verify -rawin -pubin -inkey "$pub" -in "$sums" -sigfile "$sig" >/dev/null 2>&1; then
    echo "verify-mldsa-signature: the ML-DSA-87 signature of $(basename "$sums") verified"
    exit 0
fi
echo "verify-mldsa-signature: the ML-DSA-87 signature of $(basename "$sums") does NOT verify" >&2
exit 1
