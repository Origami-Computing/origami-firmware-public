#include "KappCanvas.h"
#include "kapp_game_helpers.h"
#include "kapp_imu_roll.h"
#include "kapp_kres_art.h"
#include "ui/dial_icon.h"
#include "ui/doodle_notebook_draw.h"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

constexpr uint16_t kPanel = doodle_draw::panel;
constexpr uint16_t kPanelText = doodle_draw::ink;

constexpr float kScreenW = 280.0f;
constexpr float kScreenH = 240.0f;
constexpr float kPlayerW = 22.0f;
constexpr float kPlatformW = 46.0f;
constexpr float kPlatformH = 8.0f;
constexpr uint8_t kPlatformCount = 13;
constexpr float kGravity = -760.0f;
constexpr float kJumpVelocity = 430.0f;
constexpr float kVelocitySmooth = 0.35f;
constexpr float kCameraTargetY = 188.0f;
constexpr float kCameraLandingY = 220.0f;
constexpr float kCameraMaxRetreat = 96.0f;
constexpr float kFallMargin = 34.0f;
constexpr float kMinPlatformGap = 30.0f;
constexpr float kMaxPlatformGap = 50.0f;
constexpr uint32_t kMaxElapsedMs = 48u;
constexpr int kPlayfieldTop = 63;
constexpr uint16_t kHeader = doodle_draw::rgb(233, 222, 192);
constexpr uint8_t kPelletCount = 8;

struct Pellet {
  float x, y;
  bool active;
};

enum class Mode : uint8_t {
  WaitNeutral,
  Running,
  Paused,
  GameOver,
  NoImu,
};

struct Platform {
  float x = 0.0f;
  float y = 0.0f;
};

struct PauseDial {
  uint16_t pixels[24 * 24]{};
  bool ready = false;
  void fillRect(int x, int y, int w, int h, uint16_t color) {
    for (int yy = y; yy < y + h; ++yy) {
      for (int xx = x; xx < x + w; ++xx) {
        if (xx >= 0 && xx < 24 && yy >= 0 && yy < 24) pixels[yy * 24 + xx] = color;
      }
    }
  }
  void prepare() {
    if (!ready) {
      ui::drawDialIcon(*this, 12.0f, 12.0f, 0.6f, kPanel);
      ready = true;
    }
  }
  void draw(KappCanvas& canvas) {
    prepare();
    for (int y = 0; y < 24; ++y) {
      for (int x = 0; x < 24;) {
        const auto color = pixels[y * 24 + x];
        int end = x + 1;
        while (end < 24 && pixels[y * 24 + end] == color) ++end;
        canvas.drawFastHLine(128 + x, 160 + y, end - x, color);
        x = end;
      }
    }
  }
};

struct State {
  Mode mode = Mode::WaitNeutral;
  float playerX = 0.0f;
  float playerY = 0.0f;
  float previousPlayerY = 0.0f;
  float vx = 0.0f;
  float vy = 0.0f;
  float cameraY = 0.0f;
  float peakCameraY = 0.0f;
  float highestPlayerY = 0.0f;
  float neutralRollDeg = 0.0f;
  uint32_t score = 0;
  uint32_t highScore = 0;
  uint32_t lastMs = 0;
  bool imuOk = false;
  uint32_t landings = 0;
  uint32_t frames = 0;
  Pellet pellets[kPelletCount] = {};
  uint32_t shotsFired = 0;
  uint32_t lastShotMs = 0;
  uint32_t pausedAt = 0;
  kapp_imu_roll::ActivityDetector motion;
  kapp_imu_roll::Control control;
  Platform platforms[kPlatformCount];
};

const KamiAppAbiV1* g_abi = nullptr;
#if !defined(KAMI_KAPP_EMBED_ART)
kapp_kres::ArtCache g_kres;
#endif
kapp_imu_roll::Tuning g_tuning;
PauseDial s_pauseDial;
State s{};
uint32_t g_savedHigh = 0;

float clampf(float value, float low, float high) {
  return fmaxf(low, fminf(high, value));
}

uint32_t randRange(uint32_t minValue, uint32_t maxValue) {
  if (maxValue <= minValue) return minValue;
  const uint32_t r = g_abi ? g_abi->rng_u32() : 17u;
  return minValue + (r % (maxValue - minValue + 1u));
}

float screenYForWorld(float worldY) {
  return kScreenH - (worldY - s.cameraY);
}

void wrapPlayerX() {
  if (s.playerX < -kPlayerW) {
    s.playerX = kScreenW;
  } else if (s.playerX > kScreenW) {
    s.playerX = -kPlayerW;
  }
}

void sortPlatformsByHeight() {
  for (uint8_t i = 1; i < kPlatformCount; ++i) {
    const Platform p = s.platforms[i];
    int j = i - 1;
    while (j >= 0 && s.platforms[j].y > p.y) {
      s.platforms[j + 1] = s.platforms[j];
      --j;
    }
    s.platforms[j + 1] = p;
  }
}

float highestPlatformY() {
  float highest = s.platforms[0].y;
  for (uint8_t i = 1; i < kPlatformCount; ++i) {
    if (s.platforms[i].y > highest) highest = s.platforms[i].y;
  }
  return highest;
}

void placePlatformAbove(Platform& platform, float baseY) {
  const float gap = static_cast<float>(randRange(static_cast<uint32_t>(kMinPlatformGap),
                                                 static_cast<uint32_t>(kMaxPlatformGap)));
  platform.y = baseY + gap;
  platform.x = static_cast<float>(randRange(6u, static_cast<uint32_t>(kScreenW - kPlatformW - 6.0f)));
}

void resetGameWorld() {
  s.playerX = (kScreenW - kPlayerW) * 0.5f;
  s.playerY = 72.0f;
  s.previousPlayerY = s.playerY;
  s.vx = 0.0f;
  s.vy = kJumpVelocity;
  s.cameraY = 0.0f;
  s.peakCameraY = 0.0f;
  s.highestPlayerY = s.playerY;
  s.score = 0;
  s.landings = 0;
  s.frames = 0;
  memset(s.pellets, 0, sizeof(s.pellets));
  s.shotsFired = 0;

  s.platforms[0].x = (kScreenW - kPlatformW) * 0.5f;
  s.platforms[0].y = 48.0f;
  float y = s.platforms[0].y;
  for (uint8_t i = 1; i < kPlatformCount; ++i) {
    placePlatformAbove(s.platforms[i], y);
    y = s.platforms[i].y;
  }
}

void refreshTuning() {
  g_tuning = kapp_imu_roll::Tuning{};
  if (g_abi &&
      g_abi->struct_size >= offsetof(KamiAppAbiV1, doodle_roll_tuning) + sizeof(g_abi->doodle_roll_tuning) &&
      g_abi->doodle_roll_tuning) {
    float raw[6]{};
    g_abi->doodle_roll_tuning(raw);
    if (raw[0] > 0.0f && raw[3] > 0.0f) {
      g_tuning.maxSpeedPxPerSec = raw[0];
      g_tuning.zeroDeadZoneDeg = raw[1];
      g_tuning.softDeadZoneDeg = raw[2];
      g_tuning.maxRollDeg = raw[3];
      g_tuning.softZoneSpeedFraction = raw[4];
      g_tuning.sign = (raw[5] < 0.0f) ? -1.0f : 1.0f;
    }
  }
}

bool readAccelForDoodle(int32_t accel[3]) {
  return g_abi && g_abi->imu_read_accel && g_abi->imu_read_accel(accel);
}

bool readControl(kapp_imu_roll::Control* outControl) {
  int32_t accel[3] = {};
  s.imuOk = readAccelForDoodle(accel);
  if (!s.imuOk) return false;
  if (outControl) {
    *outControl = kapp_imu_roll::mapAccelToControl(accel, s.neutralRollDeg, g_tuning);
  }
  return true;
}

bool captureNeutral() {
  if (!g_abi || !g_abi->imu_ready()) {
    s.mode = Mode::NoImu;
    s.imuOk = false;
    s.vx = 0.0f;
    return false;
  }
  int32_t accel[3] = {};
  if (!readAccelForDoodle(accel)) {
    s.mode = Mode::NoImu;
    s.imuOk = false;
    s.vx = 0.0f;
    return false;
  }
  kapp_imu_roll::captureNeutralDeg(accel, &s.neutralRollDeg, g_tuning);
  s.control = kapp_imu_roll::mapAccelToControl(accel, s.neutralRollDeg, g_tuning);
  s.motion.reset(s.control.relativeRollDeg);
  s.imuOk = true;
  s.lastMs = g_abi->time_millis();
  return true;
}

bool startGameFromCurrentPose() {
  if (!captureNeutral()) return false;
  resetGameWorld();
  s.mode = Mode::Running;
  return true;
}

void recyclePlatforms() {
  const float bottomWorldY = fmaxf(0.0f, s.peakCameraY - kCameraMaxRetreat) - kFallMargin;
  float highest = highestPlatformY();
  for (uint8_t i = 0; i < kPlatformCount; ++i) {
    if (s.platforms[i].y < bottomWorldY) {
      placePlatformAbove(s.platforms[i], highest);
      highest = s.platforms[i].y;
    }
  }
  sortPlatformsByHeight();
}

void handlePlatformLandings() {
  if (s.vy > 0.0f) return;
  const float playerLeft = s.playerX + 3.0f;
  const float playerRight = s.playerX + kPlayerW - 3.0f;
  for (uint8_t i = 0; i < kPlatformCount; ++i) {
    const Platform& platform = s.platforms[i];
    const float platformTop = platform.y + kPlatformH * 0.5f;
    if (s.previousPlayerY >= platformTop && s.playerY <= platformTop &&
        playerRight >= platform.x && playerLeft <= platform.x + kPlatformW) {
      s.playerY = platformTop;
      s.vy = kJumpVelocity;
      ++s.landings;
      kapp_sfx::playDef(g_abi, kapp_sfx::Square, 440.f, 720.f, 0.030f, 0.28f, 0.02f, 0.35f);
      return;
    }
  }
}

void updateCameraAndScore() {
  if (s.playerY > s.highestPlayerY) s.highestPlayerY = s.playerY;
  const float targetCameraY = s.playerY - (kScreenH - kCameraTargetY);
  s.peakCameraY = fmaxf(s.peakCameraY, targetCameraY);
  s.cameraY = clampf(s.cameraY, targetCameraY, s.playerY - (kScreenH - kCameraLandingY));
  s.cameraY = clampf(s.cameraY, fmaxf(0.0f, s.peakCameraY - kCameraMaxRetreat), s.peakCameraY);
  const float climbed = s.highestPlayerY - 72.0f;
  s.score = climbed > 0.0f ? static_cast<uint32_t>(climbed * 0.25f) : 0u;
}

void syncHighScore() {
  if (g_abi && s.highScore > g_savedHigh) {
    g_savedHigh = s.highScore;
    g_abi->store_put_u32("kapp_doodle_jump", "high", g_savedHigh);
  }
}

void endGame() {
  if (s.score > s.highScore) s.highScore = s.score;
  syncHighScore();
  s.mode = Mode::GameOver;
  s.vx = 0.0f;
  s.vy = 0.0f;
  kapp_sfx::playDef(g_abi, kapp_sfx::Saw, 340.f, 110.f, 0.18f, 0.42f, 0.01f, 0.55f);
}

void firePellet() {
  for (auto& p : s.pellets) {
    if (!p.active) {
      p = {s.playerX + 11.0f, s.playerY + 34.0f, true};
      ++s.shotsFired;
      s.lastShotMs = g_abi ? g_abi->time_millis() : 0u;
      kapp_sfx::playDef(g_abi, kapp_sfx::Square, 760.f, 1180.f, 0.030f, 0.28f, 0.02f, 0.35f);
      return;
    }
  }
}

void drawPlatform(KappCanvas& canvas, const Platform& platform) {
  const int y = static_cast<int>(screenYForWorld(platform.y));
  if (y < 55 || y >= canvas.height()) return;
  doodle_draw::platform(canvas, static_cast<int>(platform.x), y, static_cast<int>(kPlatformW));
}

void drawPlayer(KappCanvas& canvas) {
  const uint32_t poseMs = (s.mode == Mode::Paused) ? s.pausedAt : (g_abi ? g_abi->time_millis() : 0u);
  const bool firing = (s.mode == Mode::Running || s.mode == Mode::Paused) &&
                      s.shotsFired > 0 && (poseMs - s.lastShotMs < 350u);
  doodle_draw::sprite(canvas,
                      firing ? doodle_draw::shootingPlayer() : doodle_draw::player(),
                      static_cast<int>(s.playerX) - 3,
                      static_cast<int>(screenYForWorld(s.playerY)) - 34,
                      !firing && s.vx < -1.0f);
}

void drawPellets(KappCanvas& canvas) {
  if (s.mode != Mode::Running && s.mode != Mode::Paused) return;
  for (const auto& p : s.pellets) {
    if (p.active) {
      canvas.fillEllipse(static_cast<int16_t>(p.x),
                         static_cast<int16_t>(screenYForWorld(p.y)),
                         3, 3, doodle_draw::rgb(213, 218, 69));
      canvas.drawEllipse(static_cast<int16_t>(p.x),
                         static_cast<int16_t>(screenYForWorld(p.y)),
                         3, 3, doodle_draw::ink);
    }
  }
}

void drawWorld(KappCanvas& canvas) {
  canvas.setViewport(0, kPlayfieldTop, canvas.width(), canvas.height() - kPlayfieldTop, false);
  if (s.mode != Mode::WaitNeutral) {
    for (uint8_t i = 0; i < kPlatformCount; ++i) drawPlatform(canvas, s.platforms[i]);
    drawPlayer(canvas);
    drawPellets(canvas);
  }
  canvas.setViewport(0, 38, canvas.width(), canvas.height() - 38, false);
}

void drawHud(KappCanvas& canvas) {
  canvas.fillRect(0, 38, canvas.width(), kPlayfieldTop - 38, kHeader);
  canvas.drawLine(0, 61, 82, 62, doodle_draw::rgb(119, 112, 82));
  canvas.drawLine(82, 62, 190, 61, doodle_draw::rgb(119, 112, 82));
  canvas.drawLine(190, 61, 279, 62, doodle_draw::rgb(119, 112, 82));
  char line[40];
  snprintf(line, sizeof(line), "%lu", static_cast<unsigned long>(s.score));
  doodle_draw::text(canvas, line, 14, 56, doodle_draw::font16());
  snprintf(line, sizeof(line), "best %lu", static_cast<unsigned long>(s.highScore));
  doodle_draw::text(canvas, line, 265, 55, doodle_draw::font11(), doodle_draw::ink, 2);
}

void drawNoImu(KappCanvas& canvas) {
  canvas.fillRoundRect(30, 87, 220, 100, 4, kPanel);
  canvas.drawRoundRect(30, 87, 220, 100, 4, kPanelText);
  doodle_draw::text(canvas, "motion sensor unavailable", 140, 114, doodle_draw::font13(), kPanelText, 1);
  doodle_draw::text(canvas, "press dial to retry", 140, 143, doodle_draw::font13(), kPanelText, 1);
  doodle_draw::text(canvas, "both buttons: back", 140, 169, doodle_draw::font13(), kPanelText, 1);
}

void onEnter(const KamiAppAbiV1* abi) {
  g_abi = abi;
#if !defined(KAMI_KAPP_EMBED_ART)
  g_kres.init(abi);
  doodle_draw::setKresCache(&g_kres);
#endif
  refreshTuning();

  const uint32_t high = g_abi ? g_abi->store_get_u32("kapp_doodle_jump", "high", 0) : 0u;
  g_savedHigh = high;
  s = State{};
  s.highScore = high;
  s.lastMs = g_abi ? g_abi->time_millis() : 0u;
  resetGameWorld();
  const bool ready = g_abi && g_abi->imu_ready();
  s.mode = ready ? Mode::WaitNeutral : Mode::NoImu;
  s.imuOk = ready;
  if (g_abi) g_abi->display_set_chrome_bg(kHeader, false);
}

void onExit(void) {
  syncHighScore();
#if !defined(KAMI_KAPP_EMBED_ART)
  doodle_draw::setKresCache(nullptr);
  g_kres.releaseAll();
#endif
  if (g_abi && g_abi->haptic_release) g_abi->haptic_release();
}

void onTick(uint32_t now) {
  if (!g_abi) return;
  uint32_t elapsed = now - s.lastMs;
  if (elapsed > kMaxElapsedMs) elapsed = kMaxElapsedMs;
  s.lastMs = now;

  if (s.mode != Mode::Running) return;

  kapp_imu_roll::Control control;
  if (!readControl(&control)) {
    s.mode = Mode::NoImu;
    s.vx = 0.0f;
    s.vy = 0.0f;
    return;
  }

  ++s.frames;
  if (s.motion.update(control.relativeRollDeg)) {
    g_abi->notify_activity();
  }
  const float dt = static_cast<float>(elapsed) / 1000.0f;
  s.control = control;
  s.previousPlayerY = s.playerY;
  s.vx += (s.control.velocityPxPerSec - s.vx) * kVelocitySmooth;
  s.playerX += s.vx * dt;
  wrapPlayerX();

  s.vy += kGravity * dt;
  s.playerY += s.vy * dt;
  handlePlatformLandings();
  updateCameraAndScore();
  for (auto& p : s.pellets) {
    if (p.active) {
      p.y += 520.0f * dt;
      if (screenYForWorld(p.y) + 3 < kPlayfieldTop) p.active = false;
    }
  }
  recyclePlatforms();

  if (screenYForWorld(s.playerY) > kScreenH + kFallMargin) {
    endGame();
    return;
  }
}

void onInput(int32_t ev, int32_t delta) {
  (void)delta;
  if (!g_abi) return;
  g_abi->notify_activity();

  if (ev == KAMI_INPUT_BTN_C_TAP) {
    if (s.mode == Mode::Running) {
      s.mode = Mode::Paused;
      s.pausedAt = g_abi->time_millis();
    } else if (s.mode == Mode::Paused) {
      const uint32_t now = g_abi->time_millis();
      s.lastShotMs += now - s.pausedAt;
      s.lastMs = now;
      s.mode = Mode::Running;
    } else {
      startGameFromCurrentPose();
    }
    return;
  }
  if (ev == KAMI_INPUT_BTN_B_TAP) {
    if (s.mode == Mode::Running) firePellet();
    return;
  }
  if (ev == KAMI_INPUT_BTN_A_TAP) {
    if (s.mode == Mode::GameOver || s.mode == Mode::WaitNeutral) {
      startGameFromCurrentPose();
    } else if (s.mode == Mode::Running) {
      captureNeutral();
    }
    return;
  }
}

bool onChord(void) { return false; }

void onDraw(uint16_t* px, int16_t w, int16_t h) {
  if (!g_abi) return;
  g_abi->display_set_chrome_bg(kHeader, false);
  KappCanvas canvas(g_abi, px, w, h);
  doodle_draw::background(canvas);
  drawWorld(canvas);
  drawHud(canvas);
  if (s.mode == Mode::WaitNeutral) {
    doodle_draw::ready(canvas);
  } else if (s.mode == Mode::Paused) {
    canvas.fillRoundRect(30, 90, 220, 98, 5, kPanel);
    canvas.drawRoundRect(30, 90, 220, 98, 5, kPanelText);
    doodle_draw::text(canvas, "paused", 140, 119, doodle_draw::font25(), kPanelText, 1);
    doodle_draw::text(canvas, "press dial to resume", 140, 148, doodle_draw::font13(), kPanelText, 1);
    s_pauseDial.draw(canvas);
  } else if (s.mode == Mode::GameOver) {
    doodle_draw::gameOver(canvas, s.score, s.highScore);
  } else if (s.mode == Mode::NoImu) {
    drawNoImu(canvas);
  }
  g_abi->display_mark_all_dirty();
}

const KamiCAppDescriptor kDesc = {
    KAMI_CAPP_MAGIC, KAMI_KAPP_ABI_VERSION, "doodle_jump", "Doodle Jump",
    onEnter, onExit, onTick, onInput, onChord, onDraw,
};

}  // namespace

KAPP_DEFINE_ENTRY(kDesc)
