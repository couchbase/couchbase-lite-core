/**
 * \file threading_alt.h
 *
 * \brief Alternate threading abstraction layer (Windows)
 */
/*
 *  Copyright Couchbase, Inc.
 *  SPDX-License-Identifier: Apache-2.0 OR GPL-2.0-or-later
 */

// NOTE: This is found via the include path that CMake adds to the TF-PSA-Crypto library
// target (see the Windows setup in cmake/platform_win.cmake). It is included by
// mbedtls/threading.h when MBEDTLS_THREADING_ALT is defined.

#ifndef MBEDTLS_THREADING_ALT_H
#define MBEDTLS_THREADING_ALT_H

#ifdef _WIN32
// Keep <windows.h> from pulling in winsock.h, which conflicts with winsock2.h (net_sockets.h)
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>

typedef CRITICAL_SECTION   mbedtls_platform_mutex_t;
typedef CONDITION_VARIABLE mbedtls_platform_condition_variable_t;
#endif  // _WIN32

#endif  // MBEDTLS_THREADING_ALT_H
