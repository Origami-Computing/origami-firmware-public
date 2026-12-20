#pragma once
#include <stddef.h>
#include <stdint.h>

// IMA ADPCM (4 bits/sample) for agent relay audio over Kami Link.
// Pure and allocation-free; shared by services::agent_transport and host tests.
//
// Relay audio frame (one binary AGENT_OUT message, little-endian):
//   u8  codec      kCodecImaAdpcm (kCodecPcm16: raw s16le follows the header)
//   u8  stepIndex  0..88, decoder state at the first sample
//   u16 seq        per-turn frame counter; a gap means lost audio
//   i16 first      the first sample, verbatim (decoder predictor)
//   u16 count      samples in this frame, including `first`
//   ... (count - 1) 4-bit codes, low nibble first
// Every frame restarts from its own header state, so a dropped or replayed
// frame never corrupts later ones (as in WAV IMA ADPCM blocks).
namespace core { namespace ima_adpcm {

constexpr uint8_t kCodecPcm16 = 0x00;
constexpr uint8_t kCodecImaAdpcm = 0x01;
constexpr size_t kHeaderBytes = 8;
constexpr size_t encodedBytes(size_t samples) { return kHeaderBytes + (samples ? samples / 2 : 0); }

namespace detail {
constexpr int16_t kStep[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88,
    97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
    724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660,
    4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
    18500, 20350, 22385, 24623, 27086, 29794, 32767};
constexpr int8_t kIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

struct State { int32_t predictor; int32_t index; };

inline uint8_t encodeSample(State& s, int16_t sample) {
  const int32_t step = kStep[s.index];
  int32_t diff = int32_t(sample) - s.predictor;
  uint8_t code = 0;
  if (diff < 0) { code = 8; diff = -diff; }
  int32_t delta = step >> 3;
  if (diff >= step) { code |= 4; diff -= step; delta += step; }
  if (diff >= step >> 1) { code |= 2; diff -= step >> 1; delta += step >> 1; }
  if (diff >= step >> 2) { code |= 1; delta += step >> 2; }
  s.predictor += (code & 8) ? -delta : delta;
  if (s.predictor > 32767) s.predictor = 32767;
  if (s.predictor < -32768) s.predictor = -32768;
  s.index += kIndex[code];
  if (s.index < 0) s.index = 0;
  if (s.index > 88) s.index = 88;
  return code;
}
inline int16_t decodeSample(State& s, uint8_t code) {
  const int32_t step = kStep[s.index];
  int32_t delta = step >> 3;
  if (code & 4) delta += step;
  if (code & 2) delta += step >> 1;
  if (code & 1) delta += step >> 2;
  s.predictor += (code & 8) ? -delta : delta;
  if (s.predictor > 32767) s.predictor = 32767;
  if (s.predictor < -32768) s.predictor = -32768;
  s.index += kIndex[code & 15];
  if (s.index < 0) s.index = 0;
  if (s.index > 88) s.index = 88;
  return int16_t(s.predictor);
}
}  // namespace detail

// Encoder state carried between frames of one turn (better first-step size).
struct Encoder { uint8_t stepIndex = 0; };

// Encodes `count` (1..65535) samples into `out` (>= encodedBytes(count) bytes,
// rounded up for an even count). Returns bytes written, 0 on bad arguments.
inline size_t encode(Encoder& encoder, uint16_t seq, const int16_t* pcm, size_t count, uint8_t* out, size_t capacity) {
  if (!pcm || !out || count == 0 || count > 0xFFFF) return 0;
  const size_t bytes = kHeaderBytes + count / 2;  // (count - 1) codes, rounded up
  if (capacity < bytes) return 0;
  detail::State state{pcm[0], encoder.stepIndex > 88 ? 0 : encoder.stepIndex};
  out[0] = kCodecImaAdpcm; out[1] = uint8_t(state.index);
  out[2] = uint8_t(seq); out[3] = uint8_t(seq >> 8);
  out[4] = uint8_t(uint16_t(pcm[0])); out[5] = uint8_t(uint16_t(pcm[0]) >> 8);
  out[6] = uint8_t(count); out[7] = uint8_t(count >> 8);
  uint8_t* data = out + kHeaderBytes;
  for (size_t i = 1; i < count; ++i) {
    const uint8_t code = detail::encodeSample(state, pcm[i]);
    const size_t n = i - 1;
    if (n & 1) data[n >> 1] |= uint8_t(code << 4);
    else data[n >> 1] = code;
  }
  encoder.stepIndex = uint8_t(state.index);
  return bytes;
}

// Decodes one frame; returns samples written (0 on a malformed frame).
inline size_t decode(const uint8_t* frame, size_t length, int16_t* out, size_t capacity, uint16_t* seq = nullptr) {
  if (!frame || length < kHeaderBytes || frame[0] != kCodecImaAdpcm || frame[1] > 88) return 0;
  const size_t count = size_t(frame[6]) | size_t(frame[7]) << 8;
  if (!count || count > capacity || length < kHeaderBytes + count / 2) return 0;
  if (seq) *seq = uint16_t(frame[2] | frame[3] << 8);
  detail::State state{int16_t(uint16_t(frame[4] | frame[5] << 8)), frame[1]};
  out[0] = int16_t(state.predictor);
  for (size_t i = 1; i < count; ++i) {
    const size_t n = i - 1;
    const uint8_t byte = frame[kHeaderBytes + (n >> 1)];
    out[i] = detail::decodeSample(state, (n & 1) ? uint8_t(byte >> 4) : uint8_t(byte & 15));
  }
  return count;
}

}}  // namespace core::ima_adpcm
