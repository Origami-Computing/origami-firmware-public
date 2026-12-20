#pragma once
/**
 * @file stopwatch.h
 * @brief Pure stopwatch model: run/stop, cumulative laps and display formatting.
 *
 * Owns the elapsed-time arithmetic and lap bookkeeping so the Stopwatch app
 * only maps buttons to intent. Times are caller-supplied millisecond ticks
 * (millis() on device); unsigned subtraction keeps a single wrap harmless.
 * Not thread-safe: the UI task owns the instance. No allocation.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

namespace core {
namespace stopwatch {

// Display ceiling: 99:59:59.99. Elapsed time saturates here.
constexpr uint32_t kMaxElapsedMs = 100u * 3600u * 1000u - 10u;
constexpr uint8_t kMaxLaps = 99;

class Stopwatch {
 public:
  bool running() const { return running_; }
  uint8_t lapCount() const { return lapCount_; }
  bool hasTime(uint32_t now) const { return elapsed(now) > 0; }

  uint32_t elapsed(uint32_t now) const {
    uint64_t total = accumulated_;
    if (running_ && (int32_t)(now - startedAt_) > 0) total += now - startedAt_;
    return total > kMaxElapsedMs ? kMaxElapsedMs : (uint32_t)total;
  }

  // Start (or resume) when stopped; stop when running. Returns running().
  bool toggle(uint32_t now) {
    if (running_) {
      accumulated_ = elapsed(now);
      running_ = false;
    } else {
      startedAt_ = now;
      running_ = true;
    }
    return running_;
  }

  // Record a lap at `now`. Only while running and below kMaxLaps.
  bool lap(uint32_t now) {
    if (!running_ || lapCount_ >= kMaxLaps) return false;
    laps_[lapCount_++] = elapsed(now);
    return true;
  }

  // Stop and clear. Returns false (no change) when already at zero.
  bool reset(uint32_t now) {
    if (!hasTime(now) && !lapCount_) return false;
    running_ = false;
    accumulated_ = 0;
    lapCount_ = 0;
    return true;
  }

  // Duration of lap `index` (0 = first lap). index must be < lapCount().
  uint32_t lapSplit(uint8_t index) const {
    return laps_[index] - (index ? laps_[index - 1] : 0u);
  }
  // Time since the last recorded lap (or since start when there are none).
  uint32_t currentLap(uint32_t now) const {
    return elapsed(now) - (lapCount_ ? laps_[lapCount_ - 1] : 0u);
  }

 private:
  uint32_t laps_[kMaxLaps] = {};
  uint32_t accumulated_ = 0, startedAt_ = 0;
  uint8_t lapCount_ = 0;
  bool running_ = false;
};

// Service clock after a deep sleep or reset: the clock value stamped before it,
// plus the time the RTC timer measured since, re-based onto this boot's
// millis(). Returns the carry to add to millis(). An RTC reading before the
// stamp (should not happen while the record is valid) counts as no time slept.
inline uint32_t resumeCarry(uint32_t stampClockMs, uint64_t stampRtcUs, uint64_t rtcNowUs,
                            uint32_t millisNow) {
  const uint64_t slept = rtcNowUs > stampRtcUs ? (rtcNowUs - stampRtcUs) / 1000u : 0u;
  return stampClockMs + (uint32_t)slept - millisNow;
}

// FNV-1a over a retained record, so power-on garbage is rejected.
inline uint32_t recordCheck(const uint8_t* bytes, size_t size) {
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 16777619u;
  return hash;
}

// "MM:SS.cc", or "H:MM:SS.cc" from one hour. out must hold 12 bytes.
inline void format(uint32_t ms, char* out, size_t size) {
  if (ms > kMaxElapsedMs) ms = kMaxElapsedMs;
  const unsigned h = ms / 3600000u, m = ms / 60000u % 60u, s = ms / 1000u % 60u, c = ms / 10u % 100u;
  if (h) snprintf(out, size, "%u:%02u:%02u.%02u", h, m, s, c);
  else snprintf(out, size, "%02u:%02u.%02u", m, s, c);
}

}  // namespace stopwatch
}  // namespace core
