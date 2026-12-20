#pragma once
#include <Arduino.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <stddef.h>
#include <stdint.h>
#include <type_traits>
#include "core/watchdog.h"
#include "services/tls_trust.h"
#include "services/net_poll.h"

namespace services {

namespace detail {
template<typename D>
inline auto readCaBundleFlag(const D* self, int)
    -> decltype((void)self->_use_ca_bundle, bool()) {
  return self->_use_ca_bundle;
}
template<typename D>
inline bool readCaBundleFlag(const D*, long) {
  return false;
}
}  // namespace detail

// Bounds every HTTP/TLS phase (connect, chunked write, header wait, body read)
// against slow or blackholed servers while keeping the calling task's
// subscribed TWDT fed. Also re-applies root CA bundle verification before every
// connect() so Arduino-ESP32 stop_ssl_socket() wiping bundle_attach_cb cannot
// trigger (-30336) SSL - No CA Chain is set on TLS retry or HTTPClient reuse.
template<class Transport>
class WatchdogClient : public Transport {
public:
  using StopFn = bool (*)();
  using StopCtxFn = bool (*)(void*);

  explicit WatchdogClient(uint32_t idleTimeoutMs = 5000u,
                          uint32_t maxDurationMs = 25000u,
                          StopFn stopFn = nullptr)
      : idleTimeoutMs_(idleTimeoutMs),
        maxDurationMs_(maxDurationMs),
        stopFn_(stopFn) {}

  WatchdogClient(uint32_t idleTimeoutMs,
                 uint32_t maxDurationMs,
                 StopCtxFn stopCtxFn,
                 void* stopCtx)
      : idleTimeoutMs_(idleTimeoutMs),
        maxDurationMs_(maxDurationMs),
        stopCtxFn_(stopCtxFn),
        stopCtx_(stopCtx) {}

  void setStopCheck(StopFn fn) {
    stopFn_ = fn;
    stopCtxFn_ = nullptr;
    stopCtx_ = nullptr;
  }

  void setStopCheck(StopCtxFn fn, void* ctx) {
    stopFn_ = nullptr;
    stopCtxFn_ = fn;
    stopCtx_ = ctx;
  }

  bool timedOut() const { return timedOut_; }

  void resetWindow() {
    started_ = false;
    timedOut_ = false;
    startedMs_ = 0;
    lastActivityMs_ = 0;
    lastFeedMs_ = 0;
  }

  void useRootBundle() {
    useBundle_ = true;
    applyRootBundle(std::is_base_of<WiFiClientSecure, Transport>{});
  }

  void setHandshakeTimeout(unsigned long seconds) {
    handshakeTimeoutSec_ = seconds;
    setHandshakeTimeoutImpl(seconds, std::is_base_of<WiFiClientSecure, Transport>{});
  }

  void setCACert(const char* rootCA) {
    useBundle_ = false;
    setCACertImpl(rootCA, std::is_base_of<WiFiClientSecure, Transport>{});
  }

  using Transport::connect;

  size_t write(uint8_t b) { return write(&b, 1); }

  int connect(const char* host, uint16_t port, int32_t timeout) override {
    core::watchdog::feed();
    if (shouldStop() || timedOut_) return 0;
    const uint32_t now = millis();
    if (!started_) { started_ = true; startedMs_ = now; }
    lastActivityMs_ = now;
    lastFeedMs_ = now;
    reapplyBundleIfNeeded();
    int res;
#ifdef ARDUINO_ARCH_ESP32
    if constexpr (std::is_same<Transport, WiFiClientSecure>::value) {
      if (net_poll::isCurrentWorker() && useBundle_) {
        res = connectPollTls(host, port, timeout);
      } else {
        res = Transport::connect(host, port, timeout);
      }
    } else
#endif
    {
      res = Transport::connect(host, port, timeout);
    }
    const uint32_t after = millis();
    lastActivityMs_ = after;
    lastFeedMs_ = after;
    core::watchdog::feed();
    return res;
  }

  size_t write(const uint8_t* data, size_t size) override {
    const uint32_t now = millis();
    if (!started_) { started_ = true; startedMs_ = now; lastActivityMs_ = now; lastFeedMs_ = now; }
    size_t sent = 0;
    while (sent < size) {
      core::watchdog::feed();
      const uint32_t t = millis();
      lastFeedMs_ = t;
      if (shouldStop() || timedOut_ ||
          (maxDurationMs_ && uint32_t(t - startedMs_) >= maxDurationMs_)) {
        abortTransfer();
        break;
      }
      const size_t chunk = (size - sent < 1024u) ? (size - sent) : 1024u;
      const size_t written = Transport::write(data + sent, chunk);
      const uint32_t after = millis();
      lastFeedMs_ = after;
      core::watchdog::feed();
      if (!written || written > chunk) break;
      lastActivityMs_ = after;
      sent += written;
    }
    return sent;
  }

  int available() override {
    const uint32_t now = millis();
    if (!started_) { started_ = true; startedMs_ = now; lastActivityMs_ = now; lastFeedMs_ = now; }
    if (uint32_t(now - lastFeedMs_) >= 250u) {
      lastFeedMs_ = now;
      core::watchdog::feed();
    }
    if (shouldStop() || timedOut_) {
      abortTransfer();
      return 0;
    }
    const int avail = Transport::available();
    if (avail > 0) {
      lastActivityMs_ = now;
      return avail;
    }
    if ((idleTimeoutMs_ && uint32_t(now - lastActivityMs_) >= idleTimeoutMs_) ||
        (maxDurationMs_ && uint32_t(now - startedMs_) >= maxDurationMs_)) {
      abortTransfer();
      return 0;
    }
    return avail;
  }

  uint8_t connected() override {
    if (timedOut_) return 0;
    return Transport::connected();
  }

private:
#ifdef ARDUINO_ARCH_ESP32
  // A background poll and voice share one network worker. Arduino's synchronous
  // handshake cannot see a foreground stop request. Use its deferred handshake
  // API to check the poll lease between nonblocking TLS reads and writes.
  // No application bytes are sent until startTLS completes peer verification.
  int connectPollTls(const char* host, uint16_t port, int32_t timeout) {
    if (net_poll::stopRequested()) return 0;
    this->setPlainStart();
    if (!Transport::connect(host, port, timeout)) {
      this->_stillinPlainStart = false;
      return 0;
    }
    auto* tls = this->sslclient.get();
    mbedtls_ssl_set_bio(&tls->ssl_ctx, &tls->socket,
      [](void* fd, const unsigned char* data, size_t n) -> int {
        return net_poll::stopRequested() ? MBEDTLS_ERR_NET_SEND_FAILED : mbedtls_net_send(fd, data, n);
      },
      [](void* fd, unsigned char* data, size_t n) -> int {
        return net_poll::stopRequested() ? MBEDTLS_ERR_NET_RECV_FAILED : mbedtls_net_recv(fd, data, n);
      }, nullptr);
    if (!this->startTLS()) {
      // NetworkClientSecure closes the failed connection but leaves this flag set.
      this->_stillinPlainStart = false;
      return 0;
    }
    mbedtls_ssl_set_bio(&tls->ssl_ctx, &tls->socket, mbedtls_net_send, mbedtls_net_recv, nullptr);
    if (net_poll::stopRequested()) {
      Transport::stop();
      return 0;
    }
    return 1;
  }
#endif

  bool shouldStop() const {
    if (stopFn_ && stopFn_()) return true;
    if (stopCtxFn_ && stopCtxFn_(stopCtx_)) return true;
    return false;
  }

  void abortTransfer() {
    if (!timedOut_) {
      timedOut_ = true;
      Transport::stop();
    }
  }

  void applyRootBundle(std::true_type) {
    services::tls::useRootBundle(*this);
    if (handshakeTimeoutSec_ > 0) {
      Transport::setHandshakeTimeout(handshakeTimeoutSec_);
    }
  }
  void applyRootBundle(std::false_type) {}

  void reapplyBundleIfNeeded() {
    reapplyBundleImpl(std::is_base_of<WiFiClientSecure, Transport>{});
  }
  void reapplyBundleImpl(std::true_type) {
    if (useBundle_ || detail::readCaBundleFlag(this, 0)) {
      useBundle_ = true;
      services::tls::useRootBundle(*this);
      if (handshakeTimeoutSec_ > 0) {
        Transport::setHandshakeTimeout(handshakeTimeoutSec_);
      }
    }
  }
  void reapplyBundleImpl(std::false_type) {}

  void setHandshakeTimeoutImpl(unsigned long seconds, std::true_type) {
    Transport::setHandshakeTimeout(seconds);
  }
  void setHandshakeTimeoutImpl(unsigned long, std::false_type) {}

  void setCACertImpl(const char* rootCA, std::true_type) {
    Transport::setCACert(rootCA);
  }
  void setCACertImpl(const char*, std::false_type) {}

  uint32_t idleTimeoutMs_;
  uint32_t maxDurationMs_;
  StopFn stopFn_ = nullptr;
  StopCtxFn stopCtxFn_ = nullptr;
  void* stopCtx_ = nullptr;
  unsigned long handshakeTimeoutSec_ = 0;
  bool useBundle_ = false;
  bool started_ = false;
  bool timedOut_ = false;
  uint32_t startedMs_ = 0;
  uint32_t lastActivityMs_ = 0;
  uint32_t lastFeedMs_ = 0;
};

}  // namespace services
