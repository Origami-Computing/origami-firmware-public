#include "services/media_upload_index.h"
#include "services/outbox.h"
#include "services/gallery_receipt.h"
#include "services/video_upload_state.h"
#include "services/video_upload_accounts.h"
#include "hal/hal_sd.h"
#include "upload_queue.h"
#include <Arduino.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <stddef.h>
#include <esp_heap_caps.h>
#include <new>

namespace services { namespace media_upload_index {
namespace {
std::atomic<uint32_t> generation{1};

bool validPath(const char* path) {
    if (!path || path[0] != '/' || strlen(path) >= outbox::kPathCap) return false;
    const char* name = strrchr(path, '/');
    if (!name || !name[1]) return false;
    ++name;
    for (const char* p = name; *p; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.')) return false;
    }
    return true;
}

const char* typeForKind(outbox::Kind kind) {
    switch (kind) {
        case outbox::Kind::Video:     return "video";
        case outbox::Kind::Audio:
        case outbox::Kind::VoiceMemo: return "audio";
        default:                      return "image";
    }
}

// Keep refill scan buffer in PSRAM (zero stack/DRAM bloat).
struct ScanWork {
    outbox::Entry entries[outbox::kMaxEntries];
};
struct Scratch {
    char account[65] = {};
};
struct PsramScratch {
    Scratch* value = static_cast<Scratch*>(heap_caps_malloc(sizeof(Scratch), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    PsramScratch() { if (value) new (value) Scratch; }
    ~PsramScratch() { if (value) { value->~Scratch(); heap_caps_free(value); } }
};

size_t cursor = 0;
uint32_t observed = 0, nextScanMs = 0;
}  // namespace

bool remember(const char* type, const char* path, const char* mime, bool owned, uint32_t captured) {
    if (!validPath(path) || !type || !mime || strlen(type) >= 8u || strlen(mime) >= outbox::kMimeCap) return false;
    PsramScratch scratch;
    if (!scratch.value) return false;
    size_t bytes = 0;
    uint32_t modified = 0;
    if (!hal::sd::fileInfo(path, bytes, modified) || !bytes || bytes > UINT32_MAX) return false;
    video_upload::binding(core::secrets::backendConfig(), scratch.value->account);
    if (!outbox::rememberPendingIndex(type, path, mime, owned, captured,
                                      uint32_t(bytes), modified, scratch.value->account)) {
        return false;
    }
    generation.fetch_add(1);
    return true;
}

bool forget(const char* path) {
    if (!validPath(path)) return false;
    if (!outbox::forgetPendingIndex(path)) return false;
    generation.fetch_add(1);
    return true;
}

bool prepareMutation(const char* path, bool removePending) {
    if (!path || !path[0]) return false;
    if (!outbox::preparePendingIndexMutation(path, removePending)) return false;
    if (removePending) generation.fetch_add(1);
    return true;
}

void tick(UploadQueue& queue) {
    if (queue.workerRunning() || queue.uploadPaused() || queue.size() >= UPLOAD_QUEUE_CAPACITY) return;
    const uint32_t current = generation.load();
    if (cursor == 0u && observed == current && int32_t(millis() - nextScanMs) < 0) return;

    auto* work = static_cast<ScanWork*>(heap_caps_malloc(sizeof(ScanWork), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!work) return;
    const size_t total = outbox::listPendingIndex(work->entries, outbox::kMaxEntries);
    if (cursor >= total) {
        cursor = 0u;
        observed = current;
        nextScanMs = millis() + 5000u;
        heap_caps_free(work);
        return;
    }
    const outbox::Entry entry = work->entries[cursor++];
    if (cursor >= total) {
        cursor = 0u;
        observed = current;
        nextScanMs = millis() + 5000u;
    }
    heap_caps_free(work);

    if (queue.containsFile(entry.path)) return;  // Preserve retry/failure history.
    const auto backend = core::secrets::backendRequest();
    char account[65] = {};
    if (!video_upload::binding(backend.backend, account)) return;
    if (gallery_receipt::tracked(entry.path)) {
        using Ownership = gallery_receipt::Ownership;
        const auto status = gallery_receipt::inspect(entry.path, true);
        auto owner = status.owner;
        if (owner == Ownership::Unowned && entry.ownerAccountHash[0])
            owner = gallery_receipt::adoptLegacyRequest(entry.path, entry.ownerAccountHash);
        if (owner == Ownership::SentHere || status.suppressed || status.failed) {
            (void)forget(entry.path);
            return;
        }
        if (owner != Ownership::Mine && owner != Ownership::Unowned) return;
    } else {
        if (entry.ownerAccountHash[0] && strcmp(account, entry.ownerAccountHash) != 0) return;
        if (gallery_receipt::suppressed(entry.path)) {
            (void)forget(entry.path);
            return;
        }
    }
    size_t bytes = 0;
    uint32_t modified = 0;
    if (!hal::sd::fileInfo(entry.path, bytes, modified) ||
        bytes != entry.fileSize || modified != entry.fileModified) return;
    queue.enqueue(typeForKind(entry.kind), entry.path, entry.mimeType,
                  entry.deleteAfterUpload, entry.capturedAtUnix, true);
}

} }
