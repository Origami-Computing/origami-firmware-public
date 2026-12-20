#include "services/device_reset.h"
#include <Arduino.h>
#include "core/secrets.h"
#include "core/store.h"
#include "hal/hal_ble.h"
#include "services/outbox.h"

namespace services { namespace device_reset {

Result factoryReset() {
  Result r;
  // Bonds first: once the key is gone a phone must pair again anyway, and a
  // stale bond would otherwise keep the old phone's hotspot password valid.
  r.bonds = hal::ble::deleteAllBonds() || hal::ble::bondCount() == 0;
  r.outbox = services::outbox::wipeForFactoryReset();
  r.accounts = core::store::clearNamespace("video_accounts");
  r.secrets = core::secrets::factoryReset();   // key, token, Wi-Fi, hotspot password
  Serial.printf("[device-reset] factory reset secrets=%u bonds=%u outbox=%u accounts=%u (media kept)\n",
                r.secrets ? 1u : 0u, r.bonds ? 1u : 0u, r.outbox ? 1u : 0u, r.accounts ? 1u : 0u);
  return r;
}

}}
