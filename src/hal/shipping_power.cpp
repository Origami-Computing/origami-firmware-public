#include "hal/shipping_power.h"
#include "hal/hal_bus.h"
#include "hal/sleep_pins.h"
#include "Pins.h"
#include <Wire.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#if defined(CONFIG_RTC_CLK_SRC_INT_8MD256) && CONFIG_RTC_CLK_SRC_INT_8MD256
#include <esp_private/esp_sleep_internal.h>
#endif

namespace hal { namespace shipping {
namespace {
constexpr uint8_t address=0x22;
// Also drive low every input that can float into the shared interrupt and
// turn shipping sleep into a boot loop: IMU/codec INT (P05/P06, unpowered with
// VSYS off) and the no-connect pins P00, P01, P10, P11 and P20.
constexpr uint8_t outputs[3]={0xff,0x87,0x79};
constexpr uint8_t levels[3]={0,0,0x40}; // camera PWDN asserted; all enables low
bool writeReg(uint8_t reg,uint8_t value) {
    Wire.beginTransmission(address); Wire.write(reg); Wire.write(value);
    return Wire.endTransmission()==0;
}
bool readReg(uint8_t reg,uint8_t& value) {
    Wire.beginTransmission(address); Wire.write(reg);
    if(Wire.endTransmission(false)!=0 || Wire.requestFrom(address,uint8_t(1))!=1) return false;
    value=Wire.read(); return true;
}
}
bool prepare() {
    hal::bus::lockI2c();
    Wire.begin(SDA_PIN,SCL_PIN); Wire.setTimeOut(50);
    bool ok=true;
    for(uint8_t p=0;p<3;++p) ok=writeReg(4+p,levels[p]) && ok;
    for(uint8_t p=0;p<3;++p) ok=writeReg(12+p,uint8_t(~outputs[p])) && ok;
    hal::bus::unlockI2c();
    // Panel and VSYS rails are off: park direct pads low so none back-feeds them.
    hal::sleep_pins::parkForRailsOff();
    pinMode(IO_EXPANDER_INT_B_PIN,INPUT_PULLUP);
    return ok && outputsOff();
}
bool read(Inputs& out) {
    uint8_t a=0,b=0,c=0;
    hal::bus::lockI2c();
    bool ok=readReg(0,a) && readReg(1,b) && readReg(2,c);
    hal::bus::unlockI2c();
    if(!ok) return false;
    out.buttons=(!(b&(1u<<5))?1:0)|(!(b&(1u<<6))?2:0)|
                (!(b&(1u<<4))?4:0)|(!(b&(1u<<3))?8:0);
    out.usb=!(c&(1u<<1));
    return true;
}
bool outputsOff() {
    hal::bus::lockI2c(); bool ok=true;
    for(uint8_t p=0;p<3;++p) {
        uint8_t latch=0,dir=0;
        ok=readReg(4+p,latch) && readReg(12+p,dir) && ok;
        ok=ok && ((latch&outputs[p])==levels[p]) && ((dir&outputs[p])==0);
    }
    hal::bus::unlockI2c(); return ok;
}
void sleep(uint32_t retrySeconds,bool expectedUsb) {
    Inputs unused{}; const bool ok=read(unused); // acknowledge all ports
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if(!ok || digitalRead(IO_EXPANDER_INT_B_PIN)==LOW) retrySeconds=30;
    else if(hal::sleep_pins::armExpanderWake()!=ESP_OK) retrySeconds=30;
    if(ok && unused.usb!=expectedUsb) retrySeconds=1;
    if(retrySeconds) esp_sleep_enable_timer_wakeup(uint64_t(retrySeconds)*1000000ULL);
#if defined(CONFIG_RTC_CLK_SRC_INT_8MD256) && CONFIG_RTC_CLK_SRC_INT_8MD256
    // The RTC slow clock is RC_FAST/256 on rev4 (no 32 kHz crystal). IDF 5.4.2
    // deep_sleep_start() powers RC_FAST down unless ESP_SLEEP_RTC_USE_RC_FAST_MODE
    // is active, which stops the RTC controller and with it the EXT0 wake: a
    // pure-EXT0 shelf sleep then never sees the USB removal/insertion edge and
    // the lock cannot be exited without a power-on reset. Keep RC_FAST on for
    // every shipping sleep, with or without a retry timer (shipping lock runs
    // before core::time::init()).
    (void)esp_sleep_pd_config(ESP_PD_DOMAIN_RC_FAST, ESP_PD_OPTION_ON);
    (void)esp_sleep_sub_mode_config(ESP_SLEEP_RTC_USE_RC_FAST_MODE, true);
#endif
    Serial.printf("[shipping] sleeping retry_s=%lu\n",(unsigned long)retrySeconds);
    Serial.flush(); esp_deep_sleep_start();
}
} }
