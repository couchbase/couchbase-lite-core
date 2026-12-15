//
// mbedUtils.cc
//
// Copyright 2019-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#include "mbedUtils.hh"
#include "Error.hh"
#include "Logging.hh"
#include "StringUtil.hh"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdocumentation"
#include "mbedtls/error.h"
#include "mbedtls/pem.h"
#include "mbedtls/x509.h"
#include "psa/crypto.h"
#pragma clang diagnostic pop

#include <mutex>

namespace litecore::crypto {
    using namespace std;
    using namespace fleece;

    void describeMbedTLSError(int err, char* buffer, size_t bufferSize) {
        const char* psaName = nullptr;
        switch ( err ) {
#define PSA_NAME(X)                                                                                                    \
    case X:                                                                                                            \
        psaName = #X;                                                                                                  \
        break
            PSA_NAME(PSA_ERROR_GENERIC_ERROR);
            PSA_NAME(PSA_ERROR_NOT_SUPPORTED);
            PSA_NAME(PSA_ERROR_NOT_PERMITTED);
            PSA_NAME(PSA_ERROR_BUFFER_TOO_SMALL);
            PSA_NAME(PSA_ERROR_ALREADY_EXISTS);
            PSA_NAME(PSA_ERROR_DOES_NOT_EXIST);
            PSA_NAME(PSA_ERROR_BAD_STATE);
            PSA_NAME(PSA_ERROR_INVALID_ARGUMENT);
            PSA_NAME(PSA_ERROR_INSUFFICIENT_MEMORY);
            PSA_NAME(PSA_ERROR_INSUFFICIENT_STORAGE);
            PSA_NAME(PSA_ERROR_COMMUNICATION_FAILURE);
            PSA_NAME(PSA_ERROR_STORAGE_FAILURE);
            PSA_NAME(PSA_ERROR_HARDWARE_FAILURE);
            PSA_NAME(PSA_ERROR_INVALID_SIGNATURE);
            PSA_NAME(PSA_ERROR_INVALID_PADDING);
            PSA_NAME(PSA_ERROR_INSUFFICIENT_ENTROPY);
            PSA_NAME(PSA_ERROR_CORRUPTION_DETECTED);
            PSA_NAME(PSA_ERROR_DATA_CORRUPT);
            PSA_NAME(PSA_ERROR_DATA_INVALID);
            PSA_NAME(PSA_ERROR_SERVICE_FAILURE);
            PSA_NAME(PSA_ERROR_INVALID_HANDLE);
            PSA_NAME(PSA_ERROR_INSUFFICIENT_DATA);
            PSA_NAME(PSA_OPERATION_INCOMPLETE);
#undef PSA_NAME
            default:
                break;
        }
        if ( psaName ) snprintf(buffer, bufferSize, "%s", psaName);
        else
            mbedtls_strerror(err, buffer, bufferSize);
    }

    [[noreturn]] void throwMbedTLSError(int err) {
        char description[100];
        describeMbedTLSError(err, description, sizeof(description));
        WarnError("mbedTLS error %s0x%x: %s", (err < 0 ? "-" : ""), unsigned(abs(err)), description);
        error::_throw(error::MbedTLS, err);
    }

    alloc_slice getX509Name(mbedtls_x509_name* xname) {
        char nameBuf[256];
        TRY(mbedtls_x509_dn_gets(nameBuf, sizeof(nameBuf), xname));
        return alloc_slice(nameBuf);
    }

#ifdef _WIN32
    void setupMbedThreading();  // in MSVC/mbedThreading.cc
#endif

    void initCrypto() {
        static once_flag    f;
        static psa_status_t sStatus = PSA_SUCCESS;

        call_once(f, []() {
#ifdef _WIN32
            // mbedTLS needs to be told how to lock mutexes before it's used (see threading_alt.h)
            setupMbedThreading();
#endif
            Log("Initializing the PSA crypto subsystem...");
            sStatus = psa_crypto_init();
        });
        TRY(int(sStatus));  // PSA error codes are negative, like mbedTLS's
    }

    alloc_slice allocString(size_t maxSize, function_ref<int(char*, size_t)> writer) {
        alloc_slice data(maxSize);
        int         len = TRY(writer((char*)data.buf, data.size));
        Assert(len <= maxSize);
        data.resize(len);
        return data;
    }

    alloc_slice allocDER(size_t maxSize, function_ref<int(uint8_t*, size_t)> writer) {
        alloc_slice data(maxSize);
        int         len = TRY(writer((uint8_t*)data.buf, data.size));
        Assert(len <= maxSize);
        memmove((char*)&data[0], &data[data.size - len], len);
        data.resize(len);
        return data;
    }

    void parsePEMorDER(slice data, const char* what, ParseCallback fn) {
        int err;
        if ( data.containsBytes("-----BEGIN "_sl) && !data.hasSuffix('\0') ) {
            // mbedTLS requires a null byte at the end of PEM data:
            alloc_slice adjustedData(data);
            adjustedData.resize(data.size + 1);
            *((char*)adjustedData.end() - 1) = '\0';

            err = fn((const uint8_t*)adjustedData.buf, adjustedData.size);
        } else {
            err = fn((const uint8_t*)data.buf, data.size);
        }

        if ( err != 0 ) {
            char buf[100];
            describeMbedTLSError(err, buf, sizeof(buf));
            error::_throw(error::CryptoError, "Can't parse %s data (%s)", what, buf);
        }
    }

    alloc_slice convertToPEM(const slice& data, const char* name NONNULL) {
        return allocString(10000, [&](char* buf, size_t size) {
            size_t olen = 0;
            int    err  = mbedtls_pem_write_buffer(stringprintf("-----BEGIN %s-----\n", name).c_str(),
                                                   stringprintf("-----END %s-----\n", name).c_str(),
                                                   (const uint8_t*)data.buf, data.size, (uint8_t*)buf, size, &olen);
            if ( err != 0 ) return err;
            if ( olen > 0 && buf[olen - 1] == '\0' ) --olen;
            return (int)olen;
        });
    }

}  // namespace litecore::crypto
