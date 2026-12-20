#pragma once

#include "app.h"

namespace apps {
namespace game_launcher {

extern App app;

// Select one of the 8 mounted .kapp game IDs ("tennis", "bowling", "golf",
// "dumb_flappy_bird", "doodle_jump", "pong", "tetris", "trex") and push the
// launcher onto NavHandler. Loads /kami/apps/<id>.kapp (SD) or
// /customapps/apps/<id>.kapp (flash) via services::native_apps + KamiAppAbiV1,
// or shows a clear "Install game pack" screen when not installed.
void launch(const char* gameId, const char* gameTitle);

}  // namespace game_launcher
}  // namespace apps
