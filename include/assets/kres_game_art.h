#pragma once

#include <stddef.h>
#include <stdint.h>

#include "core/kres.h"

namespace assets {
namespace kres_game_art {

// Typed lookup helpers for packed game art blobs in /kami/assets.kres
// (bowling/*, tennis/*, golf/*, doodle/*). Every helper returns nullptr / false
// gracefully when .kres is absent or corrupted, so callers can fall back to
// procedural vector art without crashing or null-dereferencing.
inline const uint16_t* loadU16(const char* id, size_t expectedElements) {
  const auto view = core::kres::load(id);
  if (!view || view.size != expectedElements * sizeof(uint16_t)) return nullptr;
  return reinterpret_cast<const uint16_t*>(view.data);
}

inline const uint8_t* loadU8(const char* id, size_t expectedElements) {
  const auto view = core::kres::load(id);
  if (!view || view.size != expectedElements) return nullptr;
  return view.data;
}

inline const uint16_t* tennisBackground() { return loadU16("tennis/kBackground", 280u * 240u); }
inline const uint16_t* bowlingApproachBg() { return loadU16("bowling/kApproachBg", 280u * 202u); }
inline const uint16_t* bowlingDeckBg() { return loadU16("bowling/kDeckBg", 280u * 202u); }
inline const uint8_t* golfDetailFine() { return loadU8("golf/detail_fine", 64u * 64u * 2u); }
inline const uint16_t* doodlePlayerPixels() { return loadU16("doodle/playerPixels", 34u * 35u); }
inline const uint8_t* doodlePlayerAlpha() { return loadU8("doodle/playerAlpha", 34u * 35u); }

}  // namespace kres_game_art
}  // namespace assets
