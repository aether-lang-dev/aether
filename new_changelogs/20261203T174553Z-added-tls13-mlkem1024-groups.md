- **The pure TLS 1.3 client and server speak the ML-KEM-1024 groups CNSA 2.0
  asks for: SecP384r1MLKEM1024 (0x11ED) and MLKEM1024 (0x0202).** The NSA's
  post-quantum advisory (PP-26-4956) wants ML-KEM-1024 for key establishment;
  the pure stack offered only X25519MLKEM768. The server now takes a share of
  either, and of secp384r1, preferring SecP384r1MLKEM1024, MLKEM1024,
  X25519MLKEM768, X25519, secp384r1, secp256r1 in that order, and asks for one
  in a HelloRetryRequest when a client names it without a share. The client
  names both, and secp384r1, without a share (an ML-KEM-1024 share is 1568
  bytes or more, too much to send every server) and follows a
  HelloRetryRequest for any of them; `tls13_client.conn_group` reports which
  was agreed. Both directions interoperate with OpenSSL 3.5. Choosing them up
  front, and leaving the weaker groups out, is the policy setting still to
  come.
