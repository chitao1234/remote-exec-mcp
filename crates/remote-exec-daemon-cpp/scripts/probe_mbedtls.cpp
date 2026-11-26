// Compile and link only: cross builds must not execute this program.
#include <cstddef>

#if defined(REMOTE_EXEC_CPP_HAS_MBEDTLS)
#include <mbedtls/version.h>
#if MBEDTLS_VERSION_NUMBER >= 0x03000000
#include <mbedtls/build_info.h>
#else
#include <mbedtls/config.h>
#endif
#include <mbedtls/error.h>
#include <mbedtls/platform.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/threading.h>
#include <mbedtls/x509_crt.h>
#if MBEDTLS_VERSION_NUMBER >= 0x04000000
#include <psa/crypto.h>
#else
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#endif

#if MBEDTLS_VERSION_NUMBER < 0x02000000
#error mbedTLS 2.0.0 or newer is required; select TLS=polarssl for the 1.3 API
#endif
#if !defined(MBEDTLS_SSL_PROTO_TLS1_2) || !defined(MBEDTLS_SSL_CLI_C) || !defined(MBEDTLS_SSL_SRV_C)
#error mbedTLS TLS 1.2 client and server support is required
#endif
#if !defined(MBEDTLS_X509_CRT_PARSE_C) || !defined(MBEDTLS_PEM_PARSE_C)                            \
    || !defined(MBEDTLS_PK_PARSE_C)
#error mbedTLS X509, PEM and private key parsing support is required
#endif
#if !defined(MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED)                                             \
    || !defined(MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED)
#error mbedTLS ECDHE ECDSA and RSA authentication support is required
#endif
#if MBEDTLS_VERSION_NUMBER < 0x04000000
#if !defined(MBEDTLS_ECP_DP_SECP256R1_ENABLED) || !defined(MBEDTLS_ECDSA_C)                        \
    || !defined(MBEDTLS_RSA_C) || !defined(MBEDTLS_GCM_C) || !defined(MBEDTLS_SHA256_C)
#error mbedTLS P-256, ECDSA, RSA, AES-GCM and SHA-256 support is required
#endif
#endif
#if (MBEDTLS_VERSION_NUMBER >= 0x04000000 || defined(MBEDTLS_USE_PSA_CRYPTO)                       \
     || defined(MBEDTLS_SSL_PROTO_TLS1_3))                                                         \
    && !defined(MBEDTLS_THREADING_C)
#error mbedTLS PSA global state requires native threading support
#endif
#if MBEDTLS_VERSION_NUMBER < 0x03060000 && defined(MBEDTLS_USE_PSA_CRYPTO)
#error mbedTLS PSA global state before 3.6 lacks the required thread safety
#endif

#elif defined(REMOTE_EXEC_CPP_HAS_POLARSSL)
#include <polarssl/config.h>
#include <polarssl/ctr_drbg.h>
#include <polarssl/entropy.h>
#include <polarssl/error.h>
#include <polarssl/pk.h>
#include <polarssl/ssl.h>
#if defined(POLARSSL_THREADING_C)
#include <polarssl/threading.h>
#endif
#include <polarssl/version.h>
#include <polarssl/x509_crt.h>

#if POLARSSL_VERSION_NUMBER < 0x01030600 || POLARSSL_VERSION_NUMBER >= 0x02000000
#error PolarSSL 1.3.6 or newer in the 1.3 API family is required for native certificate usage checks
#endif
#if !defined(POLARSSL_SSL_PROTO_TLS1_2) || !defined(POLARSSL_SSL_CLI_C)                            \
    || !defined(POLARSSL_SSL_SRV_C)
#error PolarSSL TLS 1.2 client and server support is required
#endif
#if !defined(POLARSSL_X509_CRT_PARSE_C) || !defined(POLARSSL_PEM_PARSE_C)                          \
    || !defined(POLARSSL_PK_PARSE_C)
#error PolarSSL X509, PEM and private key parsing support is required
#endif
#if !defined(POLARSSL_X509_CHECK_KEY_USAGE) || !defined(POLARSSL_X509_CHECK_EXTENDED_KEY_USAGE)
#error PolarSSL certificate key-usage and extended-key-usage checks are required
#endif
#if !defined(POLARSSL_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED)                                            \
    || !defined(POLARSSL_KEY_EXCHANGE_ECDHE_RSA_ENABLED)
#error PolarSSL ECDHE ECDSA and RSA authentication support is required
#endif
#if !defined(POLARSSL_ECP_DP_SECP256R1_ENABLED) || !defined(POLARSSL_ECDSA_C)                      \
    || !defined(POLARSSL_RSA_C) || !defined(POLARSSL_GCM_C) || !defined(POLARSSL_SHA256_C)
#error PolarSSL P-256, ECDSA, RSA, AES-GCM and SHA-256 support is required
#endif
#else
#error Select the mbedTLS or PolarSSL probe provider
#endif

// Volatile stores retain references even under optimization, so an installation
// with headers but missing implementation libraries fails during linking.
template <typename T> void require_symbol(T symbol) {
    volatile T address = symbol;
    (void)address;
}

int main() {
#if defined(REMOTE_EXEC_CPP_HAS_MBEDTLS)
    require_symbol(&mbedtls_ssl_init);
    require_symbol(&mbedtls_ssl_setup);
    require_symbol(&mbedtls_ssl_config_defaults);
    require_symbol(&mbedtls_ssl_conf_authmode);
    require_symbol(&mbedtls_ssl_conf_ca_chain);
    require_symbol(&mbedtls_ssl_conf_own_cert);
    require_symbol(&mbedtls_ssl_set_hostname);
    require_symbol(&mbedtls_ssl_set_bio);
    require_symbol(&mbedtls_ssl_handshake);
    require_symbol(&mbedtls_ssl_read);
    require_symbol(&mbedtls_ssl_write);
    require_symbol(&mbedtls_x509_crt_parse_file);
    require_symbol(&mbedtls_pk_parse_keyfile);
    require_symbol(&mbedtls_pk_check_pair);
    require_symbol(&mbedtls_strerror);
#if defined(MBEDTLS_THREADING_C)
    require_symbol(&mbedtls_mutex_lock);
#endif
#if MBEDTLS_VERSION_NUMBER >= 0x04000000
    require_symbol(&psa_crypto_init);
#else
    require_symbol(&mbedtls_entropy_func);
    require_symbol(&mbedtls_ctr_drbg_seed);
    require_symbol(&mbedtls_ctr_drbg_random);
#endif
#else
    require_symbol(&ssl_init);
    require_symbol(&ssl_set_endpoint);
    require_symbol(&ssl_set_authmode);
    require_symbol(&ssl_set_ca_chain);
    require_symbol(&ssl_set_own_cert);
    require_symbol(&ssl_set_hostname);
    require_symbol(&ssl_set_bio);
    require_symbol(&ssl_handshake);
    require_symbol(&ssl_read);
    require_symbol(&ssl_write);
    require_symbol(&x509_crt_parse_file);
    require_symbol(&x509_crt_check_key_usage);
    require_symbol(&x509_crt_check_extended_key_usage);
    require_symbol(&pk_parse_keyfile);
#if POLARSSL_VERSION_NUMBER >= 0x01030A00
    require_symbol(&pk_check_pair);
#else
    require_symbol(&pk_sign);
    require_symbol(&pk_verify);
#endif
    require_symbol(&polarssl_strerror);
#if defined(POLARSSL_THREADING_C)
    require_symbol(&polarssl_mutex_lock);
#endif
    require_symbol(&entropy_func);
    require_symbol(&ctr_drbg_init);
    require_symbol(&ctr_drbg_random);
#endif
    return 0;
}
