#pragma once

// Provider selection is a build-time choice. Callers of the transport shim
// depend on TLS availability, never on a particular provider's API.
#if defined(REMOTE_EXEC_CPP_HAS_OPENSSL) || defined(REMOTE_EXEC_CPP_HAS_MBEDTLS)                   \
    || defined(REMOTE_EXEC_CPP_HAS_POLARSSL) || defined(REMOTE_EXEC_CPP_HAS_WOLFSSL)
#define REMOTE_EXEC_CPP_HAS_TLS 1
#endif

#if (defined(REMOTE_EXEC_CPP_HAS_OPENSSL) + defined(REMOTE_EXEC_CPP_HAS_MBEDTLS)                   \
     + defined(REMOTE_EXEC_CPP_HAS_POLARSSL) + defined(REMOTE_EXEC_CPP_HAS_WOLFSSL))               \
    > 1
#error "Select exactly one C++ TLS provider"
#endif
