# ed25519 (subset)

Vendored from https://github.com/orlp/ed25519, commit
`b1f19fab4aebe607805620d25a5e42566ce46a0e` (2022-10-03).

Kept files:

- Verification: `verify.c`, `ed25519.h`, `sha512.{c,h}`, `ge.{c,h}` +
  `precomp_data.h`, `sc.{c,h}`, `fe.{c,h}`, `fixedint.h`. `verify.c` also
  refuses a public key of small order, which upstream does not.
- Signing and key pairs from a seed: `sign.c`, `keypair.c`, unmodified. Only
  `platform/curve25519` calls them.

`seed.c`, `key_exchange.c` and `add_scalar.c` are not kept: a seed comes from
the caller, and `platform/curve25519` computes X25519 on `fe.c`.

Used by `platform/nuttx/api/crypto.c` and `platform/esp-idf/crypto.c`. Neither
platform's mbedTLS has Ed25519. Linux uses OpenSSL
(`platform/linux/api/crypto.c`).
