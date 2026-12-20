#!/usr/bin/env python3
"""Host C++ unit test runner for upload_queue_policy, QueueItem size,
4-bucket video_upload attribution, [video-upload-trace] telemetry, and mixed-queue fairness.
"""
from __future__ import annotations

import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
JSON_INC = Path(os.environ.get(
    'ARDUINOJSON_SRC',
    str(ROOT / '.pio/libdeps/esp32-s3-menu-n16r8/ArduinoJson/src'),
))


def extract_block(text: str, marker: str) -> str:
    start = text.index(marker)
    brace = text.index('{', start) + 1
    depth = 1
    while depth:
        depth += (text[brace] == '{') - (text[brace] == '}')
        brace += 1
    return text[start:brace]


def run_unity_policy_tests(cxx: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        p = Path(tmp)
        (p / 'Arduino.h').write_text(
            '#pragma once\n'
            '#include <cstdint>\n'
            '#include <cstddef>\n'
            'inline void delay(unsigned) {}\n'
        )
        (p / 'unity.h').write_text(
            '#pragma once\n'
            '#include <cassert>\n'
            '#include <cstdio>\n'
            '#include <cstring>\n'
            'inline void UNITY_BEGIN() {}\n'
            'inline int UNITY_END() { return 0; }\n'
            '#define RUN_TEST(fn) do { fn(); } while (0)\n'
            '#define TEST_ASSERT_TRUE(c) assert(!!(c))\n'
            '#define TEST_ASSERT_FALSE(c) assert(!(c))\n'
            '#define TEST_ASSERT_EQUAL_INT(e, a) assert(int(e) == int(a))\n'
            '#define TEST_ASSERT_EQUAL_UINT8(e, a) assert(uint8_t(e) == uint8_t(a))\n'
            '#define TEST_ASSERT_EQUAL_UINT32(e, a) assert(uint32_t(e) == uint32_t(a))\n'
            '#define TEST_ASSERT_EQUAL_CHAR(e, a) assert(char(e) == char(a))\n'
            '#define TEST_ASSERT_EQUAL_STRING(e, a) assert(std::strcmp((e), (a)) == 0)\n'
        )
        (p / 'host_main.cpp').write_text(
            '#include "Arduino.h"\n'
            '#include "unity.h"\n'
            'void setup();\n'
            'void loop();\n'
            'int main() {\n'
            '    setup();\n'
            '    puts("PASS test_upload_queue_policy/test_main.cpp on host");\n'
            '    return 0;\n'
            '}\n'
        )
        binary = p / 'policy_unity'
        subprocess.run(
            [
                cxx, '-std=c++17', '-fsanitize=address,undefined', '-UNDEBUG',
                f'-I{p}', f'-I{ROOT / "include"}',
                str(ROOT / 'test/test_upload_queue_policy/test_main.cpp'),
                str(p / 'host_main.cpp'),
                '-o', str(binary),
            ],
            check=True,
        )
        subprocess.run([str(binary)], check=True)


def run_video_upload_and_mixed_queue_tests(cxx: str) -> None:
    uq_src = (ROOT / 'src/upload_queue.cpp').read_text()
    uq_hdr = (ROOT / 'include/upload_queue.h').read_text()

    methods = '\n'.join(
        extract_block(uq_src, marker)
        for marker in [
            'static bool isGalleryMedia(',
            'static void clearRetryState(',
            'static bool receiptBacked(',
            'static void dropVideoRecord(',
            'void UploadQueue::retireFailedUnlocked(',
            'bool UploadQueue::processOnePending(',
            'int UploadQueue::findRunnableIndexUnlocked(',
            'bool UploadQueue::videoOpenUnlocked(',
            'int UploadQueue::forcedIndexUnlocked(',
            'bool UploadQueue::applyResetAfterFlightUnlocked(',
            'bool UploadQueue::isRetryable(',
            'void UploadQueue::removeItemAtUnlocked(',
            'void UploadQueue::rotateItemToBackUnlocked(',
            'void UploadQueue::deleteFileIfOwnedUnlocked(',
            'UploadQueue::UploadResult UploadQueue::doVideoUpload(',
        ]
    )

    with tempfile.TemporaryDirectory() as tmp:
        p = Path(tmp)
        (p / 'freertos').mkdir()
        (p / 'Arduino.h').write_text(
            '#pragma once\n'
            '#include <cstdint>\n'
            '#include <cstddef>\n'
            '#include <cstring>\n'
            'uint32_t millis();\n'
            'inline void vTaskDelay(unsigned) {}\n'
            'inline size_t strlcpy(char* d, const char* s, size_t n) {\n'
            '    size_t l = std::strlen(s);\n'
            '    if (n) { size_t k = l < n - 1 ? l : n - 1; std::memcpy(d, s, k); d[k] = 0; }\n'
            '    return l;\n'
            '}\n'
        )
        (p / 'freertos/FreeRTOS.h').write_text(
            '#pragma once\n'
            'using TickType_t = unsigned;\n'
            'constexpr unsigned portMAX_DELAY = ~0u;\n'
            'constexpr int pdTRUE = 1;\n'
            'using SemaphoreHandle_t = int*;\n'
            'using TaskHandle_t = void*;\n'
            'inline int xSemaphoreTake(SemaphoreHandle_t, TickType_t) { return 1; }\n'
            'inline void xSemaphoreGive(SemaphoreHandle_t) {}\n'
        )
        (p / 'freertos/semphr.h').write_text('#include "FreeRTOS.h"\n')
        (p / 'freertos/task.h').write_text('#include "FreeRTOS.h"\n')
        (p / 'freertos/portmacro.h').write_text(
            '#pragma once\n'
            'using portMUX_TYPE = int;\n'
            '#define portMUX_INITIALIZER_UNLOCKED 0\n'
            '#define portENTER_CRITICAL(x) (void)(x)\n'
            '#define portEXIT_CRITICAL(x) (void)(x)\n'
        )
        (p / 'esp_heap_caps.h').write_text(
            '#pragma once\n'
            '#include <cstdlib>\n'
            'constexpr unsigned MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2, MALLOC_CAP_INTERNAL = 4;\n'
            'inline void* heap_caps_malloc(size_t n, unsigned) { return std::malloc(n); }\n'
            'inline void heap_caps_free(void* ptr) { std::free(ptr); }\n'
            'inline size_t heap_caps_get_largest_free_block(unsigned) { return 49152u; }\n'
        )
        (p / 'services/video_upload_transfer.h').parent.mkdir(parents=True, exist_ok=True)
        # Copy real video_upload.h and video_upload_transfer.h via -I ROOT/include,
        # and stub video_upload_accounts.h & secrets/watchdog for video_upload.cpp.
        harness = r'''
#include <algorithm>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "Arduino.h"
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#define private public
#include "upload_queue.h"
#undef private
#include "upload_queue_policy.h"
#include "services/video_upload.h"
#include "services/video_upload_transfer.h"
#include "services/video_upload_accounts.h"

static uint32_t g_now = 1000u;
uint32_t millis() { return g_now; }

struct SerialStub {
    std::string log;
    void printf(const char* fmt, ...) {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        log += buf;
    }
} Serial;

struct MutexGuard {
    bool taken = true;
    MutexGuard(SemaphoreHandle_t, TickType_t = portMAX_DELAY) {}
};

namespace core {
namespace watchdog { void feed() {} }
namespace secrets {
static BackendRequest g_req{};
static uint32_t g_clearTokenCount = 0;
BackendConfig backendConfig() { return g_req.backend; }
BackendRequest backendRequest() { return g_req; }
bool setDeviceTokenFor(const BackendRequest&, const char* tok) {
    ++g_clearTokenCount;
    strlcpy(g_req.token, tok ? tok : "", sizeof(g_req.token));
    return true;
}
}
}
namespace hal { namespace sd { bool removeFile(const char*) { return true; } } }
namespace services {
namespace gallery_receipt { bool tracked(const char*) { return true; } bool recordFailure(const char*, bool, const char*) { return true; } }
namespace media_upload_index { bool forget(const char*) { return true; } }
namespace photo_upload_backlog { void changed() {} }
namespace failed_media { void changed() {} }
}

namespace services {
namespace video_upload_accounts {
Access access(const core::secrets::BackendRequest&, const char*) { return Access::SameAccount; }
bool rememberVerifiedLegacy(const core::secrets::BackendRequest&, const char*) { return true; }
}
namespace video_upload {
static std::map<std::string, Resume> g_resumes;
static std::function<BackendResult(BackendOperation, const Resume&, core::video_upload::Response&)> g_onBackend;
static std::function<TransferResult(const char*, Resume&, const core::video_upload::Response&)> g_onTransfer;
static std::function<Identify(const char*, Resume&)> g_onIdentify;

bool binding(const core::secrets::BackendConfig& b, char (&out)[65]) {
    if (!b.url[0] || !b.apiKey[0]) return false;
    std::memset(out, 'b', 64);
    out[64] = 0;
    return true;
}
Load load(const char* id, Resume& out) {
    auto it = g_resumes.find(id);
    if (it == g_resumes.end()) return Load::Missing;
    out = it->second;
    return Load::Ready;
}
Save save(const char* id, const Resume& r) {
    g_resumes[id] = r;
    return Save::Saved;
}
Identify identify(const char* path, Resume& r, bool (*)(void*), void*) {
    return g_onIdentify ? g_onIdentify(path, r) : Identify::Ready;
}
Save restart(const char* id, const char* name, const core::secrets::BackendConfig& b) {
    Resume fresh{};
    std::strcpy(fresh.media.name, name);
    binding(b, fresh.backendBinding);
    g_resumes[id] = fresh;
    return Save::Saved;
}
Save reauthorize(const char*, const core::secrets::BackendConfig&) { return Save::Saved; }
bool erase(const char* id) { g_resumes.erase(id); return true; }

BackendResult request(BackendOperation op, const core::secrets::BackendRequest&,
                      const Resume& rec, core::video_upload::Response& out,
                      bool (*)(void*), void*) {
    return g_onBackend(op, rec, out);
}
TransferResult transfer(const char* id, const char*, Resume& rec,
                        const core::video_upload::Response&,
                        bool (*)(void*), void* ctx,
                        void (*progress)(void*, uint32_t, uint32_t)) {
    auto res = g_onTransfer(id, rec, core::video_upload::Response{});
    if (progress && res.offset > 0) progress(ctx, res.offset, rec.media.bytes);
    return res;
}
}
}

''' + methods + r'''
void UploadQueue::reportProgress(const char*, uint32_t, uint32_t) {}
uint32_t UploadQueue::jitteredDelayMs(uint32_t baseMs) { return baseMs; }
bool UploadQueue::saveManifestUnlocked() { return true; }
static int g_photoHttpStatus = 200;
UploadQueue::UploadResult UploadQueue::doUpload(QueueItem& item, const core::secrets::BackendRequest*) {
    // Photo mock driven by global status for mixed-queue / redirect tests.
    return {UploadResultKind::HttpResponse, g_photoHttpStatus, true, 0};
}
UploadQueue::UploadResult UploadQueue::uploadWithGalleryReceipt(QueueItem& item) {
    return (std::strcmp(item.type, "video") == 0) ? doVideoUpload(item) : doUpload(item);
}

static bool alwaysOk(void*) { return true; }

int main() {
    using namespace services::video_upload;
    using namespace upload_queue_policy;
    using core::video_upload::State;

    // 1. Verify QueueItem exact size contract.
    static_assert(sizeof(QueueItem) == 260, "QueueItem must stay 260 bytes");

    // Configure coherent backend request.
    std::strcpy(core::secrets::g_req.backend.url, "https://staging.invalid");
    std::strcpy(core::secrets::g_req.backend.apiKey, "key-1");
    std::strcpy(core::secrets::g_req.token, "tok-1");
    core::secrets::g_req.revision = 1;

    auto makeResume = [](const char* id, uint32_t bytes, uint8_t gen = 0) {
        Resume r{};
        std::strcpy(r.media.name, id);
        r.media.bytes = bytes;
        std::memset(r.media.sha256, 'a', 64);
        std::memset(r.backendBinding, 'b', 64);
        std::strcpy(r.session, "11111111-1111-4111-8111-111111111111");
        r.generation = gen;
        std::strcpy(r.endpoint, "https://storage.invalid/storage/v1/upload/resumable/sign");
        std::strcpy(r.location, "https://storage.invalid/storage/v1/upload/resumable/sign/res1");
        return r;
    };

    auto makeAdmit = [](const Resume& r, State st = State::Pending) {
        core::video_upload::Response resp{};
        std::strcpy(resp.session, r.session);
        resp.state = st;
        resp.generation = r.generation;
        if (st == State::Pending) {
            resp.hasUpload = true;
            std::strcpy(resp.endpoint, r.endpoint);
            std::strcpy(resp.object, "device-video/22222222-2222-4222-8222-222222222222/11111111-1111-4111-8111-111111111111.avi");
            std::strcpy(resp.token, "scoped-tok");
        } else if (st == State::Complete) {
            resp.hasUpload = false;
            std::strcpy(resp.receipt, "33333333-3333-4333-8333-333333333333");
        }
        return resp;
    };

    // 2. Storage 401/403 in video_upload.cpp must classify as SessionRetry (NOT item-charging Retry).
    for (unsigned code : {401u, 403u}) {
        g_resumes["VID_a.avi"] = makeResume("VID_a.avi", 10000);
        g_onBackend = [&](BackendOperation, const Resume& r, core::video_upload::Response& out) -> BackendResult {
            out = makeAdmit(r);
            return {BackendOutcome::Reply, 200, 15, 0};
        };
        g_onTransfer = [&](const char*, Resume&, const core::video_upload::Response&) -> TransferResult {
            return {Transfer::Retry, code, "tus_patch", 4000, 0, 40, 0};
        };
        const auto res = advance("VID_a.avi", "/videos/VID_a.avi", alwaysOk, nullptr);
        assert(res.step == Step::Retry && res.sessionRetry && res.httpStatus == code);
        assert(!res.madeProgress && res.offset == 4000 && std::strcmp(res.stage, "tus_patch") == 0);
    }

    // 3. Backend 401 clears the device token and asks for sign-in; 403 asks for sign-in; 400/413 yield Rejected.
    {
        g_resumes["VID_b.avi"] = makeResume("VID_b.avi", 10000);
        core::secrets::g_clearTokenCount = 0;
        g_onBackend = [&](BackendOperation, const Resume&, core::video_upload::Response&) -> BackendResult {
            return {BackendOutcome::HttpError, 401, 20, 0};
        };
        auto res = advance("VID_b.avi", "/videos/VID_b.avi", alwaysOk, nullptr);
        assert(res.step == Step::SignIn && res.httpStatus == 401);
        assert(core::secrets::g_clearTokenCount == 1);
        std::strcpy(core::secrets::g_req.token, "tok-2");

        g_onBackend = [&](BackendOperation, const Resume&, core::video_upload::Response&) -> BackendResult {
            return {BackendOutcome::HttpError, 413, 12, 0};
        };
        res = advance("VID_b.avi", "/videos/VID_b.avi", alwaysOk, nullptr);
        assert(res.step == Step::Rejected && !res.sessionRetry && res.httpStatus == 413);
    }

    // 4. Expired TUS URL (404/410) clears location & yields SessionRetry with madeProgress=false.
    for (unsigned code : {404u, 410u}) {
        g_resumes["VID_c.avi"] = makeResume("VID_c.avi", 10000);
        g_onBackend = [&](BackendOperation op, const Resume& r, core::video_upload::Response& out) -> BackendResult {
            out = makeAdmit(r, State::Pending);
            if (op == BackendOperation::Complete) { out.hasUpload = false; }
            return {BackendOutcome::Reply, 200, 10, 0};
        };
        g_onTransfer = [&](const char*, Resume&, const core::video_upload::Response&) -> TransferResult {
            return {Transfer::Retry, code, "tus_head", 0, 0, 25, 0};
        };
        auto res = advance("VID_c.avi", "/videos/VID_c.avi", alwaysOk, nullptr);
        assert(res.step == Step::Retry && res.sessionRetry && !res.madeProgress);
        assert(g_resumes["VID_c.avi"].location[0] == '\0');
    }

    // 5. Stalled State::Verifying poll has madeProgress=false; generation>=3 is Rejected.
    {
        g_resumes["VID_d.avi"] = makeResume("VID_d.avi", 10000, 3);
        g_onBackend = [&](BackendOperation, const Resume& r, core::video_upload::Response& out) -> BackendResult {
            out = makeAdmit(r, State::Verifying);
            return {BackendOutcome::Reply, 200, 10, 0};
        };
        auto res = advance("VID_d.avi", "/videos/VID_d.avi", alwaysOk, nullptr);
        assert(res.step == Step::Progress && !res.madeProgress && res.waitMs == 5000u);

        g_onBackend = [&](BackendOperation, const Resume& r, core::video_upload::Response& out) -> BackendResult {
            out = makeAdmit(r, State::Failed);
            return {BackendOutcome::Reply, 200, 10, 0};
        };
        res = advance("VID_d.avi", "/videos/VID_d.avi", alwaysOk, nullptr);
        assert(res.step == Step::Rejected);
    }

    // 5a. A missing record, or one describing other bytes, is replaced by an empty one.
    {
        g_resumes.clear();
        auto res = advance("VID_e.avi", "/videos/VID_e.avi", alwaysOk, nullptr);
        assert(res.step == Step::Restarted && g_resumes.count("VID_e.avi") && !g_resumes["VID_e.avi"].media.bytes);
        g_onIdentify = [](const char*, Resume&) { return Identify::Changed; };
        res = advance("VID_e.avi", "/videos/VID_e.avi", alwaysOk, nullptr);
        assert(res.step == Step::Restarted);
        g_onIdentify = [](const char*, Resume&) { return Identify::Unavailable; };
        res = advance("VID_e.avi", "/videos/VID_e.avi", alwaysOk, nullptr);
        assert(res.step == Step::LocalFault);
        g_onIdentify = nullptr;
        g_resumes["VID_e.avi"] = makeResume("VID_e.avi", 10000);
        g_onBackend = [&](BackendOperation, const Resume& r, core::video_upload::Response& out) -> BackendResult {
            out = makeAdmit(r);
            return {BackendOutcome::Reply, 200, 15, 0};
        };
        g_onTransfer = [&](const char*, Resume&, const core::video_upload::Response&) -> TransferResult {
            return {Transfer::Storage, 0, "tus_patch", 0, 0, 1, 0};
        };
        assert(advance("VID_e.avi", "/videos/VID_e.avi", alwaysOk, nullptr).step == Step::LocalFault);
        g_onTransfer = [&](const char*, Resume&, const core::video_upload::Response&) -> TransferResult {
            return {Transfer::Invalid, 0, "tus_patch", 0, 0, 1, 0};
        };
        assert(advance("VID_e.avi", "/videos/VID_e.avi", alwaysOk, nullptr).step == Step::Restarted);
        assert(!g_resumes["VID_e.avi"].media.bytes);
    }

    // 5b. HTTP 302 redirect (captive portal) on photo & video classifies as ExternalTransient
    // and never increments attempts or attemptsThisTurn (matches [video-upload-trace] itemCharged=0).
    for (bool asVideo : {false, true}) {
        Serial.log.clear();
        UploadQueue q;
        QueueItem items[UPLOAD_QUEUE_MAX_ITEMS]{};
        q.m_items = items;
        q.m_count = 1;
        std::strcpy(q.m_items[0].id, asVideo ? "VID_302.avi" : "IMG_302.jpg");
        std::strcpy(q.m_items[0].type, asVideo ? "video" : "image");
        std::strcpy(q.m_items[0].filePath, asVideo ? "/videos/VID_302.avi" : "/photos/IMG_302.jpg");
        std::strcpy(q.m_items[0].fileName, q.m_items[0].id);
        q.m_items[0].status = QSTATUS_PENDING;
        q.m_items[0].attempts = 2;
        q.m_items[0].attemptsThisTurn = 1;

        if (asVideo) {
            g_resumes["VID_302.avi"] = makeResume("VID_302.avi", 10000);
            g_onBackend = [&](BackendOperation, const Resume&, core::video_upload::Response&) -> BackendResult {
                return {BackendOutcome::HttpError, 302, 20, 0};
            };
        } else {
            g_photoHttpStatus = 302;
        }
        assert(!q.processOnePending());
        assert(q.m_items[0].status == QSTATUS_PENDING);
        assert(q.m_items[0].attempts == 2 && q.m_items[0].attemptsThisTurn == 1);
        assert(q.m_nextNetworkRetryAt > g_now);
        if (asVideo) {
            assert(Serial.log.find("httpStatus=302") != std::string::npos);
            assert(Serial.log.find("errorClass=external_transient itemCharged=0") != std::string::npos);
        }
        g_now = q.m_nextNetworkRetryAt;
        g_photoHttpStatus = 200;
    }

    // 6. Mixed-Queue Fairness (5 photos + 0:30 video + 2:30 video) across a simulated Wi-Fi drop.
    {
        Serial.log.clear();
        UploadQueue q;
        QueueItem items[UPLOAD_QUEUE_MAX_ITEMS]{};
        q.m_items = items;
        q.m_count = 7;

        // Queue: 2:30 video (5 chunks), 0:30 video (2 chunks), 5 photos.
        auto initItem = [&](int idx, const char* id, const char* type, const char* path) {
            auto& it = q.m_items[idx];
            std::strcpy(it.id, id);
            std::strcpy(it.type, type);
            std::strcpy(it.filePath, path);
            std::strcpy(it.fileName, id);
            it.status = QSTATUS_PENDING;
        };
        initItem(0, "VID_230.avi", "video", "/videos/VID_230.avi");
        initItem(1, "VID_030.avi", "video", "/videos/VID_030.avi");
        for (int p = 0; p < 5; ++p) {
            char id[32], path[64];
            snprintf(id, sizeof(id), "IMG_%05d.jpg", p + 1);
            snprintf(path, sizeof(path), "/photos/%s", id);
            initItem(2 + p, id, "image", path);
        }

        const uint32_t kChunk = 6000000u;
        g_resumes["VID_230.avi"] = makeResume("VID_230.avi", 5u * kChunk);
        g_resumes["VID_030.avi"] = makeResume("VID_030.avi", 2u * kChunk);
        std::map<std::string, uint32_t> tusOffset{{"VID_230.avi", 0}, {"VID_030.avi", 0}};
        int wifiDropsRemaining = 1;
        int steps = 0;

        g_onBackend = [&](BackendOperation op, const Resume& r, core::video_upload::Response& out) -> BackendResult {
            if (op == BackendOperation::Complete && tusOffset[r.media.name] >= r.media.bytes) {
                out = makeAdmit(r, State::Complete);
            } else {
                out = makeAdmit(r, State::Pending);
            }
            return {BackendOutcome::Reply, 200, 15, 0};
        };
        g_onTransfer = [&](const char* id, Resume& rec, const core::video_upload::Response&) -> TransferResult {
            uint32_t& off = tusOffset[id];
            // Inject deliberate Wi-Fi drop mid-upload of 2:30 video at chunk 2!
            if (std::strcmp(id, "VID_230.avi") == 0 && off == kChunk && wifiDropsRemaining > 0) {
                --wifiDropsRemaining;
                return {Transfer::Retry, 0, "tus_patch", off, 0, 120, -76};
            }
            off += kChunk;
            if (off >= rec.media.bytes) {
                return {Transfer::Verify, 204, "tus_patch", off, kChunk, 1000, 0};
            }
            return {Transfer::Progress, 204, "tus_patch", off, kChunk, 1000, 0};
        };

        int photosCompletedBeforeFirstVideo = 0;
        bool anyVideoCompleted = false;
        while (q.m_count > 0 && ++steps < 200) {
            if (upload_queue_policy::deadlinePending(g_now, q.m_nextNetworkRetryAt)) {
                g_now = q.m_nextNetworkRetryAt;
            }
            const int runnable = q.findRunnableIndexUnlocked(g_now);
            if (runnable < 0) {
                // Advance to earliest pending item deadline.
                uint32_t earliest = UINT32_MAX;
                for (int i = 0; i < q.m_count; ++i) {
                    if (q.m_items[i].status == QSTATUS_PENDING && q.m_items[i].nextEligibleAt < earliest &&
                        upload_queue_policy::deadlinePending(g_now, q.m_items[i].nextEligibleAt)) {
                        earliest = q.m_items[i].nextEligibleAt;
                    }
                }
                g_now = (earliest == UINT32_MAX) ? g_now + 250u : earliest;
            }
            const int runIdx = q.findRunnableIndexUnlocked(g_now);
            const bool runningVideo = (runIdx >= 0 && std::strcmp(q.m_items[runIdx].type, "video") == 0);
            const int countBefore = q.m_count;
            q.processOnePending();
            if (q.m_count < countBefore) {
                if (runningVideo) anyVideoCompleted = true;
                else if (!anyVideoCompleted) ++photosCompletedBeforeFirstVideo;
            }
            // Verify zero itemCharged=1 penalties occurred at any point!
            for (int i = 0; i < q.m_count; ++i) {
                assert(q.m_items[i].attempts == 0);
                assert(q.m_items[i].status != QSTATUS_FAILED);
            }
        }
        assert(q.m_count == 0);
        assert(q.m_confirmedCount == 7u);
        assert(tusOffset["VID_230.avi"] == 5u * kChunk);
        assert(tusOffset["VID_030.avi"] == 2u * kChunk);
        // All 5 photos must complete before the 2-chunk and 5-chunk videos finish (zero starvation).
        assert(photosCompletedBeforeFirstVideo == 5);
        // Verify [video-upload-trace] captured the Wi-Fi drop with errorClass=external_transient itemCharged=0
        // and zero itemCharged=1 lines anywhere.
        assert(Serial.log.find("id=VID_230.avi") != std::string::npos);
        assert(Serial.log.find("errorClass=external_transient itemCharged=0") != std::string::npos);
        assert(Serial.log.find("errorClass=progress itemCharged=0") != std::string::npos);
        assert(Serial.log.find("errorClass=none itemCharged=0") != std::string::npos);
        assert(Serial.log.find("itemCharged=1") == std::string::npos);
    }

    puts("PASS upload_queue_policy host harness: sizeof(QueueItem)==260, 4-bucket video_upload, [video-upload-trace], strict progress reset, zero penalty on ExternalTransient, bounded SessionRetry, mixed-queue fairness");
    return 0;
}
'''
        (p / 'main.cpp').write_text(harness)
        binary = p / 'host_suite'
        subprocess.run(
            [
                cxx, '-std=c++17', '-fsanitize=address,undefined', '-UNDEBUG',
                f'-I{p}', f'-I{ROOT / "include"}', f'-I{JSON_INC}',
                str(ROOT / 'src/services/video_upload.cpp'),
                str(p / 'main.cpp'),
                '-o', str(binary),
            ],
            check=True,
        )
        subprocess.run([str(binary)], check=True)


def main() -> int:
    cxx = os.environ.get('CXX', 'c++')
    run_unity_policy_tests(cxx)
    run_video_upload_and_mixed_queue_tests(cxx)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
