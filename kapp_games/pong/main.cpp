#include "KappCanvas.h"
#include "kapp_game_helpers.h"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

constexpr uint16_t kBg = 0x0000;
constexpr uint16_t kCourt = 0x39E7;
constexpr uint16_t kDim = 0x18E3;
constexpr uint16_t kInk = 0xFFFF;
constexpr uint16_t kAccent = 0x07FF;
constexpr uint16_t kWarn = 0xFBE0;

constexpr float kPaddleW = 8.0f;
constexpr float kPaddleH = 46.0f;
constexpr float kPaddleMargin = 20.0f;
constexpr float kBallSize = 7.0f;
constexpr float kPlayerStep = 10.5f;
constexpr float kPlayfieldTop = ui::safe_area::contentTop() + 52.0f;
constexpr float kPlayfieldBottomPad = 16.0f;
constexpr float kBaseSpeed = 126.0f;
constexpr float kMaxSpeed = 224.0f;
constexpr float kAiSpeed = 118.0f;
constexpr float kAiDeadband = 6.0f;
constexpr uint8_t kWinningScore = 7;

struct State {
  float playerY;
  float aiY;
  float ballX;
  float ballY;
  float ballVx;
  float ballVy;
  float ballSpeed;
  int8_t servingDir;
  uint8_t playerScore;
  uint8_t aiScore;
  uint32_t lastMs;
  bool waitingServe;
  bool paused;
  bool matchOver;
};

const KamiAppAbiV1* g_abi = nullptr;
State s{};

float clampf(float v, float lo, float hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

float paddleMaxY(int16_t height) {
  return static_cast<float>(height) - kPaddleH - kPlayfieldBottomPad;
}

void centerPaddles(int16_t height) {
  const float y = (kPlayfieldTop + static_cast<float>(height) - kPlayfieldBottomPad - kPaddleH) * 0.5f;
  s.playerY = y;
  s.aiY = y;
}

void holdBallForServe(int16_t width, int16_t height, int8_t dir) {
  s.servingDir = dir < 0 ? -1 : 1;
  s.ballX = static_cast<float>(width) * 0.5f - kBallSize * 0.5f;
  s.ballY = (kPlayfieldTop + static_cast<float>(height) - kPlayfieldBottomPad - kBallSize) * 0.5f;
  s.ballVx = 0.0f;
  s.ballVy = 0.0f;
  s.ballSpeed = kBaseSpeed;
  s.waitingServe = true;
}

void resetMatch(int16_t width, int16_t height) {
  memset(&s, 0, sizeof(s));
  centerPaddles(height);
  s.lastMs = g_abi ? g_abi->time_millis() : 0u;
  holdBallForServe(width, height, 1);
}

void serveBall() {
  if (s.matchOver) {
    resetMatch(ui::safe_area::kWidth, ui::safe_area::kHeight);
    kapp_sfx::playDef(g_abi, kapp_sfx::Square, 520.f, 880.f, 0.055f, 0.40f, 0.02f, 0.30f);
    return;
  }
  if (!s.waitingServe) return;

  const uint32_t rnd = g_abi ? g_abi->rng_u32() : 17u;
  const float angle = (static_cast<int32_t>(rnd % 70u) - 35) * 3.14159265f / 180.0f;
  s.ballSpeed = kBaseSpeed;
  s.ballVx = cosf(angle) * s.ballSpeed * static_cast<float>(s.servingDir);
  s.ballVy = sinf(angle) * s.ballSpeed;
  if (fabsf(s.ballVy) < 28.0f) s.ballVy = s.ballVy < 0.0f ? -28.0f : 28.0f;
  s.waitingServe = false;
  s.paused = false;
  s.lastMs = g_abi ? g_abi->time_millis() : 0u;
  kapp_sfx::playDef(g_abi, kapp_sfx::Square, 620.f, 760.f, 0.035f, 0.35f, 0.02f, 0.35f);
}

void awardPoint(bool playerScored, int16_t width, int16_t height) {
  if (playerScored) {
    if (s.playerScore < 99) s.playerScore++;
  } else if (s.aiScore < 99) {
    s.aiScore++;
  }

  s.matchOver = s.playerScore >= kWinningScore || s.aiScore >= kWinningScore;
  if (s.matchOver) {
    if (s.playerScore > s.aiScore) {
      kapp_sfx::playDef(g_abi, kapp_sfx::Square, 523.f, 523.f, 0.24f, 0.50f, 0.02f, 0.25f, 659.f, 784.f);
    } else {
      kapp_sfx::playDef(g_abi, kapp_sfx::Saw, 340.f, 120.f, 0.26f, 0.45f, 0.01f, 0.60f);
    }
  } else if (playerScored) {
    kapp_sfx::playDef(g_abi, kapp_sfx::Square, 660.f, 1047.f, 0.10f, 0.45f, 0.02f, 0.30f);
    if (g_abi && g_abi->haptic_pulse) g_abi->haptic_pulse(25);
  } else {
    kapp_sfx::playDef(g_abi, kapp_sfx::Square, 320.f, 160.f, 0.11f, 0.40f, 0.02f, 0.40f);
  }

  centerPaddles(height);
  holdBallForServe(width, height, playerScored ? -1 : 1);
}

void bounceFromPaddle(float paddleY, bool playerPaddle) {
  const float paddleCenter = paddleY + kPaddleH * 0.5f;
  const float ballCenter = s.ballY + kBallSize * 0.5f;
  const float offset = clampf((ballCenter - paddleCenter) / (kPaddleH * 0.5f), -1.0f, 1.0f);
  s.ballSpeed = clampf(s.ballSpeed + 11.0f, kBaseSpeed, kMaxSpeed);
  s.ballVx = (playerPaddle ? 1.0f : -1.0f) * s.ballSpeed;
  s.ballVy = offset * 118.0f;
  if (fabsf(s.ballVy) < 24.0f) s.ballVy = offset < 0.0f ? -24.0f : 24.0f;

  kapp_sfx::playDef(g_abi, kapp_sfx::Square,
                    playerPaddle ? 700.f : 480.f,
                    playerPaddle ? 920.f : 560.f,
                    0.032f, 0.42f, 0.02f, 0.35f);
  if (playerPaddle && g_abi && g_abi->haptic_pulse) g_abi->haptic_pulse(14);
}

void bounceOffHorizontalWalls(int16_t height) {
  const float minY = kPlayfieldTop;
  const float maxY = static_cast<float>(height) - kPlayfieldBottomPad - kBallSize;
  bool bounced = false;

  for (uint8_t i = 0; i < 2; ++i) {
    if (s.ballY < minY) {
      s.ballY = minY + (minY - s.ballY);
      s.ballVy = fabsf(s.ballVy);
      bounced = true;
    } else if (s.ballY > maxY) {
      s.ballY = maxY - (s.ballY - maxY);
      s.ballVy = -fabsf(s.ballVy);
      bounced = true;
    } else {
      break;
    }
  }
  if (bounced) {
    kapp_sfx::playDef(g_abi, kapp_sfx::Square, 340.f, 340.f, 0.020f, 0.28f, 0.02f, 0.35f);
  }
  s.ballY = clampf(s.ballY, minY, maxY);
}

void updateGame(uint32_t now, int16_t width, int16_t height) {
  uint32_t elapsed = now - s.lastMs;
  if (elapsed > 50u) elapsed = 50u;
  s.lastMs = now;
  if (s.waitingServe || s.paused || s.matchOver) return;

  if (g_abi) g_abi->notify_activity();

  const float dt = static_cast<float>(elapsed) / 1000.0f;
  const float aiTarget = s.ballY + kBallSize * 0.5f - kPaddleH * 0.5f;
  const float aiDelta = aiTarget - s.aiY;
  if (fabsf(aiDelta) > kAiDeadband) {
    s.aiY += clampf(aiDelta, -kAiSpeed * dt, kAiSpeed * dt);
    s.aiY = clampf(s.aiY, kPlayfieldTop, paddleMaxY(height));
  }

  s.ballX += s.ballVx * dt;
  s.ballY += s.ballVy * dt;
  bounceOffHorizontalWalls(height);

  const float playerX = kPaddleMargin;
  const float aiX = static_cast<float>(width) - kPaddleMargin - kPaddleW;
  const float ballMidY = s.ballY + kBallSize * 0.5f;

  if (s.ballVx < 0.0f &&
      s.ballX <= playerX + kPaddleW &&
      s.ballX + kBallSize >= playerX &&
      ballMidY >= s.playerY &&
      ballMidY <= s.playerY + kPaddleH) {
    s.ballX = playerX + kPaddleW;
    bounceFromPaddle(s.playerY, true);
  }

  if (s.ballVx > 0.0f &&
      s.ballX + kBallSize >= aiX &&
      s.ballX <= aiX + kPaddleW &&
      ballMidY >= s.aiY &&
      ballMidY <= s.aiY + kPaddleH) {
    s.ballX = aiX - kBallSize;
    bounceFromPaddle(s.aiY, false);
  }

  if (s.ballX < -16.0f) {
    awardPoint(false, width, height);
  } else if (s.ballX > width + 16.0f) {
    awardPoint(true, width, height);
  }
}

void drawCourt(KappCanvas& canvas) {
  canvas.clearContent(kBg);
  const int16_t width = canvas.width();
  const int16_t height = canvas.height();

  canvas.drawRect(18, static_cast<int>(kPlayfieldTop),
                  width - 36, height - static_cast<int>(kPlayfieldTop + kPlayfieldBottomPad), kDim);
  for (int16_t y = static_cast<int16_t>(kPlayfieldTop); y < height - static_cast<int16_t>(kPlayfieldBottomPad); y += 16) {
    canvas.drawFastVLine(width / 2, y, 8, kCourt);
  }
}

void drawScore(KappCanvas& canvas) {
  char left[4];
  char right[4];
  snprintf(left, sizeof(left), "%u", s.playerScore);
  snprintf(right, sizeof(right), "%u", s.aiScore);

  canvas.setTextFont(1);
  canvas.setTextSize(3);
  canvas.setTextColor(kCourt, kBg);
  ui::safe_area::drawRightString(canvas, left, canvas.width() / 2 - 18, ui::safe_area::contentTop() + 24, 1);
  ui::safe_area::drawString(canvas, right, canvas.width() / 2 + 18, ui::safe_area::contentTop() + 24, 1);

  canvas.setTextFont(1);
  canvas.setTextSize(2);
  canvas.setTextColor(kInk, kBg);
  ui::safe_area::drawString(canvas, "PONG", 5, 2, 1);
  canvas.setTextColor(kAccent, kBg);
  ui::safe_area::drawRightString(canvas, "1P", canvas.width() - 5, 2, 1);
}

void drawOverlay(KappCanvas& canvas) {
  canvas.setTextFont(1);
  canvas.setTextSize(2);
  if (s.matchOver) {
    canvas.fillRect(36, 112, 168, 56, kBg);
    canvas.drawRect(36, 112, 168, 56, kWarn);
    canvas.setTextColor(kWarn, kBg);
    ui::safe_area::drawCentreString(canvas, s.playerScore > s.aiScore ? "YOU WIN" : "AI WINS",
                                    canvas.width() / 2, 119, 1);
    canvas.setTextColor(kInk, kBg);
    ui::safe_area::drawCentreString(canvas, "B: NEW MATCH", canvas.width() / 2, 143, 1);
    return;
  }

  if (s.waitingServe) {
    canvas.fillRect(50, 116, 140, 42, kBg);
    canvas.drawRect(50, 116, 140, 42, kDim);
    canvas.setTextColor(kInk, kBg);
    ui::safe_area::drawCentreString(canvas, "B: SERVE", canvas.width() / 2, 128, 1);
    return;
  }

  if (s.paused) {
    canvas.fillRect(66, 120, 108, 34, kBg);
    canvas.drawRect(66, 120, 108, 34, kDim);
    canvas.setTextColor(kInk, kBg);
    ui::safe_area::drawCentreString(canvas, "PAUSED", canvas.width() / 2, 128, 1);
  }
}

void onEnter(const KamiAppAbiV1* abi) {
  g_abi = abi;
  resetMatch(ui::safe_area::kWidth, ui::safe_area::kHeight);
  if (g_abi) g_abi->display_set_chrome_bg(kBg, false);
}

void onExit(void) {
  if (g_abi && g_abi->haptic_release) g_abi->haptic_release();
}

void onTick(uint32_t now) {
  updateGame(now, ui::safe_area::kWidth, ui::safe_area::kHeight);
}

void onInput(int32_t ev, int32_t delta) {
  if (!g_abi) return;
  g_abi->notify_activity();

  if (ev == KAMI_INPUT_SCROLL && delta != 0) {
    s.playerY = clampf(s.playerY + delta * kPlayerStep, kPlayfieldTop, paddleMaxY(ui::safe_area::kHeight));
    return;
  }

  if (ev == KAMI_INPUT_BTN_B_TAP || ev == KAMI_INPUT_BTN_B_PRESS) {
    serveBall();
    return;
  }

  if (ev == KAMI_INPUT_BTN_A_TAP || ev == KAMI_INPUT_BTN_A_PRESS) {
    resetMatch(ui::safe_area::kWidth, ui::safe_area::kHeight);
    return;
  }

  if (ev == KAMI_INPUT_BTN_C_TAP && !s.waitingServe && !s.matchOver) {
    s.paused = !s.paused;
    s.lastMs = g_abi->time_millis();
    return;
  }
}

bool onChord(void) { return false; }

void onDraw(uint16_t* px, int16_t w, int16_t h) {
  if (!g_abi) return;
  g_abi->display_set_chrome_bg(kBg, false);
  KappCanvas canvas(g_abi, px, w, h);
  drawCourt(canvas);
  drawScore(canvas);

  const int16_t width = canvas.width();
  const float playerX = kPaddleMargin;
  const float aiX = static_cast<float>(width) - kPaddleMargin - kPaddleW;

  canvas.fillRect(static_cast<int16_t>(playerX), static_cast<int16_t>(s.playerY),
                  static_cast<int16_t>(kPaddleW), static_cast<int16_t>(kPaddleH), kInk);
  canvas.fillRect(static_cast<int16_t>(aiX), static_cast<int16_t>(s.aiY),
                  static_cast<int16_t>(kPaddleW), static_cast<int16_t>(kPaddleH), kCourt);
  canvas.fillRect(static_cast<int16_t>(s.ballX), static_cast<int16_t>(s.ballY),
                  static_cast<int16_t>(kBallSize), static_cast<int16_t>(kBallSize), kInk);

  drawOverlay(canvas);
  g_abi->display_mark_all_dirty();
}

const KamiCAppDescriptor kDesc = {
    KAMI_CAPP_MAGIC, KAMI_KAPP_ABI_VERSION, "pong", "Pong",
    onEnter, onExit, onTick, onInput, onChord, onDraw,
};

}  // namespace

KAPP_DEFINE_ENTRY(kDesc)
