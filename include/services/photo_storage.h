#pragma once
#include <stddef.h>
#include <stdint.h>

namespace services { namespace photos {
// UI-task photo storage. Naming uses the existing persisted upload sequence;
// prepared paths are not filesystem locks and must be used by one capture flow.
struct Target {
    uint32_t sequence = 0;
    uint32_t capturedAtUnix = 0; // UTC seconds; zero means clock was unknown.
    char path[64] = {};
    bool valid() const { return sequence != 0 && path[0] != 0; }
};
bool initialize();
bool available();
Target prepare(); // Empty on invalid naming or an existing destination.
// UI task: sample at capture, before review/save delays. Never
// refresh at enqueue: tutorial review and offline uploads can be delayed.
void markCaptured(Target& target);
bool write(const Target& target, const uint8_t* jpeg, size_t length);
// Insert a complete bounded Exif APP1 segment without copying/re-encoding JPEG.
// A zero segment length preserves the original write path (metadata unavailable).
bool write(const Target& target, const uint8_t* jpeg, size_t length,
           const uint8_t* exif, size_t exifLength);
// Accept a saved photo for upload. A full 20-item window leaves it in the SD
// backlog for automatic refill; true need not mean an active queue entry yet.
bool enqueue(const Target& saved);
} }
