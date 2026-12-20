#include "apps/game_launcher_app.h"
#include "apps/app_store_app.h"

#include <Arduino.h>
#include <atomic>
#include <esp_heap_caps.h>
#include <fcntl.h>
#include <new>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config/menu_layout.h"
#include "config/ui_theme.h"
#include "control/native_apps.h"
#include "hal/app_storage.h"
#include "hal/hal_display.h"
#include "hal/hal_sd.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "services/custom_apps.h"
#include "services/native_apps.h"
#include "services/storage_actor.h"
#include "ui/nav_controls.h"
#include "ui/scene.h"

namespace apps {
namespace game_launcher {

namespace {

enum class Status : uint8_t {
  Pending = 0,
  NotInstalled,
  InvalidPackage,
  LoaderBusy,
  LaunchFailed,
};

enum class AsyncPhase : uint8_t {
  Running = 0,
  Done,
  Abandoned,
};

struct AsyncLoadJob {
  std::atomic<AsyncPhase> phase{AsyncPhase::Running};
  char gameId[32] = {};
  bool requireSignature = false;
  Status outcome = Status::Pending;
  uint32_t ioMs = 0;
  uint32_t prepMs = 0;
};

char s_gameId[32] = {};
char s_gameTitle[48] = {};
Status s_status = Status::Pending;
bool s_needRedraw = true;
AsyncLoadJob* s_activeJob = nullptr;
uint32_t s_launchStartMs = 0;

uint8_t* readSdKapp(const char* path, size_t& outSize) {
  outSize = 0;
  if (!hal::sd::mounted()) return nullptr;
  size_t fileBytes = 0;
  uint32_t mod = 0;
  if (!hal::sd::fileInfo(path, fileBytes, mod) || fileBytes < 12u ||
      fileBytes > services::custom_apps::kPackageBytes) {
    return nullptr;
  }
  auto* buf = static_cast<uint8_t*>(
      heap_caps_malloc(fileBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!buf) return nullptr;
  hal::sd::StreamReader reader{};
  if (!hal::sd::openStream(path, &reader)) {
    heap_caps_free(buf);
    return nullptr;
  }
  size_t got = 0;
  bool ok = reader.size == fileBytes;
  while (ok && got < fileBytes) {
    const size_t chunk = (fileBytes - got) > 4096u ? 4096u : (fileBytes - got);
    const size_t n = hal::sd::readStream(&reader, buf + got, chunk);
    if (n == 0) {
      ok = false;
      break;
    }
    got += n;
  }
  hal::sd::closeStream(&reader);
  if (!ok || got != fileBytes) {
    heap_caps_free(buf);
    return nullptr;
  }
  outSize = got;
  return buf;
}

uint8_t* readFlashKapp(const char* path, size_t& outSize) {
  outSize = 0;
  if (hal::app_storage::mount(hal::app_storage::Medium::Flash) !=
      hal::app_storage::Result::Ok) {
    return nullptr;
  }
  struct stat st{};
  if (::stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 12 ||
      static_cast<size_t>(st.st_size) > services::custom_apps::kPackageBytes) {
    return nullptr;
  }
  const size_t fileBytes = static_cast<size_t>(st.st_size);
  auto* buf = static_cast<uint8_t*>(
      heap_caps_malloc(fileBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!buf) return nullptr;
  const int fd = ::open(path, O_RDONLY);
  if (fd < 0) {
    heap_caps_free(buf);
    return nullptr;
  }
  size_t got = 0;
  bool ok = true;
  while (got < fileBytes) {
    const size_t chunk = (fileBytes - got) > 4096u ? 4096u : (fileBytes - got);
    const ssize_t n = ::read(fd, buf + got, chunk);
    if (n <= 0) {
      ok = false;
      break;
    }
    got += static_cast<size_t>(n);
  }
  ::close(fd);
  if (!ok || got != fileBytes) {
    heap_caps_free(buf);
    return nullptr;
  }
  outSize = got;
  return buf;
}

void asyncLoadWorker(void* raw) {
  auto* job = static_cast<AsyncLoadJob*>(raw);
  if (!job) return;
  if (job->phase.load(std::memory_order_acquire) == AsyncPhase::Abandoned) {
    delete job;
    return;
  }

#ifdef ORIGAMI_NATIVE_APPS
  const uint32_t ioStartMs = millis();
  char path[96];
  size_t size = 0;
  uint8_t* bytes = nullptr;
  services::custom_apps::Package managedPkg;
  services::custom_apps::View managedView;
  bool fromManaged = false;
  services::custom_apps::Result managedRes =
      services::custom_apps::loadById(job->gameId, managedPkg, &managedView);
  if (managedRes == services::custom_apps::Result::Ok && managedPkg.bytes && managedPkg.size) {
    fromManaged = true;
    bytes = managedPkg.bytes;
    size = managedPkg.size;
  } else {
    snprintf(path, sizeof(path), "/kami/apps/%s.kapp", job->gameId);
    bytes = readSdKapp(path, size);
    if (!bytes) {
      snprintf(path, sizeof(path), "/customapps/apps/%s.kapp", job->gameId);
      bytes = readFlashKapp(path, size);
    }
  }
  job->ioMs = static_cast<uint32_t>(millis() - ioStartMs);

  if (job->phase.load(std::memory_order_acquire) == AsyncPhase::Abandoned) {
    if (bytes && !fromManaged) heap_caps_free(bytes);
    delete job;
    return;
  }

  if (!bytes) {
    const bool badManaged =
        managedRes == services::custom_apps::Result::Invalid ||
        managedRes == services::custom_apps::Result::Corrupt ||
        managedRes == services::custom_apps::Result::Incompatible;
    job->outcome = badManaged ? Status::InvalidPackage : Status::NotInstalled;
  } else {
    const uint32_t prepStartMs = millis();
    const bool prepared = services::native_apps::prepareKapp(
        bytes, size, job->gameId, job->requireSignature);
    if (!fromManaged) heap_caps_free(bytes);
    job->prepMs = static_cast<uint32_t>(millis() - prepStartMs);
    job->outcome = prepared ? Status::Pending : Status::InvalidPackage;
  }
#else
  job->outcome = Status::NotInstalled;
#endif

  AsyncPhase expected = AsyncPhase::Running;
  if (!job->phase.compare_exchange_strong(expected, AsyncPhase::Done,
                                          std::memory_order_acq_rel)) {
#ifdef ORIGAMI_NATIVE_APPS
    if (job->outcome == Status::Pending) {
      services::native_apps::discardPrepared();
    }
#endif
    delete job;
  }
}

void abandonActiveJob() {
  if (!s_activeJob) return;
  AsyncLoadJob* job = s_activeJob;
  s_activeJob = nullptr;
  AsyncPhase expected = AsyncPhase::Running;
  if (!job->phase.compare_exchange_strong(expected, AsyncPhase::Abandoned,
                                          std::memory_order_acq_rel)) {
#ifdef ORIGAMI_NATIVE_APPS
    if (job->outcome == Status::Pending) {
      services::native_apps::discardPrepared();
    }
#endif
    delete job;
  }
}

void startAsyncLaunch() {
#ifdef ORIGAMI_NATIVE_APPS
  // Collect any module retired earlier in the same UI loop tick (e.g., exit + relaunch).
  control::native_apps::collect();

  auto* job = new (std::nothrow) AsyncLoadJob{};
  if (!job) {
    s_status = Status::LoaderBusy;
    s_needRedraw = true;
    hal::display::markAllDirty();
    return;
  }
  snprintf(job->gameId, sizeof(job->gameId), "%s", s_gameId);
#if defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN
  job->requireSignature = true;
#else
  job->requireSignature = false;
#endif
  s_activeJob = job;
  if (!services::storage_actor::executeAsync(asyncLoadWorker, job)) {
    s_activeJob = nullptr;
    delete job;
    s_status = Status::LoaderBusy;
    s_needRedraw = true;
    hal::display::markAllDirty();
  }
#else
  s_status = Status::NotInstalled;
  s_needRedraw = true;
  hal::display::markAllDirty();
#endif
}

void finishAsyncLaunch(AsyncLoadJob* job) {
  const Status outcome = job->outcome;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  const uint32_t ioMs = job->ioMs;
  const uint32_t prepMs = job->prepMs;
#endif
  delete job;

  if (outcome != Status::Pending) {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    Serial.printf("[game-launcher] launch %s failed status=%u io=%lums prep=%lums total=%lums\n",
                  s_gameId, static_cast<unsigned>(outcome),
                  static_cast<unsigned long>(ioMs),
                  static_cast<unsigned long>(prepMs),
                  static_cast<unsigned long>(millis() - s_launchStartMs));
#endif
    s_status = outcome;
    s_needRedraw = true;
    hal::display::markAllDirty();
    return;
  }

#ifdef ORIGAMI_NATIVE_APPS
  // Replace this launcher screen with the live native .kapp game on NavHandler.
  NavHandler::instance().pop();
  if (!control::native_apps::openPrepared()) {
    services::native_apps::discardPrepared();
    control::native_apps::collect();
    NavHandler::instance().push(&app);
    s_status = Status::LaunchFailed;
    s_needRedraw = true;
    hal::display::markAllDirty();
    return;
  }
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  Serial.printf("[game-launcher] launch %s ok io=%lums prep=%lums total=%lums\n",
                s_gameId, static_cast<unsigned long>(ioMs),
                static_cast<unsigned long>(prepMs),
                static_cast<unsigned long>(millis() - s_launchStartMs));
#endif
#else
  s_status = Status::NotInstalled;
  s_needRedraw = true;
  hal::display::markAllDirty();
#endif
}

void onEnter() {
  s_needRedraw = true;
  hal::display::markAllDirty();
}

void onExit() {
  abandonActiveJob();
}

void onTick(uint32_t) {
  if (s_status != Status::Pending) return;
  if (!s_activeJob) {
    startAsyncLaunch();
  }
  if (s_activeJob && s_activeJob->phase.load(std::memory_order_acquire) == AsyncPhase::Done) {
    AsyncLoadJob* job = s_activeJob;
    s_activeJob = nullptr;
    finishAsyncLaunch(job);
  }
}

void onInput(hal::input::InputEvent ev) {
  if (ui::nav::isBackTap(ev)) {
    abandonActiveJob();
    NavHandler::instance().pop();
    return;
  }
  if (ui::nav::isEnterTap(ev) && s_status != Status::Pending) {
    abandonActiveJob();
    if (s_status == Status::NotInstalled) {
      NavHandler::instance().pop();
      NavHandler::instance().push(&apps::app_store::app);
      return;
    }
    s_launchStartMs = millis();
    s_status = Status::Pending;
    s_needRedraw = true;
    hal::display::markAllDirty();
  }
}

bool onChord() { return false; }

void buildScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  const int16_t top = menu_layout::kMenuContentBgY;
  const int16_t h = height - top;
  scene.clear();
  scene.addRect("gl.bg", {0, top, width, h}, kUiBg);
  scene.addLabel("gl.title", {12, int16_t(top + 20), int16_t(width - 24), 24},
                 s_gameTitle[0] ? s_gameTitle : "Game",
                 kUiFg, kUiBg, 2, ui::scene::TextAlign::TopCenter);

  const char* headline = "Loading game...";
  const char* hint = "C: retry    A: back";
  char detail[80] = {};
  switch (s_status) {
    case Status::Pending:
      headline = "Loading game...";
      snprintf(detail, sizeof(detail), "Preparing %s", s_gameTitle[0] ? s_gameTitle : s_gameId);
      break;
    case Status::NotInstalled:
      headline = "Not installed";
      snprintf(detail, sizeof(detail), "Get in App Downloader");
      hint = "C: download   A: back";
      break;
    case Status::InvalidPackage:
      headline = "Update needed";
      snprintf(detail, sizeof(detail), "Reinstall %s in Downloader", s_gameTitle[0] ? s_gameTitle : s_gameId);
      break;
    case Status::LoaderBusy:
      headline = "Game loader busy";
      snprintf(detail, sizeof(detail), "Retry in a moment");
      break;
    case Status::LaunchFailed:
      headline = "Could not start game";
      snprintf(detail, sizeof(detail), "Try launching again");
      break;
  }

  scene.addLabel("gl.status", {12, int16_t(top + 66), int16_t(width - 24), 22},
                 headline, kUiFg, kUiBg, 2, ui::scene::TextAlign::TopCenter);
  scene.addLabel("gl.detail", {12, int16_t(top + 102), int16_t(width - 24), 20},
                 detail, kUiMuted, kUiBg, 1, ui::scene::TextAlign::TopCenter);
  scene.addLabel("gl.hint", {12, int16_t(height - 28), int16_t(width - 24), 16},
                 hint, kUiMuted, kUiBg, 1,
                 ui::scene::TextAlign::TopCenter);
}

void onDraw(TFT_eSprite& canvas) {
  if (!s_needRedraw) return;
  s_needRedraw = false;
  ui::scene::Scene& scene = ui::scene::scratchScene();
  ui::scene::setCurrentScene(&scene);
  buildScene(scene, canvas.width(), canvas.height());
  scene.render(canvas);
  NavHandler::instance().invalidateChrome();
  hal::display::markAllDirty();
}

const ::scene::Screen kScreen = {
    "Game Launcher",
    onEnter,
    onExit,
    onTick,
    onInput,
    onChord,
    onDraw,
    "game_launcher",
    buildScene,
};

const ::scene::Screen* const kScreens[] = {&kScreen};

}  // namespace

App app = SCENE_APP_CATALOG("Game Launcher", "game_launcher", &kScreen, nullptr,
                            "src/apps/game_launcher_app.cpp", kScreens);

void launch(const char* gameId, const char* gameTitle) {
  if (!gameId || !gameId[0]) return;
  abandonActiveJob();
  snprintf(s_gameId, sizeof(s_gameId), "%s", gameId);
  snprintf(s_gameTitle, sizeof(s_gameTitle), "%s",
           (gameTitle && gameTitle[0]) ? gameTitle : gameId);
  s_launchStartMs = millis();
  s_status = Status::Pending;
  s_needRedraw = true;
  if (NavHandler::instance().top() != &app) {
    NavHandler::instance().push(&app);
  }
}

}  // namespace game_launcher
}  // namespace apps
