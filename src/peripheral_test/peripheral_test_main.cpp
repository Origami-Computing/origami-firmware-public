#include <Arduino.h>
#include <SD.h>
#include <SPI.h>
#include <Wire.h>
#include <driver/i2s.h>
#include <driver/gpio.h>
#include <esp_camera.h>
#include <esp_heap_caps.h>
#include <esp_sleep.h>
#include <math.h>

#include "Pins.h"
#include "hal/hal_audio.h"
#include "hal/hal_bus.h"
#include "hal/hal_camera.h"
#include "hal/hal_display.h"
#include "hal/hal_imu.h"
#include "hal/hal_io.h"
#include "hal/hal_sd.h"

namespace {

constexpr uint8_t kFuelGaugeAddr = 0x55;
constexpr uint8_t kCodecAddr = 0x18;
constexpr uint8_t kImuAddr = 0x6B;
constexpr uint8_t kCameraAddr = 0x3C;
constexpr size_t kLineCapacity = 160;

char s_line[kLineCapacity] = {};
size_t s_lineLen = 0;
bool s_vsysOn = false;
bool s_accessoryBusStarted = false;
bool s_displayInitialized = false;
bool s_cameraInitialized = false;
bool s_imuInitialized = false;
bool s_buttonModeEnabled = true;
bool s_profileActive = false;
size_t s_selectedProfile = 0;
static constexpr const char* kProfiles[] = {
    "off", "vsys", "stemma", "display", "camera", "audio", "sd", "all"};
static constexpr size_t kProfileCount = sizeof(kProfiles) / sizeof(kProfiles[0]);

struct InputSample {
  uint32_t elapsed;
  uint8_t p0;
  uint8_t p1;
  uint8_t p2;
  uint8_t direct;
  bool irqLatched;
};
InputSample s_inputCapture[128] = {};
size_t s_inputCaptureCount = 0;

bool parseOnOff(const char* value, bool* out) {
  if (!value || !out) return false;
  if (!strcasecmp(value, "on") || !strcmp(value, "1") || !strcasecmp(value, "high") ||
      !strcasecmp(value, "release")) {
    *out = true;
    return true;
  }
  if (!strcasecmp(value, "off") || !strcmp(value, "0") || !strcasecmp(value, "low") ||
      !strcasecmp(value, "assert")) {
    *out = false;
    return true;
  }
  return false;
}

uint32_t parseSeconds(const char* value, uint32_t fallback, uint32_t maximum = 3600) {
  if (!value || !*value) return fallback;
  char* end = nullptr;
  const unsigned long parsed = strtoul(value, &end, 10);
  if (end == value || *end != '\0') return fallback;
  return parsed > maximum ? maximum : (uint32_t)parsed;
}

bool i2cProbe(TwoWire& bus, uint8_t address) {
  bus.beginTransmission(address);
  return bus.endTransmission(true) == 0;
}

bool readI2cWord(TwoWire& bus, uint8_t address, uint8_t command, uint16_t* out) {
  if (!out) return false;
  bus.beginTransmission(address);
  bus.write(command);
  if (bus.endTransmission(false) != 0) return false;
  if (bus.requestFrom((int)address, 2, (int)true) != 2) return false;
  const uint8_t lo = (uint8_t)bus.read();
  const uint8_t hi = (uint8_t)bus.read();
  *out = (uint16_t)lo | ((uint16_t)hi << 8);
  return true;
}

void startAccessoryBus() {
  if (s_accessoryBusStarted) return;
  Wire1.begin(ACC_SDA_PIN, ACC_SCL_PIN);
  Wire1.setClock(100000);
  Wire1.setTimeOut(50);
  s_accessoryBusStarted = true;
}

void restartAccessoryBus() {
  if (s_accessoryBusStarted) {
    Wire1.end();
    delay(20);
  }
  s_accessoryBusStarted = false;
  startAccessoryBus();
}

void setVsys(bool on) {
  hal::io::setEnVsys(on);
  s_vsysOn = on;
  if (on) {
    delay(75);
    restartAccessoryBus();
  }
  Serial.printf("[rail] VSYS=%d\n", on ? 1 : 0);
}

void stopActiveDrivers() {
  if (s_cameraInitialized || hal::camera::initialized()) {
    hal::camera::deinit();
    s_cameraInitialized = false;
  }
  hal::audio::deinitMic();
  hal::audio::txEnd();
  if (hal::sd::mounted()) hal::sd::end();
}

void safeOff() {
  stopActiveDrivers();
  hal::display::setBacklight(false);
  digitalWrite(LCD_RESET_PIN, LOW);
  hal::display::setEnabled(false);
  hal::io::setCameraPwdn(true);
  hal::io::setCameraReset(false);
  hal::io::enableRegulators(false, false);
  hal::io::setAudioReset(true);
  hal::io::setStemmaPower(false);
  hal::io::setVibration(false);
  setVsys(false);
  pinMode(LCD_CS_PIN, OUTPUT);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(LCD_CS_PIN, HIGH);
  digitalWrite(SD_CS, HIGH);
  s_displayInitialized = false;
  s_profileActive = false;
  Serial.println("[profile] SAFE_OFF: all controllable accessory outputs off; camera/audio held reset");
}

void printOutputState(const char* tag = "state") {
  uint8_t p0 = 0, p1 = 0, p2 = 0;
  const bool ok = hal::io::readExpanderInputs(&p0, &p1, &p2);
  Serial.printf("[%s] read=%d P0=%02X P1=%02X P2=%02X "
                "2V8=%d 1V8=%d VIBE=%d STEMMA=%d AUDIO_RST_N=%d "
                "VSYS=%d DISP_EN=%d DISP_BL=%d CAM_RST_N=%d CAM_PWDN=%d\n",
                tag, ok ? 1 : 0, p0, p1, p2,
                (p0 >> (IOX_REGULATOR_2V8_EN & 7)) & 1,
                (p0 >> (IOX_REGULATOR_1V8_EN & 7)) & 1,
                (p0 >> (IOX_VIBRATION_MOTOR & 7)) & 1,
                (p0 >> (IOX_STEMMA_POWER_EN & 7)) & 1,
                (p1 >> (IOX_AUDIO_RESET & 7)) & 1,
                (p2 >> (IOX_EN_VSYS & 7)) & 1,
                (p2 >> (IOX_DISPLAY_EN & 7)) & 1,
                (p1 >> (IOX_DISPLAY_BL & 7)) & 1,
                (p2 >> (IOX_CAMERA_RESET & 7)) & 1,
                (p2 >> (IOX_CAMERA_PWDN & 7)) & 1);
}

void printInputState(uint32_t elapsed = 0, int latchedOverride = -1) {
  uint8_t p0 = 0, p1 = 0, p2 = 0;
  const bool ok = hal::io::readExpanderInputs(&p0, &p1, &p2);
  Serial.printf("[inputs] t=%lu read=%d P0=%02X P1=%02X P2=%02X "
                "IMU_INT=%d AUDIO_INT=%d PWRSW=%d C=%d B=%d A=%d "
                "PG_N=%d CHG_N=%d SD_DET_N=%d ROT=%d%d TCA_INT_N=%d latched=%d\n",
                (unsigned long)elapsed, ok ? 1 : 0, p0, p1, p2,
                (p0 >> (IOX_IMU_INT1 & 7)) & 1,
                (p0 >> (IOX_AUDIO_INT & 7)) & 1,
                (p1 >> (IOX_PWRSW & 7)) & 1,
                (p1 >> (IOX_BUTTON_C & 7)) & 1,
                (p1 >> (IOX_BUTTON_B & 7)) & 1,
                (p1 >> (IOX_BUTTON_A & 7)) & 1,
                (p2 >> (IOX_CHARGER_PG & 7)) & 1,
                (p2 >> (IOX_CHARGER_CHG & 7)) & 1,
                (p2 >> (IOX_SD_DETECT & 7)) & 1,
                digitalRead(ROTARY_A_PIN), digitalRead(ROTARY_B_PIN),
                digitalRead(IO_EXPANDER_INT_B_PIN),
                latchedOverride >= 0 ? latchedOverride :
                    (hal::io::buttonInterruptPending() ? 1 : 0));
}

void scanBus(TwoWire& bus, const char* name, bool externalOnly = false) {
  Serial.printf("[i2c] scanning %s\n", name);
  unsigned found = 0;
  unsigned external = 0;
  for (uint8_t address = 0x08; address < 0x78; ++address) {
    if (!i2cProbe(bus, address)) continue;
    ++found;
    const bool onboard = address == 0x18 || address == 0x22 || address == 0x3C ||
                         address == 0x55 || address == 0x6B;
    if (!onboard) ++external;
    if (!externalOnly || !onboard) {
      const char* label = address == 0x22 ? "TCA6424A" :
                          address == 0x55 ? "BQ27220" :
                          address == 0x18 ? "TLV320DAC3100" :
                          address == 0x3C ? "camera SCCB" :
                          address == 0x6B ? "LSM6DSL" : "external/unknown";
      Serial.printf("[i2c] 0x%02X %s\n", address, label);
    }
  }
  Serial.printf("[i2c] %s found=%u external=%u\n", name, found, external);
}

bool readFuelGauge(bool print = true) {
  uint16_t temp = 0, mv = 0, status = 0, currentRaw = 0;
  uint16_t remaining = 0, full = 0, soc = 0, health = 0, op = 0;
  const bool ok = readI2cWord(Wire, kFuelGaugeAddr, 0x06, &temp) &&
                  readI2cWord(Wire, kFuelGaugeAddr, 0x08, &mv) &&
                  readI2cWord(Wire, kFuelGaugeAddr, 0x0A, &status) &&
                  readI2cWord(Wire, kFuelGaugeAddr, 0x0C, &currentRaw) &&
                  readI2cWord(Wire, kFuelGaugeAddr, 0x10, &remaining) &&
                  readI2cWord(Wire, kFuelGaugeAddr, 0x12, &full) &&
                  readI2cWord(Wire, kFuelGaugeAddr, 0x2C, &soc) &&
                  readI2cWord(Wire, kFuelGaugeAddr, 0x2E, &health) &&
                  readI2cWord(Wire, kFuelGaugeAddr, 0x3A, &op);
  if (!ok) {
    if (print) Serial.println("[fuel] RESULT=FAIL I2C register read");
    return false;
  }
  if (print) {
    const int32_t deciC = (int32_t)temp - 2731;
    Serial.printf("[fuel] RESULT=%s voltage=%u_mV current=%d_mA temp=%ld.%01ld_C "
                  "soc=%u%% remaining=%u_mAh full=%u_mAh health=%u%% "
                  "present=%d initialized=%d discharging=%d raw=%04X op=%04X\n",
                  (mv >= 2000 && mv <= 6000 && soc <= 100) ? "PASS" : "FAIL",
                  mv, (int16_t)currentRaw, (long)(deciC / 10),
                  (long)labs(deciC % 10), soc, remaining, full, health,
                  (status >> 3) & 1, (op >> 5) & 1, status & 1,
                  status, op);
  }
  return mv >= 2000 && mv <= 6000 && soc <= 100;
}

void fuelWatch(uint32_t seconds) {
  const uint32_t start = millis();
  do {
    readFuelGauge(true);
    const uint32_t until = millis() + 500;
    while ((int32_t)(millis() - until) < 0) delay(10);
  } while ((uint32_t)(millis() - start) < seconds * 1000u);
}

void watchInputs(uint32_t seconds) {
  Serial.println("[inputs] actuate A/B/C, PWRSW, encoder, SD detect, headset, and IMU");
  uint8_t old0 = 0, old1 = 0, old2 = 0;
  int oldA = -1, oldB = -1, oldIrq = -1;
  bool first = true;
  const uint32_t start = millis();
  while ((uint32_t)(millis() - start) < seconds * 1000u) {
    uint8_t p0 = 0, p1 = 0, p2 = 0;
    const bool ok = hal::io::readExpanderInputs(&p0, &p1, &p2);
    const int a = digitalRead(ROTARY_A_PIN);
    const int b = digitalRead(ROTARY_B_PIN);
    const int irq = digitalRead(IO_EXPANDER_INT_B_PIN);
    const bool latched = hal::io::buttonInterruptPending();
    if (ok && (first || p0 != old0 || p1 != old1 || p2 != old2 || a != oldA ||
               b != oldB || irq != oldIrq || latched)) {
      printInputState(millis() - start, latched ? 1 : 0);
      old0 = p0; old1 = p1; old2 = p2;
      oldA = a; oldB = b; oldIrq = irq;
      first = false;
    }
    delay(10);
  }
  Serial.println("[inputs] done");
}

void dumpInputCapture() {
  Serial.printf("[input-capture] samples=%u\n", (unsigned)s_inputCaptureCount);
  for (size_t i = 0; i < s_inputCaptureCount; ++i) {
    const InputSample& s = s_inputCapture[i];
    Serial.printf("[input-capture] t=%lu P0=%02X P1=%02X P2=%02X ROT=%d%d "
                  "TCA_INT_N=%d latched=%d PG_N=%d CHG_N=%d SD_DET_N=%d "
                  "PWRSW=%d C=%d B=%d A=%d\n",
                  (unsigned long)s.elapsed, s.p0, s.p1, s.p2,
                  (s.direct >> 2) & 1, (s.direct >> 1) & 1, s.direct & 1,
                  s.irqLatched ? 1 : 0,
                  (s.p2 >> (IOX_CHARGER_PG & 7)) & 1,
                  (s.p2 >> (IOX_CHARGER_CHG & 7)) & 1,
                  (s.p2 >> (IOX_SD_DETECT & 7)) & 1,
                  (s.p1 >> (IOX_PWRSW & 7)) & 1,
                  (s.p1 >> (IOX_BUTTON_C & 7)) & 1,
                  (s.p1 >> (IOX_BUTTON_B & 7)) & 1,
                  (s.p1 >> (IOX_BUTTON_A & 7)) & 1);
  }
}

void captureInputs(uint32_t seconds) {
  s_inputCaptureCount = 0;
  bool first = true;
  InputSample previous{};
  const uint32_t start = millis();
  Serial.printf("[input-capture] recording %lu_s in RAM; USB may be unplugged/replugged. "
                "Run 'inputs dump' afterward.\n", (unsigned long)seconds);
  Serial.flush();
  while ((uint32_t)(millis() - start) < seconds * 1000u) {
    InputSample current{};
    current.elapsed = millis() - start;
    if (!hal::io::readExpanderInputs(&current.p0, &current.p1, &current.p2)) {
      delay(10);
      continue;
    }
    current.direct = (uint8_t)((digitalRead(ROTARY_A_PIN) << 2) |
                               (digitalRead(ROTARY_B_PIN) << 1) |
                               digitalRead(IO_EXPANDER_INT_B_PIN));
    current.irqLatched = hal::io::buttonInterruptPending();
    const bool changed = first || current.p0 != previous.p0 ||
                         current.p1 != previous.p1 || current.p2 != previous.p2 ||
                         current.direct != previous.direct || current.irqLatched;
    if (changed && s_inputCaptureCount < sizeof(s_inputCapture) / sizeof(s_inputCapture[0])) {
      s_inputCapture[s_inputCaptureCount++] = current;
      previous = current;
      first = false;
    }
    delay(10);
  }
  Serial.printf("[input-capture] complete samples=%u\n", (unsigned)s_inputCaptureCount);
  dumpInputCapture();
}

void encoderWatch(uint32_t seconds) {
  // Standard 4-bit transition table; four valid quarter-steps per detent.
  static constexpr int8_t table[16] = {
      0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0};
  uint8_t previous = (digitalRead(ROTARY_A_PIN) << 1) | digitalRead(ROTARY_B_PIN);
  int transitions = 0;
  const uint32_t start = millis();
  Serial.println("[encoder] rotate both directions");
  while ((uint32_t)(millis() - start) < seconds * 1000u) {
    const uint8_t current = (digitalRead(ROTARY_A_PIN) << 1) | digitalRead(ROTARY_B_PIN);
    if (current != previous) {
      const int8_t delta = table[(previous << 2) | current];
      transitions += delta;
      Serial.printf("[encoder] t=%lu state=%u%u delta=%d quarter_total=%d detents=%.2f\n",
                    (unsigned long)(millis() - start), current >> 1, current & 1,
                    delta, transitions, transitions / 4.0f);
      previous = current;
    }
    delay(1);
  }
  Serial.printf("[encoder] done quarter_total=%d approximate_detents=%.2f result=%s\n",
                transitions, transitions / 4.0f, transitions ? "PASS" : "NO_MOTION");
}

const char* cardTypeName(uint8_t type) {
  switch (type) {
    case CARD_MMC: return "MMC";
    case CARD_SD: return "SDSC";
    case CARD_SDHC: return "SDHC/SDXC";
    default: return "NONE/UNKNOWN";
  }
}

bool ensureSdMounted() {
  if (!s_vsysOn) setVsys(true);
  if (!hal::io::sdDetect()) {
    Serial.println("[sd] RESULT=FAIL detect=0");
    return false;
  }
  if (hal::sd::mounted()) return true;
  const bool mounted = hal::sd::begin(10000000);
  Serial.printf("[sd] mount=%d spi_hz=10000000\n", mounted ? 1 : 0);
  return mounted;
}

bool sdTest() {
  if (!ensureSdMounted()) return false;
  const uint8_t type = SD.cardType();
  const uint64_t size = SD.cardSize();
  static constexpr char path[] = "/ee_peripheral_test.tmp";
  static constexpr char payload[] = "origami-ee-peripheral-test\n";
  SD.remove(path);
  const bool wrote = hal::sd::writeFile(path,
      reinterpret_cast<const uint8_t*>(payload), strlen(payload));
  char back[64] = {};
  const size_t n = wrote ? hal::sd::readFile(path, back, sizeof(back)) : 0;
  const bool read = n == strlen(payload) && !memcmp(back, payload, n);
  const bool removed = hal::sd::removeFile(path) && !SD.exists(path);
  const bool pass = type != CARD_NONE && size > 0 && wrote && read && removed;
  Serial.printf("[sd] RESULT=%s detect=1 type=%s size=%llu_MiB write=%d read=%d delete=%d\n",
                pass ? "PASS" : "FAIL", cardTypeName(type),
                (unsigned long long)(size / (1024u * 1024u)),
                wrote, read, removed);
  return pass;
}

bool ensureImu() {
  if (s_imuInitialized && hal::imu::isReady()) return true;
  if (!s_vsysOn) setVsys(true);
  s_imuInitialized = hal::imu::init();
  Serial.printf("[imu] init=%d\n", s_imuInitialized ? 1 : 0);
  return s_imuInitialized;
}

bool imuTest() {
  if (!ensureImu()) return false;
  unsigned good = 0;
  int32_t accel[3] = {}, gyro[3] = {};
  for (unsigned i = 0; i < 20; ++i) {
    if (hal::imu::readAxes(accel, gyro)) ++good;
    delay(20);
  }
  Serial.printf("[imu] RESULT=%s samples=%u/20 accel_mg=%ld,%ld,%ld gyro_mdps=%ld,%ld,%ld\n",
                good == 20 ? "PASS" : "FAIL", good,
                (long)accel[0], (long)accel[1], (long)accel[2],
                (long)gyro[0], (long)gyro[1], (long)gyro[2]);
  return good == 20;
}

bool imuInterruptTest() {
  if (!ensureImu() || !hal::imu::setAccelDataReadyInterrupt(true)) {
    Serial.println("[imu-int] RESULT=FAIL route");
    return false;
  }
  bool high = false;
  bool low = false;
  uint8_t p0 = 0, p1 = 0, p2 = 0;
  const uint32_t highDeadline = millis() + 250;
  while ((int32_t)(millis() - highDeadline) < 0) {
    if (hal::io::readExpanderInputs(&p0, &p1, &p2) &&
        ((p0 >> (IOX_IMU_INT1 & 7)) & 1)) {
      high = true;
      break;
    }
    delay(2);
  }
  int32_t accel[3] = {}, gyro[3] = {};
  const bool sample = hal::imu::readAxes(accel, gyro);
  const bool restored = hal::imu::setAccelDataReadyInterrupt(false);
  const uint32_t lowDeadline = millis() + 100;
  while ((int32_t)(millis() - lowDeadline) < 0) {
    if (hal::io::readExpanderInputs(&p0, &p1, &p2) &&
        !((p0 >> (IOX_IMU_INT1 & 7)) & 1)) {
      low = true;
      break;
    }
    delay(2);
  }
  const bool pass = high && low && sample && restored;
  Serial.printf("[imu-int] RESULT=%s high=%d low=%d sample=%d restore=%d\n",
                pass ? "PASS" : "FAIL", high, low, sample, restored);
  return pass;
}

bool displayInit() {
  if (!s_vsysOn) setVsys(true);
  s_displayInitialized = hal::display::coldResetAndInit(300, 150);
  if (s_displayInitialized) {
    hal::display::setCanvasRedirect(false);
    hal::display::directTft().setRotation(0);
    hal::display::directTft().fillScreen(TFT_BLACK);
  }
  Serial.printf("[display] init=%d EN=%d BL=%d RST_N=%d TE_edges=%lu\n",
                s_displayInitialized, hal::io::displayEnableReadback(),
                hal::io::backlightReadback(), digitalRead(LCD_RESET_PIN),
                (unsigned long)hal::display::teEdgeCount());
  return s_displayInitialized;
}

uint16_t colorFromName(const char* name) {
  if (!name || !strcasecmp(name, "black")) return TFT_BLACK;
  if (!strcasecmp(name, "red")) return TFT_RED;
  if (!strcasecmp(name, "green")) return TFT_GREEN;
  if (!strcasecmp(name, "blue")) return TFT_BLUE;
  if (!strcasecmp(name, "white")) return TFT_WHITE;
  if (!strcasecmp(name, "yellow")) return TFT_YELLOW;
  if (!strcasecmp(name, "cyan")) return TFT_CYAN;
  if (!strcasecmp(name, "magenta")) return TFT_MAGENTA;
  return TFT_BLACK;
}

void displayFill(const char* color) {
  if (!s_displayInitialized && !displayInit()) return;
  hal::display::directTft().fillScreen(colorFromName(color));
  hal::display::setBacklight(true);
  Serial.printf("[display] fill=%s BL=1 TE_edges=%lu\n", color ? color : "black",
                (unsigned long)hal::display::teEdgeCount());
}

bool displayTest() {
  if (!s_displayInitialized && !displayInit()) return false;
  TFT_eSPI& tft = hal::display::directTft();
  const uint32_t before = hal::display::teEdgeCount();
  const uint16_t colors[] = {TFT_RED, TFT_GREEN, TFT_BLUE, TFT_WHITE, TFT_BLACK};
  for (uint16_t color : colors) {
    tft.fillScreen(color);
    hal::display::setBacklight(true);
    delay(400);
  }
  // Leave a high-contrast checkerboard for visual inspection.
  for (int y = 0; y < 280; y += 20) {
    for (int x = 0; x < 240; x += 20) {
      tft.fillRect(x, y, 20, 20, ((x + y) / 20) & 1 ? TFT_WHITE : TFT_BLUE);
    }
  }
  delay(200);
  const uint32_t edges = hal::display::teEdgeCount() - before;
  const bool pass = edges > 0 && hal::io::displayEnableReadback() &&
                    hal::io::backlightReadback();
  Serial.printf("[display] RESULT=%s TE_delta=%lu (confirm colors/checkerboard visually)\n",
                pass ? "PASS" : "FAIL", (unsigned long)edges);
  return pass;
}

void displayOff() {
  hal::display::setBacklight(false);
  digitalWrite(LCD_RESET_PIN, LOW);
  hal::display::setEnabled(false);
  s_displayInitialized = false;
  Serial.println("[display] OFF BL=0 RST_N=0 EN=0");
}

bool cameraTest(unsigned frames = 3) {
  hal::audio::deinitMic();
  hal::audio::txEnd();
  if (!s_vsysOn) setVsys(true);
  const bool init = hal::camera::init(HAL_CAMERA_FRAMESIZE_QVGA,
                                      HAL_CAMERA_PIXFORMAT_JPEG);
  s_cameraInitialized = init;
  unsigned good = 0;
  size_t minBytes = SIZE_MAX, maxBytes = 0;
  for (unsigned i = 0; init && i < frames; ++i) {
    hal::camera::CameraFrame frame{};
    if (!hal::camera::getFrame(&frame)) break;
    const bool jpeg = frame.len >= 4 && frame.buf[0] == 0xFF && frame.buf[1] == 0xD8 &&
                      frame.buf[frame.len - 2] == 0xFF && frame.buf[frame.len - 1] == 0xD9;
    const bool dims = frame.width == 320 && frame.height == 240;
    if (jpeg && dims) {
      ++good;
      minBytes = min(minBytes, frame.len);
      maxBytes = max(maxBytes, frame.len);
    }
    Serial.printf("[camera] frame=%u bytes=%u dims=%ux%u jpeg=%d\n",
                  i + 1, (unsigned)frame.len, frame.width, frame.height, jpeg);
    hal::camera::returnFrame();
  }
  hal::camera::deinit();
  s_cameraInitialized = false;
  const bool pass = init && good == frames;
  Serial.printf("[camera] RESULT=%s frames=%u/%u bytes=%u..%u; external 24MHz clock "
                "functionally required for this capture (scope Y1 for direct frequency proof)\n",
                pass ? "PASS" : "FAIL", good, frames,
                good ? (unsigned)minBytes : 0, (unsigned)maxBytes);
  return pass;
}

bool cameraHold() {
  hal::audio::deinitMic();
  hal::audio::txEnd();
  if (!s_vsysOn) setVsys(true);
  s_cameraInitialized = hal::camera::init(HAL_CAMERA_FRAMESIZE_QVGA,
                                           HAL_CAMERA_PIXFORMAT_JPEG);
  Serial.printf("[camera] HOLD=%d: camera active; scope Y1=24MHz oscillator, PCLK/HREF/VSYNC/data. "
                "Use 'camera off' afterward.\n", s_cameraInitialized);
  return s_cameraInitialized;
}

void cameraOff() {
  if (s_cameraInitialized || hal::camera::initialized()) hal::camera::deinit();
  s_cameraInitialized = false;
  hal::io::setCameraPwdn(true);
  hal::io::setCameraReset(false);
  hal::io::enableRegulators(false, false);
  Serial.println("[camera] OFF 2V8=0 1V8=0 RESET_N=0 PWDN=1");
}

bool prepareAudio(hal::audio::OutputRoute route, bool clock) {
  if (s_cameraInitialized) cameraOff();
  if (!s_vsysOn) setVsys(true);
  hal::audio::deinitMic();
  hal::audio::txEnd();
  hal::audio::hardwareReset();
  const bool codec = hal::audio::initCodec(kCodecAddr);
  const bool playback = codec && hal::audio::configureForPlayback();
  if (playback) hal::audio::setOutputRoute(route);
  const bool tx = !clock || (playback && hal::audio::txBegin(44100));
  Serial.printf("[audio] codec=%d playback=%d clock=%d route=%u\n",
                codec, playback, tx, (unsigned)route);
  return codec && playback && tx;
}

bool audioTone(hal::audio::OutputRoute route, uint32_t seconds) {
  if (!prepareAudio(route, true)) return false;
  int16_t samples[512];
  double phase = 0.0;
  size_t total = 0;
  const uint32_t deadline = millis() + seconds * 1000u;
  while ((int32_t)(millis() - deadline) < 0) {
    for (size_t i = 0; i < 256; ++i) {
      const int16_t sample = (int16_t)(sin(phase) * 6000.0);
      samples[2 * i] = sample;
      samples[2 * i + 1] = sample;
      phase += 2.0 * M_PI * 440.0 / 44100.0;
      if (phase >= 2.0 * M_PI) phase -= 2.0 * M_PI;
    }
    size_t written = 0;
    const esp_err_t err = hal::audio::txWrite(samples, 512, &written, pdMS_TO_TICKS(100));
    total += written;
    if (err != ESP_OK) {
      Serial.printf("[audio] write error=%d\n", (int)err);
      break;
    }
  }
  hal::audio::txEnd();
  const bool pass = total > 0;
  Serial.printf("[audio] RESULT=%s tone=440Hz seconds=%lu bytes=%u (confirm acoustically)\n",
                pass ? "PASS" : "FAIL", (unsigned long)seconds, (unsigned)total);
  return pass;
}

void audioIdle(hal::audio::OutputRoute route) {
  const bool ok = prepareAudio(route, true);
  Serial.printf("[audio] IDLE=%d I2S clocks and selected analog output remain on; use 'audio off'\n", ok);
}

void audioOff() {
  hal::audio::deinitMic();
  hal::audio::txEnd();
  hal::io::setAudioReset(true);
  Serial.println("[audio] OFF I2S=0 AUDIO_RST_N=0");
}

const char* headsetName(uint8_t status) {
  switch (status) {
    case TLV320_HEADSET_NONE: return "NONE";
    case TLV320_HEADSET_WITHOUT_MIC: return "HEADPHONES";
    case TLV320_HEADSET_WITH_MIC: return "HEADSET_WITH_MIC";
    default: return "INVALID";
  }
}

void headsetWatch(uint32_t seconds) {
  if (!prepareAudio(hal::audio::OutputRoute::HeadphonesOnly, true) ||
      !hal::audio::configureHeadsetDetection()) {
    Serial.println("[headset] RESULT=FAIL setup");
    hal::audio::txEnd();
    return;
  }
  uint8_t previous = 0xFF;
  const uint32_t start = millis();
  Serial.println("[headset] insert/remove plug now");
  while ((uint32_t)(millis() - start) < seconds * 1000u) {
    const uint8_t status = hal::audio::headsetStatus();
    const uint8_t flags = hal::audio::headsetIrqFlags(true);
    if (status != previous || flags) {
      uint8_t detect = 0xFF, rawStatus = 0xFF;
      uint8_t p0 = 0, p1 = 0, p2 = 0;
      hal::io::readExpanderInputs(&p0, &p1, &p2);
      hal::audio::readRegister(0, 67, &detect);
      hal::audio::readRegister(0, 46, &rawStatus);
      Serial.printf("[headset] t=%lu status=%u %s irq=%02X P0R67=%02X P0R46=%02X AUDIO_INT=%d\n",
                    (unsigned long)(millis() - start), status, headsetName(status), flags,
                    detect, rawStatus,
                    (p0 >> (IOX_AUDIO_INT & 7)) & 1);
      previous = status;
    }
    delay(100);
  }
  hal::audio::txEnd();
  Serial.printf("[headset] done final=%s\n", headsetName(previous));
}

bool micTest(uint32_t seconds) {
  if (s_cameraInitialized) cameraOff();
  if (!s_vsysOn) setVsys(true);
  hal::audio::txEnd();
  hal::audio::deinitMic();
  hal::audio::hardwareReset();
  const bool codec = hal::audio::initCodec(kCodecAddr);
  const bool mic = codec && hal::audio::initMic();
  uint64_t count = 0, squares = 0, absolute = 0;
  uint32_t errors = 0;
  int32_t minSample = INT32_MAX, maxSample = INT32_MIN;
  int32_t raw[256];
  const uint32_t deadline = millis() + seconds * 1000u;
  while (mic && (int32_t)(millis() - deadline) < 0) {
    size_t bytes = 0;
    const esp_err_t err = hal::audio::readMic(raw, sizeof(raw), &bytes, pdMS_TO_TICKS(100));
    if (err != ESP_OK) {
      ++errors;
      continue;
    }
    const size_t samples = bytes / sizeof(raw[0]);
    for (size_t i = 0; i < samples; ++i) {
      const int32_t sample = raw[i] >> 16;
      minSample = min(minSample, sample);
      maxSample = max(maxSample, sample);
      const int64_t wide = sample;
      squares += (uint64_t)(wide * wide);
      absolute += (uint64_t)(sample < 0 ? -wide : wide);
    }
    count += samples;
  }
  hal::audio::endMicSession();
  const uint32_t rms = count ? (uint32_t)sqrt((double)squares / count) : 0;
  const uint32_t meanAbs = count ? (uint32_t)(absolute / count) : 0;
  const bool pass = codec && mic && count >= seconds * 40000u &&
                    maxSample > minSample && rms > 1;
  Serial.printf("[mic] RESULT=%s samples=%llu errors=%u min=%ld max=%ld rms=%u meanAbs=%u\n",
                pass ? "PASS" : "FAIL", (unsigned long long)count, errors,
                (long)minSample, (long)maxSample, rms, meanAbs);
  return pass;
}

void applyProfile(const char* name) {
  if (!name || !strcasecmp(name, "off") || !strcasecmp(name, "core")) {
    if (name && !strcasecmp(name, "off")) s_selectedProfile = 0;
    safeOff();
    return;
  }
  bool known = false;
  for (size_t i = 1; i < kProfileCount; ++i) {
    if (!strcasecmp(name, kProfiles[i])) {
      s_selectedProfile = i;
      known = true;
      break;
    }
  }
  if (!known) {
    Serial.println("[profile] unknown; use off|core|vsys|stemma|display|camera|audio|sd|all");
    return;
  }
  safeOff();
  if (!strcasecmp(name, "vsys")) {
    setVsys(true);
  } else if (!strcasecmp(name, "stemma")) {
    hal::io::setStemmaPower(true);
  } else if (!strcasecmp(name, "display")) {
    setVsys(true);
    displayInit();
    hal::display::setBacklight(true);
  } else if (!strcasecmp(name, "camera")) {
    setVsys(true);
    hal::io::enableRegulators(true, false);
    delay(10);
    hal::io::enableRegulators(true, true);
    hal::io::setCameraPwdn(false);
    hal::io::setCameraReset(true);
  } else if (!strcasecmp(name, "audio")) {
    setVsys(true);
    hal::io::setAudioReset(false);
  } else if (!strcasecmp(name, "sd")) {
    setVsys(true);
    ensureSdMounted();
  } else if (!strcasecmp(name, "all")) {
    setVsys(true);
    hal::io::setStemmaPower(true);
    hal::io::enableRegulators(true, true);
    hal::io::setCameraPwdn(false);
    hal::io::setCameraReset(true);
    hal::io::setAudioReset(false);
    hal::display::setEnabled(true);
    digitalWrite(LCD_RESET_PIN, HIGH);
    hal::display::setBacklight(true);
  }
  s_profileActive = true;
  printOutputState("profile");
  Serial.printf("[profile] %s held indefinitely; use 'profile off' before rewiring\n", name);
}

void setOutput(const char* name, const char* value) {
  bool on = false;
  if (!name || !parseOnOff(value, &on)) {
    Serial.println("usage: set NAME on|off");
    return;
  }
  if (!strcasecmp(name, "vsys")) {
    if (!on) {
      stopActiveDrivers();
      hal::io::setAudioReset(true);
      hal::io::setCameraPwdn(true);
      hal::io::setCameraReset(false);
      hal::io::enableRegulators(false, false);
    }
    setVsys(on);
  } else if (!strcasecmp(name, "cam1v8") || !strcasecmp(name, "1v8cam")) {
    if (on && !s_vsysOn) setVsys(true);
    hal::io::setCamera1v8Enable(on);
  } else if (!strcasecmp(name, "cam2v8") || !strcasecmp(name, "2v8cam")) {
    if (on && !s_vsysOn) setVsys(true);
    uint8_t p0 = 0, p1 = 0, p2 = 0;
    hal::io::readExpanderInputs(&p0, &p1, &p2);
    const bool oneV8 = ((p0 >> (IOX_REGULATOR_1V8_EN & 7)) & 1) != 0;
    hal::io::enableRegulators(on, oneV8);
  } else if (!strcasecmp(name, "stemma")) {
    hal::io::setStemmaPower(on);
  } else if (!strcasecmp(name, "vibe")) {
    hal::io::setVibration(on);
  } else if (!strcasecmp(name, "display") || !strcasecmp(name, "disp_en")) {
    hal::display::setEnabled(on);
  } else if (!strcasecmp(name, "backlight") || !strcasecmp(name, "disp_bl")) {
    hal::display::setBacklight(on);
  } else if (!strcasecmp(name, "cam_reset_n")) {
    hal::io::setCameraReset(on);
  } else if (!strcasecmp(name, "cam_pwdn")) {
    hal::io::setCameraPwdn(on);
  } else if (!strcasecmp(name, "audio_reset_n")) {
    hal::io::setAudioReset(!on);
  } else {
    Serial.println("unknown NAME: vsys cam1v8 cam2v8 stemma vibe display backlight cam_reset_n cam_pwdn audio_reset_n");
    return;
  }
  printOutputState("set");
}

void printMemory() {
  Serial.printf("[memory] internal_free=%u internal_largest=%u dma_largest=%u "
                "psram_free=%u psram_largest=%u\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

void enterDeepSleep(uint32_t seconds) {
  safeOff();
  // Reading all input registers releases any already-latched TCA ~INT state.
  uint8_t p0 = 0, p1 = 0, p2 = 0;
  hal::io::readExpanderInputs(&p0, &p1, &p2);
  (void)hal::io::buttonInterruptPending();
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  const esp_err_t ext = esp_sleep_enable_ext0_wakeup(GPIO_NUM_1, 0);
  if (seconds) esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
  // Hold direct control pins so the sleeping MCU cannot float them and
  // parasitically power a shared-SPI peripheral. The TCA retains its own output
  // latches while its core supply remains present.
  gpio_hold_en((gpio_num_t)LCD_RESET_PIN);
  gpio_hold_en((gpio_num_t)LCD_CS_PIN);
  gpio_hold_en((gpio_num_t)SD_CS);
  gpio_deep_sleep_hold_en();
  Serial.printf("[sleep] DEEP now: safe outputs, TCA_INT_N wake=%d, timer=%lu_s. "
                "USB serial will disconnect. Measure on battery with USB unplugged.\n",
                (int)ext, (unsigned long)seconds);
  Serial.flush();
  delay(100);
  esp_deep_sleep_start();
}

void printButtonModeStatus() {
  Serial.printf("[buttons] mode=%s selected=%s active=%d mapping: "
                "A=next B=previous C=toggle PWRSW=safe-off/hold-2s-deep-sleep\n",
                s_buttonModeEnabled ? "ON" : "OFF",
                kProfiles[s_selectedProfile], s_profileActive ? 1 : 0);
}

void setButtonMode(const char* value) {
  bool on = false;
  if (!parseOnOff(value, &on)) {
    Serial.println("usage: buttons mode on|off");
    return;
  }
  s_buttonModeEnabled = on;
  printButtonModeStatus();
}

void serviceProfileButtons() {
  if (!s_buttonModeEnabled) return;
  static bool initialized = false;
  static uint8_t candidate = 0;
  static uint8_t stable = 0;
  static uint32_t candidateSince = 0;
  static uint32_t powerPressedAt = 0;
  static bool deepSleepTriggered = false;
  static uint32_t lastPoll = 0;
  const uint32_t now = millis();
  if ((uint32_t)(now - lastPoll) < 15u) return;
  lastPoll = now;

  uint8_t p0 = 0, p1 = 0, p2 = 0;
  if (!hal::io::readExpanderInputs(&p0, &p1, &p2)) return;
  const uint8_t raw = (uint8_t)(
      ((((p1 >> (IOX_BUTTON_A & 7)) & 1u) == 0u) ? 0x01u : 0u) |
      ((((p1 >> (IOX_BUTTON_B & 7)) & 1u) == 0u) ? 0x02u : 0u) |
      ((((p1 >> (IOX_BUTTON_C & 7)) & 1u) == 0u) ? 0x04u : 0u) |
      ((((p1 >> (IOX_PWRSW & 7)) & 1u) == 0u) ? 0x08u : 0u));

  if (!initialized) {
    initialized = true;
    candidate = stable = raw;
    candidateSince = now;
    return;
  }
  if (raw != candidate) {
    candidate = raw;
    candidateSince = now;
  }
  if (candidate != stable && (uint32_t)(now - candidateSince) >= 35u) {
    const uint8_t pressed = candidate & (uint8_t)~stable;
    stable = candidate;

    if (pressed & 0x08u) {
      powerPressedAt = now;
      deepSleepTriggered = false;
      safeOff();
      Serial.println("[buttons] PWRSW press -> SAFE_OFF; keep holding 2s for deep sleep");
      return;
    }
    if (pressed & 0x01u) {
      s_selectedProfile = (s_selectedProfile + 1u) % kProfileCount;
      Serial.printf("[buttons] A -> next profile %s\n", kProfiles[s_selectedProfile]);
      applyProfile(kProfiles[s_selectedProfile]);
      return;
    }
    if (pressed & 0x02u) {
      s_selectedProfile = (s_selectedProfile + kProfileCount - 1u) % kProfileCount;
      Serial.printf("[buttons] B -> previous profile %s\n", kProfiles[s_selectedProfile]);
      applyProfile(kProfiles[s_selectedProfile]);
      return;
    }
    if (pressed & 0x04u) {
      if (s_profileActive) {
        Serial.printf("[buttons] C -> selected %s OFF\n", kProfiles[s_selectedProfile]);
        safeOff();
      } else {
        Serial.printf("[buttons] C -> selected %s ON\n", kProfiles[s_selectedProfile]);
        applyProfile(kProfiles[s_selectedProfile]);
      }
      return;
    }
  }

  if ((stable & 0x08u) != 0u && powerPressedAt != 0u && !deepSleepTriggered &&
      (uint32_t)(now - powerPressedAt) >= 2000u) {
    deepSleepTriggered = true;
    Serial.println("[buttons] PWRSW long hold armed; release switch to enter deep sleep");
  }
  if ((stable & 0x08u) == 0u) {
    if (deepSleepTriggered) {
      Serial.println("[buttons] PWRSW released -> deep sleep");
      enterDeepSleep(0);
    }
    powerPressedAt = 0;
    deepSleepTriggered = false;
  }
}

void printHelp() {
  Serial.println("\n=== Origami N16R8 EE Peripheral / Power Console ===");
  Serial.println("Safety: power off before rewiring. Outputs remain in their last commanded state.");
  Serial.println("  help | checklist | status | memory");
  Serial.println("  buttons mode on|off | buttons status");
  Serial.println("  profile off|core|vsys|stemma|display|camera|audio|sd|all");
  Serial.println("  set vsys|cam1v8|cam2v8|stemma|vibe|display|backlight on|off");
  Serial.println("  set cam_reset_n|cam_pwdn|audio_reset_n on|off");
  Serial.println("  scan core | scan accessory | stemma scan");
  Serial.println("  fuel read | fuel watch [seconds]");
  Serial.println("  inputs | inputs watch [seconds] | inputs capture [seconds] | inputs dump");
  Serial.println("  encoder watch [seconds]");
  Serial.println("  sd test | sd mount | sd unmount");
  Serial.println("  imu test | imu int");
  Serial.println("  display init | display test | display fill COLOR | display off");
  Serial.println("  camera test [frames] | camera hold | camera off");
  Serial.println("  audio speaker|headphone|both tone [seconds]");
  Serial.println("  audio speaker|headphone|both idle | audio off");
  Serial.println("  headset watch [seconds] | mic test [seconds]");
  Serial.println("  sleep deep [seconds]   safe-off + ESP deep sleep; 0 = no timer");
  Serial.println("Notes: PG_N/CHG_N/SD_DET_N/TCA_INT_N are raw active-low levels.");
  Serial.println("       Camera external clock requires an oscilloscope for direct 24MHz proof.\n");
}

void printChecklist() {
  Serial.println("[checklist] Fuel gauge V/I/T: fuel read");
  Serial.println("[checklist] VSYS/camera rails/display/backlight/STEMMA/vibe/reset/PWDN: set ... on|off");
  Serial.println("[checklist] CHG/PG/TCA INT/SD.DET/A/B/C/PWRSW: inputs watch 10");
  Serial.println("[checklist] USB-removal PG/CHG: inputs capture 30; unplug/replug; inputs dump");
  Serial.println("[checklist] SD SPI: sd test");
  Serial.println("[checklist] IMU data/INT: imu test; imu int");
  Serial.println("[checklist] Display SPI/TE: display test");
  Serial.println("[checklist] Encoder: encoder watch 10");
  Serial.println("[checklist] STEMMA I2C: stemma scan (attach known device)");
  Serial.println("[checklist] Camera data/clock: camera test; camera hold + scope Y1");
  Serial.println("[checklist] Speaker/HP: audio speaker tone 3; audio headphone tone 3");
  Serial.println("[checklist] HP detect: headset watch 10");
  Serial.println("[checklist] Microphone I2S: mic test 2");
  Serial.println("[checklist] True off-current: sleep deep 0; unplug USB and measure battery path");
}

void execute(char* line) {
  while (*line == ' ' || *line == '\t') ++line;
  if (!*line) return;
  char* save = nullptr;
  const char* command = strtok_r(line, " \t", &save);
  const char* arg1 = strtok_r(nullptr, " \t", &save);
  const char* arg2 = strtok_r(nullptr, " \t", &save);
  const char* arg3 = strtok_r(nullptr, " \t", &save);

  if (!strcasecmp(command, "help") || !strcmp(command, "?")) printHelp();
  else if (!strcasecmp(command, "checklist")) printChecklist();
  else if (!strcasecmp(command, "buttons")) {
    if (arg1 && !strcasecmp(arg1, "mode")) setButtonMode(arg2);
    else printButtonModeStatus();
  }
  else if (!strcasecmp(command, "status")) { printOutputState(); printInputState(); readFuelGauge(); printMemory(); }
  else if (!strcasecmp(command, "memory")) printMemory();
  else if (!strcasecmp(command, "profile")) applyProfile(arg1);
  else if (!strcasecmp(command, "set")) setOutput(arg1, arg2);
  else if (!strcasecmp(command, "scan")) {
    if (arg1 && !strcasecmp(arg1, "core")) scanBus(Wire, "core");
    else { if (!s_vsysOn) setVsys(true); scanBus(Wire1, "accessory"); }
  } else if (!strcasecmp(command, "stemma") && arg1 && !strcasecmp(arg1, "scan")) {
    hal::io::setStemmaPower(true); delay(50); if (!s_vsysOn) setVsys(true);
    scanBus(Wire1, "STEMMA/accessory", true);
  } else if (!strcasecmp(command, "fuel")) {
    if (arg1 && !strcasecmp(arg1, "watch")) fuelWatch(parseSeconds(arg2, 10));
    else readFuelGauge();
  } else if (!strcasecmp(command, "inputs")) {
    if (arg1 && !strcasecmp(arg1, "watch")) watchInputs(parseSeconds(arg2, 10));
    else if (arg1 && !strcasecmp(arg1, "capture")) captureInputs(parseSeconds(arg2, 30, 3600));
    else if (arg1 && !strcasecmp(arg1, "dump")) dumpInputCapture();
    else printInputState();
  } else if (!strcasecmp(command, "encoder") && arg1 && !strcasecmp(arg1, "watch")) {
    encoderWatch(parseSeconds(arg2, 10));
  } else if (!strcasecmp(command, "sd")) {
    if (arg1 && !strcasecmp(arg1, "test")) sdTest();
    else if (arg1 && !strcasecmp(arg1, "mount")) ensureSdMounted();
    else if (arg1 && !strcasecmp(arg1, "unmount")) { hal::sd::end(); Serial.println("[sd] unmounted"); }
    else Serial.println("usage: sd test|mount|unmount");
  } else if (!strcasecmp(command, "imu")) {
    if (arg1 && !strcasecmp(arg1, "int")) imuInterruptTest();
    else imuTest();
  } else if (!strcasecmp(command, "display")) {
    if (arg1 && !strcasecmp(arg1, "init")) displayInit();
    else if (arg1 && !strcasecmp(arg1, "test")) displayTest();
    else if (arg1 && !strcasecmp(arg1, "fill")) displayFill(arg2);
    else if (arg1 && !strcasecmp(arg1, "off")) displayOff();
    else Serial.println("usage: display init|test|fill COLOR|off");
  } else if (!strcasecmp(command, "camera")) {
    if (arg1 && !strcasecmp(arg1, "test")) cameraTest(parseSeconds(arg2, 3, 100));
    else if (arg1 && !strcasecmp(arg1, "hold")) cameraHold();
    else if (arg1 && !strcasecmp(arg1, "off")) cameraOff();
    else Serial.println("usage: camera test [frames]|hold|off");
  } else if (!strcasecmp(command, "audio")) {
    if (arg1 && !strcasecmp(arg1, "off")) audioOff();
    else {
      const hal::audio::OutputRoute route = arg1 && !strcasecmp(arg1, "headphone") ?
          hal::audio::OutputRoute::HeadphonesOnly :
          arg1 && !strcasecmp(arg1, "both") ? hal::audio::OutputRoute::Both :
          hal::audio::OutputRoute::SpeakerOnly;
      if (arg2 && !strcasecmp(arg2, "tone")) audioTone(route, parseSeconds(arg3, 3, 60));
      else if (arg2 && !strcasecmp(arg2, "idle")) audioIdle(route);
      else Serial.println("usage: audio speaker|headphone|both tone [seconds]|idle; audio off");
    }
  } else if (!strcasecmp(command, "headset") && arg1 && !strcasecmp(arg1, "watch")) {
    headsetWatch(parseSeconds(arg2, 10, 60));
  } else if (!strcasecmp(command, "mic") && arg1 && !strcasecmp(arg1, "test")) {
    micTest(parseSeconds(arg2, 2, 30));
  } else if (!strcasecmp(command, "sleep") && arg1 && !strcasecmp(arg1, "deep")) {
    enterDeepSleep(parseSeconds(arg2, 0, 86400));
  } else {
    Serial.println("[console] unknown command; type 'help'");
  }
}

}  // namespace

void setup() {
#if defined(ARDUINO_USB_CDC_ON_BOOT)
  Serial.setTxTimeoutMs(5);
  Serial.setTxBufferSize(4096);
#endif
  Serial.begin(115200);
  delay(1200);
  Serial.println("\n=== Origami N16R8 EE Peripheral / Power Console boot ===");
  Serial.printf("[boot] flash=%uMB psram=%uKB reset=%d\n",
                ESP.getFlashChipSize() / (1024u * 1024u),
                ESP.getPsramSize() / 1024u, (int)esp_reset_reason());

  // A deep-sleep wake resets the CPU but preserves digital GPIO holds. Release
  // the three safe-state holds before configuring them for the new session.
  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)LCD_RESET_PIN);
  gpio_hold_dis((gpio_num_t)LCD_CS_PIN);
  gpio_hold_dis((gpio_num_t)SD_CS);

  pinMode(LCD_RESET_PIN, OUTPUT);
  digitalWrite(LCD_RESET_PIN, LOW);
  pinMode(LCD_CS_PIN, OUTPUT);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(LCD_CS_PIN, HIGH);
  digitalWrite(SD_CS, HIGH);
  pinMode(ROTARY_A_PIN, INPUT_PULLUP);
  pinMode(ROTARY_B_PIN, INPUT_PULLUP);

  if (!hal::io::begin()) {
    Serial.println("[boot] FATAL: TCA6424A @0x22 unavailable; outputs left at POR inputs");
    return;
  }
  hal::io::configureDefaultPins();
  safeOff();
  scanBus(Wire, "core");
  printHelp();
  printButtonModeStatus();
  Serial.println("[boot] READY >");
}

void loop() {
  while (Serial.available()) {
    const char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      s_line[s_lineLen] = '\0';
      execute(s_line);
      s_lineLen = 0;
      Serial.println(">");
    } else if (c == '\b' || c == 0x7F) {
      if (s_lineLen) --s_lineLen;
    } else if (s_lineLen + 1 < sizeof(s_line)) {
      s_line[s_lineLen++] = c;
    }
  }
  serviceProfileButtons();
  delay(2);
}
