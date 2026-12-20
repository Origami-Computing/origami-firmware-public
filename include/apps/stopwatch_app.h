#pragma once

/**
 * @file stopwatch_app.h
 * @brief Clock -> Stopwatch (Glyph Dock, docs/handoff-ui-nitpicks/ui-nitpicks-design-spec.md §6).
 *
 * Input map:
 *   B tap      start / stop (resume)          A tap   record a lap (while running)
 *   C press    reset to zero                  C turn  scroll laps
 *   A+B chord or hold A (>= 600 ms, on release)  exit to the Clock menu
 * Button actions use the press timestamp, so a lap or stop is not delayed by
 * the tap being reported on release.
 *
 * The measurement belongs to services::stopwatch (shared with the Home readout):
 * leaving the app does not stop or clear it, and it continues through deep
 * sleep; Reset or a power loss clears it. While the
 * stopwatch runs and the app is mounted, idle sleep is inhibited (whileBusy).
 */

#include "app.h"

namespace apps {
namespace stopwatch {

extern App app;

#ifdef ORIGAMI_DEV_SERIAL_INPUT
// UI task: one "[stopwatch] ..." status line for device checks.
void printStatus();
#endif

}  // namespace stopwatch
}  // namespace apps
