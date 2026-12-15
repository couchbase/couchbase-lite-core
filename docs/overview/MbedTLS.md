# Mbed TLS 4.x in LiteCore

LiteCore uses [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) 4.1 (LTS) for TLS, X.509 certificates and
key-pairs, and, on non-Apple platforms, for digests, random numbers and symmetric encryption. This
page explains how the 4.x library is put together and where it plugs into LiteCore.

## Mbed TLS 4.x architecture

4.x is a major redesign, not an update of 3.x. The library is split in two:

| Layer | Repo / submodule | Library | Contents |
|---|---|---|---|
| TLS & X.509 | `vendor/mbedtls` | `libmbedtls`, `libmbedx509` | TLS 1.2/1.3, certificates, CSRs, the `mbedtls_pk_*` key wrapper |
| Crypto | `vendor/mbedtls/tf-psa-crypto` ([TF-PSA-Crypto](https://github.com/Mbed-TLS/TF-PSA-Crypto)) | `libtfpsacrypto` | All cryptography, behind the **PSA Crypto API** (`psa_*`) |

Things engineers coming from 3.x should know:

- **PSA is the only crypto API.** The old `mbedtls_md_*`, `mbedtls_cipher_*`, `mbedtls_rsa_*`,
  `mbedtls_ctr_drbg_*` and `mbedtls_entropy_*` APIs are gone (or private). Hash with `psa_hash_*`,
  encrypt with `psa_cipher_*`, get random bytes with `psa_generate_random()`. There is no RNG
  context to pass around; PSA owns the RNG.
- **Keys live in the PSA key store** and are referred to by a `psa_key_id_t`. `mbedtls_pk_context`
  still exists for the X.509/TLS code, but now usually *wraps* a PSA key (`mbedtls_pk_wrap_psa()`).
- **`psa_crypto_init()` must be called** before any crypto, including parsing keys and certs.
- **Errors are PSA status codes** (`PSA_ERROR_*`, -128…-151) from crypto calls, and classic
  `MBEDTLS_ERR_*` codes from TLS and X.509. `mbedtls_strerror()` only understands the latter.
- **Drivers replace "alt" implementations.** Hardware or external keys are handled by PSA
  *drivers*. An *opaque* driver owns keys whose material PSA never sees. Dispatch is by the key's
  *location*, a field of its lifetime, and is compiled in: `generate_driver_wrappers.py` renders
  Jinja templates using the driver JSON files under `scripts/data_files/driver_jsons/`.
- **Removed from TLS:** RSA-alt, and the static-RSA, DHE and static-ECDH key exchanges. TLS 1.2
  always uses ECDHE. TLS 1.3 is available.
- **Sources are generated at build time.** A git checkout has no pre-generated files, so the
  build runs Python (with `jinja2` and `jsonschema`) and Perl to create the driver dispatch layer,
  config checks, `error.c` and friends in the build directory (`GEN_FILES=ON`).

## Where it plugs into LiteCore

```
 C API (c4Certificate, c4KeyPair, c4Replicator, c4Listener, ...)
        │
 ┌──────┴───────────────────────┐        ┌───────────────────────────────┐
 │ Crypto/                      │        │ Networking/                   │
 │  Certificate, CertSigningReq │        │  TLSContext ──► sockpp        │
 │  PublicKey, PrivateKey       │◄───────┤  TCPSocket       mbedtls_ctx  │
 │  ExternalPrivateKey ─────────┼─┐      │                               │
 │  SecureDigest/Randomize/AES  │ │      └──────────────┬────────────────┘
 │  mbedUtils (initCrypto, errs)│ │                     │
 └──────┬───────────────────────┘ │                     │
        │ mbedtls_x509_*, pk_*    │ PSA opaque driver   │ mbedtls_ssl_*
        │ psa_*                   │ "cbl-external"      │
 ┌──────┴─────────────────────────┴─────────────────────┴────────────────┐
 │ libmbedx509 / libmbedtls  ─────────►  libtfpsacrypto (PSA Crypto)      │
 └────────────────────────────────────────────────────────────────────────┘
```

### Crypto/

- **`mbedUtils`**: `initCrypto()` calls `psa_crypto_init()` once, thread-safely. Every entry point
  that touches crypto calls it first. `describeMbedTLSError()` names PSA status codes and falls back
  to `mbedtls_strerror()` for everything else; `throwMbedTLSError()` uses it.
- **`PublicKey` / `PrivateKey`**: `Key` holds an `mbedtls_pk_context`. Generated key-pairs come
  from `psa_generate_key()`; parsed keys use `mbedtls_pk_parse_key()`.
- **`Certificate`, `CertSigningRequest`**: thin wrappers over `mbedtls_x509_crt`, `mbedtls_x509_csr`
  and `mbedtls_x509write_*`.
- **`SecureDigest`, `SecureRandomize`, `SecureSymmetricCrypto`**: PSA on Linux, Windows and
  Android; CommonCrypto on Apple platforms.

### External (persistent) private keys

Keys kept in the macOS/iOS Keychain, in Windows NCrypt, or supplied by a client through
`C4ExternalKeyCallbacks` never leave their keystore. They are reached through a small PSA
opaque driver that we carry in our TF-PSA-Crypto fork (`drivers/cbl-external`, location `0x800001`):

1. `ExternalPrivateKey` imports a descriptor (callback table plus `this`) into PSA with
   `CBL_EXTERNAL_KEY_LIFETIME`, then wraps the resulting PSA key in an `mbedtls_pk_context`.
2. When TLS or X.509 code signs with that PK, PSA dispatches by location to
   `cbl_external_opaque_signature_sign_hash()`. That calls back into `ExternalPrivateKey`, which
   calls the platform's `_sign()` (Keychain, NCrypt or the C4 callback).
3. Public-key export works the same way.

Limits:

- **Signing only, PKCS#1 v1.5 only.** There is no decrypt, because TLS no longer does RSA key exchange.
- **TLS 1.2 cap.** TLS 1.3 requires RSA-PSS, so `TLSContext::setIdentity()` caps a context at
  TLS 1.2 when its identity's key is external.

The dispatch for `import_key` and `export_public_key` is generated from
`cbl_external_opaque_driver.json`. The generator can't emit `sign_hash` for opaque drivers, so that
case, and the key-buffer-size case `import_key` needs, are hand-written in
`psa_crypto_driver_wrappers.h.jinja`. That is the approach upstream documents. The location value
appears both in the JSON and in `CBL_EXTERNAL_KEY_LOCATION`; keep them in sync.

### Networking/

- **`TLSContext`** owns a `sockpp::mbedtls_context`, which holds the shared `mbedtls_ssl_config`:
  role, trusted roots, identity, verification callbacks.
- **sockpp's `mbedtls_socket`** (`vendor/sockpp/src/mbedtls_context.cpp`) runs the handshake and
  wraps reads and writes. It retries reads interrupted by TLS 1.3 post-handshake messages
  (NewSessionTicket), so blocking callers never see a spurious `WANT_READ`. Trusted roots are
  looked up on demand via `MBEDTLS_X509_TRUSTED_CERTIFICATE_CALLBACK`.
- **`TCPSocket`** maps mbedTLS and PSA errors to `NetworkDomain` errors such as
  `kC4NetErrTLSHandshakeFailed` and `kC4NetErrTimeout`.
- EE's P2P (`TLSCodec`) and Listener use the same `TLSContext` and sockpp layer.

## Configuration

We don't patch the submodule's config. Our options live in two files that CMake (and the Xcode
project) pass as `MBEDTLS_USER_CONFIG_FILE` and `TF_PSA_CRYPTO_USER_CONFIG_FILE`:

- `cmake/mbedtls_user_config.h` (TLS/X.509): enables the trusted-certificate callback, and drops
  DTLS, renegotiation, context serialization and version-feature strings.
- `cmake/tf_psa_crypto_user_config.h` (crypto): enables threading (pthreads, or
  `MBEDTLS_THREADING_ALT` with `MSVC/mbedThreading.cc` on Windows), and drops file I/O, PSA
  persistent storage and self-tests.

**Any target that includes Mbed TLS headers must see the same two defines.** Otherwise structs
such as `mbedtls_ssl_context` can differ in layout between LiteCore and the library.
`LiteCoreObjects` exports them publicly. Targets that don't link it, such as EE's `LiteCoreP2P`,
must add them, along with the `tf-psa-crypto/include` and `tf-psa-crypto/drivers/builtin/include`
paths.

## Building

- **CMake**: the top-level `CMakeLists.txt` adds `vendor/mbedtls` and links `mbedtls`, `mbedx509`
  and `tfpsacrypto`. Pass `-DPython3_EXECUTABLE=` if the default Python lacks `jinja2` and
  `jsonschema`.
- **Xcode**: the `mbedTLS` external target runs `Xcode/build_mbedtls.sh`, a CMake + make build into
  DerivedData, and copies the three static libraries into the products directory. CMake's
  FindPython prefers the Homebrew framework Python on macOS. Set `VIRTUAL_ENV` to point it at a venv.
- **Android**: `jenkins/build_server_android.sh` merges `libmbedtls`, `libmbedx509` and
  `libtfpsacrypto` into `libLiteCoreFull.a`.

## Updating Mbed TLS

The submodules point at Couchbase forks in `couchbasedeps`:

- `mbedtls`: upstream plus `.gitmodules` pointing at the mirrors.
- `TF-PSA-Crypto`: upstream plus the `cbl-external` driver and its template cases.
- `mbedtls-framework`: an unchanged mirror.

To update, rebase the TF-PSA-Crypto patch onto the new tag and re-check the hand-written template
cases. Upstream rewrites those templates often. Then bump the pointers. Editing a driver JSON file
does not trigger regeneration in an existing build directory: delete the generated
`psa_crypto_driver_wrappers*` files there, or do a clean build.
