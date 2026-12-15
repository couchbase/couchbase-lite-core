//
// mbedUtils.hh
//
// Copyright 2019-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#pragma once
#include "Base.hh"

struct mbedtls_asn1_named_data;

namespace litecore::crypto {

    [[noreturn]] void throwMbedTLSError(int err);

    // Writes a description of an mbedTLS error code into the buffer, always null-terminated.
    // Unlike `mbedtls_strerror`, this also understands the PSA status codes (`PSA_ERROR_...`)
    // that mbedTLS 4.x returns from most crypto operations.
    void describeMbedTLSError(int err, char* buffer, size_t bufferSize);

    // Wrap this around mbed API calls that return an error code.
    inline int TRY(int err) {
        if ( _usuallyFalse(err < 0) ) throwMbedTLSError(err);
        return err;
    }

    // Converts X509 name structure to a string
    fleece::alloc_slice getX509Name(mbedtls_asn1_named_data /*mbedtls_x509_name*/* xname);

    // Initializes the PSA Crypto subsystem on the first call; later calls are cheap no-ops.
    // mbedTLS 4.x draws all its randomness from PSA Crypto, so anything that uses mbedTLS crypto,
    // X.509 or TLS must call this first. Throws if initialization fails.
    void initCrypto();

    // Utility wrapper for mbedTLS functions that write to a string buffer.
    fleece::alloc_slice allocString(size_t maxSize, function_ref<int(char*, size_t)> writer);

    // Utility wrapper for mbedTLS functions that write DER to a buffer
    fleece::alloc_slice allocDER(size_t maxSize, function_ref<int(uint8_t*, size_t)> writer);

    using ParseCallback = function_ref<int(const uint8_t*, size_t)>;

    // Invokes the callback with the given data. If the data is in PEM format, it will be
    // null-terminated when passed to the callback (mbedTLS expects this.)
    // If the callback returns nonzero, it's thrown as an mbedTLS error.
    void parsePEMorDER(slice data, const char* what, ParseCallback);

    // alternative form that takes a C function directly, like `mbedtls_pk_parse_public_key`.
    template <typename CTX>
    void parsePEMorDER(slice data, const char* what, CTX* context, int (*cfn)(CTX*, const uint8_t*, size_t)) {
        parsePEMorDER(data, what, [=](const uint8_t* bytes, size_t size) { return cfn(context, bytes, size); });
    }

    fleece::alloc_slice convertToPEM(const slice& derData, const char* name NONNULL);

}  // namespace litecore::crypto
