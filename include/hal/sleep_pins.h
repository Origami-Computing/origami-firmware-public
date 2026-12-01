#pragma once

#include <esp_err.h>

// Direct ESP32 pads that run into parts powered from switched rails (VSYS: SD,
// codec; DISP.EN: panel). Deep sleep and shipping switch those rails off. A pad
// held HIGH into an unpowered part feeds it through its input protection diode,
// which can cost more than the whole intended deep-sleep budget. This module
// owns that pad state so the two deep-sleep paths cannot drift apart.
namespace hal { namespace sleep_pins {

// Call after the panel, SD and codec rails are off (or about to be) and the
// display/SD/I2S drivers have released their pins. Drives every listed output
// LOW, leaves MISO/DIN as plain inputs, and holds them through deep sleep.
// Boot/UI task only; no bus locks are taken.
void parkForRailsOff();

// Boot only, before VSYS or the panel rail is enabled. Releases every hold set
// by parkForRailsOff() and restores the deselected chip-select levels that
// bringup expects (LCD/SD CS high, panel reset low).
void releaseAfterDeepSleep();

// Arm ext0 wake on the expander's open-drain ~INT (GPIO1, active low) with the
// RTC-domain pull-up. The board has no pull-up on that line, and while ext0
// runs the pad from the RTC domain the digital pull-up from pinMode() does not
// apply, so without this the wake pin itself can float. Call after clearing
// wake sources; for light and deep sleep alike. Returns the ext0 result.
esp_err_t armExpanderWake();

} }  // namespace hal::sleep_pins
