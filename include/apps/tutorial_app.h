#pragma once

#include "app.h"
#include "services/phone_link.h"

namespace apps { namespace tutorial {
extern App app;
// Called by the UI task. Offers once per boot, after the boot animation exits.
void serviceBootOffer();
bool isActive();
// Remains true while a real scanner/menu is above the tutorial on the stack.
bool sessionActive();
bool navigationLessonActive();
bool navigationPracticed();
void noteNavigation();
void noteNavigationBack();
// UI-task return from a menu/app practice chord, preserving tutorial ownership.
bool returnFromNavigation();
// Explicit user replay: open the first lesson without clearing saved settings.
void replay();
// Reuse just the Wi-Fi lessons, returning to the caller without saving progress.
void beginWifiSetup();
// services::phone_link hooks, wired by boot composition (UI task). False means
// the onboarding workflow is not the visible top app (or setup is complete).
bool phoneLeap(uint32_t landInMs);   // show the leap page; eyes touch down at now+landInMs
bool phoneLessons();                 // open the controls lessons (page 3)
bool phonePhoto();                   // open the first-photo camera (page 30)
bool phoneFinish();                  // play the outro, then home; completes onboarding
bool phoneSetupDone();
bool phoneSetupVisible();            // setup is on screen (not its agent/camera child)
bool phoneSetupActive();             // onboarding (not Settings Wi-Fi reuse) is mounted
const char* phoneSetupPhase();       // "waiting_phone" | "leap_idle" | "controls" | "photo" | "done"
const char* phoneCoveredBy();        // "none" | "menu" | "camera" | "agent"
const char* phoneLesson();           // current lesson name | "done" | "none"
services::phone_link::SyncOutcome phoneSync(const char* phase, bool completed, const char* lesson = nullptr);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Developer-only controls for repeatable first-boot and persistence checks.
bool restartForTesting();
void printStatus();
bool debugSeek(unsigned page,unsigned ms);
// Frozen shared-painter diagnostics only; no service outcomes or account mutation.
bool debugPreview(unsigned page,unsigned ms,unsigned selection,const char* detail);
void debugPlay();
#endif
}} // namespace apps::tutorial
