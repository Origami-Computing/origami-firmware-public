#include "KappCanvas.h"
#include "kapp_game_helpers.h"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

constexpr uint16_t kSky = 0x7DDF;
constexpr uint16_t kSkyDark = 0x5D1C;
constexpr uint16_t kCloud = 0xFFFF;
constexpr uint16_t kGround = 0xC5A6;
constexpr uint16_t kGroundDark = 0x7BE0;
constexpr uint16_t kPipe = 0x05E0;
constexpr uint16_t kPipeDark = 0x03A0;
constexpr uint16_t kPipeLight = 0x87F0;
constexpr uint16_t kBird = 0xFFE0;
constexpr uint16_t kBirdWing = 0xFD20;
constexpr uint16_t kBeak = 0xFBE0;
constexpr uint16_t kInk = 0x0000;
constexpr uint16_t kPanel = 0x0000;
constexpr uint16_t kPanelText = 0xFFFF;
constexpr uint16_t kWarn = 0xFBE0;

constexpr float kDbfsToApproxSpl = 104.0f;
constexpr float kControlLowDb = 35.0f;
constexpr float kControlHighDb = 80.0f;
constexpr float kBirdX = 62.0f;
constexpr float kBirdRadius = 9.0f;
constexpr float kPipeW = 34.0f;
constexpr float kPipeGap = 78.0f;
constexpr float kPipeSpacing = 128.0f;
constexpr float kPipeSpeed = 72.0f;
constexpr float kGroundH = 28.0f;
constexpr float kTopPad = 63.0f;
constexpr int16_t kWidth = 280;
constexpr int16_t kHeight = 240;
constexpr uint8_t kPipeCount = 4;
constexpr uint32_t kMaxElapsedMs = 48u;

enum class Mode : uint8_t {
  Ready,
  Calibrating,
  Running,
  Paused,
  GameOver,
  NoMic,
};

struct Pipe {
  float x = 0.0f;
  float gapY = 0.0f;
  bool scored = false;
};

struct State {
  Mode mode = Mode::Running;
  bool active = false;
  bool micOk = false;
  uint32_t lastMs = 0;
  uint32_t lastMicMs = 0;
  float db = 18.0f;
  float displayDb = 35.0f;
  float peakDb = 18.0f;
  float birdY = 140.0f;
  float previousBirdY = 140.0f;
  float targetY = 140.0f;
  float control = 0.0f;
  float baselineDb = 35.0f;
  bool calibrated = false;
  uint32_t calibrationStarted = 0;
  uint8_t calibrationCount = 0;
  float calibrationWindows[64] = {};
  Mode afterCalibration = Mode::Ready;
  float groundOffset = 0.0f;
  uint16_t score = 0;
  uint16_t highScore = 0;
  Pipe pipes[kPipeCount];
  char dbText[20] = {};
};

const KamiAppAbiV1* g_abi = nullptr;
State s{};
uint16_t g_savedHigh = 0;

float clampf(float value, float lo, float hi) {
  if (value < lo) return lo;
  if (value > hi) return hi;
  return value;
}

uint32_t randRange(uint32_t minValue, uint32_t maxValue) {
  if (maxValue <= minValue) return minValue;
  const uint32_t r = g_abi ? g_abi->rng_u32() : 17u;
  return minValue + (r % (maxValue - minValue + 1u));
}

float dbFromRms(float rms) {
  if (rms < 1.0f) rms = 1.0f;
  const float dbfs = 20.0f * log10f(rms / 32768.0f);
  return clampf(dbfs + kDbfsToApproxSpl, 18.0f, 112.0f);
}

float voiceControl(float db, float baseline) {
  return clampf((db - baseline - 3.0f) / 24.0f, 0.0f, 1.0f);
}

float roomBaseline(float* values, uint8_t count) {
  for (uint8_t i = 1; i < count; ++i) {
    const float v = values[i];
    int j = i - 1;
    while (j >= 0 && values[j] > v) {
      values[j + 1] = values[j];
      --j;
    }
    values[j + 1] = v;
  }
  return values[(count - 1) * 3 / 4];
}

void beginCalibration() {
  if (!s.micOk || !g_abi) return;
  s.afterCalibration = (s.mode == Mode::Running || s.mode == Mode::Paused) ? Mode::Paused : Mode::Ready;
  s.mode = Mode::Calibrating;
  s.calibrationStarted = g_abi->time_millis();
  s.calibrationCount = 0;
  if (g_abi->mic_stream_poll_stats) {
    KamiMicWindowStats dummy{};
    g_abi->mic_stream_poll_stats(&dummy);
  }
}

float yForDb(float db, int16_t height) {
  const float topY = kTopPad + kBirdRadius + 6.0f;
  const float bottomY = static_cast<float>(height) - kGroundH - kBirdRadius - 4.0f;
  const float t = voiceControl(db, s.baselineDb);
  return bottomY - t * (bottomY - topY);
}

float randomGapY(int16_t height) {
  const float top = kTopPad + kPipeGap * 0.5f + 12.0f;
  const float bottom = static_cast<float>(height) - kGroundH - kPipeGap * 0.5f - 12.0f;
  return static_cast<float>(randRange(static_cast<uint32_t>(top), static_cast<uint32_t>(bottom)));
}

void resetPipes(int16_t width, int16_t height) {
  for (uint8_t i = 0; i < kPipeCount; ++i) {
    s.pipes[i].x = static_cast<float>(width) + 44.0f + i * kPipeSpacing;
    s.pipes[i].gapY = randomGapY(height);
    s.pipes[i].scored = false;
  }
}

void resetGame(int16_t width, int16_t height) {
  s.mode = s.micOk ? Mode::Running : Mode::NoMic;
  s.score = 0;
  s.displayDb = clampf(s.displayDb, kControlLowDb, kControlHighDb);
  s.birdY = yForDb(s.displayDb, height);
  s.previousBirdY = s.birdY;
  s.targetY = s.birdY;
  s.groundOffset = 0.0f;
  resetPipes(width, height);
  s.lastMs = g_abi ? g_abi->time_millis() : 0u;
}

void updateMic(uint32_t now, int16_t height) {
  if (!g_abi || !s.active || !s.micOk) return;
  if (!g_abi->mic_stream_poll_stats) return;

  // Poll every frame to drain stream, but evaluate stats at 20 Hz (50 ms).
  if (static_cast<uint32_t>(now - s.lastMicMs) < 50u) return;
  s.lastMicMs = now;

  KamiMicWindowStats stats{};
  if (!g_abi->mic_stream_poll_stats(&stats)) return;

  if (stats.sample_count > 0u) {
    const double meanSquare = static_cast<double>(stats.square_sum) / static_cast<double>(stats.sample_count);
    s.db = dbFromRms(sqrtf(static_cast<float>(meanSquare)));
    s.peakDb = dbFromRms(static_cast<float>(stats.abs_peak));
    if (s.mode == Mode::Calibrating && s.calibrationCount < 64u) {
      s.calibrationWindows[s.calibrationCount++] = s.db;
    }
  }

  const float attack = s.db > s.displayDb ? 0.42f : 0.18f;
  s.displayDb += (s.db - s.displayDb) * attack;
  s.displayDb = clampf(s.displayDb, 18.0f, 112.0f);
  if (s.mode == Mode::Calibrating) {
    if (now - s.calibrationStarted >= 2000u && s.calibrationCount >= 20u) {
      s.baselineDb = roomBaseline(s.calibrationWindows, s.calibrationCount);
      s.calibrated = true;
      s.displayDb = s.baselineDb;
      s.mode = s.afterCalibration;
    } else if (now - s.calibrationStarted >= 5000u) {
      s.mode = Mode::NoMic;
    }
  }
  s.control = voiceControl(s.displayDb, s.baselineDb);
  s.targetY = yForDb(s.displayDb, height);
  snprintf(s.dbText, sizeof(s.dbText), "VOICE %u", static_cast<unsigned>(100.0f * s.control));
  if (s.mode == Mode::Running && s.control > 0.02f) {
    g_abi->notify_activity();
  }
}

float rightmostPipeX() {
  float rightmost = s.pipes[0].x;
  for (uint8_t i = 1; i < kPipeCount; ++i) {
    if (s.pipes[i].x > rightmost) rightmost = s.pipes[i].x;
  }
  return rightmost;
}

bool circleHitsRect(float cx, float cy, float radius, float x, float y, float w, float h) {
  const float nx = clampf(cx, x, x + w);
  const float ny = clampf(cy, y, y + h);
  const float dx = cx - nx;
  const float dy = cy - ny;
  return dx * dx + dy * dy <= radius * radius;
}

void syncHighScore() {
  if (g_abi && s.highScore > g_savedHigh) {
    g_savedHigh = s.highScore;
    g_abi->store_put_u32("kapp_dumb_flappy_bird", "best", g_savedHigh);
  }
}

void endGame() {
  if (s.score > s.highScore) s.highScore = s.score;
  syncHighScore();
  s.mode = Mode::GameOver;
  kapp_sfx::playDef(g_abi, kapp_sfx::Saw, 340.f, 110.f, 0.18f, 0.42f, 0.01f, 0.55f);
}

uint16_t mix565(uint16_t a, uint16_t b, uint8_t amount) {
  const uint8_t ar = static_cast<uint8_t>((a >> 11) & 0x1F);
  const uint8_t ag = static_cast<uint8_t>((a >> 5) & 0x3F);
  const uint8_t ab = static_cast<uint8_t>(a & 0x1F);
  const uint8_t br = static_cast<uint8_t>((b >> 11) & 0x1F);
  const uint8_t bg = static_cast<uint8_t>((b >> 5) & 0x3F);
  const uint8_t bb = static_cast<uint8_t>(b & 0x1F);
  const uint8_t inv = static_cast<uint8_t>(255u - amount);
  const uint16_t r = static_cast<uint16_t>((ar * inv + br * amount) / 255u);
  const uint16_t g = static_cast<uint16_t>((ag * inv + bg * amount) / 255u);
  const uint16_t bl = static_cast<uint16_t>((ab * inv + bb * amount) / 255u);
  return static_cast<uint16_t>((r << 11) | (g << 5) | bl);
}

void drawBackground(KappCanvas& canvas) {
  const int16_t w = canvas.width();
  const int16_t h = canvas.height();
  canvas.fillRect(0, 38, w, 2, kSky);
  for (int16_t y = 40; y < h - static_cast<int16_t>(kGroundH); y += 4) {
    const uint8_t mix = y < 64 ? 0 : static_cast<uint8_t>(((y - 64) * 255) / (h - 64));
    canvas.fillRect(0, y, w, 4, mix565(kSky, kSkyDark, mix));
  }

  canvas.fillCircle(26, 62, 10, kCloud);
  canvas.fillCircle(40, 56, 14, kCloud);
  canvas.fillCircle(58, 62, 11, kCloud);
  canvas.fillRect(26, 62, 34, 9, kCloud);

  canvas.fillCircle(158, 98, 8, kCloud);
  canvas.fillCircle(170, 93, 12, kCloud);
  canvas.fillCircle(185, 98, 9, kCloud);
  canvas.fillRect(158, 98, 28, 8, kCloud);

  const int16_t groundY = h - static_cast<int16_t>(kGroundH);
  canvas.fillRect(0, groundY, w, static_cast<int16_t>(kGroundH), kGround);
  canvas.drawFastHLine(0, groundY, w, kInk);
  for (int16_t x = -static_cast<int16_t>(s.groundOffset); x < w; x += 16) {
    canvas.drawFastVLine(x, groundY + 5, 12, kGroundDark);
  }
}

void drawPipe(KappCanvas& canvas, const Pipe& pipe) {
  const int16_t x = static_cast<int16_t>(pipe.x);
  const int16_t gapTop = static_cast<int16_t>(pipe.gapY - kPipeGap * 0.5f);
  const int16_t gapBottom = static_cast<int16_t>(pipe.gapY + kPipeGap * 0.5f);
  const int16_t groundY = canvas.height() - static_cast<int16_t>(kGroundH);

  if (x > canvas.width() || x + static_cast<int16_t>(kPipeW) < 0) return;

  constexpr int16_t kTopY = 38;
  if (gapTop > kTopY) {
    canvas.fillRect(x, kTopY, static_cast<int16_t>(kPipeW), gapTop - kTopY, kPipe);
    if (gapTop - 10 > kTopY) {
      canvas.drawFastVLine(x + 5, kTopY, gapTop - 10 - kTopY, kPipeLight);
      canvas.drawFastVLine(x + static_cast<int16_t>(kPipeW) - 3, kTopY, gapTop - 10 - kTopY, kPipeDark);
    }
  }
  canvas.fillRect(x - 3, gapTop - 10, static_cast<int16_t>(kPipeW) + 6, 10, kPipe);
  canvas.drawRect(x - 3, gapTop - 10, static_cast<int16_t>(kPipeW) + 6, 10, kInk);

  canvas.fillRect(x, gapBottom, static_cast<int16_t>(kPipeW), groundY - gapBottom, kPipe);
  canvas.fillRect(x - 3, gapBottom, static_cast<int16_t>(kPipeW) + 6, 10, kPipe);
  canvas.drawRect(x - 3, gapBottom, static_cast<int16_t>(kPipeW) + 6, 10, kInk);
  canvas.drawFastVLine(x + 5, gapBottom + 10, groundY - gapBottom - 10, kPipeLight);
  canvas.drawFastVLine(x + static_cast<int16_t>(kPipeW) - 3, gapBottom + 10,
                       groundY - gapBottom - 10, kPipeDark);
}

void drawBird(KappCanvas& canvas) {
  const int16_t x = static_cast<int16_t>(kBirdX);
  const int16_t y = static_cast<int16_t>(s.birdY);
  const float dy = s.birdY - s.previousBirdY;
  const int16_t wingY = static_cast<int16_t>(clampf(2.0f - dy * 5.0f, -5.0f, 7.0f));

  canvas.fillCircle(x, y, static_cast<int16_t>(kBirdRadius), kBird);
  canvas.drawCircle(x, y, static_cast<int16_t>(kBirdRadius), kInk);
  canvas.fillCircle(x + 4, y - 4, 3, 0xFFFF);
  canvas.fillCircle(x + 5, y - 4, 1, kInk);
  canvas.fillTriangle(x + 8, y - 1, x + 20, y + 3, x + 8, y + 7, kBeak);
  canvas.drawTriangle(x + 8, y - 1, x + 20, y + 3, x + 8, y + 7, kInk);
  canvas.fillRoundRect(x - 12, y + wingY, 12, 7, 3, kBirdWing);
  canvas.drawRoundRect(x - 12, y + wingY, 12, 7, 3, kInk);
}

void drawHud(KappCanvas& canvas) {
  char line[28];
  canvas.setTextFont(1);
  canvas.setTextSize(2);
  canvas.setTextColor(kInk, kSky);
  canvas.fillRect(0, ui::safe_area::contentTop(), canvas.width(), 21, kSky);
  snprintf(line, sizeof(line), "%u", s.score);
  ui::safe_area::drawString(canvas, line, 5, 2, 1);
  snprintf(line, sizeof(line), "HI %u", s.highScore);
  ui::safe_area::drawCentreString(canvas, line, canvas.width() / 2, 2, 1);
  canvas.setTextColor(kInk, kSky);
  ui::safe_area::drawRightString(canvas, s.dbText[0] ? s.dbText : "-- dB", canvas.width() - 5, 2, 1);

  const int16_t meterX = canvas.width() - 56;
  const int16_t meterY = ui::safe_area::contentTop() + 23;
  canvas.drawRect(meterX, meterY, 50, 5, kInk);
  canvas.fillRect(meterX + 1, meterY + 1, static_cast<int16_t>(48.0f * s.control), 3, kWarn);
}

void drawOverlay(KappCanvas& canvas) {
  canvas.setTextFont(1);
  canvas.setTextSize(2);
  if (s.mode == Mode::Ready || s.mode == Mode::Calibrating || s.mode == Mode::Paused) {
    canvas.fillRect(18, 88, canvas.width() - 36, 112, kPanel);
    canvas.drawRect(18, 88, canvas.width() - 36, 112, kWarn);
    canvas.setTextColor(kPanelText, kPanel);
    const bool measuring = (s.mode == Mode::Calibrating);
    ui::safe_area::drawCentreString(canvas,
                                    measuring ? "SETTING ROOM NOISE"
                                              : (s.mode == Mode::Ready ? "ROOM NOISE SET" : "PAUSED"),
                                    canvas.width() / 2, 98, 1);
    ui::safe_area::drawCentreString(canvas,
                                    measuring ? "Let the room sound normal"
                                              : (s.baselineDb > 85.0f ? "Room loud: move closer"
                                                                      : "Louder voice = fly higher"),
                                    canvas.width() / 2, 124, 1);
    ui::safe_area::drawCentreString(canvas,
                                    measuring ? "Stay quiet for 2 seconds"
                                              : (s.mode == Mode::Paused ? "C: RESUME" : "C: START"),
                                    canvas.width() / 2, 149, 1);
    ui::safe_area::drawCentreString(canvas,
                                    measuring ? "Game is stopped" : "B: SET ROOM NOISE",
                                    canvas.width() / 2, 175, 1);
    return;
  }
  if (s.mode == Mode::NoMic) {
    canvas.fillRect(22, 96, canvas.width() - 44, 82, kPanel);
    canvas.drawRect(22, 96, canvas.width() - 44, 82, kWarn);
    canvas.setTextColor(kPanelText, kPanel);
    ui::safe_area::drawCentreString(canvas, "MIC UNAVAILABLE", canvas.width() / 2, 108, 1);
    ui::safe_area::drawCentreString(canvas, "A+B TO MENU", canvas.width() / 2, 136, 1);
    return;
  }
  if (s.mode == Mode::GameOver) {
    char line[28];
    canvas.fillRect(34, 88, canvas.width() - 68, 104, kPanel);
    canvas.drawRect(34, 88, canvas.width() - 68, 104, kWarn);
    canvas.setTextColor(kWarn, kPanel);
    ui::safe_area::drawCentreString(canvas, "GAME OVER", canvas.width() / 2, 100, 1);
    canvas.setTextColor(kPanelText, kPanel);
    snprintf(line, sizeof(line), "SCORE %u", s.score);
    ui::safe_area::drawCentreString(canvas, line, canvas.width() / 2, 124, 1);
    snprintf(line, sizeof(line), "BEST %u", s.highScore);
    ui::safe_area::drawCentreString(canvas, line, canvas.width() / 2, 144, 1);
    ui::safe_area::drawCentreString(canvas, "C: PLAY   B: ROOM NOISE", canvas.width() / 2, 168, 1);
  }
}

void onCover() {
  if (s.mode == Mode::Running) s.mode = Mode::Paused;
}

void onResume() {
  if (!g_abi) return;
  const uint32_t now = g_abi->time_millis();
  s.lastMs = now;
  s.lastMicMs = now;
  s.micOk = g_abi->mic_stream_poll_stats ? true : s.micOk;
}

void onEnter(const KamiAppAbiV1* abi) {
  g_abi = abi;
  const uint16_t high = g_abi ? static_cast<uint16_t>(g_abi->store_get_u32("kapp_dumb_flappy_bird", "best", 0)) : 0u;
  g_savedHigh = high;
  s = State{};
  s.baselineDb = 0.0f;
  s.highScore = high;
  s.active = true;
  s.displayDb = kControlLowDb;
  s.lastMicMs = g_abi ? g_abi->time_millis() : 0u;
  memcpy(s.dbText, "-- dB", 6);
  if (g_abi &&
      g_abi->struct_size >= offsetof(KamiAppAbiV1, set_cover_resume_hooks) + sizeof(g_abi->set_cover_resume_hooks) &&
      g_abi->set_cover_resume_hooks) {
    g_abi->set_cover_resume_hooks(onCover, onResume);
  }
  s.micOk = g_abi &&
            g_abi->struct_size >= offsetof(KamiAppAbiV1, mic_stream_open) + sizeof(g_abi->mic_stream_open) &&
            g_abi->mic_stream_open &&
            g_abi->mic_stream_open();
  resetGame(kWidth, kHeight);
  if (s.micOk) {
    s.mode = Mode::Ready;
    beginCalibration();
  }
  if (g_abi) g_abi->display_set_chrome_bg(kSky, false);
}

void onExit(void) {
  syncHighScore();
  if (g_abi && g_abi->mic_stream_close) g_abi->mic_stream_close();
  s.active = false;
  s.micOk = false;
  if (g_abi && g_abi->haptic_release) g_abi->haptic_release();
}

void onTick(uint32_t now) {
  if (!g_abi) return;
  updateMic(now, kHeight);

  uint32_t elapsed = now - s.lastMs;
  if (elapsed > kMaxElapsedMs) elapsed = kMaxElapsedMs;
  s.lastMs = now;

  if (s.mode != Mode::Running) return;

  const float dt = static_cast<float>(elapsed) / 1000.0f;
  s.previousBirdY = s.birdY;
  s.birdY += (s.targetY - s.birdY) * 0.16f;
  s.groundOffset += kPipeSpeed * dt;
  while (s.groundOffset >= 16.0f) s.groundOffset -= 16.0f;

  const float floorY = static_cast<float>(kHeight) - kGroundH - kBirdRadius;
  if (s.birdY < kTopPad + kBirdRadius || s.birdY > floorY) {
    endGame();
    return;
  }

  for (uint8_t i = 0; i < kPipeCount; ++i) {
    Pipe& pipe = s.pipes[i];
    pipe.x -= kPipeSpeed * dt;

    if (!pipe.scored && pipe.x + kPipeW < kBirdX - kBirdRadius) {
      pipe.scored = true;
      if (s.score < 999u) ++s.score;
      kapp_sfx::playDef(g_abi, kapp_sfx::Square, 660.f, 1047.f, 0.08f, 0.38f, 0.02f, 0.30f);
    }

    if (pipe.x + kPipeW < -12.0f) {
      pipe.x = rightmostPipeX() + kPipeSpacing;
      pipe.gapY = randomGapY(kHeight);
      pipe.scored = false;
    }

    const float topH = pipe.gapY - kPipeGap * 0.5f;
    const float bottomY = pipe.gapY + kPipeGap * 0.5f;
    const float bottomH = static_cast<float>(kHeight) - kGroundH - bottomY;
    if (circleHitsRect(kBirdX, s.birdY, kBirdRadius, pipe.x, 0.0f, kPipeW, topH) ||
        circleHitsRect(kBirdX, s.birdY, kBirdRadius, pipe.x, bottomY, kPipeW, bottomH)) {
      endGame();
      return;
    }
  }
}

void onInput(int32_t ev, int32_t delta) {
  (void)delta;
  if (!g_abi) return;
  g_abi->notify_activity();

  if (ev == KAMI_INPUT_BTN_B_TAP) {
    beginCalibration();
    return;
  }
  if (s.mode == Mode::Calibrating || !s.calibrated) return;

  if (ev == KAMI_INPUT_BTN_A_TAP || ev == KAMI_INPUT_BTN_A_PRESS) {
    resetGame(kWidth, kHeight);
    return;
  }

  if (ev == KAMI_INPUT_BTN_C_TAP && s.micOk) {
    if (s.mode == Mode::Ready || s.mode == Mode::GameOver) {
      resetGame(kWidth, kHeight);
    } else {
      s.mode = (s.mode == Mode::Paused) ? Mode::Running : Mode::Paused;
    }
    s.lastMs = g_abi->time_millis();
  }
}

bool onChord(void) { return false; }

void onDraw(uint16_t* px, int16_t w, int16_t h) {
  if (!g_abi) return;
  g_abi->display_set_chrome_bg(kSky, false);
  KappCanvas canvas(g_abi, px, w, h);
  canvas.setViewport(0, 38, w, h - 38, false);
  drawBackground(canvas);
  for (uint8_t i = 0; i < kPipeCount; ++i) drawPipe(canvas, s.pipes[i]);
  drawBird(canvas);
  drawHud(canvas);
  drawOverlay(canvas);
  canvas.resetViewport();
  g_abi->display_mark_all_dirty();
}

const KamiCAppDescriptor kDesc = {
    KAMI_CAPP_MAGIC, KAMI_KAPP_ABI_VERSION, "dumb_flappy_bird", "Dumb Flappy Bird",
    onEnter, onExit, onTick, onInput, onChord, onDraw,
};

}  // namespace

KAPP_DEFINE_ENTRY(kDesc)
