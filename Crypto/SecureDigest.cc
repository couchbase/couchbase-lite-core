//
// SecureDigest.cc
//
// Copyright 2019-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#include "SecureDigest.hh"
#include "Error.hh"

#ifdef __APPLE__
#    define USE_COMMON_CRYPTO
#endif

#ifdef USE_COMMON_CRYPTO
#    include <CommonCrypto/CommonDigest.h>
#    define CCONTEXT ((CC_SHA1_CTX*)_context)
#else
#    include "mbedUtils.hh"
#    include "psa/crypto.h"
#    define CCONTEXT ((psa_hash_operation_t*)_context)
#endif

namespace litecore {

    void SHA1::computeFrom(fleece::slice s) { (SHA1Builder() << s).finish(&_bytes, size()); }

    void SHA256::computeFrom(fleece::slice s) { (SHA256Builder() << s).finish(&_bytes, size()); }

    SHA1Builder::SHA1Builder() {
#ifdef USE_COMMON_CRYPTO
        static_assert(sizeof(_context) >= sizeof(CC_SHA1_CTX));
        CC_SHA1_Init(CCONTEXT);
#else
        static_assert(sizeof(_context) >= sizeof(psa_hash_operation_t));
        static_assert(alignof(decltype(_context)) >= alignof(psa_hash_operation_t));
        crypto::initCrypto();
        *CCONTEXT = PSA_HASH_OPERATION_INIT;
        crypto::TRY(psa_hash_setup(CCONTEXT, PSA_ALG_SHA_1));
#endif
    }

    SHA1Builder& SHA1Builder::operator<<(fleece::slice s) {
#ifdef USE_COMMON_CRYPTO
        CC_SHA1_Update(CCONTEXT, s.buf, (CC_LONG)s.size);
#else
        crypto::TRY(psa_hash_update(CCONTEXT, (const uint8_t*)s.buf, s.size));
#endif
        return *this;
    }

    void SHA1Builder::finish(void* result, size_t resultSize) {
        DebugAssert(resultSize == sizeof(SHA1::_bytes));
#ifdef USE_COMMON_CRYPTO
        CC_SHA1_Final((uint8_t*)result, CCONTEXT);
#else
        [[maybe_unused]] size_t length;
        crypto::TRY(psa_hash_finish(CCONTEXT, (uint8_t*)result, resultSize, &length));
        DebugAssert(length == resultSize);
#endif
    }

#undef CCONTEXT
#ifdef USE_COMMON_CRYPTO
#    include <CommonCrypto/CommonDigest.h>
#    define CCONTEXT ((CC_SHA256_CTX*)_context)
#else
#    define CCONTEXT ((psa_hash_operation_t*)_context)
#endif

    SHA256Builder::SHA256Builder() {
#ifdef USE_COMMON_CRYPTO
        static_assert(sizeof(_context) >= sizeof(CC_SHA256_CTX));
        CC_SHA256_Init(CCONTEXT);
#else
        static_assert(sizeof(_context) >= sizeof(psa_hash_operation_t));
        static_assert(alignof(decltype(_context)) >= alignof(psa_hash_operation_t));
        crypto::initCrypto();
        *CCONTEXT = PSA_HASH_OPERATION_INIT;
        crypto::TRY(psa_hash_setup(CCONTEXT, PSA_ALG_SHA_256));
#endif
    }

    SHA256Builder& SHA256Builder::operator<<(fleece::slice s) {
#ifdef USE_COMMON_CRYPTO
        CC_SHA256_Update(CCONTEXT, s.buf, (CC_LONG)s.size);
#else
        crypto::TRY(psa_hash_update(CCONTEXT, (const uint8_t*)s.buf, s.size));
#endif
        return *this;
    }

    void SHA256Builder::finish(void* result, size_t resultSize) {
        DebugAssert(resultSize == sizeof(SHA256::_bytes));
#ifdef USE_COMMON_CRYPTO
        CC_SHA256_Final((uint8_t*)result, CCONTEXT);
#else
        [[maybe_unused]] size_t length;
        crypto::TRY(psa_hash_finish(CCONTEXT, (uint8_t*)result, resultSize, &length));
        DebugAssert(length == resultSize);
#endif
    }

    // It seems odd to need these since they are base classes
    // But without them there are linker errors.
    template class Hash<20>;
    template class Hash<32>;

}  // namespace litecore
