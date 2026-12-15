#include "threading_alt.h"
#include "mbedtls/threading.h"

#if defined(_WIN32) && defined(MBEDTLS_THREADING_ALT)

extern "C" {
static int windows_mutex_init(mbedtls_platform_mutex_t* mutex) {
    if ( mutex == NULL ) { return MBEDTLS_ERR_THREADING_USAGE_ERROR; }

    InitializeCriticalSection(mutex);
    return 0;
}

static void windows_mutex_free(mbedtls_platform_mutex_t* mutex) {
    if ( mutex == NULL ) { return; }

    DeleteCriticalSection(mutex);
}

// NOTE: The lock and unlock depend on windows_mutex_init being called first.
// That is out of our hands though.  Failure to do so is undefined behavior.
static int windows_mutex_lock(mbedtls_platform_mutex_t* mutex) {
    if ( mutex == NULL ) { return MBEDTLS_ERR_THREADING_USAGE_ERROR; }

    EnterCriticalSection(mutex);
    return 0;
}

static int windows_mutex_unlock(mbedtls_platform_mutex_t* mutex) {
    if ( mutex == NULL ) { return MBEDTLS_ERR_THREADING_USAGE_ERROR; }

    LeaveCriticalSection(mutex);
    return 0;
}

static int windows_cond_init(mbedtls_platform_condition_variable_t* cond) {
    if ( cond == NULL ) { return MBEDTLS_ERR_THREADING_USAGE_ERROR; }

    InitializeConditionVariable(cond);
    return 0;
}

// Windows condition variables need no cleanup.
static void windows_cond_free(mbedtls_platform_condition_variable_t*) {}

static int windows_cond_signal(mbedtls_platform_condition_variable_t* cond) {
    if ( cond == NULL ) { return MBEDTLS_ERR_THREADING_USAGE_ERROR; }

    WakeConditionVariable(cond);
    return 0;
}

static int windows_cond_broadcast(mbedtls_platform_condition_variable_t* cond) {
    if ( cond == NULL ) { return MBEDTLS_ERR_THREADING_USAGE_ERROR; }

    WakeAllConditionVariable(cond);
    return 0;
}

static int windows_cond_wait(mbedtls_platform_condition_variable_t* cond, mbedtls_platform_mutex_t* mutex) {
    if ( cond == NULL || mutex == NULL ) { return MBEDTLS_ERR_THREADING_USAGE_ERROR; }

    return SleepConditionVariableCS(cond, mutex, INFINITE) ? 0 : MBEDTLS_ERR_THREADING_USAGE_ERROR;
}
}

namespace litecore::crypto {
    // Called by initCrypto() before PSA Crypto starts. This is deliberately not a static initializer:
    // in a static-library build the linker would drop this object file, since nothing else refers to it.
    void setupMbedThreading() {
        mbedtls_threading_set_alt(windows_mutex_init, windows_mutex_free, windows_mutex_lock, windows_mutex_unlock,
                                  windows_cond_init, windows_cond_free, windows_cond_signal, windows_cond_broadcast,
                                  windows_cond_wait);
    }
}  // namespace litecore::crypto
#endif
