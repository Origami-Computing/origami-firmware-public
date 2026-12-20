#include "sfx/sfx.h"

// hal_audio notifies the production SFX engine after an I2S ownership change.
// The standalone EE image deliberately does not link that engine, so this hook
// is intentionally empty.
namespace sfx {
void onPlaybackRestored() {}
}  // namespace sfx
