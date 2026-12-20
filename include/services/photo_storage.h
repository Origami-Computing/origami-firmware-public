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
struct AsyncMetadata {
    const char* path;
    const char* payload;
    size_t length;
};
// Copy JPEG + EXIF + optional sidecar metadata into a bounded 2-slot PSRAM pool
// and commit on Core 0 storage_task, returning once queued (or synchronously when
// storage_task is not running). When offloaded asynchronously (*asyncOut == true),
// *queuedOut indicates upload admission eligibility and actual UploadQueue::enqueue
// runs on ui_task once the SD write succeeds. When synchronous (*asyncOut == false),
// caller must call returnFrame() before calling enqueue(target).
bool writeAsync(const Target& target, const uint8_t* jpeg, size_t length,
                const uint8_t* exif, size_t exifLength,
                bool enqueueUpload, const AsyncMetadata* metadata = nullptr,
                bool* queuedOut = nullptr, bool* metadataOkOut = nullptr,
                bool* asyncOut = nullptr);
// UI task: retire completed async commits (runs receipt/index/enqueue after write).
// Returns true if any newly retired slot failed to write its JPEG.
bool drainCompleted(char* failedPath = nullptr, size_t failedPathCap = 0);
// UI task: wait for all pending async photo writes on storage_task and retire them.
// Returns true if all pending writes succeeded (or none were pending).
bool flushPending(uint32_t timeoutMs = 3000u);
// Accept a saved photo for upload. A full 20-item window leaves it in the SD
// backlog for automatic refill; true need not mean an active queue entry yet.
bool enqueue(const Target& saved);
} }
