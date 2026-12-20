"""Compile actual UploadQueue persistence methods backed by single /kami/outbox.log against a faulting SD.

Tests cuts at every swap boundary, short writes, operation failures, .bak recovery,
durable capture sequence counters, legacy /upload_queue/manifest.json boot migration,
and proves ZERO /upload_queue/manifest.json files are written on fresh saves.
"""
from pathlib import Path
import os, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'src/upload_queue.cpp').read_text()
header = (ROOT / 'include/upload_queue.h').read_text()

def block(text, marker):
    a = text.index(marker); b = text.index('{', a) + 1; depth = 1
    while depth: depth += (text[b] == '{') - (text[b] == '}'); b += 1
    return text[a:b]

code = r'''
#include "services/outbox.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <algorithm>
#define UPLOAD_QUEUE_MAX_ITEMS 20
#define UPLOAD_QUEUE_CAPACITY 24
#define UPLOAD_QUEUE_DIR "/upload_queue"
#define UPLOAD_QUEUE_MANIFEST "/upload_queue/manifest.json"
constexpr unsigned MALLOC_CAP_SPIRAM=1, MALLOC_CAP_8BIT=2;
inline void* heap_caps_malloc(size_t n, unsigned) { return malloc(n); }
inline void* heap_caps_calloc(size_t c, size_t n, unsigned) { return calloc(c, n); }
inline void heap_caps_free(void* p) { free(p); }
using Disk = std::map<std::string, std::string>;
Disk disk;
std::vector<Disk> cuts;
int operations = 0, failAt = -1;
bool snapshot = false, shortWrite = false;
bool fail() { return ++operations == failAt; }
void changed() { if (snapshot) cuts.push_back(disk); }

namespace hal { namespace sd {
bool exists(const char* p) { return disk.count(p) > 0u; }
enum class PathState : uint8_t { Present, Absent, Error };
bool cardError = false;
PathState pathState(const char* p, size_t* = nullptr) { return cardError ? PathState::Error : disk.count(p) ? PathState::Present : PathState::Absent; }
}}
static bool receiptBacked(const char* p) { return !strncmp(p, "/photos/", 8) || !strncmp(p, "/videos/", 8) || !strncmp(p, "/recordings/", 12); }

static bool ioMounted() { return true; }
static bool ioEnsureDir(const char*) { return true; }
static bool ioExists(const char* p) { return disk.count(p) > 0u; }
static size_t ioReadAll(const char* p, char* dst, size_t cap) {
    if (!disk.count(p) || cap == 0u) return 0u;
    const auto& s = disk[p];
    const size_t n = std::min(s.size(), cap - 1u);
    memcpy(dst, s.data(), n); dst[n] = '\0';
    return n;
}
static bool ioAppend(const char* p, const uint8_t* data, size_t len) {
    if (fail() || shortWrite) return false;
    disk[p].append(reinterpret_cast<const char*>(data), len);
    changed();
    return true;
}
static bool ioSwap(const char* tmp, const char* bak, const char* dst, const uint8_t* data, size_t len) {
    if (fail()) return false;
    if (shortWrite) {
        disk[tmp] = std::string(reinterpret_cast<const char*>(data), len / 2u);
        changed();
        return false;
    }
    disk[tmp] = std::string(reinterpret_cast<const char*>(data), len);
    changed();
    if (disk.count(dst)) {
        if (fail()) return false;
        disk[bak] = disk[dst];
        disk.erase(dst);
        changed();
    }
    if (fail()) return false;
    disk[dst] = disk[tmp];
    disk.erase(tmp);
    changed();
    disk.erase(bak);
    changed();
    return true;
}
static bool ioPromote(const char* bak, const char* dst) {
    if (!disk.count(dst) && disk.count(bak)) {
        disk[dst] = disk[bak];
        disk.erase(bak);
    }
    return true;
}
static bool ioRunAsync(void (*fn)(void*), void* ctx) { if (fn) fn(ctx); return true; }
static bool ioRunSync(bool (*fn)(void*), void* ctx, uint32_t) { return fn ? fn(ctx) : false; }
static uint32_t ioNowMs() { return 1000u; }
static bool ioRemove(const char* p) { disk.erase(p); return true; }
static const services::outbox::IoBackend kIo = {
    ioMounted, ioEnsureDir, ioExists, ioReadAll, ioAppend, ioSwap, ioPromote, ioRunAsync, ioRunSync, ioNowMs,
    nullptr, ioRemove, nullptr, nullptr, ioAppend
};

struct { template<class... T> void printf(const char*, T...) {} void println(const char*) {} } Serial;
enum QueueItemStatus : uint8_t { QSTATUS_PENDING, QSTATUS_UPLOADING, QSTATUS_COMPLETED, QSTATUS_FAILED };
''' + block(header, 'struct QueueItem {') + ';\n' + r'''
struct MutexGuard { explicit MutexGuard(int) {} };
class UploadQueue {
public:
    int m_mutex = 0;
    uint32_t generatePath(const char*, const char*, char*, size_t);
    QueueItem m_items[UPLOAD_QUEUE_CAPACITY]{};
    uint8_t m_sessionRetries[UPLOAD_QUEUE_CAPACITY]{};
    int m_count = 0;
    uint32_t m_nextImgId = 1, m_nextAudId = 1;
    bool loadManifestUnlocked();
    bool saveManifestUnlocked();
};
''' + '\n'.join(block(source, m) for m in [
    'bool UploadQueue::loadManifestUnlocked(',
    'bool UploadQueue::saveManifestUnlocked(',
    'uint32_t UploadQueue::generatePath(',
]) + r'''
void resetFaults() { failAt = -1; operations = 0; snapshot = false; shortWrite = false; }
void assertNoManifestJson() {
    assert(disk.count(UPLOAD_QUEUE_MANIFEST) == 0u);
    assert(disk.count(UPLOAD_QUEUE_MANIFEST ".tmp") == 0u);
    assert(disk.count(UPLOAD_QUEUE_MANIFEST ".bak") == 0u);
}
void checkRecovery(const Disk& state) {
    disk = state;
    resetFaults();
    services::outbox::resetForTest();
    UploadQueue boot;
    assert(boot.loadManifestUnlocked());
    assert(boot.m_count == 1);
    assert(boot.m_nextImgId == 164 || boot.m_nextImgId == 165);
    assert(boot.m_nextAudId == 12);
    assert(boot.m_items[0].status == QSTATUS_PENDING);
    assert(!strcmp(boot.m_items[0].id, "test-pending.jpg"));
    assert(boot.m_items[0].capturedAtUnix == 1793649600);
    assert(boot.m_items[0].attempts <= 1);
    assert(boot.m_items[0].attemptsThisTurn == 0);
    assert(boot.m_items[0].nextEligibleAt == 0);
    // Preserves valid UUIDv7 across recovery!
    char uuid[37] = {};
    assert(services::outbox::getClientMediaIdByPath(boot.m_items[0].filePath, uuid, sizeof(uuid)));
    assert(services::outbox::isValidUuidV7(uuid));
    // A recovered copy must survive the following save too.
    assert(boot.saveManifestUnlocked());
    assertNoManifestJson();
    services::outbox::resetForTest();
    UploadQueue second;
    assert(second.loadManifestUnlocked());
    assert(second.m_count == 1 && second.m_nextImgId == boot.m_nextImgId);
    char uuidAfter[37] = {};
    assert(services::outbox::getClientMediaIdByPath(second.m_items[0].filePath, uuidAfter, sizeof(uuidAfter)));
    assert(strcmp(uuid, uuidAfter) == 0);
}

int main() {
    services::outbox::setIoBackendForTest(&kIo);
    services::outbox::resetForTest();
    assert(services::outbox::init());

    UploadQueue q;
    q.m_count = 1; q.m_nextImgId = 164; q.m_nextAudId = 12;
    auto& item = q.m_items[0];
    strcpy(item.id, "test-pending.jpg");
    strcpy(item.filePath, "/upload_queue/test-pending.jpg");
    strcpy(item.type, "image");
    strcpy(item.mimeType, "image/jpeg");
    strcpy(item.fileName, item.id);
    item.capturedAtUnix = 1793649600;
    item.status = QSTATUS_UPLOADING;
    disk[item.filePath] = "media";
    assert(q.saveManifestUnlocked());
    assertNoManifestJson();
    assert(disk.count(services::outbox::kOutboxLogPath) == 1u);

    Disk initial = disk;
    q.m_nextImgId = 165;
    item.attempts = 1;
    snapshot = true;
    operations = 0;
    assert(q.saveManifestUnlocked());
    int saveOps = operations;
    auto snapshots = cuts;
    for (auto& state : snapshots) checkRecovery(state);
    for (int failure = 1; failure <= saveOps; ++failure) {
        disk = initial; resetFaults(); failAt = failure;
        services::outbox::resetForTest(); assert(services::outbox::init());
        q.saveManifestUnlocked();
        Disk failed = disk;
        checkRecovery(failed);
    }
    disk = initial; resetFaults(); shortWrite = true;
    services::outbox::resetForTest(); assert(services::outbox::init());
    assert(!q.saveManifestUnlocked());
    Disk shortState = disk;
    checkRecovery(shortState);

    // .bak promotion when primary outbox.log is missing after interrupted rename
    disk = initial;
    disk[services::outbox::kOutboxBakPath] = disk[services::outbox::kOutboxLogPath];
    disk.erase(services::outbox::kOutboxLogPath);
    checkRecovery(disk);

    // Legacy /upload_queue/manifest.json migrated cleanly on boot & retired!
    disk.clear(); resetFaults();
    disk["/photos/old.jpg"] = "jpeg";
    disk[UPLOAD_QUEUE_MANIFEST] = R"({"nextImgId":2,"nextAudId":1,"items":[{"id":"old.jpg","path":"/photos/old.jpg","type":"image","mime":"image/jpeg"}]})";
    services::outbox::resetForTest();
    UploadQueue legacy;
    assert(legacy.loadManifestUnlocked() && legacy.m_count == 1 && legacy.m_items[0].capturedAtUnix == 0 && legacy.m_nextImgId == 2);
    assertNoManifestJson();

    // Fresh SD card
    disk.clear(); resetFaults(); services::outbox::resetForTest();
    UploadQueue fresh;
    assert(fresh.loadManifestUnlocked() && fresh.m_count == 0);

    // Sequence counter reservation & rollback on write failure
    disk = initial; resetFaults(); services::outbox::resetForTest();
    UploadQueue reserve;
    assert(reserve.loadManifestUnlocked());
    char path[96]{};
    shortWrite = true;
    assert(reserve.generatePath("IMG", ".jpg", path, sizeof(path)) == 0 && path[0] == '\0');
    assert(reserve.m_nextImgId == 164);
    shortWrite = false;
    assert(reserve.generatePath("IMG", ".jpg", path, sizeof(path)) == 164);
    assert(strstr(path, "IMG_00164.jpg"));
    assertNoManifestJson();
    services::outbox::resetForTest();
    UploadQueue reserved;
    assert(reserved.loadManifestUnlocked() && reserved.m_nextImgId == 165);
    assert(reserved.generatePath("VID_C", ".avi", path, sizeof(path)) == 165 && strstr(path, "VID_C_00165.avi"));
    services::outbox::resetForTest();
    UploadQueue nextBoot;
    assert(nextBoot.loadManifestUnlocked());
    assert(nextBoot.generatePath("IMG", ".jpg", path, sizeof(path)) == 166);

    // Video deleteAfterUpload=false, failed item retention, legacy video account-error reset
    resetFaults(); disk.clear(); services::outbox::resetForTest(); assert(services::outbox::init());
    strcpy(item.type, "video"); item.deleteAfterUpload = true; disk[item.filePath] = "media";
    assert(q.saveManifestUnlocked());
    services::outbox::resetForTest(); UploadQueue videoBoot;
    assert(videoBoot.loadManifestUnlocked() && videoBoot.m_count == 1 && !videoBoot.m_items[0].deleteAfterUpload);
    item.status = QSTATUS_FAILED; strcpy(item.lastError, "HTTP 413");
    assert(q.saveManifestUnlocked());
    services::outbox::resetForTest(); UploadQueue failedBoot;
    assert(failedBoot.loadManifestUnlocked() && failedBoot.m_count == 1);
    assert(failedBoot.m_items[0].status == QSTATUS_FAILED && !strcmp(failedBoot.m_items[0].lastError, "HTTP 413"));
    // Failed media with a receipt gets a fresh start: its next failure goes to the receipt.
    strcpy(item.filePath, "/videos/VID_1.avi"); disk[item.filePath] = "media";
    for (const char* reason : {"Video account review required", "HTTP 413", "max attempts"}) {
        item.status = QSTATUS_FAILED; item.attempts = 20; strcpy(item.lastError, reason);
        assert(q.saveManifestUnlocked());
        services::outbox::resetForTest(); UploadQueue migrated;
        assert(migrated.loadManifestUnlocked() && migrated.m_items[0].status == QSTATUS_PENDING &&
               !migrated.m_items[0].attempts && !migrated.m_items[0].lastError[0]);
    }
    // Only a file known to be gone is dropped at boot, not one the card cannot look up.
    disk.erase(item.filePath); hal::sd::cardError = true;
    services::outbox::resetForTest(); UploadQueue unsure;
    assert(unsure.loadManifestUnlocked() && unsure.m_count == 1); hal::sd::cardError = false;
    services::outbox::resetForTest(); UploadQueue gone;
    assert(gone.loadManifestUnlocked() && gone.m_count == 0);
    assertNoManifestJson();

    services::outbox::resetForTest();
    services::outbox::setIoBackendForTest(nullptr);
    printf("PASS actual outbox persistence: %zu cut boundaries, %d I/O failures, short writes, .bak recovery, legacy manifest migration, UUIDv7 preservation, ZERO manifest.json writes\n",
           snapshots.size(), saveOps);
}
'''

with tempfile.TemporaryDirectory(prefix='upload-manifest-') as tmp:
    p = Path(tmp)
    (p / 'test.cpp').write_text(code)
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-fsanitize=address,undefined', '-g',
                    '-I' + str(ROOT / 'include'),
                    str(ROOT / 'src/services/outbox.cpp'),
                    str(p / 'test.cpp'), '-o', str(p / 'test')], check=True)
    subprocess.run([str(p / 'test')], check=True)
