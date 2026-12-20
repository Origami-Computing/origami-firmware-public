// Kami rev-4 board bringup diagnostic — NOT the product firmware.
//
// Goal: prove the board is electrically alive and the core I2C bus works
// before we sink time into porting the HAL to the TCA6424A. Build/flash with:
//     pio run -e esp32-s3-bringup -t upload -t monitor
//
// This targets the rev-4 board AS DRAWN (before Aaron's fixes), so it has to
// work around the un-fixed hardware:
//   - Expander ~RESET is driven from GPIO45 (a VDD_SPI strap) with a 100k
//     pulldown, so the TCA6424A powers up HELD IN RESET. We drive GPIO45 HIGH
//     after boot to release it. The strap is only sampled at reset, so driving
//     it afterward does not change VDD_SPI and is safe for the octal PSRAM.
//   - Buttons/rotary/CHG/PG have no pull-ups yet — irrelevant to this scan.
//
// First boot only SCANS. It does not energize any rail. Send 'v' over the
// serial console to enable the VSYS load switch (expander P23) once you're
// happy with the idle current.

#include <Arduino.h>
#include <Wire.h>

// Emit every diagnostic byte on both available consoles:
//   - USB Serial/JTAG (the ESP32-S3's built-in HWCDC peripheral)
//   - UART0 on GPIO43/44 (TP12/TP13 on rev 4)
//
// This intentionally avoids relying on ARDUINO_USB_CDC_ON_BOOT to decide what
// the Arduino `Serial` alias means.  That alias is exactly what we are trying
// to diagnose on a board where the product connector and the test points are
// different transports.
#if ARDUINO_USB_CDC_ON_BOOT
  #define USB_CONSOLE  Serial
  #define UART_CONSOLE Serial0
#else
  #define USB_CONSOLE  USBSerial
  #define UART_CONSOLE Serial
#endif

class MirroredConsole final : public Stream {
 public:
  int available() override {
    return USB_CONSOLE.available() + UART_CONSOLE.available();
  }
  int read() override {
    if (USB_CONSOLE.available()) return USB_CONSOLE.read();
    return UART_CONSOLE.read();
  }
  int peek() override {
    if (USB_CONSOLE.available()) return USB_CONSOLE.peek();
    return UART_CONSOLE.peek();
  }
  void flush() override {
    USB_CONSOLE.flush();
    UART_CONSOLE.flush();
  }
  size_t write(uint8_t b) override {
    const size_t usb = USB_CONSOLE.write(b);
    const size_t uart = UART_CONSOLE.write(b);
    return usb || uart ? 1 : 0;
  }
  size_t write(const uint8_t* data, size_t size) override {
    const size_t usb = USB_CONSOLE.write(data, size);
    const size_t uart = UART_CONSOLE.write(data, size);
    return usb > uart ? usb : uart;
  }
  using Print::write;
};

static MirroredConsole Console;

// ---- rev-4 pin map (KiCad, rev 4, 2026-07-03) ----
static constexpr int PIN_CORE_SDA  = 15;  // CORE I2C  (expander, codec, fuel gauge)
static constexpr int PIN_CORE_SCL  = 16;
static constexpr int PIN_ACC_SDA   = 4;   // ACCESSORY I2C (IMU, STEMMA)
static constexpr int PIN_ACC_SCL   = 5;
static constexpr int PIN_IOX_RESET = 45;  // RESET_IO — strap pin, drive HIGH only after boot

// ---- expected devices, for annotating the scan ----
struct Dev { uint8_t addr; const char* name; };
static const Dev kCore[] = {
  {0x22, "TCA6424A IO expander (3V3, should appear immediately)"},
  {0x55, "BQ27220 fuel gauge"},
};
static const Dev kAcc[] = {
  {0x18, "TLV320DAC3100 codec (on VSYS rail)"},
  {0x3C, "OV5640 camera SCCB (via level shifter, needs 2V8_CAM)"},
  {0x6B, "LSM6DSL IMU (WHO_AM_I should be 0x6A)"},
};

// ---- TCA6424A command registers (SCPS193D Table 8-4) ----
static constexpr uint8_t TCA_ADDR      = 0x22;  // ADDR strapped to GND
static constexpr uint8_t TCA_OUT_PORT2 = 0x06;  // Output Port 2 (P20-P27)
static constexpr uint8_t TCA_CFG_PORT2 = 0x0E;  // Config Port 2: 1=input(default), 0=output
static constexpr uint8_t P23_BIT       = 0x08;  // EN_VSYS = P23 = bit3 of port 2

static void annotate(const Dev* tbl, size_t n, uint8_t a) {
  for (size_t i = 0; i < n; i++) {
    if (tbl[i].addr == a) { Console.printf("  %s", tbl[i].name); return; }
  }
  Console.print("  <unexpected>");
}

static int scanBus(TwoWire& w, const char* label, const Dev* tbl, size_t n) {
  Console.printf("\n[%s]\n", label);
  int found = 0;
  for (uint8_t a = 0x08; a < 0x78; a++) {
    w.beginTransmission(a);
    if (w.endTransmission() == 0) {
      Console.printf("  0x%02X", a);
      annotate(tbl, n, a);
      Console.println();
      found++;
    }
  }
  if (!found) Console.println("  (nothing responded)");
  return found;
}

static bool readByteReg(TwoWire& w, uint8_t addr, uint8_t reg, uint8_t* out) {
  w.beginTransmission(addr);
  w.write(reg);
  if (w.endTransmission(false) != 0) return false;
  if (w.requestFrom(addr, (uint8_t)1) != 1) return false;
  *out = w.read();
  return true;
}

static void reportBusLines(const char* label, int sda, int scl) {
  Console.printf("[%s lines] SDA(GPIO%d)=%d SCL(GPIO%d)=%d (idle should be 1/1)\n",
                 label, sda, digitalRead(sda), scl, digitalRead(scl));
}

static void report() {
  reportBusLines("CORE", PIN_CORE_SDA, PIN_CORE_SCL);
  scanBus(Wire,  "CORE bus  GPIO15/16", kCore, sizeof(kCore) / sizeof(kCore[0]));
  reportBusLines("ACCESSORY", PIN_ACC_SDA, PIN_ACC_SCL);
  if (digitalRead(PIN_ACC_SDA) && digitalRead(PIN_ACC_SCL)) {
    scanBus(Wire1, "ACCESSORY bus GPIO4/5", kAcc, sizeof(kAcc) / sizeof(kAcc[0]));
    uint8_t whoAmI = 0;
    if (readByteReg(Wire1, 0x6B, 0x0F, &whoAmI)) {
      Console.printf("  identity: 0x6B reg 0x0F = 0x%02X%s\n", whoAmI,
                     whoAmI == 0x6A ? " (LSM6DSL confirmed)" : " (unexpected)");
    }
  } else {
    Console.println("\n[ACCESSORY bus GPIO4/5]");
    Console.println("  SKIPPED: bus is not idle; an I2C transaction would wedge this core version");
    Wire1.end();
    pinMode(PIN_ACC_SDA, INPUT_PULLUP);
    pinMode(PIN_ACC_SCL, INPUT_PULLUP);
    delay(10);
    Console.printf("  released + internal pull-ups: SDA=%d SCL=%d",
                   digitalRead(PIN_ACC_SDA), digitalRead(PIN_ACC_SCL));
    if (!digitalRead(PIN_ACC_SDA) || !digitalRead(PIN_ACC_SCL)) {
      Console.println(" — still LOW (external short/load or wrong pins)");
    } else {
      Console.println(" — recovered (external pull-ups absent)");
    }
    Wire1.begin(PIN_ACC_SDA, PIN_ACC_SCL, 100000);
    Wire1.setTimeOut(50);
  }
  Console.println("\n0x22 (expander) alive on 3V3 = board is up. Codec/camera need the");
  Console.println("VSYS/2V8 rails on first.  commands:  r=rescan   v=enable VSYS   ?=help");
}

static void enableVsys() {
  // Configure P23 as output, then drive it high. Writes to the output register
  // only affect pins configured as outputs, so the other (input) port-2 bits
  // are don't-care here.
  Wire.beginTransmission(TCA_ADDR); Wire.write(TCA_CFG_PORT2); Wire.write((uint8_t)~P23_BIT);
  uint8_t eCfg = Wire.endTransmission();
  Wire.beginTransmission(TCA_ADDR); Wire.write(TCA_OUT_PORT2); Wire.write(P23_BIT);
  uint8_t eOut = Wire.endTransmission();
  if (eCfg == 0 && eOut == 0) {
    Console.println("\n[VSYS] enabled (expander P23 driven high) — watch your supply current");
  } else {
    Console.printf("\n[VSYS] FAILED cfg=%u out=%u — expander not acking at 0x22\n", eCfg, eOut);
  }
  delay(100);
  report();
}

void setup() {
  UART_CONSOLE.begin(115200, SERIAL_8N1, 44, 43);
  USB_CONSOLE.begin(115200);
  uint32_t t0 = millis();
  while (!USB_CONSOLE && millis() - t0 < 3000) delay(10);  // wait for host, but don't hang headless
  delay(300);

  Console.println("\n\n=== Kami rev-4 bringup diagnostic ===");
  Console.printf("chip: %s  rev%d  flash-id ok  PSRAM: %u bytes\n",
                ESP.getChipModel(), ESP.getChipRevision(), (unsigned)ESP.getPsramSize());

  // Release the TCA6424A from reset (see file header).
  pinMode(PIN_IOX_RESET, OUTPUT);
  digitalWrite(PIN_IOX_RESET, HIGH);
  delay(10);

  Wire.begin(PIN_CORE_SDA, PIN_CORE_SCL, 100000);
  Wire1.begin(PIN_ACC_SDA, PIN_ACC_SCL, 100000);
  // A missing peripheral or pull-up must produce a diagnostic, never wedge the
  // only console available during board bring-up.
  Wire.setTimeOut(50);
  Wire1.setTimeOut(50);
  report();
}

void loop() {
  if (Console.available()) {
    char c = Console.read();
    if (c == 'r' || c == '?') report();
    else if (c == 'v') enableVsys();
  }
}
