- **A key exchange policy for the pure TLS 1.3 client and server:
  `set_key_exchange_policy(tls13_hs.KX_PQ)` or `KX_PQ1024`.** Under `KX_PQ`
  every handshake uses a group with ML-KEM in it (X25519MLKEM768,
  SecP384r1MLKEM1024 or MLKEM1024), so no session is classical alone,
  whatever becomes of 256-bit elliptic curves; under `KX_PQ1024` only CNSA
  2.0's ML-KEM-1024 groups, the client sending a SecP384r1MLKEM1024 share up
  front. A server under a policy asks for an allowed group the client names,
  and refuses with handshake_failure otherwise; resumption and external-PSK
  handshakes, which offer x25519 or secp256r1 only, are refused under one.
  The default, `KX_ANY`, is unchanged. Checked against OpenSSL 3.5 both ways.
