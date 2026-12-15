//
// SecureSymmetricCrypto.cc
//
// Copyright 2016-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#include "SecureSymmetricCrypto.hh"
#include "Error.hh"
#include "Logging.hh"

#ifdef __APPLE__
#    include <MacTypes.h>
#    include <CommonCrypto/CommonCrypto.h>
#else
#    include "mbedUtils.hh"
#    include "psa/crypto.h"
#endif


namespace litecore {
    using namespace fleece;

    // Parameters for PBDKF2 key derivation:
    static constexpr slice kPBKDFSalt   = "Salty McNaCl"_sl;
    static constexpr int   kPBKDFRounds = 64000;

#ifdef __APPLE__

    // iOS and Mac OS implementation based on system-level CommonCrypto library:

    size_t AES256(bool encrypt, slice key, slice iv, bool padding, mutable_slice dst, slice src) {
        DebugAssert(key.size == kCCKeySizeAES256);
        DebugAssert(iv.buf == nullptr || iv.size == kCCBlockSizeAES128, "IV is wrong size");
        size_t          outSize;
        CCCryptorStatus status =
                CCCrypt((encrypt ? kCCEncrypt : kCCDecrypt), kCCAlgorithmAES, (padding ? kCCOptionPKCS7Padding : 0),
                        key.buf, key.size, iv.buf, src.buf, src.size, dst.buf, dst.size, &outSize);
        if ( status != kCCSuccess ) {
            Assert(status != kCCParamError && status != kCCBufferTooSmall && status != kCCUnimplemented);
            error::_throw(error::CryptoError);
        }
        return outSize;
    }

    bool DeriveKeyFromPassword(slice password, void* outKey, size_t keyLength) {
        int status = CCKeyDerivationPBKDF(kCCPBKDF2, (const char*)password.buf, password.size,
                                          (const uint8_t*)kPBKDFSalt.buf, kPBKDFSalt.size, kCCPRFHmacAlgSHA256,
                                          kPBKDFRounds, (uint8_t*)outKey, keyLength);
        return (status == noErr);
    }

    bool DeriveKeyFromPasswordSHA1(slice password, void* outKey, size_t keyLength) {
        int status = CCKeyDerivationPBKDF(kCCPBKDF2, (const char*)password.buf, password.size,
                                          (const uint8_t*)kPBKDFSalt.buf, kPBKDFSalt.size, kCCPRFHmacAlgSHA1,
                                          kPBKDFRounds, (uint8_t*)outKey, keyLength);
        return (status == noErr);
    }
#else

    // Cross-platform implementation using the PSA Crypto API (from mbedTLS / TF-PSA-Crypto):

    // Owns a PSA key that's destroyed when it goes out of scope.
    namespace {
        class PSAKey {
          public:
            PSAKey(psa_key_attributes_t& attrs, slice data) {
                crypto::TRY(psa_import_key(&attrs, (const uint8_t*)data.buf, data.size, &_id));
            }

            ~PSAKey() { psa_destroy_key(_id); }

            PSAKey(const PSAKey&)            = delete;
            PSAKey& operator=(const PSAKey&) = delete;

            mbedtls_svc_key_id_t id() const { return _id; }

          private:
            mbedtls_svc_key_id_t _id{MBEDTLS_SVC_KEY_ID_INIT};
        };

        // Owns a PSA cipher operation that's aborted when it goes out of scope.
        class CipherOperation {
          public:
            CipherOperation() = default;

            ~CipherOperation() { psa_cipher_abort(&op); }

            CipherOperation(const CipherOperation&)            = delete;
            CipherOperation& operator=(const CipherOperation&) = delete;

            psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
        };

        // Runs `status` through TRY, converting any failure into a CryptoError
        void check(psa_status_t status, const char* what) {
            if ( status != PSA_SUCCESS ) {
                Warn("%s failed (PSA status %d)", what, int(status));
                error::_throw(error::CryptoError);
            }
        }
    }  // namespace

    size_t AES256(bool encrypt, slice key, slice iv, bool padding, mutable_slice dst, slice src) {
        DebugAssert(key.size == kAES256KeySize);
        DebugAssert(iv.buf == nullptr || iv.size == kAESBlockSize, "IV is wrong size");
        crypto::initCrypto();

        const psa_algorithm_t alg = padding ? PSA_ALG_CBC_PKCS7 : PSA_ALG_CBC_NO_PADDING;

        psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&attrs, PSA_KEY_TYPE_AES);
        psa_set_key_bits(&attrs, key.size * 8);
        psa_set_key_algorithm(&attrs, alg);
        psa_set_key_usage_flags(&attrs, encrypt ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT);
        PSAKey psaKey(attrs, key);

        CipherOperation cipher;
        check(encrypt ? psa_cipher_encrypt_setup(&cipher.op, psaKey.id(), alg)
                      : psa_cipher_decrypt_setup(&cipher.op, psaKey.id(), alg),
              "psa_cipher_*_setup");

        // A missing IV means an all-zeroes one, the same as the CommonCrypto implementation:
        static const uint8_t kZeroIV[kAESBlockSize] = {};
        check(iv.buf ? psa_cipher_set_iv(&cipher.op, (const uint8_t*)iv.buf, iv.size)
                     : psa_cipher_set_iv(&cipher.op, kZeroIV, sizeof(kZeroIV)),
              "psa_cipher_set_iv");

        size_t updateLen = 0, finishLen = 0;
        check(psa_cipher_update(&cipher.op, (const uint8_t*)src.buf, src.size, (uint8_t*)dst.buf, dst.size, &updateLen),
              "psa_cipher_update");
        check(psa_cipher_finish(&cipher.op, (uint8_t*)dst.buf + updateLen, dst.size - updateLen, &finishLen),
              "psa_cipher_finish");
        return updateLen + finishLen;
    }

    // PBKDF2-HMAC key derivation with the given hash algorithm.
    static bool deriveKeyFromPassword(psa_algorithm_t hashAlg, slice password, void* outKey, size_t keyLength) {
        try {
            crypto::initCrypto();
        } catch ( ... ) { return false; }

        psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
        bool                           ok = psa_key_derivation_setup(&op, PSA_ALG_PBKDF2_HMAC(hashAlg)) == PSA_SUCCESS
                  && psa_key_derivation_input_integer(&op, PSA_KEY_DERIVATION_INPUT_COST, kPBKDFRounds) == PSA_SUCCESS
                  && psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, (const uint8_t*)kPBKDFSalt.buf,
                                                    kPBKDFSalt.size)
                             == PSA_SUCCESS
                  && psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_PASSWORD,
                                                    (const uint8_t*)password.buf, password.size)
                             == PSA_SUCCESS
                  && psa_key_derivation_output_bytes(&op, (uint8_t*)outKey, keyLength) == PSA_SUCCESS;
        psa_key_derivation_abort(&op);
        return ok;
    }

    bool DeriveKeyFromPassword(slice password, void* outKey, size_t keyLength) {
        return deriveKeyFromPassword(PSA_ALG_SHA_256, password, outKey, keyLength);
    }

    bool DeriveKeyFromPasswordSHA1(slice password, void* outKey, size_t keyLength) {
        return deriveKeyFromPassword(PSA_ALG_SHA_1, password, outKey, keyLength);
    }

#endif

}  // namespace litecore
