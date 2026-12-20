#include "hal/sleep_pins.h"

#include <Arduino.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include "Pins.h"

namespace hal { namespace sleep_pins {
namespace {
// Outputs into the panel (DISP.EN rail), SD card and codec (VSYS). The display
// cold-reset path already drives the SPI lines low for the same reason.
constexpr int kLowOutputs[] = {
  LCD_RESET_PIN, LCD_CS_PIN, LCD_DC_PIN, SPI_MOSI, SPI_SCK, SD_CS,
  I2S_BCLK_PIN, I2S_WS_PIN, I2S_DOUT_PIN,
};
// Driven by the unpowered parts; leave them high-impedance, no pull.
constexpr int kInputs[] = { SPI_MISO, I2S_DIN_PIN };
// Active-low SPI/panel control lines that remain powered during light sleep
// (DISP.EN and VSYS stay ON). Latching them HIGH prevents GPIO45 (~RST) from
// floating LOW through its external 100 kOhm pulldown when the digital GPIO
// domain powers down in light sleep, and keeps both chip selects deselected.
constexpr int kLightSleepHighOutputs[] = {
  LCD_RESET_PIN, LCD_CS_PIN, SD_CS,
};
}  // namespace

void parkForRailsOff() {
  for (int pin : kLowOutputs) {
    gpio_hold_dis((gpio_num_t)pin);
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
    gpio_hold_en((gpio_num_t)pin);
  }
  for (int pin : kInputs) {
    gpio_hold_dis((gpio_num_t)pin);
    pinMode(pin, INPUT);
  }
  gpio_deep_sleep_hold_en();
}

void releaseAfterDeepSleep() {
  gpio_deep_sleep_hold_dis();
  for (int pin : kLowOutputs) gpio_hold_dis((gpio_num_t)pin);
  // Same levels the earlier hold left behind: both chip selects deselected and
  // the panel kept in reset until the display owner pulses it.
  pinMode(LCD_RESET_PIN, OUTPUT);
  digitalWrite(LCD_RESET_PIN, LOW);
  pinMode(LCD_CS_PIN, OUTPUT);
  digitalWrite(LCD_CS_PIN, HIGH);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
}

void holdForLightSleep() {
  for (int pin : kLightSleepHighOutputs) {
    const gpio_num_t gpio = (gpio_num_t)pin;
    gpio_set_level(gpio, 1);
    // Keep fun_ie enabled (matching Arduino OUTPUT = INPUT_OUTPUT) so
    // digitalRead(LCD_RESET_PIN) and hal::display::chipSelectLevel() keep
    // reading back the driven HIGH level.
    gpio_set_direction(gpio, GPIO_MODE_INPUT_OUTPUT);
    gpio_hold_en(gpio);
  }
}

void releaseAfterLightSleep() {
  for (int pin : kLightSleepHighOutputs) {
    const gpio_num_t gpio = (gpio_num_t)pin;
    // Per ESP-IDF driver/gpio.h: restore digital output level and direction
    // BEFORE releasing pad hold so the pin cannot glitch LOW to the 100 kOhm
    // pulldown on unhold. Keep input buffer enabled (GPIO_MODE_INPUT_OUTPUT)
    // so digitalRead() readback remains accurate after wake.
    gpio_set_level(gpio, 1);
    gpio_set_direction(gpio, GPIO_MODE_INPUT_OUTPUT);
    gpio_hold_dis(gpio);
  }
}

esp_err_t armExpanderWake() {
  const gpio_num_t pin = (gpio_num_t)IO_EXPANDER_INT_B_PIN;
  const esp_err_t result = esp_sleep_enable_ext0_wakeup(pin, 0);
  rtc_gpio_pullup_en(pin);
  rtc_gpio_pulldown_dis(pin);
  return result;
}

} }  // namespace hal::sleep_pins
