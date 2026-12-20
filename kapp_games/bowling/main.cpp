#include "KappCanvas.h"
#include "kapp_game_helpers.h"
#include "kapp_kres_art.h"

#include "core/bowling.h"
#include "games/bowling_help.h"
#include "games/bowling_view.h"

#include <math.h>
#include <new>
#include <stdio.h>
#include <string.h>

namespace {

namespace B = core::bowling;
namespace V = games::bowling_view;
namespace H = games::bowling_help;

enum class Mode : uint8_t { NoImu, Play };

struct Game {
  B::Match match;
  B::SwingReader reader;
  V::Retained view;
  H::Help help;
};

struct State {
  Mode mode;
  bool holding;
  bool thrown;
  V::View view;
  uint32_t pressMs, releaseMs, resultAt, msgUntil, activeAt, lastTickMs;
  float relArm, speedMph;
  int best;
  char msg[32];
};

const KamiAppAbiV1* g_abi = nullptr;
#if !defined(KAMI_KAPP_EMBED_ART)
kapp_kres::ArtCache g_kres = {};
#endif
State s = {};
Game* g = nullptr;
KamiMotionSample g_samples[32] = {};

constexpr uint16_t kChrome = (uint16_t)(((12 >> 3) << 11) | ((16 >> 2) << 5) | (30 >> 3));
constexpr float kDeckCutY = 14.5f;
constexpr uint32_t kResultMs = 2600;
constexpr int kStepBoards = 2;

void say(const char* text, uint32_t ms = 1400) {
  snprintf(s.msg, sizeof(s.msg), "%s", text);
  s.msgUntil = g_abi->time_millis() + ms;
}

void buzz(uint32_t ms) {
  if (g_abi->haptic_pulse) g_abi->haptic_pulse(ms);
}

void beginPlay() {
  s.holding = false;
  const bool imuOpen = g_abi->sports_motion_is_open && g_abi->sports_motion_is_open();
  s.mode = imuOpen ? Mode::Play : Mode::NoImu;
}

void launch(const B::Throw& t) {
  if (!g || !g->match.throwBall(t)) return;
  const uint32_t now = g_abi->time_millis();
  s.thrown = true;
  s.releaseMs = now;
  s.speedMph = t.speed * 2.237f;
  s.view = V::View::Approach;
  s.activeAt = now;
  if (g_abi->notify_activity) g_abi->notify_activity();
  buzz(35);
}

void throwFromSwing() {
  const B::SwingReading& r = g->reader.reading();
  const B::Throw t = B::makeThrow(r, g->match.aimDeg(), g->match.startX());
  s.relArm = s.relArm < -40 ? s.relArm : -40;
  launch(t);
}

int pollMotion(uint32_t now) {
  if (!g_abi->sports_motion_poll) return 0;
  return (int)g_abi->sports_motion_poll(now, g_samples, (int32_t)(sizeof(g_samples) / sizeof(g_samples[0])));
}

void feed(int n) {
  if (!s.holding || !g) return;
  for (int i = 0; i < n; ++i) {
    if ((int32_t)(g_samples[i].ms - s.pressMs) < 0) continue;
    if (g->reader.sample(g_samples[i].ms, g_samples[i].dps) == B::SwingResult::Throw) {
      s.holding = false;
      throwFromSwing();
      return;
    }
  }
  s.relArm = g->reader.armDeg() - 40.0f;
}

void stepPhysics(uint32_t now, float dt) {
  B::Match& m = g->match;
  if (m.phase() == B::Phase::Rolling) {
    s.activeAt = now;
    if (g_abi->notify_activity) g_abi->notify_activity();
    const B::Lane& L = m.lane();
    if (s.view == V::View::Approach && L.ball().y > kDeckCutY) s.view = V::View::Deck;
    float scale = 1.0f;
    if (s.view == V::View::Deck) {
      const float since = L.sinceHit();
      scale = since < 0 ? 0.6f : (since < 0.5f ? 0.3f : 0.7f);
    }
    if (m.advance(dt * scale)) {
      s.resultAt = now;
      s.view = V::View::Deck;
      const B::Outcome o = m.outcome();
      if (o == B::Outcome::Strike) buzz(160);
      else if (o == B::Outcome::Spare) buzz(90);
    }
  } else if (m.phase() == B::Phase::Result && (int32_t)(now - s.resultAt) >= (int32_t)kResultMs) {
    m.next();
    s.thrown = false;
    s.speedMph = 0.0f;
    s.resultAt = 0;
    s.view = V::View::Approach;
    s.activeAt = now;
    if (m.phase() == B::Phase::GameOver) {
      if (m.card().score() > s.best) s.best = m.card().score();
    }
  }
}

bool waitingForPlayer() {
  if (!g || s.holding) return false;
  const B::Phase p = g->match.phase();
  return p == B::Phase::Aiming || p == B::Phase::Result || p == B::Phase::GameOver;
}

bool helpTakes(uint8_t evType, int16_t delta, uint32_t now) {
  H::Ev e;
  switch (evType) {
    case KAMI_INPUT_BTN_A_PRESS: e = H::Ev::APress; break;
    case KAMI_INPUT_BTN_A_RELEASE: e = H::Ev::ARelease; break;
    case KAMI_INPUT_BTN_A_TAP: e = H::Ev::ATap; break;
    case KAMI_INPUT_BTN_B_PRESS: e = H::Ev::BPress; break;
    case KAMI_INPUT_BTN_B_RELEASE: e = H::Ev::BRelease; break;
    case KAMI_INPUT_BTN_B_TAP: e = H::Ev::BTap; break;
    case KAMI_INPUT_BTN_C_PRESS: e = H::Ev::CPress; break;
    case KAMI_INPUT_BTN_C_RELEASE: e = H::Ev::CRelease; break;
    case KAMI_INPUT_BTN_C_TAP: e = H::Ev::CTap; break;
    case KAMI_INPUT_SCROLL: e = H::Ev::Scroll; break;
    case KAMI_INPUT_CHORD_AB: e = H::Ev::Chord; break;
    default: return false;
  }
  return g->help.input(e, now, waitingForPlayer(), delta) != H::Act::Pass;
}

const char* hintFor(uint32_t now) {
  if (s.mode == Mode::NoImu) return "no motion sensor";
  static const char* const kHelpHint = "hold A: how to play";
  if (g->match.phase() == B::Phase::Rolling) return nullptr;
  if (g->match.phase() != B::Phase::Aiming) return kHelpHint;
  if (s.holding) {
    switch (g->reader.stage()) {
      case B::SwingStage::Address: return "swing back...";
      case B::SwingStage::Backswing: return "...and through! let go";
      default: return "let go of B";
    }
  }
  switch ((now / 3000) % 3) {
    case 0: return "hold B, swing, let go";
    case 1: return "A/B step, dial aims";
    default: return kHelpHint;
  }
}

void onEnter(const KamiAppAbiV1* abi);

void onCover(void) {
  s.holding = false;
  if (g_abi->sports_motion_is_open && g_abi->sports_motion_is_open() && g_abi->sports_motion_close) {
    g_abi->sports_motion_close();
  }
}

void onResume(void) {
  if (!g) {
    onEnter(g_abi);
    return;
  }
  s.holding = false;
  s.activeAt = g_abi->time_millis();
  V::invalidate(g->view);
  if (g_abi->sports_motion_is_open && !g_abi->sports_motion_is_open() && g_abi->sports_motion_open) {
    g_abi->sports_motion_open();
  }
  beginPlay();
  g_abi->display_mark_all_dirty();
}

void onEnter(const KamiAppAbiV1* abi) {
  g_abi = abi;
  s = State{};
  s.activeAt = g_abi->time_millis();
  s.view = V::View::Approach;
#if !defined(KAMI_KAPP_EMBED_ART)
  g_kres.init(g_abi);
  V::setKresCache(&g_kres);
#endif

  if (!g && g_abi->mem_alloc) {
    void* mem = g_abi->mem_alloc(sizeof(Game), true);
    if (mem) g = new (mem) Game();
  }
  if (g) {
    g->match.reset();
    V::invalidate(g->view);
  }
  if (g_abi->set_cover_resume_hooks) {
    g_abi->set_cover_resume_hooks(onCover, onResume);
  }
  if (g && g_abi->sports_motion_open && g_abi->sports_motion_open()) {
    beginPlay();
  } else {
    s.mode = Mode::NoImu;
  }
  g_abi->display_mark_all_dirty();
}

void onExit(void) {
  if (g_abi->set_cover_resume_hooks) {
    g_abi->set_cover_resume_hooks(nullptr, nullptr);
  }
  if (g_abi->sports_motion_close) {
    g_abi->sports_motion_close();
  }
#if !defined(KAMI_KAPP_EMBED_ART)
  V::setKresCache(nullptr);
  g_kres.releaseAll();
#endif
  if (g) {
    g->~Game();
    if (g_abi->mem_free) g_abi->mem_free(g);
    g = nullptr;
  }
}

void onTick(uint32_t /*now_ms*/) {
  const uint32_t now = g_abi->time_millis();
  const float dt = s.lastTickMs ? fminf(0.1f, (float)(now - s.lastTickMs) / 1000.0f) : 0.0f;
  s.lastTickMs = now;
  if (!g) return;
  const int n = (g_abi->sports_motion_is_open && g_abi->sports_motion_is_open()) ? pollMotion(now) : 0;
  g->help.tick(now, waitingForPlayer());
  if (g->help.isOpen()) {
    s.activeAt = now;
    if (g_abi->notify_activity) g_abi->notify_activity();
  }
  if (s.mode == Mode::Play) {
    feed(n);
  }
  stepPhysics(now, dt);
}

void onInput(int32_t evTypeRaw, int32_t deltaRaw) {
  const uint8_t evType = (uint8_t)evTypeRaw;
  const int16_t delta = (int16_t)deltaRaw;
  const uint32_t now = g_abi->time_millis();
  s.activeAt = now;
  if (g_abi->notify_activity) g_abi->notify_activity();
  if (!g) return;
  if (helpTakes(evType, delta, now)) return;
  B::Match& m = g->match;
  if (evType == KAMI_INPUT_BTN_C_TAP) {
    if (m.phase() == B::Phase::GameOver) {
      m.reset();
      s.thrown = false;
      s.view = V::View::Approach;
      say("new game", 900);
    }
    return;
  }
  if (m.phase() != B::Phase::Aiming) {
    if (evType == KAMI_INPUT_BTN_B_RELEASE) s.holding = false;
    return;
  }
  switch (evType) {
    case KAMI_INPUT_SCROLL:
      if (!s.holding) m.aim(delta);
      break;
    case KAMI_INPUT_BTN_A_TAP:
      if (!s.holding) m.move(-kStepBoards);
      break;
    case KAMI_INPUT_BTN_B_PRESS: {
      if (s.mode != Mode::Play) break;
      pollMotion(now);
      float acc[3] = {};
      if (!g_abi->sports_motion_read_accel || !g_abi->sports_motion_read_accel(acc)) {
        if (g_abi->sports_motion_up_mg) g_abi->sports_motion_up_mg(acc);
      }
      float bias[3] = {};
      if (g_abi->sports_motion_bias) g_abi->sports_motion_bias(bias);
      g->reader.setBias(bias);
      g->reader.press(now, acc);
      s.holding = true;
      s.pressMs = now;
      s.relArm = -40.0f;
      break;
    }
    case KAMI_INPUT_BTN_B_RELEASE: {
      if (s.mode == Mode::NoImu) {
        m.move(kStepBoards);
        break;
      }
      if (!s.holding) break;
      feed(pollMotion(now));
      if (!s.holding) break;
      s.holding = false;
      switch (g->reader.release(now)) {
        case B::SwingResult::Throw: throwFromSwing(); break;
        case B::SwingResult::Tap: m.move(kStepBoards); break;
        case B::SwingResult::Cancel: say("swing back, then through"); break;
        default: break;
      }
      break;
    }
    default:
      break;
  }
}

bool onChord(void) {
  if (g) g->help.input(H::Ev::Chord, g_abi->time_millis(), false);
  if (!s.holding || !g) return false;
  if (g->reader.keepsChord(g_abi->time_millis())) return true;
  g->reader.cancel();
  s.holding = false;
  return false;
}

void onDraw(uint16_t* rgb565, int16_t width, int16_t height) {
  const uint32_t now = g_abi->time_millis();
  g_abi->display_set_chrome_bg(kChrome, false);
  KappCanvas canvas(g_abi, rgb565, width, height);
  uint16_t* px = canvas.getPointer();
  if (!g || !px) {
    canvas.fillRect(0, 38, canvas.width(), canvas.height() - 38, kChrome);
    g_abi->display_mark_all_dirty();
    return;
  }
  const B::Match& m = g->match;
  V::Scene sc = {};
  sc.view = s.view;
  sc.nowMs = now;
  sc.best = s.best;
  if (s.thrown) {
    sc.pose = V::Pose::FollowThrough;
    const float t = fminf(1.0f, (float)(now - s.releaseMs) / 260.0f);
    sc.armDeg = s.relArm + (-135.0f - s.relArm) * t;
    sc.ballInHand = false;
  } else if (s.holding) {
    sc.pose = V::Pose::Swing;
    sc.armDeg = fmaxf(-150.0f, fminf(110.0f, s.relArm));
    sc.ballInHand = true;
  } else {
    sc.pose = V::Pose::Stance;
    sc.ballInHand = true;
  }
  sc.resultMs = s.resultAt && m.phase() == B::Phase::Result ? (now - s.resultAt) | 1u : 0;
  sc.speedMph = s.speedMph;
  sc.hint = hintFor(now);
  sc.helpPage = (int8_t)(g->help.isOpen() ? g->help.page() + 1 : 0);
  if ((int32_t)(now - s.msgUntil) < 0) sc.center = s.msg;

  V::draw(px, m, sc, &g->view, nullptr);
  for (int k = 0; k < g->view.rects; ++k) {
    g_abi->display_mark_dirty(g->view.rect[k].y0, (int16_t)(g->view.rect[k].y1 - g->view.rect[k].y0));
  }
}

const KamiCAppDescriptor kDesc = {
    KAMI_CAPP_MAGIC,
    KAMI_KAPP_ABI_VERSION,
    "bowling",
    "Bowling",
    onEnter,
    onExit,
    onTick,
    onInput,
    onChord,
    onDraw,
};

}  // namespace

KAPP_DEFINE_ENTRY(kDesc)
