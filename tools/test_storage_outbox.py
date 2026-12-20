#!/usr/bin/env python3
"""Host regression tests for Step 3.2: core::store NVS RAM shadow + services::outbox.

Compiles production `src/core/store.cpp` and `src/services/outbox.cpp` under
AddressSanitizer + UndefinedBehaviorSanitizer against deterministic in-memory
NVS (`Preferences.h`) and SD/storage_actor fakes.

Tests:
  1. NVS RAM-shadow read-after-write consistency (scalars, strings, empty string,
     blobs, removeKey, clearNamespace) with zero caller-thread flash I/O in async mode.
  2. Ordering invariant: clearNamespace -> putString before flush commits clear
     before write and survives simulated reboot.
  3. Coalescing & synchronous flushSync() durability barrier across reboot.
  4. Unified /kami/outbox.log lifecycle: all live staging kinds (Photo, Audio,
     VoiceMemo, Video 2-stage TUS, Telemetry), idempotent deduplication,
     peekNext/backoff, markInFlight, markDone, markRetry, markFailed, cancel,
     cancelSubtree, auto-compaction, reboot replay, torn-tail CRC recovery, and
     backup (.bak) promotion.
  5. Zero forbidden project dependencies for storage_actor, outbox, and store.
"""
from __future__ import annotations

from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

FAKE_PREFERENCES_H = r'''#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

struct FakeNvsDb {
    struct Entry {
        enum Kind { U32, U16, U8, I8, Bool, String, Blob } kind = U32;
        uint32_t scalar = 0;
        std::string str;
        std::vector<uint8_t> blob;
    };
    std::map<std::string, std::map<std::string, Entry>> ns;
    unsigned openCount = 0;
    unsigned writeCount = 0;
    unsigned clearCount = 0;
    unsigned removeCount = 0;
    bool forbidFlashAccess = false;
};

extern FakeNvsDb g_nvs;

class Preferences {
    std::string ns_;
    bool active_ = false;
    bool ro_ = true;

    void checkAllowed() const {
        assert(!g_nvs.forbidFlashAccess && "UI/caller thread touched NVS flash while async shadow was active!");
    }

public:
    bool begin(const char* name, bool readOnly = false) {
        checkAllowed();
        if (!name || !name[0]) return false;
        ++g_nvs.openCount;
        ns_ = name;
        ro_ = readOnly;
        if (readOnly) {
            if (g_nvs.ns.find(ns_) == g_nvs.ns.end()) return false;
        } else {
            g_nvs.ns[ns_];
        }
        active_ = true;
        return true;
    }

    void end() {
        assert(active_);
        active_ = false;
    }

    ~Preferences() { assert(!active_); }

    bool isKey(const char* key) {
        assert(active_);
        auto it = g_nvs.ns.find(ns_);
        return it != g_nvs.ns.end() && it->second.find(key) != it->second.end();
    }

    size_t putUInt(const char* k, uint32_t v) {
        assert(active_ && !ro_);
        ++g_nvs.writeCount;
        auto& e = g_nvs.ns[ns_][k];
        e.kind = FakeNvsDb::Entry::U32;
        e.scalar = v;
        return sizeof(uint32_t);
    }
    uint32_t getUInt(const char* k, uint32_t def = 0) {
        assert(active_);
        auto& m = g_nvs.ns[ns_];
        auto it = m.find(k);
        return it == m.end() ? def : it->second.scalar;
    }

    size_t putUShort(const char* k, uint16_t v) {
        assert(active_ && !ro_);
        ++g_nvs.writeCount;
        auto& e = g_nvs.ns[ns_][k];
        e.kind = FakeNvsDb::Entry::U16;
        e.scalar = v;
        return sizeof(uint16_t);
    }
    uint16_t getUShort(const char* k, uint16_t def = 0) {
        assert(active_);
        auto& m = g_nvs.ns[ns_];
        auto it = m.find(k);
        return it == m.end() ? def : static_cast<uint16_t>(it->second.scalar);
    }

    size_t putUChar(const char* k, uint8_t v) {
        assert(active_ && !ro_);
        ++g_nvs.writeCount;
        auto& e = g_nvs.ns[ns_][k];
        e.kind = FakeNvsDb::Entry::U8;
        e.scalar = v;
        return sizeof(uint8_t);
    }
    uint8_t getUChar(const char* k, uint8_t def = 0) {
        assert(active_);
        auto& m = g_nvs.ns[ns_];
        auto it = m.find(k);
        return it == m.end() ? def : static_cast<uint8_t>(it->second.scalar);
    }

    size_t putChar(const char* k, int8_t v) {
        assert(active_ && !ro_);
        ++g_nvs.writeCount;
        auto& e = g_nvs.ns[ns_][k];
        e.kind = FakeNvsDb::Entry::I8;
        e.scalar = static_cast<uint8_t>(v);
        return sizeof(int8_t);
    }
    int8_t getChar(const char* k, int8_t def = 0) {
        assert(active_);
        auto& m = g_nvs.ns[ns_];
        auto it = m.find(k);
        return it == m.end() ? def : static_cast<int8_t>(static_cast<uint8_t>(it->second.scalar));
    }

    size_t putBool(const char* k, bool v) {
        assert(active_ && !ro_);
        ++g_nvs.writeCount;
        auto& e = g_nvs.ns[ns_][k];
        e.kind = FakeNvsDb::Entry::Bool;
        e.scalar = v ? 1u : 0u;
        return sizeof(bool);
    }
    bool getBool(const char* k, bool def = false) {
        assert(active_);
        auto& m = g_nvs.ns[ns_];
        auto it = m.find(k);
        return it == m.end() ? def : (it->second.scalar != 0u);
    }

    size_t putString(const char* k, const char* v) {
        assert(active_ && !ro_);
        ++g_nvs.writeCount;
        auto& e = g_nvs.ns[ns_][k];
        e.kind = FakeNvsDb::Entry::String;
        e.str = v ? v : "";
        return e.str.size();
    }
    size_t getString(const char* k, char* out, size_t cap) {
        assert(active_);
        auto& m = g_nvs.ns[ns_];
        auto it = m.find(k);
        if (it == m.end() || !out || cap == 0u) return 0u;
        const std::string& s = it->second.str;
        const size_t n = s.size() < (cap - 1u) ? s.size() : (cap - 1u);
        memcpy(out, s.data(), n);
        out[n] = '\0';
        return n + 1u;  // Matches Arduino Preferences::getString() returning len + NUL
    }

    size_t getBytesLength(const char* k) {
        assert(active_);
        auto& m = g_nvs.ns[ns_];
        auto it = m.find(k);
        return it == m.end() ? 0u : it->second.blob.size();
    }
    size_t getBytes(const char* k, void* buf, size_t cap) {
        assert(active_);
        auto& m = g_nvs.ns[ns_];
        auto it = m.find(k);
        if (it == m.end() || it->second.blob.size() > cap) return 0u;
        memcpy(buf, it->second.blob.data(), it->second.blob.size());
        return it->second.blob.size();
    }
    size_t putBytes(const char* k, const void* data, size_t len) {
        assert(active_ && !ro_);
        ++g_nvs.writeCount;
        auto& e = g_nvs.ns[ns_][k];
        e.kind = FakeNvsDb::Entry::Blob;
        const auto* p = static_cast<const uint8_t*>(data);
        e.blob.assign(p, p + len);
        return len;
    }

    bool remove(const char* k) {
        assert(active_ && !ro_);
        ++g_nvs.removeCount;
        return g_nvs.ns[ns_].erase(k) > 0u;
    }

    bool clear() {
        assert(active_ && !ro_);
        ++g_nvs.clearCount;
        g_nvs.ns[ns_].clear();
        return true;
    }

    size_t freeEntries() { return 512u; }
};
'''

TEST_CPP = r'''
#include <Preferences.h>
#include "core/store.h"
#include "services/outbox.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <queue>
#include <string>
#include <vector>

FakeNvsDb g_nvs;

// ── Simulated storage_task FIFO queue for NVS + Outbox ───────────────────────

static std::queue<std::function<void()>> g_storageQueue;
static unsigned g_nvsDrainSignals = 0;

static void pumpStorageTask() {
    while (!g_storageQueue.empty()) {
        auto fn = std::move(g_storageQueue.front());
        g_storageQueue.pop();
        fn();
    }
}

static void fakeScheduleNvsDrain() {
    ++g_nvsDrainSignals;
    g_storageQueue.push([]() {
        const bool prev = g_nvs.forbidFlashAccess;
        g_nvs.forbidFlashAccess = false;
        (void)core::store::drainPendingWrites(0u);
        g_nvs.forbidFlashAccess = prev;
    });
}

static bool fakeFlushSync(uint32_t) {
    const bool prev = g_nvs.forbidFlashAccess;
    g_nvs.forbidFlashAccess = false;
    pumpStorageTask();
    (void)core::store::drainPendingWrites(0u);
    g_nvs.forbidFlashAccess = prev;
    return true;
}

static const core::store::AsyncWriterHooks kFakeStoreHooks = {
    fakeScheduleNvsDrain,
    fakeFlushSync,
};

// ── Simulated SD filesystem strictly accessed on storage_task ────────────────

static std::map<std::string, std::string> g_sd;
static bool g_sdMounted = true;
static uint32_t g_nowMs = 1000u;
static unsigned g_sdAppends = 0u;
static unsigned g_sdSwaps = 0u;

static bool fakeMounted() { return g_sdMounted; }
static bool fakeEnsureDir(const char*) { return g_sdMounted; }
static bool fakeExists(const char* path) { return g_sdMounted && g_sd.count(path) > 0u; }
static size_t fakeReadAll(const char* path, char* buf, size_t maxBytes) {
    if (!g_sdMounted || !g_sd.count(path) || maxBytes == 0u) return 0u;
    const std::string& s = g_sd[path];
    const size_t n = s.size() < (maxBytes - 1u) ? s.size() : (maxBytes - 1u);
    memcpy(buf, s.data(), n);
    buf[n] = '\0';
    return n;
}
static size_t fakeReadBinary(const char* path, uint8_t* buf, size_t maxBytes) {
    if (!g_sdMounted || !g_sd.count(path) || maxBytes == 0u) return 0u;
    const std::string& s = g_sd[path];
    const size_t n = s.size() < maxBytes ? s.size() : maxBytes;
    memcpy(buf, s.data(), n);
    return n;
}
static bool fakeRemoveSync(const char* path) {
    if (!g_sdMounted) return false;
    return g_sd.erase(path) > 0u;
}
static bool fakeListDirSync(const char* dir,
                            void (*cb)(const char* name, bool isDir, void* ctx),
                            void* ctx) {
    if (!g_sdMounted) return false;
    std::string prefix = std::string(dir) + "/";
    std::vector<std::string> names;
    for (const auto& kv : g_sd) {
        if (kv.first.rfind(prefix, 0) == 0u) {
            std::string rest = kv.first.substr(prefix.size());
            if (rest.find('/') == std::string::npos) names.push_back(rest);
        }
    }
    for (const auto& name : names) cb(name.c_str(), false, ctx);
    return true;
}
static bool g_failSwap = false;
static uint64_t g_unixTimeMs = 1733600000000ULL;
static uint64_t fakeUnixTimeMs() { return g_unixTimeMs; }
static bool fakeAppendAsync(const char* path, const uint8_t* data, size_t len) {
    if (!g_sdMounted) return false;
    std::string p(path);
    std::string payload(reinterpret_cast<const char*>(data), len);
    g_storageQueue.push([p, payload]() {
        ++g_sdAppends;
        g_sd[p].append(payload);
    });
    return true;
}
static bool fakeAppendSync(const char* path, const uint8_t* data, size_t len) {
    if (!g_sdMounted) return false;
    pumpStorageTask();
    ++g_sdAppends;
    g_sd[path].append(reinterpret_cast<const char*>(data), len);
    return true;
}
static bool fakeSwapSync(const char* tmpPath, const char* bakPath, const char* destPath,
                         const uint8_t* data, size_t len) {
    if (!g_sdMounted || g_failSwap) return false;
    ++g_sdSwaps;
    g_sd[tmpPath] = std::string(reinterpret_cast<const char*>(data), len);
    if (g_sd.count(destPath)) {
        g_sd[bakPath] = g_sd[destPath];
        g_sd.erase(destPath);
    }
    g_sd[destPath] = g_sd[tmpPath];
    g_sd.erase(tmpPath);
    g_sd.erase(bakPath);
    return true;
}
static bool fakePromoteBackup(const char* bakPath, const char* destPath) {
    if (!g_sdMounted) return false;
    if (!g_sd.count(destPath) && g_sd.count(bakPath)) {
        g_sd[destPath] = g_sd[bakPath];
        g_sd.erase(bakPath);
    }
    return true;
}
static bool fakeRunAsync(void (*fn)(void*), void* ctx) {
    g_storageQueue.push([fn, ctx]() { if (fn) fn(ctx); });
    return true;
}
static bool fakeRunSync(bool (*fn)(void*), void* ctx, uint32_t) {
    pumpStorageTask();
    return fn ? fn(ctx) : false;
}
static uint32_t fakeNowMs() { return g_nowMs; }

static const services::outbox::IoBackend kFakeOutboxIo = {
    fakeMounted,
    fakeEnsureDir,
    fakeExists,
    fakeReadAll,
    fakeAppendAsync,
    fakeSwapSync,
    fakePromoteBackup,
    fakeRunAsync,
    fakeRunSync,
    fakeNowMs,
    fakeReadBinary,
    fakeRemoveSync,
    fakeListDirSync,
    fakeUnixTimeMs,
    fakeAppendSync,
};

// ── Test 1: NVS RAM Shadow + Async Storage Actor Semantics ───────────────────

static void testNvsShadow() {
    using namespace core::store;

    // 1a. Early boot (before storage_actor registers hooks): direct writes work & warm cache.
    assert(putU32("boot_ns", "counter", 42u));
    assert(g_nvs.writeCount == 1u);
    assert(g_nvs.ns["boot_ns"]["counter"].scalar == 42u);

    // 1b. Register async writer hooks (simulates storage_actor::start()).
    registerAsyncWriter(&kFakeStoreHooks);

    // Forbid flash access on caller thread! Every read of cached keys & every async write
    // MUST succeed with ZERO Preferences flash opens on the caller thread.
    g_nvs.forbidFlashAccess = true;
    const unsigned opensBefore = g_nvs.openCount;
    const unsigned writesBefore = g_nvs.writeCount;

    // Cached read from early boot write returns immediately without touching flash.
    assert(getU32("boot_ns", "counter", 0u) == 42u);
    assert(g_nvs.openCount == opensBefore);

    // Async scalar writes + immediate read-after-write consistency.
    for (uint32_t i = 1u; i <= 10u; ++i) {
        assert(putU32("ui", "vol", i));
    }
    assert(putU16("ui", "gain", 1234u));
    assert(putU8("ui", "bright", 200u));
    assert(putI8("ui", "limit", -12));
    assert(putBool("ui", "haptic", true));
    assert(putString("secrets", "api_key", "sk-test-12345"));
    assert(putString("secrets", "empty_val", ""));

    struct BlobData { uint32_t a; uint32_t b; char tag[16]; };
    BlobData bIn{0x12345678u, 0xCAFEBABEu, "calibrated"};
    assert(putBlob("imu_cal", "profile", &bIn, sizeof(bIn)));

    // Zero flash accesses occurred on the UI thread!
    assert(g_nvs.openCount == opensBefore);
    assert(g_nvs.writeCount == writesBefore);

    // Immediate read-after-write checks from RAM shadow.
    assert(getU32("ui", "vol", 0u) == 10u);
    assert(getU32Ro("ui", "vol", 0u) == 10u);
    assert(getU16Ro("ui", "gain", 0u) == 1234u);
    assert(getU8Ro("ui", "bright", 0u) == 200u);
    assert(getI8Ro("ui", "limit", 0) == -12);
    assert(getBoolRo("ui", "haptic", false) == true);

    char sbuf[64] = {};
    assert(getString("secrets", "api_key", sbuf, sizeof(sbuf)) && strcmp(sbuf, "sk-test-12345") == 0);
    sbuf[0] = 'x';
    assert(getString("secrets", "empty_val", sbuf, sizeof(sbuf)) && sbuf[0] == '\0');

    BlobData bOut{};
    assert(blobLength("imu_cal", "profile") == sizeof(BlobData));
    assert(getBlob("imu_cal", "profile", &bOut, sizeof(bOut)));
    assert(memcmp(&bIn, &bOut, sizeof(BlobData)) == 0);

    // Remove key -> immediately invisible in RAM shadow.
    assert(removeKey("ui", "gain"));
    assert(!hasKey("ui", "gain"));
    assert(getU16("ui", "gain", 999u) == 999u);

    // Clear namespace followed IMMEDIATELY by a new write BEFORE flush!
    assert(clearNamespace("secrets"));
    assert(!hasKey("secrets", "api_key"));
    assert(putString("secrets", "api_key", "sk-after-clear"));
    assert(getString("secrets", "api_key", sbuf, sizeof(sbuf)) && strcmp(sbuf, "sk-after-clear") == 0);

    const auto preFlushStats = shadowStats();
    assert(preFlushStats.dirtyEntries > 0u);
    assert(preFlushStats.hits >= 10u);

    // Synchronous durability barrier (sleep/restart/OTA/account-switch).
    assert(flushSync(3000u));
    assert(shadowStats().dirtyEntries == 0u);

    // Simulate reboot: wipe clean RAM shadow and allow cold NVS reads.
    g_nvs.forbidFlashAccess = false;
    invalidateShadow();

    // Verify every write, coalescing, deletion, and clear->write ordering persisted to NVS!
    assert(getU32("ui", "vol", 0u) == 10u);
    assert(getU16("ui", "gain", 777u) == 777u);
    assert(getU8("ui", "bright", 0u) == 200u);
    assert(getI8("ui", "limit", 0) == -12);
    assert(getBool("ui", "haptic", false) == true);
    assert(getString("secrets", "api_key", sbuf, sizeof(sbuf)) && strcmp(sbuf, "sk-after-clear") == 0);
    assert(!hasKey("secrets", "empty_val"));  // Cleared before sk-after-clear was written!

    BlobData bBoot{};
    assert(getBlob("imu_cal", "profile", &bBoot, sizeof(bBoot)));
    assert(memcmp(&bIn, &bBoot, sizeof(BlobData)) == 0);

    // Verify coalescing: 10 putU32("ui", "vol", 1..10) committed once, not 10 times!
    assert(g_nvs.writeCount < 10u);

    // Cleanup hook.
    registerAsyncWriter(nullptr);
    puts("PASS NVS RAM-shadow: zero-stall reads/writes, coalescing, clear->write ordering, flushSync reboot durability");
}

// ── Test 2: Unified /kami/outbox.log Lifecycle & Crash Recovery ──────────────

static void testOutbox() {
    using namespace services::outbox;

    g_sd.clear();
    g_sdMounted = true;
    g_nowMs = 1000u;
    g_sdAppends = 0u;
    g_sdSwaps = 0u;

    setIoBackendForTest(&kFakeOutboxIo);
    resetForTest();
    assert(init());
    assert(initialized());
    assert(count() == 0u);

    // 2a. Enqueue all live staging payload kinds.
    uint32_t idPhoto = 0, idAudio = 0, idVideo = 0, idMemo = 0, idTel = 0;
    assert(mirrorUploadEnqueue("image", "/photos/IMG_001.jpg", "image/jpeg", false, 1733300000u, &idPhoto));
    assert(mirrorUploadEnqueue("audio", "/upload_queue/AUD_001.wav", "audio/wav", true, 1733300010u, &idAudio));
    assert(mirrorUploadEnqueue("video", "/videos/VID_001.avi", "video/x-msvideo", false, 0u, &idVideo));
    assert(mirrorUploadEnqueue("audio", "/recordings/MEMO_001.wav", "audio/wav", false, 1733300020u, &idMemo));

    EnqueueRequest telReq{};
    telReq.kind = Kind::Telemetry;
    telReq.endpoint = Endpoint::DeviceCrashes;
    telReq.dedupeKey = "crash:boot-42";
    telReq.path = "/telemetry_queue/crash-42.json";
    telReq.mimeType = "application/json";
    assert(enqueue(telReq, &idTel));

    assert(count() == 5u);

    // Verify kind/endpoint mappings.
    Entry e{};
    assert(findById(idPhoto, e) && e.kind == Kind::Photo && e.endpoint == Endpoint::ChatMultipart);
    assert(findById(idAudio, e) && e.kind == Kind::Audio && e.endpoint == Endpoint::ChatMultipart && e.deleteAfterUpload);
    assert(findById(idVideo, e) && e.kind == Kind::Video && e.endpoint == Endpoint::VideoTusTwoStage && !e.deleteAfterUpload);
    assert(findById(idMemo, e) && e.kind == Kind::VoiceMemo && e.endpoint == Endpoint::ChatMultipart && !e.deleteAfterUpload);
    assert(findById(idTel, e) && e.kind == Kind::Telemetry && e.endpoint == Endpoint::DeviceCrashes);

    // 2b. Idempotent deduplication: duplicate enqueue returns same ID, zero new records.
    pumpStorageTask();
    const unsigned appendsBeforeDedupe = g_sdAppends;
    uint32_t dupId = 0u;
    assert(mirrorUploadEnqueue("image", "/photos/IMG_001.jpg", "image/jpeg", false, 1733300000u, &dupId));
    assert(dupId == idPhoto);
    assert(count() == 5u);
    pumpStorageTask();
    assert(g_sdAppends == appendsBeforeDedupe);

    // 2c. peekNext, markInFlight, markRetry (backoff), markDone, markFailed.
    assert(peekNext(e, g_nowMs) && e.id == idPhoto);
    assert(markInFlight(idPhoto));
    assert(peekNext(e, g_nowMs) && e.id == idAudio);  // Skips InFlight photo.

    // Retry photo with 5000 ms backoff -> not runnable until t=6000.
    assert(markRetry(idPhoto, 5000u, "HTTP 503"));
    assert(peekNext(e, g_nowMs) && e.id == idAudio);
    assert(markDone(idAudio));
    assert(count() == 4u);

    // Advance time past backoff -> photo becomes runnable again!
    g_nowMs = 6500u;
    assert(peekNext(e, g_nowMs) && e.id == idPhoto && e.attempts == 1u && strcmp(e.lastError, "HTTP 503") == 0);

    // Fail memo permanently, leave video InFlight across simulated reboot.
    assert(markFailed(idMemo, "HTTP 413"));
    assert(markInFlight(idVideo));
    pumpStorageTask();

    // 2d. Simulate reboot! InFlight video must recover as Pending; done audio stays gone;
    // failed memo stays Failed; photo retains attempts=1 & lastError; nextId stays monotonic!
    resetForTest();
    assert(init());
    const Status afterBoot = status();
    assert(afterBoot.replayedAtBoot == 4u);
    assert(afterBoot.total == 4u);
    assert(afterBoot.pending == 3u);
    assert(afterBoot.inFlight == 0u);
    assert(afterBoot.failed == 1u);
    assert(afterBoot.nextId > idTel);

    assert(!findById(idAudio, e));
    assert(findById(idPhoto, e) && e.state == ItemState::Pending && e.attempts == 1u && strcmp(e.lastError, "HTTP 503") == 0);
    assert(findById(idVideo, e) && e.state == ItemState::Pending && e.endpoint == Endpoint::VideoTusTwoStage);
    assert(findById(idMemo, e) && e.state == ItemState::Failed && strcmp(e.lastError, "HTTP 413") == 0);

    // 2e. cancelSubtree (UploadQueue::FileMutation safety).
    assert(cancelSubtree("/videos") == 1u);
    assert(!findById(idVideo, e));
    pumpStorageTask();

    // 2f. Auto-compaction under churn + exact replay after compaction.
    const unsigned swapsBefore = g_sdSwaps;
    for (int i = 0; i < 20; ++i) {
        char p[64];
        snprintf(p, sizeof(p), "/photos/CHURN_%03d.jpg", i);
        uint32_t cid = 0;
        assert(mirrorUploadEnqueue("image", p, "image/jpeg", true, 0u, &cid));
        assert(markDone(cid));
    }
    pumpStorageTask();
    assert(g_sdSwaps > swapsBefore);  // Compaction ran automatically!
    assert(count() == 3u);  // idPhoto, idMemo (failed), idTel

    // 2g. Torn-tail corruption recovery: append garbage without valid CRC32 -> boot skips & repairs!
    g_sd[kOutboxLogPath].append("A\t999\t0\t0\t123\t0\t0\t0\t/corrupt/tail\t/corrupt\timage/jpeg\tDEADBEEF\n");
    g_sd[kOutboxLogPath].append("A\t1000\ttruncated_line_no_crc");
    resetForTest();
    assert(init());
    assert(count() == 3u);
    assert(status().journalErrors == 2u);
    assert(status().compactions >= 1u);  // Auto-compacted on corrupt tail!
    // Re-booting again now sees 0 errors because compaction repaired the journal!
    resetForTest();
    assert(init());
    assert(count() == 3u);
    assert(status().journalErrors == 0u);

    // 2h. Backup (.bak) promotion when primary log is missing after interrupted rename.
    g_sd[kOutboxBakPath] = g_sd[kOutboxLogPath];
    g_sd.erase(kOutboxLogPath);
    resetForTest();
    assert(init());
    assert(count() == 3u);
    assert(g_sd.count(kOutboxLogPath) == 1u);
    assert(g_sd.count(kOutboxBakPath) == 0u);

    resetForTest();
    setIoBackendForTest(nullptr);
    puts("PASS /kami/outbox.log: all 5 staging kinds, dedupe, backoff, subtree cancel, auto-compaction, reboot replay, torn-tail & .bak recovery");
}

// ── Test 3: F06 Single Outbox — UUIDv7, Legacy 4-Store Migration & Adversarial Faults ──

static uint32_t testCrc32(const uint8_t* p, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (unsigned b = 0; b < 8u; ++b) crc = (crc >> 1u) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return ~crc;
}

static std::string makeLegacyPendingRecord(const char* type, const char* path, const char* mime,
                                           const char* account, bool owned, uint32_t captured,
                                           uint32_t bytes, uint32_t modified) {
    struct PendingRecord {
        uint32_t version, captured, bytes, modified;
        char path[96], type[8], mime[24], account[65];
        uint8_t owned, reserved[2];
        uint32_t crc;
    } r{};
    static_assert(sizeof(PendingRecord) == 216u, "Legacy pending struct size");
    r.version  = 1u;
    r.captured = captured;
    r.bytes    = bytes;
    r.modified = modified;
    strncpy(r.path, path, sizeof(r.path) - 1u);
    strncpy(r.type, type, sizeof(r.type) - 1u);
    strncpy(r.mime, mime, sizeof(r.mime) - 1u);
    strncpy(r.account, account, sizeof(r.account) - 1u);
    r.owned = owned ? 1u : 0u;
    r.crc   = testCrc32(reinterpret_cast<const uint8_t*>(&r), offsetof(PendingRecord, crc));
    return std::string(reinterpret_cast<const char*>(&r), sizeof(r));
}

static std::string makeLegacyOvr1(uint32_t sequence, uint32_t mediaBytes, uint8_t generation,
                                  const char* name, const char* sha, const char* binding,
                                  const char* session, const char* endpoint, const char* location) {
    std::vector<uint8_t> b(16u, 0u);
    memcpy(b.data(), "OVR1", 4u);
    auto put32 = [](uint8_t* dst, uint32_t v) {
        for (unsigned i = 0; i < 4u; ++i) dst[i] = static_cast<uint8_t>(v >> (i * 8u));
    };
    put32(b.data() + 4u, sequence);
    auto pushU32 = [&](uint32_t v) {
        for (unsigned i = 0; i < 4u; ++i) b.push_back(static_cast<uint8_t>(v >> (i * 8u)));
    };
    auto pushStr = [&](const char* s) {
        const size_t n = strlen(s);
        b.push_back(static_cast<uint8_t>(n & 0xFFu));
        b.push_back(static_cast<uint8_t>((n >> 8u) & 0xFFu));
        b.insert(b.end(), reinterpret_cast<const uint8_t*>(s), reinterpret_cast<const uint8_t*>(s) + n);
    };
    pushU32(mediaBytes);
    b.push_back(generation);
    pushStr(name);
    pushStr(sha);
    pushStr(binding);
    pushStr(session);
    pushStr(endpoint);
    pushStr(location);
    put32(b.data() + 8u, static_cast<uint32_t>(b.size()));
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < b.size(); ++i) {
        crc ^= (i >= 12u && i < 16u) ? 0u : b[i];
        for (unsigned bit = 0; bit < 8u; ++bit) crc = (crc >> 1u) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    put32(b.data() + 12u, ~crc);
    return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

// One log line exactly as firmware up to v0.1.239 wrote it.
static std::string logLine(const std::string& body) {
    uint32_t crc = ~0u;
    for (unsigned char c : body) { crc ^= c; for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0); }
    char tail[16]; snprintf(tail, sizeof(tail), "\t%08lx\n", (unsigned long)~crc); return body + tail;
}

static void testF06SingleOutboxUuidV7AndMigration() {
    using namespace services::outbox;

    g_sd.clear();
    g_sdMounted = true;
    g_failSwap = false;
    g_nowMs = 2000u;
    g_unixTimeMs = 1733600000123ULL;
    setIoBackendForTest(&kFakeOutboxIo);
    resetForTest();
    assert(init());

    // 3a. POSITIVE: RFC-9562 UUIDv7 validity + strict burst monotonicity within same ms!
    std::string prevUuid;
    uint64_t prevTs = 0u;
    for (int i = 0; i < 500; ++i) {
        char u[kUuidCap] = {};
        generateUuidV7(u, 1733600000123ULL);
        assert(isValidUuidV7(u));
        assert(u[14] == '7');
        assert(u[19] == '8' || u[19] == '9' || u[19] == 'a' || u[19] == 'b');
        const uint64_t ts = uuidV7TimestampMs(u);
        assert(ts >= 1733600000123ULL);
        if (!prevUuid.empty()) {
            assert(std::string(u) > prevUuid);  // Strictly monotonic lexicographical order!
            assert(ts >= prevTs);
        }
        prevUuid = u;
        prevTs = ts;
    }
    // Negative UUIDv7 validation checks (reject v4, uppercase, wrong variant, bad format).
    assert(!isValidUuidV7("22222222-2222-4222-8222-222222222222"));  // version 4 rejected
    assert(!isValidUuidV7("01950000-0000-7000-0000-000000000001"));  // variant 0 rejected
    assert(!isValidUuidV7("01950000-0000-7000-c000-000000000001"));  // variant c rejected
    assert(!isValidUuidV7("01950000-0000-7000-8000-00000000000A"));  // uppercase rejected
    assert(!isValidUuidV7("short-uuid"));

    // 3b. POSITIVE: Fresh captures (photo, video, voice_memo) write ONLY /kami/outbox.log!
    const std::string hashA(64, 'a');
    const std::string hashB(64, 'b');
    uint32_t idPhoto = 0, idVideo = 0, idMemo = 0;
    assert(mirrorUploadEnqueue("image", "/photos/IMG_00101.jpg", "image/jpeg", false, 1733600100u, &idPhoto, hashA.c_str(), true));
    assert(mirrorUploadEnqueue("video", "/videos/VID_00102.avi", "video/x-msvideo", false, 1733600200u, &idVideo, hashA.c_str(), true));
    assert(mirrorUploadEnqueue("audio", "/recordings/REC_00103.wav", "audio/wav", false, 1733600300u, &idMemo, hashA.c_str(), true));
    assert(updateTusOffset("/videos/VID_00102.avi", 6291456u, true));
    pumpStorageTask();
    // A receipt left in the log by older firmware stays readable until it is moved.
    g_sd[kOutboxLogPath] += logLine("RC\t/photos/IMG_00101.jpg\t1\t" + hashA + "\t0\t0\t0\t0\t-") +
                            logLine("RS\t/photos/IMG_00101.jpg\t" + hashA + "\t4096\t1733500001");

    // Assert ZERO legacy files exist on SD — ONLY /kami/outbox.log!
    assert(g_sd.size() == 1u);
    assert(g_sd.count(kOutboxLogPath) == 1u);

    Entry ePhoto{}, eVideo{}, eMemo{};
    assert(findById(idPhoto, ePhoto) && isValidUuidV7(ePhoto.clientMediaId) &&
           ePhoto.capturedAtUnix == 1733600100u && ePhoto.ownerAccountHash == hashA);
    assert(findById(idVideo, eVideo) && isValidUuidV7(eVideo.clientMediaId) &&
           eVideo.capturedAtUnix == 1733600200u && eVideo.ownerAccountHash == hashA &&
           eVideo.tusOffset == 6291456u);
    assert(findById(idMemo, eMemo) && isValidUuidV7(eMemo.clientMediaId) &&
           eMemo.capturedAtUnix == 1733600300u && eMemo.ownerAccountHash == hashA &&
           eMemo.kind == Kind::VoiceMemo);

    // 3c. ADVERSARIAL: Mid-upload network drop + retry + reboot + fail/reactivate -> IDENTICAL UUIDv7 -> 0 server dupes!
    std::map<std::string, int> serverMediaCount;
    const std::string origMemoUuid = eMemo.clientMediaId;
    assert(markInFlight(idMemo));
    // Attempt 1: server stores payload keyed by client_media_id, then network drops before HTTP 200 arrives!
    serverMediaCount[eMemo.clientMediaId] = 1;
    assert(markRetry(idMemo, 1000u, "Timeout"));
    pumpStorageTask();
    // Simulate power cycle / reboot mid-retry!
    resetForTest();
    assert(init());
    Entry replayedMemo{};
    assert(findByPath("/recordings/REC_00103.wav", replayedMemo));
    assert(std::string(replayedMemo.clientMediaId) == origMemoUuid);
    assert(replayedMemo.capturedAtUnix == 1733600300u);
    assert(replayedMemo.ownerAccountHash == hashA);
    assert(replayedMemo.attempts == 1u);
    // Attempt 2: device retries with exact same UUIDv7 -> deduplicating server inserts 0 duplicates!
    assert(markInFlight(replayedMemo.id));
    if (serverMediaCount.count(replayedMemo.clientMediaId) == 0u) {
        serverMediaCount[replayedMemo.clientMediaId] = 1;
    }
    assert(serverMediaCount[origMemoUuid] == 1);
    assert(serverMediaCount.size() == 1u);  // Strictly 0 server duplicates!
    // Also verify markFailed -> re-enqueue reactivation preserves identical UUIDv7!
    assert(markFailed(replayedMemo.id, "HTTP 503"));
    uint32_t reactivatedId = 0u;
    assert(mirrorUploadEnqueue("audio", "/recordings/REC_00103.wav", "audio/wav", false, 1733600300u, &reactivatedId));
    assert(reactivatedId == replayedMemo.id);
    Entry afterReactivate{};
    assert(findById(reactivatedId, afterReactivate));
    assert(std::string(afterReactivate.clientMediaId) == origMemoUuid);
    assert(markDone(reactivatedId));
    pumpStorageTask();

    // 3d. ADVERSARIAL: Account switch preserves owner_account_hash (0 foreign media leak)!
    Entry replayedPhoto{}, replayedVideo{};
    assert(findByPath("/photos/IMG_00101.jpg", replayedPhoto));
    assert(findByPath("/videos/VID_00102.avi", replayedVideo));
    assert(replayedPhoto.ownerAccountHash == hashA && replayedPhoto.ownerAccountHash != hashB);
    assert(replayedVideo.ownerAccountHash == hashA && replayedVideo.tusOffset == 6291456u);
    {
        ReceiptData rd{};
        assert(getReceipt("/photos/IMG_00101.jpg", rd) == ReceiptRead::Ok);
        assert(rd.hasOwner && rd.owner == hashA && rd.owner != hashB);
    }

    // 3e. ADVERSARIAL: Truncated + corrupt CRC32 tail across A2/RC/TV/R loses 0 prior committed records!
    assert(compactSync());
    g_sd[kOutboxLogPath].append("A2\t999\t0\t0\t1\t0\t0\t0\t0\t0\t0\t0\t01950000-0000-7000-8000-000000000099\t\t/bad\t/bad\timage/jpeg\tDEADBEEF\n");
    g_sd[kOutboxLogPath].append("RC\t/photos/IMG_00101.jpg\t1\t" + hashB + "\t0\t0\t0\t0\t-\tBAD00000\n");
    g_sd[kOutboxLogPath].append("TV\tVID_00102.avi\t99\t1234\t0\t0\tVID_00102.avi\t\t\t\t\t\t12345678\n");
    g_sd[kOutboxLogPath].append("A2\t1000\ttruncated_power_cut_no_newline");
    resetForTest();
    assert(init());
    assert(status().journalErrors == 4u);
    assert(count() == 2u);  // Photo + Video untouched!
    {
        ReceiptData rd{};
        assert(getReceipt("/photos/IMG_00101.jpg", rd) == ReceiptRead::Ok && rd.owner == hashA);  // Corrupt overwrite rejected!
    }
    // Self-repaired by boot compaction -> next boot has 0 errors!
    resetForTest();
    assert(init());
    assert(status().journalErrors == 0u && count() == 2u);

    // A moved receipt leaves the table, and the log with the next rewrite.
    char waiting[kPathCap];
    assert(receiptPathAt(0u, waiting, sizeof(waiting)) && !strcmp(waiting, "/photos/IMG_00101.jpg"));
    assert(!receiptPathAt(1u, waiting, sizeof(waiting)));
    assert(dropReceipt("/photos/img_00101.jpg") && dropReceipt("/photos/IMG_00101.jpg"));
    pumpStorageTask();
    assert(status().receiptCount == 0u && count() == 2u);
    assert(g_sd[kOutboxLogPath].find("RC\t") == std::string::npos);

    // 3f. POSITIVE + ADVERSARIAL: One-Time Boot Migrator for the Legacy Stores + Mid-Migration Power-Cut Safety!
    g_sd.clear();
    const std::string sha(64, 'c');
    // Store 1: Legacy /upload_queue/manifest.json
    g_sd["/upload_queue/manifest.json"] =
        R"({"schemaVersion":2,"nextImgId":42,"nextAudId":9,"items":[)"
        R"({"id":"IMG_00041.jpg","type":"image","path":"/photos/IMG_00041.jpg","mime":"image/jpeg","name":"IMG_00041.jpg","created":100,"capturedAtUnix":1733500001,"attempts":2,"status":0,"deleteAfterUpload":false,"error":"HTTP 503"},)"
        R"({"id":"VID_00010.avi","type":"video","path":"/videos/VID_00010.avi","mime":"video/x-msvideo","name":"VID_00010.avi","created":200,"capturedAtUnix":1733500002,"attempts":3,"status":3,"deleteAfterUpload":false,"error":"Video account review required"}]})";
    // Store 2: Legacy /upload_pending/*.pending (exact 216-byte binary CRC32 struct)
    g_sd["/upload_pending/IMG_00050.jpg.pending"] =
        makeLegacyPendingRecord("image", "/photos/IMG_00050.jpg", "image/jpeg",
                                hashA.c_str(), false, 1733500050u, 8192u, 1733500055u);
    // Store 3: Legacy /upload_queue/*.receipt (v2 + v1 + .receipt.hold + .review)
    g_sd["/upload_queue/p-IMG_00041.jpg.receipt"] =
        "v2\nowner " + hashA + "\nsent " + hashA + " 4096 1733500001\ndeclined " + hashB + "\n";
    g_sd["/upload_queue/v-VID_00010.avi.receipt"] =
        "v1 " + hashA + " 99999 1733500002\n";
    g_sd["/upload_queue/p-IMG_00042.jpg.receipt.hold"] =
        "v1 " + hashA + " 1234 5678\n";
    g_sd["/upload_queue/p-IMG_00043.jpg.review"] = "\x01";
    // Store 4: Legacy /upload_queue/video/<id>.0 and .1 (exact OVR1 binary format; slot 1 newer)
    g_sd["/upload_queue/video/VID_00010.avi.0"] =
        makeLegacyOvr1(2u, 99999u, 0u, "VID_00010.avi", sha.c_str(), hashA.c_str(),
                       "11111111-1111-4111-8111-111111111111",
                       "https://project.supabase.co/storage/v1/upload/resumable/sign", "");
    g_sd["/upload_queue/video/VID_00010.avi.1"] =
        makeLegacyOvr1(5u, 99999u, 1u, "VID_00010.avi", sha.c_str(), hashA.c_str(),
                       "11111111-1111-4111-8111-111111111111",
                       "https://project.supabase.co/storage/v1/upload/resumable/sign",
                       "https://project.supabase.co/storage/v1/upload/resumable/sign/res-5");

    // ADVERSARIAL: Simulated power cut during migration compaction MUST leave all legacy files intact!
    g_failSwap = true;
    resetForTest();
    assert(init());
    assert(!status().legacyMigrated);
    assert(g_sd.count("/upload_queue/manifest.json") == 1u);
    assert(g_sd.count("/upload_pending/IMG_00050.jpg.pending") == 1u);
    assert(g_sd.count("/upload_queue/p-IMG_00041.jpg.receipt") == 1u);
    assert(g_sd.count("/upload_queue/video/VID_00010.avi.1") == 1u);

    // Clear fault & reboot -> boot migrator imports its 3 stores atomically and retires their files!
    g_failSwap = false;
    resetForTest();
    assert(init());
    const Status mig = status();
    assert(mig.legacyMigrated);
    assert(mig.migratedLegacyCount >= 4u);
    assert(mig.nextImgSeq == 42u && mig.nextAudSeq == 9u);
    assert(count() == 3u);  // IMG_00041, VID_00010, IMG_00050

    // The manifest, pending index and video records are retired. Receipts are not this
    // migrator's: it must leave every one of them for receipt_store to move.
    assert(g_sd.size() == 5u && g_sd.count(kOutboxLogPath) == 1u);
    for (const char* kept : {"/upload_queue/p-IMG_00041.jpg.receipt", "/upload_queue/v-VID_00010.avi.receipt",
                             "/upload_queue/p-IMG_00042.jpg.receipt.hold", "/upload_queue/p-IMG_00043.jpg.review"})
        assert(g_sd.count(kept) == 1u);
    assert(status().receiptCount == 0u);

    Entry m1{}, m2{}, m3{};
    assert(findByPath("/photos/IMG_00041.jpg", m1) && isValidUuidV7(m1.clientMediaId) &&
           m1.capturedAtUnix == 1733500001u && m1.attempts == 2u);
    assert(findByPath("/videos/VID_00010.avi", m2) && isValidUuidV7(m2.clientMediaId) &&
           m2.state == ItemState::Pending && m2.attempts == 0u && m2.ownerAccountHash == hashA &&
           m2.fileSize == 99999u);
    assert(findByPath("/photos/IMG_00050.jpg", m3) && isValidUuidV7(m3.clientMediaId) &&
           m3.capturedAtUnix == 1733500050u && m3.ownerAccountHash == hashA &&
           m3.fileSize == 8192u && m3.fileModified == 1733500055u && m3.indexPending);

    // Verify migrated video TUS resume (picked newest sequence=5 from slot 1!)
    {
        VideoResumeData vr{};
        assert(getVideoResume("VID_00010.avi", vr) == ResumeRead::Ok);
        assert(vr.sequence == 5u && vr.generation == 1u && vr.mediaBytes == 99999u &&
               strcmp(vr.location, "https://project.supabase.co/storage/v1/upload/resumable/sign/res-5") == 0);
        // FAT32 case-insensitive lookup: lowercase CLI query MUST match uppercase stored path/queueId without duplicates!
        VideoResumeData vrLower{};
        assert(getVideoResume("vid_00010.avi", vrLower) == ResumeRead::Ok && vrLower.sequence == 5u);
    }

    // Subsequent reboot is 100% idempotent (0 re-migrations, all UUIDv7s preserved!)
    const std::string savedUuid1 = m1.clientMediaId;
    resetForTest();
    assert(init());
    assert(status().legacyMigrated && status().migratedLegacyCount == 0u && status().journalErrors == 0u);
    Entry m1After{};
    assert(findByPath("/photos/IMG_00041.jpg", m1After) && std::string(m1After.clientMediaId) == savedUuid1);

    resetForTest();
    setIoBackendForTest(nullptr);
    puts("PASS F06 Single Outbox: RFC-9562 UUIDv7 monotonicity, captured_at on photo/video/voice_memo, TUS offset, boot migration that leaves receipts alone + power-cut safety, CRC32 torn-tail recovery, 0 server duplicates on retry, 0 foreign account leak");
}

int main() {
    testNvsShadow();
    testOutbox();
    testF06SingleOutboxUuidV7AndMigration();
    puts("PASS Step 3.2 + F06 storage_task + Single Outbox host suite");
    return 0;
}
'''


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="storage-outbox-test-") as tmp:
        p = Path(tmp)
        (p / "Preferences.h").write_text(FAKE_PREFERENCES_H, encoding="utf-8")
        (p / "test.cpp").write_text(TEST_CPP, encoding="utf-8")
        binary = p / "test_storage_outbox"
        cmd = [
            "c++",
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            f"-I{p}",
            f"-I{ROOT / 'include'}",
            str(ROOT / "src/core/store.cpp"),
            str(ROOT / "src/services/outbox.cpp"),
            str(p / "test.cpp"),
            "-o",
            str(binary),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(binary)], check=True, timeout=15)

    # Also verify dependency guard passes across the repository.
    subprocess.run(
        [sys.executable, str(ROOT / "tools/check_architecture_dependencies.py")],
        check=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
