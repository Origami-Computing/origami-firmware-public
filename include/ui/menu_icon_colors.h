#pragma once
#include "assets/menu_icons.h"
#include "ui/icon_motion.h"

// The colour a shared menu icon turns in when its row is focused (Main Menu
// palette), so submenus, Custom Apps and Manage apps agree. Masks from
// assets::menu_icons are compared by address; `static` keeps each translation
// unit on its own copies of those header arrays. Unknown icons turn white.
namespace ui { namespace menu_icon_colors {
static inline uint16_t spinColor(const uint8_t* icon) {
  namespace c = icon_motion::color;
  namespace m = assets::menu_icons;
  if (!icon) return 0;
  if (icon == m::kAudio || icon == m::kRecordings || icon == m::kTennis || icon == m::kBird) return c::kYellow;
  if (icon == m::kAlarm || icon == m::kTimer || icon == m::kStopwatch) return c::kAmber;
  if (icon == m::kFocus) return c::kRed;
  if (icon == m::kBowling || icon == m::kBlocks) return c::kPurple;
  if (icon == m::kGolf || icon == m::kJump || icon == m::kDinosaur || icon == m::kInstall) return c::kGreen;
  if (icon == m::kPong || icon == m::kGames || icon == m::kWifi || icon == m::kSdCard || icon == m::kCode) return c::kBlue;
  if (icon == m::kTools) return c::kBrown;
  return c::kWhite;
}
}}
