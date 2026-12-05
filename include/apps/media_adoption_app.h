#pragma once
#include "app.h"
#include "hal/hal_input.h"
// "N files found captured by another account. Sync these files to <account>?"
// Bottom sheet (docs/architecture/media-sync-ownership.md). Yes claims the files for
// the current account; No declines them; Back, 60 s without input, leaving Home or
// sleep leave them undecided: the sheet returns the next time the device is used
// after being idle, or after Home is left and re-entered.
namespace apps { namespace media_adoption {
extern App app;
// Main-loop composition, UI task: offers only at idle Home, after a full scan
// found another account's files, never while an earlier answer is pending. The
// automatic offer is drawn by Home itself over its live eyes (nothing is pushed),
// and this also services the open sheet (idle close, account name, sign-out).
void serviceOffer();
// Home integration while the automatic sheet is open (UI task).
bool homeSheetOpen();
void drawOverHome(TFT_eSprite& canvas);       // Home's overlay hook, every frame
bool homeInput(hal::input::InputEvent ev);    // true: the open sheet took the event
void closeHomeSheet();                        // unanswered (e.g. before sleep)
// Settings > Upload Queue: the same sheet as its own screen, also re-offering files
// this account declined. False when there is nothing to offer.
bool offerFromSettings();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
void printOfferGatesForDevelopment();
#endif
} }
