# mbedTLS 4.1 port: handoff notes (TEMPORARY)

This file exists only to carry context to other machines while the port is being tested.
**Delete it before the PR is merged.**

## Goal

Move couchbase-lite-core from mbedTLS 3.6.7 (`couchbasedeps/mbedtls` `v3.6.7-couchbase`) to the
4.1 LTS line (4.1.2). 4.x is a major-version jump, not a bump: crypto moved into TF-PSA-Crypto,
the legacy `md`/`cipher`/`rsa`/`ctr_drbg`/`entropy` APIs are gone, and RSA-alt was removed.

## Branch layout

One PR, one commit per stage:

1. Update `vendor/mbedtls` to 4.1.2
2. Update `vendor/sockpp` for mbedTLS 4.x
3. Build: user config files, CMake targets (`tfpsacrypto`), Windows threading, Xcode/Android scripts
4. Crypto utilities to PSA (`mbedUtils`, `SecureRandomize`, `SecureDigest`, `SecureSymmetricCrypto`)
5. `PublicKey` to PSA; RSA-alt replaced by a PSA opaque driver for external keys
6. `Certificate` and X.509 helpers
7. PSA status codes in the C4 external key callbacks
8. `TLSContext`: PSA init, TLS 1.2 cap for external keys
9. `describeMbedTLSError()`: names PSA status codes in error messages

## Submodules (all mirrored in `couchbasedeps`)

| Submodule | Fork branch | Notes |
|---|---|---|
| `vendor/mbedtls` | `couchbasedeps/mbedtls` `v4.1.2-couchbase` | upstream `mbedtls-4.1.2` plus `.gitmodules` redirected to the mirrors |
| `vendor/mbedtls/tf-psa-crypto` | `couchbasedeps/TF-PSA-Crypto` `tf-psa-crypto-1.1.2-couchbase` | upstream 1.1.2 plus the `cbl-external` opaque driver |
| `vendor/mbedtls/framework` (and `tf-psa-crypto/framework`) | `couchbasedeps/mbedtls-framework` `mbedtls-4.1.2-framework` | unchanged upstream commit |
| `vendor/sockpp` | `couchbasedeps/sockpp` `mbedtls-4.1` | `mbedtls_context.cpp` ported to 4.x |

The Couchbase patches to the 3.6.7 fork are not carried over: RSA-alt and "disable TLS 1.3" are
obsolete, and the config tweaks now live in `cmake/mbedtls_user_config.h` and
`cmake/tf_psa_crypto_user_config.h` (passed via `MBEDTLS_USER_CONFIG_FILE` /
`TF_PSA_CRYPTO_USER_CONFIG_FILE`).

## Building

The 4.1.2 git tree ships **no pre-generated sources**, so the build runs generators
(`GEN_FILES=ON`). You need:

- Perl
- Python 3 with `jinja2` and `jsonschema`

If the default `python3`/`perl` lack these, pass `-DPython3_EXECUTABLE=<python>` and
`-DPERL_EXECUTABLE=<perl>` to CMake. On Debian/Ubuntu install `python3-venv` (or the
`python3-jinja2` / `python3-jsonschema` packages) because of PEP 668.

The generated output is small (about 370 KB, 11 files) and lands in the CMake build directory.
CI will install the tools on its builders; we decided not to commit pre-generated files.

```
git clone --recurse-submodules https://github.com/couchbase/couchbase-lite-core
cd couchbase-lite-core
git checkout worktree-mbedtls-4.1
git submodule update --init --recursive
```

## External (persistent) keys: how it works now

3.x used RSA-alt for Keychain/NCrypt-held keys. 4.x removed it, so the fork's TF-PSA-Crypto
carries a generic PSA **opaque driver** (`drivers/cbl-external`, location `0x800001`):

- `ExternalPrivateKey` fills a `cbl_external_key_t` (magic, bits, callback table, `this`) and imports
  it with `psa_import_key` using `CBL_EXTERNAL_KEY_LIFETIME`, then wraps it with
  `mbedtls_pk_wrap_psa`. The PK wrap is lazy (`context()`), because the subclass is not yet
  constructed in the base constructor.
- The driver's `sign_hash` and `export_public_key` call back into
  `ExternalPrivateKey::signHash/exportPublicKey`, which call the platform `_sign`.
- There is no decrypt: mbedTLS 4.x has no RSA key exchange, so TLS never decrypts with the private
  key. The `decrypt` field of `C4ExternalKeyCallbacks` is kept for compatibility but never called.
- Only **PKCS#1 v1.5** is supported. TLS 1.3 needs RSA-PSS, so `TLSContext::setIdentity` caps the
  context at TLS 1.2 when the private key is external.
- The driver dispatch is generated from `scripts/data_files/driver_jsons/*.json` and the Jinja
  templates in the TF-PSA-Crypto fork. The JSON covers `import_key` and `export_public_key`; the
  generator cannot emit `sign_hash` for opaque drivers, so that case and the key-buffer-size case
  `import_key` needs were added by hand to `psa_crypto_driver_wrappers.h.jinja` (the documented way).
  Editing a driver JSON does not trigger regeneration in an existing build directory.

## Status

**macOS (Dec 15):** CMake EE build and full `C4Tests` pass. Full `CppTests` had one failure, the
sockpp bug below; `[Certs],[Encryption],[REST],[TLS]` (Keychain persistent keys included) pass with
the fix. Xcode macOS build and `[Certs],[Encryption],[TLS]` pass (set
`VIRTUAL_ENV` so CMake's FindPython uses the venv). iOS sim and device framework builds succeed.
Android arm64 (CI flags, NDK 27.2) builds and the monolithic `ar -M` step works. Linux (Docker,
clang, sanitizers) CE builds. EE needs a matching change to `couchbase-lite-core-EE/P2P/CMakeLists.txt`
(tf-psa-crypto include dirs and the `*_USER_CONFIG_FILE` defines). The sockpp `ssl_read()`
session-ticket retry was broken (bogus timeout against public TLS 1.3 servers) and is fixed.

Verified on **Windows ARM64** (MSVC, Debug): `CppTests "[Certs],[Encryption],[REST]"` and
`C4Tests "[Encryption]"` pass. The Windows "Persistent key and cert" test (NCrypt) passes.
clang-format 16 is clean on the changed files (except the pre-existing `PublicKey+Apple.mm` diff,
which already differs on `master`).

**Not tested:**

- Linux build and tests
- macOS/iOS: Xcode project (`pbxproj`, `Xcode/build_libwebsockets.sh`, `Project.xcconfig`), and
  the Apple Keychain external-key code in `Crypto/PublicKey+Apple.mm`
- Android build script
- Replicator and TLS handshake tests (TLS 1.3 is now enabled by default; session-ticket handling in
  sockpp's `ssl_read()` retry is unexercised)
- A software-key identity negotiating TLS 1.3 (the PK parse policy defaults to PKCS#1 v1.5; check
  whether RSA-PSS is needed)

## Gotchas

- A VS build may leave `CppTests.exe` stale after upstream-object changes; touch a test source to force a relink.
- CMake configure deletes `vendor/zlib/zconf.h`; run `git -C vendor/zlib checkout -- .` before committing.
- Working copies on Windows are CRLF; blobs are LF.

## What to report back

For each platform, the first failing step (configure, compile, link, or test) with the shortest
decisive error line. Fixes should be folded into the matching stage commit.
