// Couchbase Lite Core customizations to the crypto layer of Mbed TLS (TF-PSA-Crypto).
//
// This file is appended to the default crypto_config.h via TF_PSA_CRYPTO_USER_CONFIG_FILE
// (see the top-level CMakeLists.txt). TLS/X.509 options go in mbedtls_user_config.h instead.

#ifndef LITECORE_TF_PSA_CRYPTO_USER_CONFIG_H
#define LITECORE_TF_PSA_CRYPTO_USER_CONFIG_H

// Unused functionality, disabled to reduce binary size
#undef MBEDTLS_FS_IO
#undef MBEDTLS_PSA_CRYPTO_STORAGE_C
#undef MBEDTLS_PSA_ITS_FILE_C

// Nothing in LiteCore or Couchbase Lite calls the self-tests, but their test data in shipped
// binaries triggers false positives in security scans (CBSE-24169)
#undef MBEDTLS_SELF_TEST

// Mbed TLS uses mutexes to protect global state (e.g. the PSA key store and RNG).
#define MBEDTLS_THREADING_C
#if defined(_WIN32)
// MSVC has no pthreads; MSVC/mbedThreading.cc supplies the implementation
#    undef MBEDTLS_THREADING_PTHREAD
#    define MBEDTLS_THREADING_ALT
#else
#    define MBEDTLS_THREADING_PTHREAD
#endif

#endif
