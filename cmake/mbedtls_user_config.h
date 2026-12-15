// Couchbase Lite Core customizations to the TLS/X.509 layer of Mbed TLS.
//
// This file is appended to Mbed TLS's default mbedtls_config.h via MBEDTLS_USER_CONFIG_FILE
// (see the top-level CMakeLists.txt). Options that belong to the crypto layer go in
// tf_psa_crypto_user_config.h instead.

#ifndef LITECORE_MBEDTLS_USER_CONFIG_H
#define LITECORE_MBEDTLS_USER_CONFIG_H

// Needed by sockpp to look up trusted roots on demand
#define MBEDTLS_X509_TRUSTED_CERTIFICATE_CALLBACK

// Unused functionality, disabled to reduce binary size
#undef MBEDTLS_SSL_CONTEXT_SERIALIZATION
#undef MBEDTLS_SSL_RENEGOTIATION
#undef MBEDTLS_SSL_PROTO_DTLS
#undef MBEDTLS_SSL_DTLS_ANTI_REPLAY
#undef MBEDTLS_SSL_DTLS_HELLO_VERIFY
#undef MBEDTLS_SSL_DTLS_CLIENT_PORT_REUSE
#undef MBEDTLS_VERSION_FEATURES

#endif
