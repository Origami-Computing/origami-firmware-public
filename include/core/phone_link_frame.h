#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Kami Link v1 frame format (docs/architecture/phone-link-protocol.md).
// Pure, allocation-free helpers shared by services::phone_link and host tests.
// Buffers are caller-owned; nothing here is thread-safe or retains pointers.
namespace core { namespace phone_link {

enum Type : uint8_t { Request = 0x01, Response = 0x02, Event = 0x03, BlobIn = 0x10, BlobOut = 0x11,
                     Uplink = 0x12, AgentIn = 0x20, AgentOut = 0x21 };
constexpr uint8_t kMore = 0x01;
constexpr uint8_t kBinary = 0x02;       // agent relay frames: the message is a binary socket frame
constexpr size_t kHeaderBytes = 4;      // type, flags, u16 seq LE
constexpr size_t kOffsetBytes = 4;      // u32 offset LE for blob frames
constexpr size_t kMaxJson = 2048;       // reassembled JSON message bound
constexpr uint16_t kMinMtu = 23;
constexpr uint16_t kMaxMtu = 517;

struct Header { uint8_t type = 0, flags = 0; uint16_t seq = 0; };

inline bool parseHeader(const uint8_t* frame, size_t length, Header& out) {
  if (!frame || length < kHeaderBytes) return false;
  out.type = frame[0]; out.flags = frame[1];
  out.seq = uint16_t(frame[2] | (uint16_t(frame[3]) << 8));
  return true;
}
inline void writeHeader(uint8_t* frame, uint8_t type, uint8_t flags, uint16_t seq) {
  frame[0] = type; frame[1] = flags; frame[2] = uint8_t(seq); frame[3] = uint8_t(seq >> 8);
}
inline uint32_t readU32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline void writeU32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}
// Largest notification/write value for an ATT MTU ("mtu - 3"), clamped to spec.
inline size_t frameCapacity(uint16_t mtu) {
  if (mtu < kMinMtu) mtu = kMinMtu;
  if (mtu > kMaxMtu) mtu = kMaxMtu;
  return size_t(mtu) - 3;
}
inline size_t jsonChunk(uint16_t mtu) { return frameCapacity(mtu) - kHeaderBytes; }
inline size_t blobChunk(uint16_t mtu) { return frameCapacity(mtu) - kHeaderBytes - kOffsetBytes; }

// Reassembles one JSON message of one type from MORE-chained fragments.
// A fragment of a different type than the message in progress discards that
// partial message and starts over (the doc keeps one message per type in flight;
// only REQUEST is inbound, so this is a protocol error by the peer).
class Reassembler {
 public:
  enum class Result : uint8_t { Partial, Complete, Overflow };
  Reassembler(char* buffer, size_t capacity) : buffer_(buffer), capacity_(capacity) {}
  void reset() { length_ = 0; type_ = 0; overflow_ = false; if (buffer_ && capacity_) buffer_[0] = 0; }
  // Returns Complete with a NUL-terminated message, Overflow once when an
  // over-long message ends (its bytes are discarded), or Partial.
  Result feed(uint8_t type, bool more, const uint8_t* payload, size_t length) {
    if (type_ && type != type_) reset();
    type_ = type;
    if (!overflow_) {
      if (length_ + length > kMaxJson || length_ + length + 1 > capacity_) overflow_ = true;
      else { memcpy(buffer_ + length_, payload, length); length_ += length; buffer_[length_] = 0; }
    }
    if (more) return Result::Partial;
    const bool failed = overflow_;
    const size_t complete = length_;
    length_ = 0; type_ = 0; overflow_ = false;
    if (failed) { buffer_[0] = 0; return Result::Overflow; }
    completed_ = complete;
    return Result::Complete;
  }
  const char* message() const { return buffer_; }
  size_t length() const { return completed_; }
  bool active() const { return type_ != 0; }

 private:
  char* buffer_; size_t capacity_;
  size_t length_ = 0, completed_ = 0; uint8_t type_ = 0; bool overflow_ = false;
};

// Strictly sequential inbound blob accounting: each BLOB_IN must begin exactly
// where the previous one ended and must not exceed the announced size.
struct BlobProgress {
  enum class Result : uint8_t { Accepted, Gap, Overrun, Inactive };
  uint32_t size = 0, received = 0; bool active = false;
  void begin(uint32_t total) { size = total; received = 0; active = true; }
  void end() { active = false; size = received = 0; }
  Result accept(uint32_t offset, size_t length) const {
    if (!active) return Result::Inactive;
    if (offset != received) return Result::Gap;
    if (length > size - received) return Result::Overrun;
    return Result::Accepted;
  }
  bool complete() const { return active && received == size; }
};

// Splits `total` bytes into frames of at most `chunk` bytes. next() returns the
// length of the following fragment and whether more follow; position advances.
struct Fragmenter {
  size_t total = 0, position = 0;
  size_t next(size_t chunk, bool& more) {
    const size_t remaining = total - position;
    const size_t n = remaining < chunk ? remaining : chunk;
    position += n; more = position < total;
    return n;
  }
  bool done() const { return position >= total && total != 0; }
};

inline bool hexDigest(const char* text, uint8_t (&out)[32]) {
  if (!text || strlen(text) != 64) return false;
  for (int i = 0; i < 64; ++i) {
    const char c = text[i];
    const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                  c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (v < 0) return false;
    if (i & 1) out[i / 2] |= uint8_t(v); else out[i / 2] = uint8_t(v << 4);
  }
  return true;
}
inline void digestHex(const uint8_t (&digest)[32], char (&out)[65]) {
  static const char kDigits[] = "0123456789abcdef";
  for (int i = 0; i < 32; ++i) { out[i * 2] = kDigits[digest[i] >> 4]; out[i * 2 + 1] = kDigits[digest[i] & 15]; }
  out[64] = 0;
}

// Baseline/progressive JPEG SOF scan over a contiguous prefix. Returns false
// when the prefix ends before an SOF marker (caller may supply more bytes).
inline bool jpegSize(const uint8_t* data, size_t length, uint16_t& width, uint16_t& height) {
  if (!data || length < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
  size_t at = 2;
  while (at + 4 <= length) {
    if (data[at] != 0xFF) return false;
    const uint8_t marker = data[at + 1];
    if (marker == 0xFF) { ++at; continue; }
    const size_t segment = size_t(data[at + 2]) << 8 | data[at + 3];
    if (segment < 2) return false;
    if ((marker >= 0xC0 && marker <= 0xC3) || (marker >= 0xC5 && marker <= 0xC7) ||
        (marker >= 0xC9 && marker <= 0xCB) || (marker >= 0xCD && marker <= 0xCF)) {
      if (at + 9 > length) return false;
      height = uint16_t(data[at + 5] << 8 | data[at + 6]);
      width = uint16_t(data[at + 7] << 8 | data[at + 8]);
      return width && height;
    }
    if (marker == 0xDA || marker == 0xD9) return false;
    at += 2 + segment;
  }
  return false;
}

}}  // namespace core::phone_link
