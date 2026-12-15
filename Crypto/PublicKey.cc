//
// PublicKey.cc
//
// Copyright 2019-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#include "PublicKey.hh"
#include "Logging.hh"
#include "StringUtil.hh"
#include "mbedUtils.hh"
#include "Error.hh"
#include "SecureDigest.hh"
#include <type_traits>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdocumentation"
#include "mbedtls/asn1.h"
#include "mbedtls/pk.h"
#include "mbedtls/psa_util.h"
#include "psa/crypto.h"
#include "cbl_external_key.h"
#pragma clang diagnostic pop

namespace litecore::crypto {
    using namespace std;
    using namespace fleece;

    LogDomain TLSLogDomain("TLS", LogLevel::Warning);

    Key::Key() {
        initCrypto();
        _pk = new mbedtls_pk_context;
        mbedtls_pk_init(_pk);
    }

    Key::~Key() {
        if ( !_owner ) {
            mbedtls_pk_free(_pk);
            delete _pk;
        }
    }

    string Key::description() {
        return stringprintf("%zu-bit %s %s key", mbedtls_pk_get_bitlen(context()),
                            (PSA_KEY_TYPE_IS_RSA(mbedtls_pk_get_key_type(context())) ? "RSA" : "EC"),
                            (isPrivate() ? "private" : "public"));
    }

    alloc_slice Key::publicKeyDERData() {
        return allocDER(4096,
                        [&](uint8_t* buf, size_t size) { return mbedtls_pk_write_pubkey_der(context(), buf, size); });
    }

    alloc_slice Key::publicKeyRawData() {
        // In "PSA format", which for RSA is a PKCS#1 RSAPublicKey, as mbedTLS 3.x produced.
        alloc_slice data(PSA_EXPORT_PUBLIC_KEY_MAX_SIZE);
        size_t      length = 0;
        TRY(mbedtls_pk_write_pubkey_psa(context(), (uint8_t*)data.buf, data.size, &length));
        data.resize(length);
        return data;
    }

    alloc_slice Key::publicKeyData(KeyFormat format) {
        switch ( format ) {
            case KeyFormat::DER:
            case KeyFormat::PEM:
                {
                    auto result = publicKeyDERData();
                    if ( format == KeyFormat::PEM ) result = convertToPEM(result, "PUBLIC KEY");
                    return result;
                }
            case KeyFormat::Raw:
                return publicKeyRawData();
            default:
                Assert(false, "Invalid key format received (%d)", (int)format);
        }
    }

    string Key::digestString() {
        SHA1 digest(publicKeyData(KeyFormat::Raw));
        return slice(digest).hexString();
    }

    PublicKey::PublicKey(slice data) { parsePEMorDER(data, "public key", context(), &mbedtls_pk_parse_public_key); }

    PrivateKey::PrivateKey(slice data, slice password) {
        if ( password.size == 0 ) password = nullslice;  // interpret empty password as 'no password'
        parsePEMorDER(data, "private key", [&](const uint8_t* bytes, size_t size) {
            return mbedtls_pk_parse_key(context(), bytes, size, (const uint8_t*)password.buf, password.size);
        });
    }

    Retained<PrivateKey> PrivateKey::generateTemporaryRSA(unsigned keySizeInBits) {
        Retained<PrivateKey> key = new PrivateKey();  // initializes PSA
        LogTo(TLSLogDomain, "Generating %u-bit RSA key-pair...", keySizeInBits);

        // Generate the key in PSA, then copy it into the (independent) PK context so that
        // its private key data can be exported later.
        psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&attrs, PSA_KEY_TYPE_RSA_KEY_PAIR);
        psa_set_key_bits(&attrs, keySizeInBits);
        psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_EXPORT);
        mbedtls_svc_key_id_t psaKey = MBEDTLS_SVC_KEY_ID_INIT;
        TRY(psa_generate_key(&attrs, &psaKey));  // public exponent defaults to 65537
        int err = mbedtls_pk_copy_from_psa(psaKey, key->context());
        psa_destroy_key(psaKey);
        TRY(err);
        return key;
    }

    alloc_slice PrivateKey::privateKeyData(KeyFormat format) {
        switch ( format ) {
            case KeyFormat::DER:
            case KeyFormat::PEM:
                {
                    auto result = allocDER(4096, [&](uint8_t* buf, size_t size) {
                        return mbedtls_pk_write_key_der(context(), buf, size);
                    });
                    if ( format == KeyFormat::PEM ) {
                        const char* type = PSA_KEY_TYPE_IS_RSA(mbedtls_pk_get_key_type(context())) ? "RSA" : "EC";
                        string      msg  = litecore::stringprintf("%s PRIVATE KEY", type);
                        result           = convertToPEM(result, msg.c_str());
                    }
                    return result;
                }
            case KeyFormat::Raw:
                return publicKeyRawData();
            default:
                Assert(false, "Invalid key format received (%d)", (int)format);
        }
    }

    static_assert(std::is_same_v<mbedtls_svc_key_id_t, uint32_t>, "ExternalPrivateKey::_psaKeyID has wrong type");

    // Callbacks for the PSA opaque "external key" driver (see cbl_external_key.h). They forward
    // to the virtual methods implemented by the platform-specific subclass.
    namespace {
        psa_status_t externalSignHash(void* context, psa_algorithm_t alg, const uint8_t* hash, size_t hashLength,
                                      uint8_t* signature, size_t signatureSize, size_t* signatureLength) {
            auto key = static_cast<ExternalPrivateKey*>(context);
            return key->signHash(alg, slice(hash, hashLength), signature, signatureSize, signatureLength);
        }

        psa_status_t externalExportPublicKey(void* context, uint8_t* data, size_t dataSize, size_t* dataLength) {
            auto key = static_cast<ExternalPrivateKey*>(context);
            return key->exportPublicKey(data, dataSize, dataLength);
        }

        const cbl_external_key_ops_t kExternalKeyOps = {externalSignHash, externalExportPublicKey};
    }  // namespace

    int ExternalPrivateKey::signHash(uint32_t alg, slice hash, uint8_t* signature, size_t signatureSize,
                                     size_t* signatureLength) noexcept {
        // Only PKCS#1 v1.5 signatures are supported by the platform implementations.
        if ( !PSA_ALG_IS_RSA_PKCS1V15_SIGN(alg) ) return PSA_ERROR_NOT_SUPPORTED;
        if ( signatureSize < _keyLength ) return PSA_ERROR_BUFFER_TOO_SMALL;
        const psa_algorithm_t hashAlg = PSA_ALG_SIGN_GET_HASH(alg);  // 0 for a "raw" signature
        int err = _sign(hashAlg == 0 ? MBEDTLS_MD_NONE : mbedtls_md_type_from_psa_alg(hashAlg), hash, signature);
        if ( err != 0 ) return err;
        *signatureLength = _keyLength;
        return PSA_SUCCESS;
    }

    int ExternalPrivateKey::exportPublicKey(uint8_t* data, size_t dataSize, size_t* dataLength) noexcept {
        try {
            alloc_slice keyData = publicKeyRawData();
            if ( keyData.size > dataSize ) return PSA_ERROR_BUFFER_TOO_SMALL;
            memcpy(data, keyData.buf, keyData.size);
            *dataLength = keyData.size;
            return PSA_SUCCESS;
        } catch ( const std::exception& x ) {
            LogWarn(TLSLogDomain, "Unable to get data of public key: %s", x.what());
            return PSA_ERROR_STORAGE_FAILURE;
        }
    }

    ExternalPrivateKey::ExternalPrivateKey(unsigned keySizeInBits) : _keyLength((keySizeInBits + 7) / 8) {
        // mbedTLS 4.x has no "RSA-alt". Instead, the key is imported into PSA Crypto in the location
        // handled by our opaque driver, which calls back into this object for _sign and
        // publicKeyRawData (implemented by the platform-specific subclass). A PK context is
        // made to wrap the PSA key so it can be used by the X.509 and TLS code, but that's done
        // later by context(), since the subclass isn't constructed yet.
        // The key can only sign: Mbed TLS 4.x has no RSA key exchange, so TLS never decrypts with it.
        cbl_external_key_t descriptor{CBL_EXTERNAL_KEY_MAGIC, keySizeInBits, &kExternalKeyOps, this};

        psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_lifetime(&attrs, CBL_EXTERNAL_KEY_LIFETIME);
        psa_set_key_type(&attrs, PSA_KEY_TYPE_RSA_KEY_PAIR);
        psa_set_key_bits(&attrs, keySizeInBits);
        psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_SIGN_MESSAGE);
        psa_set_key_algorithm(&attrs, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_ANY_HASH));

        mbedtls_svc_key_id_t psaKey = MBEDTLS_SVC_KEY_ID_INIT;
        TRY(psa_import_key(&attrs, (const uint8_t*)&descriptor, sizeof(descriptor), &psaKey));
        _psaKeyID = psaKey;
    }

    mbedtls_pk_context* ExternalPrivateKey::context() {
        std::call_once(_wrapFlag, [&] { TRY(mbedtls_pk_wrap_psa(Key::context(), _psaKeyID)); });
        return Key::context();
    }

    ExternalPrivateKey::~ExternalPrivateKey() {
        // Release the wrapping PK context first, since it refers to the PSA key
        mbedtls_pk_free(Key::context());
        if ( _psaKeyID != 0 ) psa_destroy_key(_psaKeyID);
    }


#ifdef PERSISTENT_PRIVATE_KEY_AVAILABLE
#    if 0
    // NOTE: These factory functions are implemented in a per-platform source file such as
    // PublicKey+Apple.mm, because they need to call platform-specific APIs.

    Retained<KeyPair> PersistentPrivateKey::generateRSA(unsigned keySizeInBits) {
        ... platform specific code...
    }

    Retained<KeyPair> PersistentPrivateKey::withPersistentID(const string &id) {
        ... platform specific code...
    }

    Retained<KeyPair> PersistentPrivateKey::withPublicKey(PublicKey*) {
        ... platform specific code...
    }
#    endif
#endif  // PERSISTENT_PRIVATE_KEY_AVAILABLE

}  // namespace litecore::crypto
