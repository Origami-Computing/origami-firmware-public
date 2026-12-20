#include "KappCanvas.h"
#include "kapp_game_helpers.h"
#include "kapp_kres_art.h"

#include "core/tennis.h"
#include "games/hold_help.h"
#include "games/tennis_help.h"
#include "games/tennis_view.h"

#include <math.h>
#include <new>
#include <stdio.h>
#include <string.h>

namespace {

namespace T = core::tennis;
namespace V = games::tennis_view;
namespace H = games::tennis_help;

enum class Mode : uint8_t { NoImu, Calibrating, Playing };

struct Game {
  T::SwingDetector det;
  T::Game game;
  V::Retained view;
  games::HoldToOpen holdA;
  H::Panel help;
};

struct State {
  Mode mode;
  uint32_t calStart;
  uint32_t msgUntil;
  char msg[28];
  uint32_t swingAt, aiSwingAt;
  uint32_t activeAt;
  T::Side swingSide, aiSwingSide;
};

const KamiAppAbiV1* g_abi = nullptr;
#if !defined(KAMI_KAPP_EMBED_ART)
kapp_kres::ArtCache g_kres = {};
#endif
State s = {};
Game* g = nullptr;
int32_t g_fifoBuf[64][3] = {};

constexpr uint16_t kChrome = (uint16_t)(((95 >> 3) << 11) | ((176 >> 2) << 5) | (234 >> 3));

void logLine(const char* msg) {
  if (g_abi && g_abi->log_print && msg) g_abi->log_print(msg);
}

void say(const char* text, uint32_t ms = 1100) {
  snprintf(s.msg, sizeof(s.msg), "%s", text);
  s.msgUntil = g_abi->time_millis() + ms;
}

void buzz(uint32_t ms) {
  if (g_abi->haptic_pulse) g_abi->haptic_pulse(ms);
}

void beginCalibration() {
  if (!g) return;
  s.mode = Mode::Calibrating;
  s.calStart = g_abi->time_millis();
  g->det.calibrateBegin();
}

H::Mode helpMode() {
  return s.mode == Mode::NoImu ? H::Mode::NoImu
                               : (s.mode == Mode::Calibrating ? H::Mode::Calibrating : H::Mode::Playing);
}

bool openHelp(uint32_t now) {
  if (!g || g->help.isOpen() || !H::canOpen(helpMode(), g->game.state())) return false;
  g->help.open(now);
  s.activeAt = now;
  char line[64];
  snprintf(line, sizeof(line), "[tennis] help open page=%d", g->help.page() + 1);
  logLine(line);
  return true;
}

void closeHelp(uint32_t now) {
  if (!g || !g->help.isOpen()) return;
  g->game.shiftTime(g->help.close(now));
  s.activeAt = now;
  if (s.mode == Mode::Calibrating) beginCalibration();
  logLine("[tennis] help closed");
}

void describe(T::Event ev) {
  if (!g) return;
  char buf[28];
  const int16_t e = g->game.state().lastTimingMs;
  switch (ev) {
    case T::Event::PowerServe: say("POWER SERVE!"); buzz(90); break;
    case T::Event::Serve: say(e < 0 ? "Serve (early)" : "Serve (late)"); buzz(40); break;
    case T::Event::Fault: say(e < 0 ? "Fault: too early" : "Fault: too late"); break;
    case T::Event::DoubleFault: say("Double fault"); break;
    case T::Event::Hit:
      snprintf(buf, sizeof(buf), "%s %+d ms", e < -60 ? "Early" : (e > 60 ? "Late" : "Nice!"), e);
      say(buf, 700);
      buzz(45);
      break;
    case T::Event::Whiff:
      snprintf(buf, sizeof(buf), "Miss %s %d ms", e < 0 ? "early" : "late", e < 0 ? -e : e);
      say(buf);
      break;
    case T::Event::WrongSide:
      say(g->game.sideNeeded() == T::Side::Forehand ? "Forehand side!" : "Backhand side!");
      break;
    case T::Event::TooFar: say("Couldn't reach it"); break;
    case T::Event::AiMiss: say("Winner!"); break;
    case T::Event::Out: say(g->game.state().lastHitByPlayer ? "Out" : "AI hit it out"); break;
    case T::Event::Net: say(g->game.state().lastHitByPlayer ? "Into the net" : "AI netted it"); break;
    case T::Event::PlayerPoint: say("Your point"); break;
    case T::Event::AiPoint: say("AI's point"); break;
    case T::Event::PlayerWinsMatch: say("you win! dial: new match", 60000); buzz(200); break;
    case T::Event::AiWinsMatch: say("cpu wins. dial: new match", 60000); break;
    default: break;
  }
}

void onEnter(const KamiAppAbiV1* abi);

void onCover(void) {
  if (g) g->holdA.cancel();
  if (g_abi->gyro_fifo_close) g_abi->gyro_fifo_close();
}

void onResume(void) {
  if (!g) {
    onEnter(g_abi);
    return;
  }
  s.activeAt = g_abi->time_millis();
  V::invalidate(g->view);
  if (!g_abi->gyro_fifo_open || !g_abi->gyro_fifo_open() ||
      !g_abi->gyro_fifo_reset || !g_abi->gyro_fifo_reset()) {
    s.mode = Mode::NoImu;
  } else {
    beginCalibration();
  }
  g_abi->display_mark_all_dirty();
}

void onEnter(const KamiAppAbiV1* abi) {
  g_abi = abi;
  s = State{};
  const uint32_t now = g_abi->time_millis();
  s.activeAt = now;
#if !defined(KAMI_KAPP_EMBED_ART)
  g_kres.init(g_abi);
  V::setKresCache(&g_kres);
#endif

  if (!g && g_abi->mem_alloc) {
    void* mem = g_abi->mem_alloc(sizeof(Game), true);
    if (mem) g = new (mem) Game();
  }
  if (g) {
    const uint32_t seed = g_abi->rng_u32 ? g_abi->rng_u32() : (now ^ 0xA5A55A5Au);
    g->game.reset(now, seed);
    V::invalidate(g->view);
  }
  if (g_abi->set_cover_resume_hooks) {
    g_abi->set_cover_resume_hooks(onCover, onResume);
  }
  if (!g || !g_abi->gyro_fifo_open || !g_abi->gyro_fifo_open()) {
    if (g_abi->gyro_fifo_close) g_abi->gyro_fifo_close();
    s.mode = Mode::NoImu;
  } else {
    beginCalibration();
  }
  {
    char line[64];
    snprintf(line, sizeof(line), "[tennis] enter mode=%u", (unsigned)s.mode);
    logLine(line);
  }
  g_abi->display_mark_all_dirty();
}

void onExit(void) {
  logLine("[tennis] exit");
  if (g_abi->set_cover_resume_hooks) {
    g_abi->set_cover_resume_hooks(nullptr, nullptr);
  }
  if (g_abi->gyro_fifo_close) {
    g_abi->gyro_fifo_close();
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
  if (!g) return;
  const uint32_t now = g_abi->time_millis();
  if (g->holdA.tick(now)) openHelp(now);
  if (s.mode == Mode::NoImu) return;

  const int32_t n = g_abi->gyro_fifo_poll ? g_abi->gyro_fifo_poll(g_fifoBuf, 64) : -1;
  if (n < 0) return;

  if (g->help.isOpen()) {
    if (g_abi->notify_activity) g_abi->notify_activity();
    return;
  }

  if (s.mode == Mode::Calibrating) {
    int32_t a[3] = {};
    if (!g_abi->gyro_fifo_read_accel || !g_abi->gyro_fifo_read_accel(a)) return;
    const float acc[3] = {(float)a[0], (float)a[1], (float)a[2]};
    for (int32_t i = 0; i < n; ++i) {
      const float gyro[3] = {g_fifoBuf[i][0] / 1000.0f, g_fifoBuf[i][1] / 1000.0f, g_fifoBuf[i][2] / 1000.0f};
      g->det.calibrateSample(acc, gyro);
    }
    if ((uint32_t)(now - s.calStart) >= 1000u) {
      if (g->det.calibrateEnd()) {
        s.mode = Mode::Playing;
        say("ready! press dial to serve", 1800);
        logLine("[tennis] calibrated");
      } else {
        say("Hold still...", 800);
        beginCalibration();
      }
    }
    return;
  }

  for (int32_t i = 0; i < n; ++i) {
    const uint32_t at = now - (uint32_t)((n - 1 - i) * 1000 / 104);
    const float gyro[3] = {g_fifoBuf[i][0] / 1000.0f, g_fifoBuf[i][1] / 1000.0f, g_fifoBuf[i][2] / 1000.0f};
    T::Swing sw = {};
    if (!g->det.update(at, gyro, &sw)) continue;
    s.swingAt = now;
    s.swingSide = sw.side;
    s.activeAt = now;
    if (g_abi->notify_activity) g_abi->notify_activity();
    const T::Side needed = g->game.sideNeeded();
    const T::Event ev = g->game.swing(sw, now);
    {
      char line[120];
      snprintf(line, sizeof(line), "[tennis] swing side=%d peak=%d total=%d ev=%d timing=%d needed=%d",
               (int)sw.side, (int)sw.peakDps, (int)sw.totalDps, (int)ev,
               (int)g->game.state().lastTimingMs, (int)needed);
      logLine(line);
    }
    if (ev != T::Event::None) describe(ev);
  }
  const T::Event ev = g->game.step(now);
  if (ev == T::Event::AiHit) {
    s.aiSwingAt = now;
    s.aiSwingSide = g->game.state().ball.x > g->game.state().ai.x ? T::Side::Forehand : T::Side::Backhand;
  }
  if (ev != T::Event::None) {
    const T::State& st = g->game.state();
    const uint32_t contactAt = g->game.playerContactMs(now);
    const int32_t contactIn = contactAt > now ? (int32_t)(contactAt - now) : 0;
    char line[128];
    snprintf(line, sizeof(line), "[tennis] ev=%d phase=%u games=%u-%u pts=%u-%u needed=%d contact_in=%ld",
             (int)ev, (unsigned)st.phase, st.playerGames, st.aiGames, st.playerPoints, st.aiPoints,
             (int)g->game.sideNeeded(), (long)contactIn);
    logLine(line);
    describe(ev);
  }
}

void onInput(int32_t evTypeRaw, int32_t deltaRaw) {
  if (!g) return;
  const uint32_t now = g_abi->time_millis();
  s.activeAt = now;
  if (g_abi->notify_activity) g_abi->notify_activity();

  switch (evTypeRaw) {
    case KAMI_INPUT_BTN_A_PRESS:
      g->holdA.press(now);
      return;
    case KAMI_INPUT_BTN_A_RELEASE:
      if (g->holdA.release(now) && g->holdA.opensOnRelease()) openHelp(now);
      return;
    case KAMI_INPUT_BTN_A_TAP:
      if (!g->holdA.swallowTap()) closeHelp(now);
      return;
    case KAMI_INPUT_CHORD_AB:
      g->holdA.cancel();
      return;
    default:
      break;
  }
  if (g->help.isOpen()) {
    if (evTypeRaw == KAMI_INPUT_SCROLL) g->help.turn((int)deltaRaw);
    else if (evTypeRaw == KAMI_INPUT_BTN_B_TAP || evTypeRaw == KAMI_INPUT_BTN_C_TAP) closeHelp(now);
    return;
  }
  if (evTypeRaw == KAMI_INPUT_BTN_C_TAP) {
    if (s.mode != Mode::Playing) return;
    const T::Phase p = g->game.state().phase;
    if (p == T::Phase::MatchOver) {
      const uint32_t seed = g_abi->rng_u32 ? g_abi->rng_u32() : (now ^ 0x5A5AA5A5u);
      g->game.reset(now, seed);
      say("New match", 900);
      return;
    }
    if (g->game.startToss(now) == T::Event::TossStarted) {
      say("swing at the top!", 700);
      logLine("[tennis] toss started");
    }
    return;
  }
  if (evTypeRaw == KAMI_INPUT_BTN_B_TAP && s.mode != Mode::NoImu) {
    beginCalibration();
    logLine("[tennis] recalibrate");
  }
}

bool onChord(void) {
  if (g) g->holdA.cancel();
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
  const T::State& st = g->game.state();
  const bool serving = st.phase == T::Phase::ServeReady && st.playerServes;
  const char* msg = (int32_t)(now - s.msgUntil) < 0 ? s.msg : (serving ? "press dial: toss" : "");
  if (s.mode == Mode::Calibrating) msg = "hold still...";
  if (s.mode == Mode::NoImu) msg = "no motion sensor";
  const bool helpOpen = g->help.isOpen();

  V::Scene sc = {};
  sc.nowMs = now;
  sc.swingAt = s.swingAt;
  sc.aiSwingAt = s.aiSwingAt;
  sc.swingSide = s.swingSide;
  sc.aiSwingSide = s.aiSwingSide;
  sc.message = helpOpen ? "" : msg;
  sc.hint = !helpOpen && H::canOpen(helpMode(), st) ? H::kHint : nullptr;
  sc.helpOpen = helpOpen;
  sc.helpPage = (uint8_t)g->help.page();

  V::draw(px, g->game, sc, &g->view, nullptr);
  for (int k = 0; k < g->view.rects; ++k) {
    g_abi->display_mark_dirty(g->view.rect[k].y0, (int16_t)(g->view.rect[k].y1 - g->view.rect[k].y0));
  }
}

const KamiCAppDescriptor kDesc = {
    KAMI_CAPP_MAGIC,
    KAMI_KAPP_ABI_VERSION,
    "tennis",
    "Tennis",
    onEnter,
    onExit,
    onTick,
    onInput,
    onChord,
    onDraw,
};

}  // namespace

KAPP_DEFINE_ENTRY(kDesc)
