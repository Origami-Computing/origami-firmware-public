#pragma once

#include <cmath>
#include <cstdint>

namespace kapp_imu_roll {

struct Tuning {
  int axis = 1;
  float sign = 1.0f;
  float zeroDeadZoneDeg = 3.0f;
  float softDeadZoneDeg = 5.0f;
  float maxRollDeg = 40.0f;
  float maxSpeedPxPerSec = 280.0f;
  float softZoneSpeedFraction = 0.10f;
};

struct Control {
  float rawRollDeg = 0.0f;
  float neutralDeg = 0.0f;
  float relativeRollDeg = 0.0f;
  float clampedRollDeg = 0.0f;
  float velocityPxPerSec = 0.0f;
};

inline float clampf(float v, float lo, float hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

inline float accelMagnitude(const int32_t accel[3]) {
  const float ax = static_cast<float>(accel[0]);
  const float ay = static_cast<float>(accel[1]);
  const float az = static_cast<float>(accel[2]);
  return sqrtf(ax * ax + ay * ay + az * az);
}

inline float rollDegFromAccel(const int32_t accel[3], const Tuning& tuning = Tuning{}) {
  const float mag = accelMagnitude(accel);
  if (mag <= 1.0f || tuning.axis < 0 || tuning.axis > 2) return 0.0f;
  const float normalized = clampf(static_cast<float>(accel[tuning.axis]) / mag, -1.0f, 1.0f);
  return asinf(normalized) * 57.2957795f * tuning.sign;
}

inline bool captureNeutralDeg(const int32_t accel[3], float* outNeutralDeg,
                              const Tuning& tuning = Tuning{}) {
  if (!outNeutralDeg) return false;
  *outNeutralDeg = rollDegFromAccel(accel, tuning);
  return true;
}

inline float velocityFromRelativeRoll(float relativeRollDeg,
                                      const Tuning& tuning = Tuning{}) {
  const float clamped = clampf(relativeRollDeg, -tuning.maxRollDeg, tuning.maxRollDeg);
  const float mag = fabsf(clamped);
  if (mag < tuning.zeroDeadZoneDeg) return 0.0f;

  const float dir = clamped < 0.0f ? -1.0f : 1.0f;
  float fraction = 0.0f;
  if (mag < tuning.softDeadZoneDeg) {
    const float u = (mag - tuning.zeroDeadZoneDeg) /
                    (tuning.softDeadZoneDeg - tuning.zeroDeadZoneDeg);
    fraction = tuning.softZoneSpeedFraction * u * u;
  } else {
    const float u = (mag - tuning.softDeadZoneDeg) /
                    (tuning.maxRollDeg - tuning.softDeadZoneDeg);
    fraction = tuning.softZoneSpeedFraction +
               (1.0f - tuning.softZoneSpeedFraction) * u * u;
  }

  return dir * tuning.maxSpeedPxPerSec * clampf(fraction, 0.0f, 1.0f);
}

inline Control mapAccelToControl(const int32_t accel[3], float neutralDeg,
                                 const Tuning& tuning = Tuning{}) {
  Control control;
  control.rawRollDeg = rollDegFromAccel(accel, tuning);
  control.neutralDeg = neutralDeg;
  control.relativeRollDeg = control.rawRollDeg - neutralDeg;
  control.clampedRollDeg = clampf(control.relativeRollDeg,
                                  -tuning.maxRollDeg, tuning.maxRollDeg);
  control.velocityPxPerSec = velocityFromRelativeRoll(control.relativeRollDeg, tuning);
  return control;
}

struct ActivityDetector {
  static constexpr float kDefaultThresholdDeg = 3.0f;
  static constexpr float kSmoothing = 0.25f;

  float filteredDeg = 0.0f;
  float anchorDeg = 0.0f;
  bool anchored = false;

  void reset(float rollDeg) {
    filteredDeg = rollDeg;
    anchorDeg = rollDeg;
    anchored = true;
  }

  bool update(float rollDeg, float thresholdDeg = kDefaultThresholdDeg) {
    if (!anchored) {
      reset(rollDeg);
      return false;
    }
    filteredDeg += (rollDeg - filteredDeg) * kSmoothing;
    if (fabsf(filteredDeg - anchorDeg) < thresholdDeg) return false;
    anchorDeg = filteredDeg;
    return true;
  }
};

}  // namespace kapp_imu_roll
