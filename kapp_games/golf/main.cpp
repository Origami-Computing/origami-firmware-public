#include "KappCanvas.h"
#include "kapp_game_helpers.h"
#include "kapp_kres_art.h"

#include "core/golf.h"
#include "core/golf_course.h"
#include "core/swing_track.h"
#include "ui/golf_draw.h"
#include "ui/golf_help.h"
#include "ui/golf_render.h"

#include <math.h>
#include <new>
#include <stdio.h>
#include <string.h>

namespace {

namespace G = core::golf;
namespace GV = ui::golf;

constexpr int kMapW = 280, kMapMaxH = 470, kAuxW = 280, kAuxH = 202, kTrajMax = 640;
constexpr uint32_t kRenderBudgetUs = 45000;
constexpr uint32_t kLoadBudgetUs = 75000;

enum class Mode : uint8_t { Title, CourseMenu, Intro, Aim, Swing, Flight, Banner, Card, Overview };
enum class Aux : uint8_t { None, Title, Overview, Green };
enum class Job : uint8_t { None, Title, Map, Green };

struct Game {
  Mode mode;
  uint32_t activeAt, frame, modeAt;
  int8_t menuSel, courseSel;
  bool imu, calibrated, calibrating;
  int8_t course, hole;
  bool practice;
  uint8_t strokes[9];
  int stroke;
  uint32_t roundSeed;
  G::HoleMap map;
  G::Wind wind;
  float ballX, ballY;
  G::Surface lie;
  int club;
  float aimDeg;
  float putterRange;
  uint16_t* mapBuf;
  GV::View mapView;
  uint16_t* aux;
  GV::View auxView;
  int auxW, auxH;
  Aux auxKind;
  Job job;
  GV::HoleRenderer renderer;
  float camY;
  G::SwingTuning tuning;
  core::motion::SwingTracker tracker;
  G::SwingReader reader;
  G::SwingAnalyzer analyzer;
  bool bDown;
  bool tapOk;
  uint32_t bDownAt;
  G::SwingResult swing;
  G::Point3* traj;
  G::ShotResult shot;
  uint32_t flightAt;
  float flightSpeed;
  bool afterShotHandled;
  char banner[28], sub[44], lines[4][40];
  uint16_t bannerColor;
  uint32_t bannerUntil;
  Mode afterBanner;
  bool swingOnly;
  bool practiceMode;
  G::Point3 livePts[G::kPreviewPoints];
  G::Point3 frozen[G::kPreviewPoints];
  int frozenN;
  uint32_t frozenUntil;
  char practiceMsg[48];
  uint32_t practiceMsgUntil;
  GV::HelpController help;
  G::SwingFeedback fb;
  G::SwingFeedback fbShown;
  bool fbOn;
  float fbCarry;
  uint16_t* fbCache;
  uint32_t fbKey;
  bool following;
  float liveStart, liveCurve;
  uint32_t liveAt;
  float shotX, shotY;
  G::Surface shotLie;
  uint8_t followKind;
  GV::Scene scene;
  uint8_t cardPars[9], cardOne[9];
};

const KamiAppAbiV1* g_abi = nullptr;
#if !defined(KAMI_KAPP_EMBED_ART)
kapp_kres::ArtCache g_kres = {};
#endif
Game* g = nullptr;
KamiMotionSample g_samples[32] = {};

const char* const kCourseItems[] = {
    "Willow Park", "Gull Point Links", "Red Mesa Canyon", "Driving Range", "Swing Practice",
};
constexpr int kTitleItems = 5;
const char* const kHoleItems[] = {
    "Play 9 holes",    "Practice hole 1", "Practice hole 2", "Practice hole 3", "Practice hole 4",
    "Practice hole 5", "Practice hole 6", "Practice hole 7", "Practice hole 8", "Practice hole 9",
};

uint32_t mix32(uint32_t h) {
  h ^= h >> 16;
  h *= 0x7feb352du;
  h ^= h >> 15;
  h *= 0x846ca68bu;
  h ^= h >> 16;
  return h;
}

void buzz(uint32_t ms) {
  if (g_abi->haptic_pulse) g_abi->haptic_pulse(ms);
}

bool waiting() {
  switch (g->mode) {
    case Mode::Title:
    case Mode::CourseMenu:
    case Mode::Intro:
    case Mode::Card:
    case Mode::Overview:
      return true;
    case Mode::Aim:
      return !g->bDown;
    case Mode::Banner:
      return g->bannerUntil == 0;
    default:
      return false;
  }
}

void setMode(Mode m) {
  g->mode = m;
  g->modeAt = g_abi->time_millis();
}

void say(const char* banner, const char* sub, uint16_t color, uint32_t ms, Mode after) {
  snprintf(g->banner, sizeof(g->banner), "%s", banner);
  snprintf(g->sub, sizeof(g->sub), "%s", sub ? sub : "");
  g->bannerColor = color;
  g->bannerUntil = ms ? g_abi->time_millis() + ms : 0;
  g->afterBanner = after;
  setMode(Mode::Banner);
}

void clearFeedback() {
  g->fbOn = false;
  g->following = false;
}

bool isRange() { return g->course == 3; }
const G::HoleDef& holeDef() { return G::course(g->course).holes[g->hole]; }
float toPin() {
  const float dx = g->map.pinX() - g->ballX;
  const float dy = g->map.pinY() - g->ballY;
  return sqrtf(dx * dx + dy * dy);
}
bool putter() { return g->club == G::kPutter; }

void startJob(Job job) {
  g->job = job;
  if (job == Job::Map) {
    g->mapView = GV::holeView(g->map, kMapW, kMapMaxH, 1.2f);
    g->renderer.begin(&g->map, g->mapView, g->mapBuf, kMapW, false);
  } else if (job == Job::Green) {
    g->auxView = GV::greenView(g->map, kAuxW, kAuxH);
    g->auxW = kAuxW;
    g->auxH = kAuxH;
    g->auxKind = Aux::None;
    g->renderer.begin(&g->map, g->auxView, g->aux, kAuxW, true);
  } else if (job == Job::Title) {
    g->auxView = GV::greenView(g->map, kAuxW, kAuxH);
    g->auxW = kAuxW;
    g->auxH = kAuxH;
    g->auxKind = Aux::None;
    g->renderer.begin(&g->map, g->auxView, g->aux, kAuxW, false);
  }
}

void makeOverview() {
  int ow = 0;
  g->auxView = GV::makeOverview(g->mapBuf, g->mapView, g->aux, 130, kAuxH - 8, &ow);
  g->auxW = ow;
  g->auxH = kAuxH - 8;
  g->auxKind = Aux::Overview;
}

void runJobs() {
  if (g->job == Job::None) return;
  const uint32_t t0 = g_abi->time_micros();
  const bool still = g->mode == Mode::Intro || g->mode == Mode::Title || g->mode == Mode::CourseMenu;
  const uint32_t budget = still ? kLoadBudgetUs : kRenderBudgetUs;
  while (!g->renderer.done() && (uint32_t)(g_abi->time_micros() - t0) < budget) {
    g->renderer.step(2);
  }
  if (!g->renderer.done()) return;
  const Job finished = g->job;
  g->job = Job::None;
  if (finished == Job::Map) makeOverview();
  else if (finished == Job::Green) g->auxKind = Aux::Green;
  else if (finished == Job::Title) g->auxKind = Aux::Title;
}

bool wantGreenView() {
  if (g->lie != G::Surface::Green && g->lie != G::Surface::Fringe) return false;
  const GV::View v = GV::greenView(g->map, kAuxW, kAuxH);
  const float x = GV::viewX(v, g->ballX), y = GV::viewY(v, g->ballY);
  return x > 10 && x < kAuxW - 10 && y > 10 && y < kAuxH - 30;
}

void titleBackdrop() {
  const int c = g->courseSel > 3 ? 3 : g->courseSel;
  g->map.load(G::course(c).holes[0], G::course(c).theme, (uint32_t)c * 100u);
  startJob(Job::Title);
}

void planShot() {
  if (isRange()) {
    g->aimDeg = 0;
    g->putterRange = 20;
    if (g->club == G::kPutter) g->club = G::kDriver;
    return;
  }
  const G::Plan p = G::caddie(g->map, g->wind, g->ballX, g->ballY, g->lie, false);
  g->club = p.club;
  g->aimDeg = p.club == G::kPutter ? G::headingTo(g->ballX, g->ballY, g->map.pinX(), g->map.pinY()) : p.aimDeg;
  g->putterRange = G::putterRangeFor(toPin());
}

void startHole(int course, int hole, bool practice) {
  clearFeedback();
  g->course = (int8_t)course;
  g->hole = (int8_t)hole;
  g->practice = practice;
  const G::CourseDef& c = G::course(course);
  g->map.load(c.holes[hole], c.theme, (uint32_t)course * 100u + (uint32_t)hole);
  const uint32_t h = mix32(g->roundSeed + (uint32_t)hole * 7919u + (uint32_t)course * 104729u);
  g->wind.mph = c.windMinMph + (float)((h & 0xFF) / 255.0) * (c.windMaxMph - c.windMinMph);
  g->wind.dirDeg = (float)((h >> 8) % 360);
  g->stroke = 0;
  g->ballX = holeDef().teeX;
  g->ballY = holeDef().teeY;
  g->lie = G::Surface::Tee;
  planShot();
  startJob(Job::Map);
  g->camY = 1e9f;
  setMode(Mode::Intro);
}

void startRound(int course, int firstHole, bool practice) {
  memset(g->strokes, 0, sizeof(g->strokes));
  g->swingOnly = false;
  g->frozenN = 0;
  g->roundSeed = g_abi->rng_u32 ? g_abi->rng_u32() : g_abi->time_millis();
  startHole(course, firstHole, practice);
}

void startPractice() {
  startRound(3, 0, true);
  g->swingOnly = true;
}

void backToTitle() {
  clearFeedback();
  setMode(Mode::Title);
  titleBackdrop();
}

void holeOver() {
  const int par = holeDef().par;
  if (!g->practice) g->strokes[g->hole] = (uint8_t)(g->stroke > 255 ? 255 : g->stroke);
  char sub[44];
  snprintf(sub, sizeof(sub), "%d stroke%s, par %d", g->stroke, g->stroke == 1 ? "" : "s", par);
  const int d = g->stroke - par;
  const uint16_t col = d < 0 ? GV::gfx::rgb(255, 150, 140)
                             : (d == 0 ? GV::gfx::rgb(255, 255, 255) : GV::gfx::rgb(255, 214, 90));
  say(G::scoreName(g->stroke, par), sub, col, 0, Mode::Card);
  buzz(d < 0 ? 220 : 60);
}

void describeSwing(const G::SwingResult& r, char* grade, size_t n) {
  if (r.overswing) snprintf(grade, n, "Overswing!");
  else if (r.perfect) snprintf(grade, n, "Perfect!");
  else if (r.tooSlow) snprintf(grade, n, "Too slow");
  else if (fabsf(r.curveDeg) >= fabsf(r.startDeg) && fabsf(r.curveDeg) > 1.5f) {
    snprintf(grade, n, r.curveDeg > 0 ? "Slice" : "Hook");
  } else if (fabsf(r.startDeg) > 1.5f) {
    snprintf(grade, n, r.startDeg > 0 ? "Push" : "Pull");
  } else {
    snprintf(grade, n, "Nice shot");
  }
}

uint16_t shapeColor(float start, float curve, bool over) {
  if (over) return GV::gfx::rgb(255, 100, 90);
  if (fabsf(start) < 1.5f && fabsf(curve) < 1.5f) return 0;
  if (fabsf(curve) >= fabsf(start)) {
    return curve > 0 ? GV::gfx::rgb(255, 180, 90) : GV::gfx::rgb(120, 190, 255);
  }
  return GV::gfx::rgb(255, 230, 120);
}

void freezeLine(const G::SwingResult& r, uint32_t forMs) {
  g->frozenN = G::previewShot(g->swingOnly ? G::Wind{0, 0} : g->wind, g->club, g->lie, g->ballX, g->ballY,
                              g->aimDeg, r, g->putterRange, g->frozen);
  g->frozenUntil = forMs ? g_abi->time_millis() + forMs : 0;
}

void practiceResult(const G::SwingResult& r) {
  g->swing = r;
  G::ShotInput in = {};
  in.x = g->ballX;
  in.y = g->ballY;
  in.lie = g->lie;
  in.club = g->club;
  in.aimDeg = g->aimDeg;
  in.putterRange = g->putterRange;
  in.swing = r;
  const G::ShotResult pr = G::playShot(g->map, g->swingOnly ? G::Wind{0, 0} : g->wind, in, nullptr, 0);
  freezeLine(r, g->swingOnly ? 0 : 4000);
  const uint32_t now = g_abi->time_millis();
  g->activeAt = now;
  char dist[16];
  if (g->club == G::kPutter) snprintf(dist, sizeof(dist), "%.1f yd", pr.total);
  else snprintf(dist, sizeof(dist), "%d yd", (int)lroundf(pr.total));
  snprintf(g->practiceMsg, sizeof(g->practiceMsg), "%s%s  %s%s", g->swingOnly ? "" : "practice: ",
           r.perfect ? "Perfect!" : G::shotShape(r), dist, r.backspin > 0.5f ? "  Backspin!" : "");
  g->practiceMsgUntil = now + (g->swingOnly ? 600000u : 4000u);
}

void hit(const G::SwingResult& r) {
  g->swing = r;
  g->shotX = g->ballX;
  g->shotY = g->ballY;
  g->shotLie = g->lie;
  G::ShotInput in = {};
  in.x = g->ballX;
  in.y = g->ballY;
  in.lie = g->lie;
  in.club = g->club;
  in.aimDeg = g->aimDeg;
  in.putterRange = g->putterRange;
  in.swing = r;
  freezeLine(r, 1800);
  g->shot = G::playShot(g->map, g->wind, in, g->traj, kTrajMax, 0.05f);
  ++g->stroke;
  const uint32_t now = g_abi->time_millis();
  g->flightAt = now;
  g->flightSpeed = g->club == G::kPutter ? 1.0f : 1.6f;
  g->afterShotHandled = false;
  g->activeAt = now;
  buzz(r.perfect ? 90 : 40);
  setMode(Mode::Flight);
}

void followDone() {
  const G::SwingResult& r = g->analyzer.result();
  g->swing.followDeg = r.followDeg;
  g->swing.backspin = r.backspin;
  g->swing.followDone = true;
  if (g->followKind == 1) {
    if (g->club != G::kPutter && r.backspin > 0.02f && g->mode == Mode::Flight && !g->afterShotHandled) {
      G::ShotInput in = {};
      in.x = g->shotX;
      in.y = g->shotY;
      in.lie = g->shotLie;
      in.club = g->club;
      in.aimDeg = g->aimDeg;
      in.putterRange = g->putterRange;
      in.swing = g->swing;
      g->shot = G::playShot(g->map, g->wind, in, g->traj, kTrajMax, 0.05f);
    }
  } else {
    practiceResult(g->swing);
  }
}

void nextShot() {
  if (g->stroke >= 10 && !isRange()) {
    g->stroke = 10;
    holeOver();
    return;
  }
  planShot();
  if (wantGreenView()) {
    if (g->auxKind != Aux::Green) startJob(Job::Green);
  }
  g->camY = 1e9f;
  setMode(Mode::Aim);
}

void afterFlight() {
  g->afterShotHandled = true;
  const G::ShotResult& s = g->shot;
  char grade[20], sub[44];
  describeSwing(g->swing, grade, sizeof(grade));
  if (isRange()) {
    g->ballX = s.outcome == G::Outcome::OutOfBounds ? g->ballX : s.x;
    g->ballY = s.outcome == G::Outcome::OutOfBounds ? g->ballY : s.y;
    snprintf(g->practiceMsg, sizeof(g->practiceMsg), "%s  %d yd%s",
             g->swing.perfect ? "Perfect!" : G::shotShape(g->swing),
             (int)lroundf(s.total), g->swing.backspin > 0.5f ? "  Backspin!" : "");
    g->practiceMsgUntil = g_abi->time_millis() + 4000;
    say("", nullptr, 0, 1800, Mode::Aim);
    return;
  }
  switch (s.outcome) {
    case G::Outcome::Holed:
      g->ballX = g->map.pinX();
      g->ballY = g->map.pinY();
      holeOver();
      return;
    case G::Outcome::Water:
      ++g->stroke;
      g->ballX = s.x;
      g->ballY = s.y;
      g->lie = s.lie;
      snprintf(sub, sizeof(sub), "%s  +1 stroke, drop", grade);
      {
        const G::Point3& end = g->traj[s.points > 0 ? s.points - 1 : 0];
        const bool canyon = s.points > 0 && g->map.surfaceAt(end.x, end.y) == G::Surface::Canyon;
        say(canyon ? "Into the canyon!" : "Water!", sub, GV::gfx::rgb(140, 200, 255), 2200, Mode::Aim);
      }
      buzz(150);
      return;
    case G::Outcome::OutOfBounds:
      ++g->stroke;
      snprintf(sub, sizeof(sub), "%s  +1 stroke, replay", grade);
      say("Out of bounds", sub, GV::gfx::rgb(255, 170, 120), 2200, Mode::Aim);
      buzz(150);
      return;
    default:
      break;
  }
  g->ballX = s.x;
  g->ballY = s.y;
  g->lie = s.lie;
  if (s.gimme) {
    ++g->stroke;
    g->ballX = g->map.pinX();
    g->ballY = g->map.pinY();
    say("Gimme", "tapped in", GV::gfx::rgb(255, 255, 255), 1300, Mode::Banner);
    return;
  }
  if (g->club == G::kPutter) {
    snprintf(g->practiceMsg, sizeof(g->practiceMsg), "%.1f yd left", toPin());
  } else {
    snprintf(g->practiceMsg, sizeof(g->practiceMsg), "%s  %s  %d yd%s%s", G::surfaceName(s.lie),
             g->swing.perfect ? "Perfect!" : G::shotShape(g->swing), (int)lroundf(s.total),
             g->swing.backspin > 0.5f ? "  Backspin!" : "", s.hitTree ? "  (tree)" : "");
  }
  g->practiceMsgUntil = g_abi->time_millis() + 4000;
  nextShot();
}

void bannerDone() {
  const Mode next = g->afterBanner;
  g->lines[0][0] = g->lines[1][0] = g->lines[2][0] = g->lines[3][0] = 0;
  if (next == Mode::Banner) {
    holeOver();
    return;
  }
  if (next == Mode::Card) {
    setMode(Mode::Card);
    return;
  }
  if (isRange()) {
    g->ballX = holeDef().teeX;
    g->ballY = holeDef().teeY;
    g->lie = G::Surface::Tee;
    g->camY = 1e9f;
    setMode(Mode::Aim);
    return;
  }
  nextShot();
}

void cardDone() {
  if (g->practice) {
    startHole(g->course, g->hole, true);
    return;
  }
  if (g->hole + 1 < G::course(g->course).holeCount) {
    startHole(g->course, g->hole + 1, false);
    return;
  }
  backToTitle();
}

int pollMotion(uint32_t now) {
  if (!g_abi->sports_motion_poll) return 0;
  return (int)g_abi->sports_motion_poll(now, g_samples, (int32_t)(sizeof(g_samples) / sizeof(g_samples[0])));
}

void address(bool drainFifo) {
  const uint32_t now = g_abi->time_millis();
  if (drainFifo) pollMotion(now);
  g->tracker.begin();
  float bias[3] = {};
  if (g_abi->sports_motion_bias) g_abi->sports_motion_bias(bias);
  g->tracker.setBias(bias);
  float acc[3] = {};
  const bool haveAcc = g_abi->sports_motion_read_accel && g_abi->sports_motion_read_accel(acc);
  if (!(haveAcc && g->tracker.setUp(acc))) {
    float up[3] = {};
    if (g_abi->sports_motion_up_mg) g_abi->sports_motion_up_mg(up);
    g->tracker.setUp(up);
  }
  g->reader.begin();
  g->analyzer.begin(g->club, g->tuning);
}

void swingTick(uint32_t now) {
  const int n = pollMotion(now);
  if (g->calibrating && g_abi->sports_motion_cal_step) {
    if (g_abi->sports_motion_cal_step(now) == 1u) {
      g->calibrating = false;
      g->calibrated = true;
    }
  }
  if (g->help.isOpen()) return;
  if (g->following) {
    for (int i = 0; i < n && g->following; ++i) {
      g->tracker.update(g_samples[i].dps, 1.0f / 104.0f);
      g->analyzer.feed(g->reader.read(g->tracker, g_samples[i].ms, false));
      if (g->analyzer.result().followDone) {
        g->following = false;
        followDone();
      }
    }
    return;
  }
  if (g->mode != Mode::Swing) return;
  for (int i = 0; i < n; ++i) {
    g->tracker.update(g_samples[i].dps, 1.0f / 104.0f);
    const G::SwingSample ss = g->reader.read(g->tracker, g_samples[i].ms, false);
    const G::SwingPhase p = g->analyzer.feed(ss);
    if (p != G::SwingPhase::Address) {
      g->activeAt = now;
      if (g_abi->notify_activity) g_abi->notify_activity();
    }
    if (p == G::SwingPhase::Impact) {
      g->following = true;
      if (g->swingOnly || g->practiceMode) {
        g->swing = g->analyzer.result();
        g->followKind = g->swingOnly ? 3 : 2;
        freezeLine(g->swing, g->swingOnly ? 0 : 6000);
        setMode(Mode::Aim);
      } else {
        g->followKind = 1;
        hit(g->analyzer.result());
      }
      for (int j = i + 1; j < n && g->following; ++j) {
        g->tracker.update(g_samples[j].dps, 1.0f / 104.0f);
        g->analyzer.feed(g->reader.read(g->tracker, g_samples[j].ms, false));
        if (g->analyzer.result().followDone) {
          g->following = false;
          followDone();
        }
      }
      return;
    }
  }
}

void updateCamera(float targetY, bool snap) {
  const float want = (float)GV::followCam(g->mapView, g->mapView.h, g->ballY, targetY);
  if (snap || g->camY > 1e8f) g->camY = want;
  else g->camY += (want - g->camY) * 0.35f;
}

void flightBall(float* x, float* y, float* h, bool* done) {
  const float t = (g_abi->time_millis() - g->flightAt) / 1000.0f * g->flightSpeed;
  const float idx = t / 0.05f;
  const int n = g->shot.points;
  *done = false;
  if (n <= 0) {
    *x = g->shot.x;
    *y = g->shot.y;
    *h = 0;
    *done = true;
    return;
  }
  if (idx >= n - 1) {
    const G::Point3& p = g->traj[n - 1];
    *x = p.x;
    *y = p.y;
    *h = p.h < 0 ? 0 : p.h;
    *done = t > (n - 1) * 0.05f + 0.35f;
    return;
  }
  const int i = (int)idx;
  const float f = idx - i;
  const G::Point3& a = g->traj[i];
  const G::Point3& b = g->traj[i + 1];
  *x = a.x + (b.x - a.x) * f;
  *y = a.y + (b.y - a.y) * f;
  *h = a.h + (b.h - a.h) * f;
}

void freeAll() {
  if (!g) return;
  if (g_abi->sports_motion_close) g_abi->sports_motion_close();
  if (g_abi->mem_free) {
    if (g->mapBuf) g_abi->mem_free(g->mapBuf);
    if (g->aux) g_abi->mem_free(g->aux);
    if (g->traj) g_abi->mem_free(g->traj);
    if (g->fbCache) g_abi->mem_free(g->fbCache);
  }
  g->~Game();
  if (g_abi->mem_free) g_abi->mem_free(g);
  g = nullptr;
}

void onEnter(const KamiAppAbiV1* abi);

void onCover(void) {
  if (g) {
    if (g->mode == Mode::Swing) setMode(Mode::Aim);
    g->bDown = false;
  }
  if (g_abi->sports_motion_is_open && g_abi->sports_motion_is_open() && g_abi->sports_motion_close) {
    g_abi->sports_motion_close();
  }
}

void onResume(void) {
  if (!g) {
    onEnter(g_abi);
    return;
  }
  if (g->mode == Mode::Swing) setMode(Mode::Aim);
  g->bDown = false;
  g->imu = g_abi->sports_motion_open && g_abi->sports_motion_open();
  if (g->imu && !g->calibrated && g_abi->sports_motion_cal_begin) {
    g_abi->sports_motion_cal_begin(g_abi->time_millis(), 1000);
    g->calibrating = true;
  }
  g_abi->display_mark_all_dirty();
}

void onEnter(const KamiAppAbiV1* abi) {
  g_abi = abi;
#if !defined(KAMI_KAPP_EMBED_ART)
  g_kres.init(g_abi);
  GV::setRenderKresCache(&g_kres);
  GV::setDrawKresCache(&g_kres);
#endif

  if (g_abi->set_cover_resume_hooks) {
    g_abi->set_cover_resume_hooks(onCover, onResume);
  }

  if (!g && g_abi->mem_calloc && g_abi->mem_alloc) {
    void* mem = g_abi->mem_calloc(1, sizeof(Game), true);
    if (mem) {
      g = new (mem) Game();
      g->mapBuf = (uint16_t*)g_abi->mem_alloc((size_t)kMapW * kMapMaxH * 2u, true);
      g->aux = (uint16_t*)g_abi->mem_alloc((size_t)kAuxW * kAuxH * 2u, true);
      g->traj = (G::Point3*)g_abi->mem_alloc(sizeof(G::Point3) * kTrajMax, true);
      g->fbCache = (uint16_t*)g_abi->mem_alloc((size_t)GV::kFeedbackW * GV::kFeedbackH * 2u, true);
      if (!g->mapBuf || !g->aux || !g->traj) {
        freeAll();
      } else {
        g->tuning = G::defaultTuning();
        g->courseSel = 0;
        g->course = 0;
        g->imu = g_abi->sports_motion_open && g_abi->sports_motion_open();
        const uint32_t now = g_abi->time_millis();
        if (g->imu && g_abi->sports_motion_cal_begin) {
          g_abi->sports_motion_cal_begin(now, 1000);
          g->calibrating = true;
        }
        g->activeAt = now;
        backToTitle();
      }
    }
  }
  g_abi->display_mark_all_dirty();
}

void onExit(void) {
  if (g_abi->set_cover_resume_hooks) {
    g_abi->set_cover_resume_hooks(nullptr, nullptr);
  }
  freeAll();
#if !defined(KAMI_KAPP_EMBED_ART)
  GV::setRenderKresCache(nullptr);
  GV::setDrawKresCache(nullptr);
  g_kres.releaseAll();
#endif
}

void onTick(uint32_t /*now_ms*/) {
  if (!g) return;
  const uint32_t now = g_abi->time_millis();
  ++g->frame;
  g->help.tick(now, waiting());
  if (g->imu) swingTick(now);
  if (g->fbOn) g->fb = G::swingFeedback(g->analyzer);
  runJobs();
  if ((g->job != Job::None || g->help.isOpen() || g->mode == Mode::Flight) && g_abi->notify_activity) {
    g_abi->notify_activity();
  }
  switch (g->mode) {
    case Mode::Flight: {
      float x = 0, y = 0, h = 0;
      bool done = false;
      flightBall(&x, &y, &h, &done);
      if (done && !g->afterShotHandled) afterFlight();
      break;
    }
    case Mode::Banner:
      if (g->bannerUntil && (int32_t)(now - g->bannerUntil) >= 0) bannerDone();
      break;
    default:
      break;
  }
  g_abi->display_mark_all_dirty();
}

void fillPlay(GV::Scene& sc, uint32_t now) {
  const bool green = g->auxKind == Aux::Green && (g->mode != Mode::Flight || g->club == G::kPutter) && wantGreenView();
  sc.screen = GV::Screen::Play;
  sc.map = &g->map;
  sc.theme = g->map.theme();
  sc.pinX = g->map.pinX();
  sc.pinY = g->map.pinY();
  sc.frame = (int)g->frame;
  sc.showBall = true;
  sc.ballX = g->ballX;
  sc.ballY = g->ballY;
  sc.rangeTargets = isRange();
  float targetY = g->ballY + 60;
  const bool live = g->mode == Mode::Swing;
  const bool frozenOn = g->frozenN > 1 && (!g->frozenUntil || (int32_t)(now - g->frozenUntil) < 0);
  if (g->mode == Mode::Aim || g->mode == Mode::Swing) {
    sc.showAim = true;
    sc.aimDeg = g->aimDeg;
    G::SwingResult ls = {};
    ls.quality = 1;
    ls.power = putter()
                   ? fminf(1.0f, toPin() / fmaxf(1.0f, g->putterRange * G::lieFactor(g->lie, g->club)))
                   : 1.0f;
    if (live) {
      float st = 0, cu = 0;
      g->analyzer.liveShape(&st, &cu);
      const float dt = g->liveAt ? (float)(uint32_t)(now - g->liveAt) : 0.0f;
      g->liveAt = now;
      g->liveStart = G::smoothToward(g->liveStart, st, dt, 80);
      g->liveCurve = G::smoothToward(g->liveCurve, cu, dt, 80);
      ls.startDeg = g->liveStart;
      ls.curveDeg = g->liveCurve;
      if (g->analyzer.phase() != G::SwingPhase::Address) {
        ls.power = fmaxf(0.15f, fminf(g->analyzer.meterFill(), 1.1f));
      }
    }
    if (!live && frozenOn) {
      sc.preview = g->frozen;
    } else {
      G::previewShot(g->wind, g->club, g->lie, g->ballX, g->ballY, g->aimDeg, ls, g->putterRange, g->livePts);
      sc.preview = g->livePts;
    }
    sc.previewCount = G::kPreviewPoints;
    const G::SwingResult& shown = (!live && frozenOn) ? g->swing : ls;
    const bool over = (live && g->analyzer.meterRed()) || (!live && frozenOn && g->swing.grade == G::SwingGrade::Over);
    sc.previewWarn = fabsf(shown.startDeg) > 1.5f || fabsf(shown.curveDeg) > 1.5f || over;
    sc.previewColor = shapeColor(shown.startDeg, shown.curveDeg, over);
    const float full = (putter() ? g->putterRange : G::club(g->club).carry) * G::lieFactor(g->lie, g->club);
    sc.distCount = 4;
    for (int k = 0; k < 4; ++k) sc.distYd[k] = full * (k + 1) * 0.25f;
    const G::Point3& e = sc.preview[G::kPreviewPoints - 1];
    const float carry = putter() ? fminf(toPin(), g->putterRange * G::lieFactor(g->lie, g->club))
                                 : G::club(g->club).carry * G::lieFactor(g->lie, g->club);
    sc.aimYd = carry;
    targetY = fmaxf(e.y, g->ballY + 20);
  }
  if (g->fbOn && g->mode != Mode::Card && (g->fb.active || g->mode == Mode::Swing)) {
    if (!g->fb.active) {
      memset(&g->fbShown, 0, sizeof(g->fbShown));
      g->fbShown.active = true;
      g->fbShown.phase = 1;
      sc.feedback = &g->fbShown;
    } else {
      sc.feedback = &g->fb;
    }
    if (live || !g->fb.frozen) {
      sc.meterBend = G::meterBend(g->liveStart, g->liveCurve, g->fb.fill, g->fb.red, g->liveCurve >= 0 ? 1.0f : -1.0f);
    } else {
      sc.meterBend = G::meterBend(g->swing.startDeg, g->swing.curveDeg, g->swing.meterPower, g->swing.overswing,
                                  g->swing.driftSide);
    }
    sc.feedbackCarry = g->fbCarry;
    sc.feedbackCache = g->fbCache;
    sc.feedbackKey = &g->fbKey;
  }
  if (g->mode == Mode::Aim && !live && g->practiceMsg[0] && (int32_t)(now - g->practiceMsgUntil) < 0) {
    sc.hint = g->practiceMsg;
  } else if (g->mode == Mode::Aim && g->swingOnly) {
    sc.hint = "hold B: swing   C: club   A: title";
  } else if (g->mode == Mode::Aim && g->practiceMode) {
    sc.hint = "practice mode: hold B to swing   A: back to play";
  }
  if (g->mode == Mode::Flight) {
    float x = 0, y = 0, h = 0;
    bool done = false;
    flightBall(&x, &y, &h, &done);
    sc.ballX = x;
    sc.ballY = y;
    sc.ballH = h;
    targetY = y + (h > 0.5f ? 40 : 20);
    if (frozenOn) {
      sc.preview = g->frozen;
      sc.previewCount = g->frozenN;
      sc.previewAlpha = 110;
      sc.previewWarn = fabsf(g->swing.startDeg) > 1.5f || fabsf(g->swing.curveDeg) > 1.5f || g->swing.overswing;
      sc.previewColor = shapeColor(g->swing.startDeg, g->swing.curveDeg, g->swing.overswing);
    }
  }
  if (green) {
    sc.image = g->aux;
    sc.imageW = g->auxW;
    sc.imageH = g->auxH;
    sc.view = g->auxView;
    sc.camX = 0;
    sc.camY = 0;
    sc.bigFlag = true;
    sc.showSlope = true;
    sc.slopeX = g->map.slopeX();
    sc.slopeY = g->map.slopeY();
  } else {
    updateCamera(targetY, false);
    sc.image = g->mapBuf;
    sc.imageW = kMapW;
    sc.imageH = g->mapView.h;
    sc.view = g->mapView;
    sc.camX = 0;
    sc.camY = (int)g->camY;
  }
  sc.hud = g->mode == Mode::Aim || g->mode == Mode::Swing;
  sc.hole = g->hole + 1;
  sc.par = holeDef().par;
  sc.yards = (int)lroundf(g->map.yards());
  sc.stroke = g->stroke + 1;
  sc.toPin = toPin();
  sc.club = g->club;
  sc.clubYd = (putter() ? g->putterRange : G::club(g->club).carry) * G::lieFactor(g->lie, g->club);
  sc.lieName = G::surfaceName(g->lie);
  sc.windMph = g->wind.mph;
  sc.windDeg = g->wind.dirDeg;
  if (isRange()) sc.hole = 0;
  if (g->swingOnly) sc.title = "Swing practice";
}

void onDraw(uint16_t* rgb565, int16_t width, int16_t height) {
  const uint16_t kChrome = GV::gfx::rgb(20, 40, 24);
  g_abi->display_set_chrome_bg(kChrome, false);
  KappCanvas canvas(g_abi, rgb565, width, height);
  uint16_t* px = canvas.getPointer();
  if (!g || !px) {
    canvas.fillRect(0, 38, canvas.width(), canvas.height() - 38, TFT_BLACK);
    canvas.setTextColor(TFT_WHITE, TFT_BLACK);
    canvas.drawString("Golf needs PSRAM", 60, 120);
    g_abi->display_mark_all_dirty();
    return;
  }
  const uint32_t now = g_abi->time_millis();
  GV::Scene& sc = g->scene;
  GV::clearScene(sc);
  sc.frame = (int)g->frame;
  switch (g->mode) {
    case Mode::Title:
    case Mode::CourseMenu: {
      sc.screen = g->mode == Mode::Title ? GV::Screen::Title : GV::Screen::CourseMenu;
      if (g->auxKind == Aux::Title) {
        sc.image = g->aux;
        sc.imageW = g->auxW;
        sc.imageH = g->auxH;
        sc.view = g->auxView;
      }
      if (g->mode == Mode::Title) {
        sc.title = "motion golf";
        sc.items = kCourseItems;
        sc.itemCount = kTitleItems;
        sc.selected = g->courseSel;
      } else {
        sc.title = kCourseItems[g->courseSel];
        sc.items = kHoleItems;
        sc.itemCount = 10;
        sc.selected = g->menuSel;
      }
      if (!g->imu) sc.hint = "no motion sensor";
      else if (g->calibrating && g->mode == Mode::Title) sc.hint = nullptr;
      else sc.hint = g->mode == Mode::Title ? "dial: choose  C: select  B: recalibrate"
                                            : "dial: choose  C: start  A: back";
      break;
    }
    case Mode::Intro:
    case Mode::Overview: {
      sc.screen = GV::Screen::Intro;
      sc.progress = g->job == Job::Map ? g->renderer.percent() : 100;
      if (g->auxKind == Aux::Overview) {
        sc.image = g->aux;
        sc.imageW = g->auxW;
        sc.imageH = g->auxH;
        sc.view = g->auxView;
      } else {
        sc.progress = sc.progress >= 100 ? 99 : sc.progress;
      }
      sc.courseName = G::course(g->course).name;
      sc.hole = g->hole + 1;
      sc.par = holeDef().par;
      sc.yards = (int)lroundf(g->map.yards());
      sc.windMph = g->wind.mph;
      sc.windDeg = g->wind.dirDeg;
      sc.pinX = g->map.pinX();
      sc.pinY = g->map.pinY();
      sc.showBall = true;
      sc.ballX = g->ballX;
      sc.ballY = g->ballY;
      sc.stroke = g->mode == Mode::Overview ? 2 : 1;
      if (isRange()) sc.hole = 0;
      break;
    }
    case Mode::Card: {
      uint8_t* pars = g->cardPars;
      const G::CourseDef& c = G::course(g->course);
      for (int i = 0; i < 9; ++i) pars[i] = i < c.holeCount ? c.holes[i].par : 0;
      fillPlay(sc, now);
      sc.screen = GV::Screen::Card;
      sc.hud = false;
      sc.title = c.name;
      sc.pars = pars;
      sc.strokes = g->strokes;
      sc.holeCount = c.holeCount;
      if (g->practice) {
        memset(g->cardOne, 0, sizeof(g->cardOne));
        g->cardOne[g->hole] = (uint8_t)g->stroke;
        sc.strokes = g->cardOne;
      }
      sc.hint = g->practice ? "C: play it again   A: menu"
                            : (g->hole + 1 < c.holeCount ? "C: next hole" : "C: finish");
      break;
    }
    default:
      fillPlay(sc, now);
      if (g->mode == Mode::Banner) {
        if (g->swingOnly && g->frozenN > 1) {
          sc.preview = g->frozen;
          sc.previewCount = g->frozenN;
          sc.previewWarn = fabsf(g->swing.startDeg) > 1.5f || fabsf(g->swing.curveDeg) > 1.5f || g->swing.overswing;
          sc.previewColor = shapeColor(g->swing.startDeg, g->swing.curveDeg, g->swing.overswing);
        }
        if (g->swingOnly) sc.hint = "B: swing again   C: club   A: title";
        sc.banner = g->banner[0] ? g->banner : nullptr;
        sc.sub = g->sub[0] ? g->sub : nullptr;
        sc.bannerColor = g->bannerColor;
        for (int i = 0; i < 4; ++i) sc.lines[i] = g->lines[i][0] ? g->lines[i] : nullptr;
        if (!g->bannerUntil && !g->lines[0][0]) sc.hint = "C: continue";
        if (!g->banner[0] && g->practiceMsg[0]) sc.hint = g->practiceMsg;
      }
      if (g->job == Job::Green && g->mode == Mode::Aim) sc.hint = "loading the green...";
      break;
  }
  sc.helpHint = waiting();
  sc.helpOpen = g->help.isOpen();
  sc.helpPage = g->help.page();
  GV::drawScene(px, sc, nullptr);
  g_abi->display_mark_all_dirty();
}

void onInput(int32_t evTypeRaw, int32_t deltaRaw) {
  if (!g) return;
  const uint8_t evType = (uint8_t)evTypeRaw;
  const int16_t delta = (int16_t)deltaRaw;
  const uint32_t now = g_abi->time_millis();
  g->activeAt = now;
  if (g_abi->notify_activity) g_abi->notify_activity();

  {
    using HE = GV::HelpEvent;
    HE he = HE::Other;
    switch (evType) {
      case KAMI_INPUT_BTN_A_PRESS: he = HE::APress; break;
      case KAMI_INPUT_BTN_A_RELEASE: he = HE::ARelease; break;
      case KAMI_INPUT_BTN_A_TAP: he = HE::ATap; break;
      case KAMI_INPUT_BTN_B_PRESS: he = HE::BPress; break;
      case KAMI_INPUT_BTN_B_RELEASE: he = HE::BRelease; break;
      case KAMI_INPUT_BTN_B_TAP: he = HE::BTap; break;
      case KAMI_INPUT_BTN_C_PRESS: he = HE::CPress; break;
      case KAMI_INPUT_BTN_C_RELEASE: he = HE::CRelease; break;
      case KAMI_INPUT_BTN_C_TAP: he = HE::CTap; break;
      case KAMI_INPUT_SCROLL: he = HE::Scroll; break;
      case KAMI_INPUT_CHORD_AB: he = HE::ChordAB; break;
      default: break;
    }
    if (g->help.event(he, now, waiting(), (int)delta) != GV::HelpAction::Pass) {
      g_abi->display_mark_all_dirty();
      return;
    }
  }

  switch (g->mode) {
    case Mode::Title:
      if (evType == KAMI_INPUT_SCROLL && delta) {
        g->courseSel = (int8_t)((g->courseSel + (delta > 0 ? 1 : kTitleItems - 1)) % kTitleItems);
        titleBackdrop();
      } else if (evType == KAMI_INPUT_BTN_C_TAP) {
        if (g->courseSel == 4) startPractice();
        else if (g->courseSel == 3) startRound(3, 0, true);
        else {
          g->menuSel = 0;
          setMode(Mode::CourseMenu);
        }
      } else if (evType == KAMI_INPUT_BTN_B_TAP && g->imu && g_abi->sports_motion_cal_begin) {
        g_abi->sports_motion_cal_begin(now, 1000);
        g->calibrating = true;
      }
      return;
    case Mode::CourseMenu:
      if (evType == KAMI_INPUT_SCROLL && delta) {
        g->menuSel = (int8_t)((g->menuSel + (delta > 0 ? 1 : 9)) % 10);
      } else if (evType == KAMI_INPUT_BTN_C_TAP) {
        if (g->menuSel == 0) startRound(g->courseSel, 0, false);
        else startRound(g->courseSel, g->menuSel - 1, true);
      } else if (evType == KAMI_INPUT_BTN_A_TAP) {
        setMode(Mode::Title);
      }
      return;
    case Mode::Intro:
      if ((evType == KAMI_INPUT_BTN_C_TAP || evType == KAMI_INPUT_BTN_B_TAP) && g->job != Job::Map) {
        g->camY = 1e9f;
        setMode(Mode::Aim);
        if (wantGreenView() && g->auxKind != Aux::Green) startJob(Job::Green);
      } else if (evType == KAMI_INPUT_BTN_A_TAP) {
        backToTitle();
      }
      return;
    case Mode::Overview:
      if (evType == KAMI_INPUT_BTN_C_TAP || evType == KAMI_INPUT_BTN_B_PRESS || evType == KAMI_INPUT_BTN_A_TAP) {
        g->tapOk = false;
        g->camY = 1e9f;
        setMode(Mode::Aim);
        if (wantGreenView()) startJob(Job::Green);
      }
      return;
    case Mode::Aim:
      if (evType == KAMI_INPUT_SCROLL || evType == KAMI_INPUT_BTN_A_TAP || evType == KAMI_INPUT_BTN_C_TAP) {
        g->frozenN = 0;
      }
      if (evType == KAMI_INPUT_SCROLL && delta) {
        g->aimDeg += delta * (putter() ? 0.5f : 1.0f);
        if (g->aimDeg > 180) g->aimDeg -= 360;
        if (g->aimDeg < -180) g->aimDeg += 360;
      } else if (evType == KAMI_INPUT_BTN_C_TAP) {
        g->club = (g->club + 1) % G::kClubCount;
        if (putter()) g->putterRange = G::putterRangeFor(toPin());
      } else if (evType == KAMI_INPUT_BTN_A_TAP) {
        if (g->swingOnly) {
          backToTitle();
          return;
        }
        g->practiceMode = !g->practiceMode;
        clearFeedback();
        g->practiceMsg[0] = 0;
        g->frozenN = 0;
        buzz(20);
      } else if (evType == KAMI_INPUT_BTN_B_PRESS) {
        g->bDown = true;
        g->bDownAt = now;
        g->tapOk = false;
        if (g->imu && g->job != Job::Green) {
          address(true);
          g->liveStart = g->liveCurve = 0;
          g->liveAt = 0;
          g->fbOn = true;
          g->following = false;
          g->fbCarry = (putter() ? g->putterRange : G::club(g->club).carry) * G::lieFactor(g->lie, g->club);
          setMode(Mode::Swing);
        }
      } else if (evType == KAMI_INPUT_BTN_B_RELEASE && g->bDown) {
        g->bDown = false;
        g->tapOk = (int32_t)(now - g->bDownAt) < 350;
      } else if (evType == KAMI_INPUT_BTN_B_TAP) {
        if (g->tapOk && g->job != Job::Green && g->job != Job::Map) {
          makeOverview();
          setMode(Mode::Overview);
        }
        g->tapOk = false;
      }
      return;
    case Mode::Swing:
      if (evType == KAMI_INPUT_BTN_B_RELEASE) {
        swingTick(now);
        g->bDown = false;
        if (g->mode != Mode::Swing) return;
        g->tapOk = (int32_t)(now - g->bDownAt) < 350 && g->analyzer.phase() == G::SwingPhase::Address;
        clearFeedback();
        setMode(Mode::Aim);
      }
      return;
    case Mode::Banner:
      if (g->swingOnly && evType == KAMI_INPUT_BTN_B_PRESS && !g->bannerUntil) {
        g->lines[0][0] = g->lines[1][0] = g->lines[2][0] = g->lines[3][0] = 0;
        setMode(Mode::Aim);
        onInput(evTypeRaw, deltaRaw);
        return;
      }
      if (evType == KAMI_INPUT_BTN_B_PRESS) {
        g->bDown = true;
        g->bDownAt = now;
        g->tapOk = true;
        return;
      }
      if (evType == KAMI_INPUT_BTN_B_RELEASE) {
        g->bDown = false;
        return;
      }
      if (evType == KAMI_INPUT_BTN_B_TAP && !(g->tapOk && (int32_t)(g->bDownAt - g->modeAt) > 0)) return;
      if ((evType == KAMI_INPUT_BTN_C_TAP || evType == KAMI_INPUT_BTN_B_TAP) &&
          (!g->bannerUntil || (int32_t)(now - g->modeAt) > 400)) {
        g->tapOk = false;
        bannerDone();
      }
      return;
    case Mode::Card:
      if (evType == KAMI_INPUT_BTN_C_TAP) cardDone();
      else if (evType == KAMI_INPUT_BTN_A_TAP && g->practice) backToTitle();
      return;
    default:
      return;
  }
}

bool onChord(void) {
  if (g) g->help.event(GV::HelpEvent::ChordAB, g_abi->time_millis(), false);
  return false;
}

const KamiCAppDescriptor kDesc = {
    KAMI_CAPP_MAGIC,
    KAMI_KAPP_ABI_VERSION,
    "golf",
    "Golf",
    onEnter,
    onExit,
    onTick,
    onInput,
    onChord,
    onDraw,
};

}  // namespace

KAPP_DEFINE_ENTRY(kDesc)
