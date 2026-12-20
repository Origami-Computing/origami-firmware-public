#include "KappCanvas.h"
#include "kapp_game_helpers.h"
#include "assets/trex_chromium.h"
#include "games/trex_runner.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>

namespace {

constexpr uint16_t kBg = 0xFFFF;
constexpr uint16_t kInk = 0x528A;

const KamiAppAbiV1* g_abi = nullptr;
alignas(games::trex::Runner) uint8_t g_runnerStorage[sizeof(games::trex::Runner)]{};
inline games::trex::Runner& runner() {
  return *reinterpret_cast<games::trex::Runner*>(g_runnerStorage);
}
#define g_runner (runner())
uint32_t g_lastMs = 0;
uint32_t g_savedBest = 0;
bool g_wasDead = false;

void drawSprite(KappCanvas& c, const trex_art::Sprite& a, int x, int y) {
  for (unsigned i = 0; i < a.count; ++i) {
    const auto& r = a.runs[i];
    const int yy = y + r.y;
    if (yy < 38 || yy >= c.height()) continue;
    const int left = std::max(0, x + int(r.x));
    const int right = std::min(int(c.width()), x + int(r.x + r.w));
    if (right > left) c.drawFastHLine(left, yy, right - left, r.color);
  }
}

void drawText(KappCanvas& c, const char* t, int y, int font = 2) {
  c.setTextFont(static_cast<uint8_t>(font));
  c.setTextSize(1);
  c.setTextColor(kInk, kBg);
  c.drawCentreString(t, c.width() / 2, y, static_cast<uint8_t>(font));
}

void drawScore(KappCanvas& c) {
  char value[32];
  snprintf(value, sizeof(value), "HI %05lu %05lu",
           static_cast<unsigned long>(g_runner.best % 100000u),
           static_cast<unsigned long>(g_runner.score % 100000u));
  int x = c.width() - int(strlen(value)) * 11 - 8;
  for (const char* p = value; *p; ++p, x += 11) {
    int i = (*p >= '0' && *p <= '9') ? (*p - '0') : (*p == 'H' ? 10 : (*p == 'I' ? 11 : -1));
    if (i >= 0) drawSprite(c, *trex_art::chars[i], x, 40);
  }
}

void syncBest() {
  if (!g_abi) return;
  if (g_runner.best > g_savedBest) {
    g_savedBest = g_runner.best;
    g_abi->store_put_u32("kapp_trex", "best", g_savedBest);
  }
}

void onEnter(const KamiAppAbiV1* abi) {
  g_abi = abi;
  new (g_runnerStorage) games::trex::Runner{};
  if (g_abi) {
    g_runner.width = g_abi->display_width();
    g_runner.height = g_abi->display_height();
    g_runner.rng = g_abi->rng_u32();
    g_runner.best = g_abi->store_get_u32("kapp_trex", "best", 0);
    g_savedBest = g_runner.best;
    g_runner.reset();
    g_lastMs = g_abi->time_millis();
    g_wasDead = false;
    g_abi->display_set_chrome_bg(kBg, false);
  }
}

void onExit(void) {
  syncBest();
  if (g_abi && g_abi->haptic_release) g_abi->haptic_release();
}

void onTick(uint32_t now) {
  if (!g_abi) return;
  g_runner.advance(now - g_lastMs);
  g_lastMs = now;
  if (!g_runner.ready && !g_runner.paused && !g_runner.dead) {
    g_abi->notify_activity();
  }
  if (g_runner.dead && !g_wasDead) {
    g_wasDead = true;
    syncBest();
    if (g_abi->sfx_cue) g_abi->sfx_cue(KAMI_SFX_LOSE);
    if (g_abi->haptic_pulse) g_abi->haptic_pulse(55);
  } else if (!g_runner.dead) {
    g_wasDead = false;
    syncBest();
  }
}

void onInput(int32_t ev, int32_t delta) {
  (void)delta;
  if (!g_abi) return;
  g_abi->notify_activity();

  if (ev == KAMI_INPUT_BTN_C_TAP) {
    g_runner.dial();
    g_lastMs = g_abi->time_millis();
    return;
  }
  if (ev == KAMI_INPUT_BTN_B_RELEASE) {
    g_runner.releaseJump();
    return;
  }
  if (ev == KAMI_INPUT_BTN_A_RELEASE) {
    g_runner.releaseDuck();
    return;
  }
  if (g_runner.paused) return;
  if (ev == KAMI_INPUT_BTN_B_PRESS) {
    const bool wasReady = g_runner.ready;
    const bool wasGrounded = g_runner.grounded;
    g_runner.pressJump();
    if (!wasReady && wasGrounded && !g_runner.grounded && g_abi->sfx_cue) {
      g_abi->sfx_cue(KAMI_SFX_TAP);
    }
    g_lastMs = g_abi->time_millis();
  }
  if (ev == KAMI_INPUT_BTN_A_PRESS) {
    if (g_runner.dead) {
      g_runner.reset(false);
      g_wasDead = false;
    } else {
      g_runner.pressDuck();
    }
  }
}

bool onChord(void) { return false; }

void onDraw(uint16_t* px, int16_t w, int16_t h) {
  if (!g_abi) return;
  g_abi->display_set_chrome_bg(kBg, false);
  KappCanvas c(g_abi, px, w, h);
  c.clearContent(kBg);

  const int g = int(g_runner.ground());
  const int scroll = int(g_runner.distance) % 600;
  drawSprite(c, trex_art::cloud, 115 - int(g_runner.distance * 0.10f) % 350, 83);
  drawSprite(c, trex_art::cloud, 236 - int(g_runner.distance * 0.07f) % 370, 105);
  drawSprite(c, trex_art::horizon, -scroll, g - 3);
  drawSprite(c, trex_art::horizon, 600 - scroll, g - 3);

  for (const auto& o : g_runner.obstacles) {
    if (!o.active) continue;
    const int x = int(o.x);
    switch (o.kind) {
      case games::trex::Kind::Small:
        drawSprite(c, trex_art::small, x, g - 35);
        break;
      case games::trex::Kind::Tall:
        drawSprite(c, trex_art::tall, x, g - 50);
        break;
      case games::trex::Kind::Pair:
        drawSprite(c, trex_art::small, x, g - 35);
        drawSprite(c, trex_art::small, x + 17, g - 35);
        break;
      case games::trex::Kind::Bird:
        drawSprite(c, ((g_runner.simMs / 167u) % 2u) ? trex_art::bird1 : trex_art::bird0, x, g - 65);
        break;
    }
  }

  const trex_art::Sprite* d = &trex_art::dino0;
  if (g_runner.dead) {
    d = &trex_art::dino3;
  } else if (g_runner.duck && g_runner.grounded) {
    d = ((g_runner.simMs / 125u) % 2u) ? &trex_art::duck1 : &trex_art::duck0;
  } else if (g_runner.grounded && !g_runner.ready) {
    d = ((g_runner.simMs / 83u) % 2u) ? &trex_art::dino2 : &trex_art::dino1;
  }
  drawSprite(c, *d, int(games::trex::kPlayerX), g - 47 + int(g_runner.y));
  drawScore(c);

  if (g_runner.ready) {
    drawText(c, "T - R E X", 90);
    drawText(c, "press B to start", 119);
    drawText(c, "B jump  A duck  C pause", 220, 1);
  } else if (g_runner.paused) {
    c.fillRect(45, 89, c.width() - 90, 55, kBg);
    drawText(c, "P A U S E D", 95);
    drawText(c, "press dial to resume", 122, 1);
  } else if (g_runner.dead) {
    drawText(c, "G A M E  O V E R", 94);
    drawText(c, "press dial to play again", 124, 1);
  }

  g_abi->display_mark_all_dirty();
}

const KamiCAppDescriptor kDesc = {
    KAMI_CAPP_MAGIC, KAMI_KAPP_ABI_VERSION, "trex", "T-Rex Game",
    onEnter, onExit, onTick, onInput, onChord, onDraw,
};

}  // namespace

KAPP_DEFINE_ENTRY(kDesc)
