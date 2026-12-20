#pragma once

#include <stddef.h>
#include <stdint.h>

namespace core {
namespace kres {

// Binary .kres resource pack (v1, little-endian):
//   Header (32 bytes):
//     [0..3]   magic[4]      = "KRES"
//     [4..7]   version       = 1
//     [8..11]  entry_count   (<= kMaxEntries)
//     [12..15] flags         = 0
//     [16..19] dir_crc32     (IEEE 802.3 CRC32 over directory table bytes)
//     [20..23] total_size    (exact file size in bytes)
//     [24..31] reserved[2]   = {0, 0}
//   Directory (entry_count * 24 bytes, sorted strictly ascending by id_hash):
//     [0..7]   id_hash       (64-bit FNV-1a hash of asset string id)
//     [8..11]  offset        (byte offset from start of file, 4-byte aligned)
//     [12..15] raw_size      (payload byte length)
//     [16..19] flags         (0 = raw payload)
//     [20..23] crc32         (IEEE 802.3 CRC32 of payload bytes)
//   Payload:
//     4-byte aligned immutable binary asset blobs.
constexpr uint32_t kVersion = 1;
constexpr size_t kHeaderBytes = 32;
constexpr size_t kEntryBytes = 24;
constexpr size_t kMaxEntries = 512;
constexpr size_t kMaxAssetBytes = 1024u * 1024u;
constexpr const char* kDefaultSdPath = "/kami/assets.kres";
constexpr const char* kDefaultFlashPath = "/customapps/assets.kres";

// Deterministic 64-bit FNV-1a hash of an asset ID string.
constexpr uint64_t hashId(const char* id) {
  uint64_t h = 14695981039346656037ULL;
  if (id) {
    while (*id) {
      h ^= static_cast<uint8_t>(*id++);
      h *= 1099511628211ULL;
    }
  }
  return h;
}

// IEEE 802.3 CRC32 (matches Python zlib.crc32(data) & 0xFFFFFFFF).
uint32_t crc32(const uint8_t* data, size_t len, uint32_t seed = 0);

// Immutable view into a PSRAM-cached, CRC32-verified asset payload.
struct AssetView {
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint32_t flags = 0;
  explicit operator bool() const { return data != nullptr && size > 0; }
};

// Optional custom random-access byte source (host tests or alternative storage).
// Caller owns ctx for the lifetime of the mount (until unmount()).
struct Source {
  size_t (*sizeFn)(void* ctx) = nullptr;
  bool (*readFn)(void* ctx, size_t offset, uint8_t* dst, size_t len) = nullptr;
  void* ctx = nullptr;
};

// Mount a .kres pack from a custom source or default device paths
// (/kami/assets.kres on SD, falling back to /customapps/assets.kres in flash).
bool mountSource(const Source& src);
bool mountDefault();
void unmount();

// True if a valid .kres directory is mounted (lazily probes default paths on device).
bool available();
uint32_t entryCount();

// Check whether an asset exists in the mounted directory without loading it.
bool exists(uint64_t idHash);
bool exists(const char* id);

// PSRAM-backed on-demand cache with reference counting.
// acquire() loads + CRC32-verifies on miss and increments the entry refcount.
// release() decrements refcount; unreferenced entries stay cached until LRU eviction.
AssetView acquire(uint64_t idHash);
AssetView acquire(const char* id);
void release(uint64_t idHash);
void release(const char* id);

// Convenience frame-safe cached load: loads + verifies once into PSRAM cache
// and returns the cached view without growing refcount on repeated calls.
AssetView load(uint64_t idHash);
AssetView load(const char* id);

// Evict unreferenced (refcount == 0) cached entries down to maxRetainedBytes.
void trimCache(size_t maxRetainedBytes = 0);
size_t cachedBytes();

}  // namespace kres
}  // namespace core
