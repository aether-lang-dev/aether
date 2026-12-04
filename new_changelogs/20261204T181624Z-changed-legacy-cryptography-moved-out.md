- **MD2, MD4, MD5, SHA-1, the RIPEMDs, Tiger, Whirlpool and 3DES left
  `std.cryptography` for the
  [aether-extra-cryptography](https://github.com/aether-lang-dev/aether-extra-cryptography)
  package (`ae add github.com/aether-lang-dev/aether-extra-cryptography`,
  `import extra.cryptography.legacy.sha1`).** After the NSA's post-quantum
  advisory (PP-26-4956), `std` ships no collision-broken hash, and a program
  that uses one says so in its import line. Breaking:
  - the `std.cryptography.md2` … `des3` modules are gone;
  - `cryptography.sha1_hex`, `md4_hex`, `md5_hex` and their `_bytes` forms are
    gone: `extra.cryptography.legacy.digest` has them in the same shapes;
  - `hash_hex`, `hash_bytes`, `digest_new` and `hash_supported` refuse the
    legacy names in any case (`cryptography.legacy_algorithm` says which),
    with an error naming the package, instead of computing them through
    OpenSSL;
  - `rsa.encrypt_oaep_hash` / `decrypt_oaep_hash` and the PSS functions no
    longer take `"sha1"`: OAEP with SHA-1 (MySQL's `caching_sha2_password`) is
    `extra.cryptography.legacy.rsa_oaep_sha1`, on the new `rsa.modulus(k)`;
  - `contrib.templating.liquid`'s `md5` and `sha1` filters fail with an error
    saying how to bind the digest from the program instead (its README).
  The never-reachable `"sha1"` branches of `pbkdf2` and `hkdf` are gone too.
