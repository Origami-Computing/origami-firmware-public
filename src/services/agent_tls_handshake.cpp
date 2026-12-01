#include "services/agent_coordination.h"
#include "services/net_poll.h"
#include <esp_arduino_version.h>
#include <mbedtls/ssl.h>

// Arduino 2.0.17 retries WANT_READ/WANT_WRITE on its nonblocking socket.
// Return a terminal error between retries so WiFiClientSecure::connect performs
// its normal stop() cleanup. Only the owning Agent or network poll worker can
// cancel here; stop/pause acknowledgment still follows transport cleanup.
// Never terminate a task or close another task's socket from this boundary.
static_assert(ESP_ARDUINO_VERSION == ESP_ARDUINO_VERSION_VAL(2, 0, 17),
              "Revalidate Agent TLS cancellation against the upgraded core");
extern "C" int __real_mbedtls_ssl_handshake(mbedtls_ssl_context* ssl);
extern "C" int __wrap_mbedtls_ssl_handshake(mbedtls_ssl_context* ssl) {
    if (services::agent_coordination::cancelHandshakeForCurrentTask() ||
        services::net_poll::cancelHandshakeForCurrentTask())
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    // Arduino checks its deadline only after handshake() returns WANT_*. The
    // ordinary implementation may execute several costly crypto stages in one
    // call, hiding that deadline from the periodic worker's watchdog. Return
    // between stages through the existing nonblocking retry/cleanup path.
    // Preserve the library's validation and DTLS behavior for other contexts.
    if (services::net_poll::isCurrentWorker() && ssl && ssl->conf &&
        ssl->conf->transport == MBEDTLS_SSL_TRANSPORT_STREAM) {
        if (ssl->state == MBEDTLS_SSL_HANDSHAKE_OVER) return 0;
        const int result = mbedtls_ssl_handshake_step(ssl);
        if (result) return result;
        return ssl->state == MBEDTLS_SSL_HANDSHAKE_OVER ? 0 : MBEDTLS_ERR_SSL_WANT_READ;
    }
    return __real_mbedtls_ssl_handshake(ssl);
}
