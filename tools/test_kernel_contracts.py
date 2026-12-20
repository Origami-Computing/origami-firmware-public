#!/usr/bin/env python3
"""Host C++ contract verification for the 5 frozen Step 2B kernel & UX headers.

Compiles and runs:
  1. Host C++17 strict (-Wall -Wextra -Werror) verification of all 5 headers:
     - 46 KiB (47,104 B) 6-actor static stack budget and core pinning
     - Trivially-copyable IPC payloads and SystemMode policy helpers
     - StaticQueue<T, Capacity> push/pushFront/pop/peek/overwrite/reset semantics
     - AtomicSnapshot<T> lock-free seqlock coherence under concurrent stress
     - IEyeRenderer (7 EyeModes, framebuffer + direct-band paths)
     - IReplyRenderer (4 ReplyKinds, measure/render/scroll)
  2. Simulated ESP32 FreeRTOS (-std=gnu++11 -DESP_PLATFORM=1) compile check
     of the FreeRTOS static-queue, portMUX_TYPE seqlock, and StaticActorStorage
     code paths.
  3. Positive cross-file parity verification confirming include/kernel/static_tasks.h
     and src/hal/hal_tasks.cpp agree on core, priority, and stackBytes for all
     6 actors (Ui, SysHw, Storage, Net, AudioRt, CamCap).
  4. Negative / adversarial compile-fail proof confirming synthetic core-pinning
     drift (CamCap mutated to kCoreUi in either HAL or header) fails compilation
     via static_assert.
  5. Static include-boundary verification confirming zero forbidden project
     dependencies across all 5 headers.
"""
from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import check_architecture_dependencies as dep_check  # noqa: E402


FROZEN_HEADERS = (
    Path("include/kernel/system_mode.h"),
    Path("include/kernel/ipc.h"),
    Path("include/kernel/static_tasks.h"),
    Path("include/ui/eye_renderer.h"),
    Path("include/ui/reply_renderer.h"),
)


def check_dependencies() -> None:
    graph = dep_check.include_graph(ROOT)
    for rel in FROZEN_HEADERS:
        if rel not in graph:
            raise AssertionError(f"Missing frozen header in include graph: {rel}")
        edges = graph[rel]
        if rel.parts[1] == "kernel":
            for edge in edges:
                if edge.target.parts[:2] != ("include", "kernel"):
                    raise AssertionError(
                        f"Forbidden non-kernel project include in {rel}: "
                        f"line {edge.line} -> {edge.target}"
                    )
        else:
            if edges:
                targets = ", ".join(str(e.target) for e in edges)
                raise AssertionError(
                    f"UI contract header {rel} must be self-contained, found: {targets}"
                )

    failures = dep_check.violations(graph)
    if failures:
        raise AssertionError(
            f"Architecture dependency violations detected: {len(failures)}"
        )


HOST_CPP_TEST = r'''
#include "kernel/system_mode.h"
#include "kernel/ipc.h"
#include "kernel/static_tasks.h"
#include "ui/eye_renderer.h"
#include "ui/reply_renderer.h"

#include <atomic>
#include <cassert>
#include <cstring>
#include <thread>
#include <type_traits>

// ── 1. Compile-time contract invariants ─────────────────────────────────────

static_assert(kernel::tasks::kUiTaskStackBytes      == 12u * 1024u, "ui_task = 12 KiB");
static_assert(kernel::tasks::kNetTaskStackBytes     == 14u * 1024u, "net_task = 14 KiB");
static_assert(kernel::tasks::kStorageTaskStackBytes ==  6u * 1024u, "storage_task = 6 KiB");
static_assert(kernel::tasks::kAudioRtTaskStackBytes ==  6u * 1024u, "audio_rt_task = 6 KiB");
static_assert(kernel::tasks::kSysHwTaskStackBytes   ==  4u * 1024u, "sys_hw_task = 4 KiB");
static_assert(kernel::tasks::kCamCapTaskStackBytes  ==  4u * 1024u, "cam_cap_task = 4 KiB");
static_assert(kernel::tasks::kTotalActorStackBytes  == 46u * 1024u, "Total = 46 KiB");
static_assert(kernel::tasks::kTotalActorStackBytes  == 47104u,      "Total = 47,104 B");
static_assert(kernel::tasks::kActorCount            == 6u,          "6 actors");

static_assert(kernel::tasks::actorSpec(kernel::tasks::ActorId::Ui).core      == 1, "UI on Core 1");
static_assert(kernel::tasks::actorSpec(kernel::tasks::ActorId::Net).core     == 0, "Net on Core 0");
static_assert(kernel::tasks::actorSpec(kernel::tasks::ActorId::Storage).core == 0, "Storage on Core 0");
static_assert(kernel::tasks::actorSpec(kernel::tasks::ActorId::AudioRt).core == 0, "AudioRt on Core 0");
static_assert(kernel::tasks::actorSpec(kernel::tasks::ActorId::SysHw).core      == 1, "SysHw on Core 1");
static_assert(kernel::tasks::actorSpec(kernel::tasks::ActorId::CamCap).core     == 0, "CamCap on Core 0");
static_assert(kernel::tasks::actorSpec(kernel::tasks::ActorId::CamCap).priority == 2u,
              "cam_cap_task runs at kPrioService == 2");
static_assert(kernel::tasks::actorSpec(kernel::tasks::ActorId::SysHw).priority >
              kernel::tasks::actorSpec(kernel::tasks::ActorId::Ui).priority,
              "sys_hw_task must preempt ui_task so 8 ms button polling is never starved");
static_assert(kernel::tasks::actorSpec(kernel::tasks::ActorId::SysHw).priority == 6u,
              "sys_hw_task runs at kPrioHardware == 6 (below ESP-IDF 19-24)");

static_assert(alignof(kernel::tasks::StaticActorStorage<kernel::tasks::kUiTaskStackBytes>) >= 16u,
              "Actor stack storage must be 16-byte aligned");
static_assert(kernel::tasks::StaticActorStorage<kernel::tasks::kUiTaskStackBytes>::kStackBytes == 12288u,
              "StaticActorStorage preserves stack byte size");

static_assert(kernel::kSystemModeCount == 10u, "10 system modes");
static_assert(ui::kEyeModeCount        ==  7u, "7 eye modes");
static_assert(ui::kReplyKindCount      ==  4u, "4 reply kinds");

static_assert(std::is_trivially_copyable<kernel::ModeSnapshot>::value,   "ModeSnapshot POD");
static_assert(std::is_trivially_copyable<kernel::SysHwEvent>::value,     "SysHwEvent POD");
static_assert(std::is_trivially_copyable<kernel::SysHwCommand>::value,   "SysHwCommand POD");
static_assert(std::is_trivially_copyable<kernel::StorageRequest>::value, "StorageRequest POD");
static_assert(std::is_trivially_copyable<kernel::StorageResult>::value,  "StorageResult POD");
static_assert(std::is_trivially_copyable<kernel::NetCommand>::value,     "NetCommand POD");
static_assert(std::is_trivially_copyable<kernel::NetSnapshot>::value,    "NetSnapshot POD");
static_assert(std::is_trivially_copyable<kernel::UiNotification>::value, "UiNotification POD");
static_assert(std::is_trivially_copyable<ui::EyeRenderState>::value,     "EyeRenderState POD");
static_assert(std::is_trivially_copyable<ui::ReplyModel>::value,         "ReplyModel POD");

static_assert(std::is_same<decltype(&ui::setEyeRenderer), void (*)(ui::IEyeRenderer*)>::value,
              "setEyeRenderer signature");
static_assert(std::is_same<decltype(&ui::eyeRenderer), ui::IEyeRenderer* (*)()>::value,
              "eyeRenderer signature");
static_assert(std::is_same<decltype(&ui::setReplyRenderer), void (*)(ui::IReplyRenderer*)>::value,
              "setReplyRenderer signature");
static_assert(std::is_same<decltype(&ui::replyRenderer), ui::IReplyRenderer* (*)()>::value,
              "replyRenderer signature");

// Test-local registry definitions (real ownership lives in Step 5A / Step 5B).
namespace ui {
namespace {
IEyeRenderer*   g_testEyeRenderer   = nullptr;
IReplyRenderer* g_testReplyRenderer = nullptr;
}  // namespace
void setEyeRenderer(IEyeRenderer* r) { g_testEyeRenderer = r; }
IEyeRenderer* eyeRenderer() { return g_testEyeRenderer; }
void setReplyRenderer(IReplyRenderer* r) { g_testReplyRenderer = r; }
IReplyRenderer* replyRenderer() { return g_testReplyRenderer; }
}  // namespace ui

namespace {

void testSystemMode() {
    using kernel::SystemMode;
    const SystemMode allModes[kernel::kSystemModeCount] = {
        SystemMode::Boot,
        SystemMode::Onboarding,
        SystemMode::Home,
        SystemMode::AppActive,
        SystemMode::VoicePtt,
        SystemMode::CameraActive,
        SystemMode::AudioPlayback,
        SystemMode::Ota,
        SystemMode::Sleep,
        SystemMode::Shipping,
    };
    for (SystemMode m : allModes) {
        assert(kernel::modeName(m) != nullptr);
        assert(std::strcmp(kernel::modeName(m), "Unknown") != 0);
    }

    assert(!kernel::allowsBackgroundNet(SystemMode::Boot));
    assert(!kernel::allowsBackgroundNet(SystemMode::Onboarding));
    assert(kernel::allowsBackgroundNet(SystemMode::Home));
    assert(kernel::allowsBackgroundNet(SystemMode::AppActive));
    assert(!kernel::allowsBackgroundNet(SystemMode::VoicePtt));
    assert(!kernel::allowsBackgroundNet(SystemMode::CameraActive));
    assert(!kernel::allowsBackgroundNet(SystemMode::AudioPlayback));
    assert(!kernel::allowsBackgroundNet(SystemMode::Ota));
    assert(!kernel::allowsBackgroundNet(SystemMode::Sleep));
    assert(!kernel::allowsBackgroundNet(SystemMode::Shipping));

    assert(kernel::allowsCamera(SystemMode::CameraActive));
    assert(kernel::allowsCamera(SystemMode::Onboarding));
    assert(!kernel::allowsCamera(SystemMode::Home));
    assert(!kernel::allowsCamera(SystemMode::VoicePtt));
    assert(!kernel::allowsCamera(SystemMode::Sleep));

    assert(kernel::allowsAudioTx(SystemMode::Boot));
    assert(kernel::allowsAudioTx(SystemMode::Onboarding));
    assert(kernel::allowsAudioTx(SystemMode::Home));
    assert(kernel::allowsAudioTx(SystemMode::AppActive));
    assert(kernel::allowsAudioTx(SystemMode::VoicePtt));
    assert(kernel::allowsAudioTx(SystemMode::AudioPlayback));
    assert(!kernel::allowsAudioTx(SystemMode::CameraActive));
    assert(!kernel::allowsAudioTx(SystemMode::Ota));
    assert(!kernel::allowsAudioTx(SystemMode::Sleep));
    assert(!kernel::allowsAudioTx(SystemMode::Shipping));
}

void testStaticQueueSemantics() {
    // Capacity = 1 mailbox overwrite semantics.
    kernel::StaticQueue<kernel::SysHwEvent, 1> singleQ;
    assert(singleQ.init());
    assert(singleQ.empty());
    assert(!singleQ.full());
    assert(singleQ.capacity() == 1u);

    kernel::SysHwEvent e1{};
    e1.kind = kernel::SysHwEventKind::BatteryTelemetry;
    e1.batteryPercent = 82;
    e1.seq = 1;
    assert(singleQ.push(e1));
    assert(singleQ.full());
    assert(!singleQ.push(e1));

    kernel::SysHwEvent e2{};
    e2.kind = kernel::SysHwEventKind::BatteryTelemetry;
    e2.batteryPercent = 81;
    e2.seq = 2;
    assert(singleQ.overwrite(e2));
    assert(singleQ.count() == 1u);

    kernel::SysHwEvent out{};
    assert(singleQ.peek(out));
    assert(out.batteryPercent == 81 && out.seq == 2);
    assert(singleQ.pop(out));
    assert(out.batteryPercent == 81 && out.seq == 2);
    assert(singleQ.empty());
    assert(!singleQ.pop(out));

    // Capacity = 4 FIFO, priority pushFront (Voice PTT), overwrite, and wrap-around.
    kernel::StaticQueue<kernel::NetCommand, 4> netQ;
    assert(netQ.init());
    for (uint32_t i = 1; i <= 4; ++i) {
        kernel::NetCommand cmd{};
        cmd.kind = kernel::NetCommandKind::OutboxFlushChat;
        cmd.priority = kernel::NetPriority::Background;
        cmd.requestId = i;
        assert(netQ.push(cmd));
    }
    assert(netQ.full());
    assert(netQ.spacesAvailable() == 0u);

    kernel::NetCommand extra{};
    extra.kind = kernel::NetCommandKind::Heartbeat;
    extra.requestId = 5;
    assert(!netQ.push(extra));
    assert(netQ.overwrite(extra));  // Drops id=1, keeps 2,3,4,5.
    assert(netQ.count() == 4u);

    kernel::NetCommand popped{};
    assert(netQ.pop(popped) && popped.requestId == 2);

    // Priority Voice PTT jumps to front ahead of 3,4,5.
    kernel::NetCommand ptt{};
    ptt.kind = kernel::NetCommandKind::VoicePttBegin;
    ptt.priority = kernel::NetPriority::VoicePtt;
    ptt.requestId = 99;
    assert(netQ.pushFront(ptt));
    assert(netQ.full());

    assert(netQ.pop(popped) && popped.requestId == 99 &&
           popped.kind == kernel::NetCommandKind::VoicePttBegin);
    assert(netQ.pop(popped) && popped.requestId == 3);
    assert(netQ.pop(popped) && popped.requestId == 4);
    assert(netQ.pop(popped) && popped.requestId == 5);
    assert(netQ.empty());

    // Reset semantics.
    assert(netQ.push(ptt));
    assert(netQ.count() == 1u);
    netQ.reset();
    assert(netQ.empty());

    // Exercise StorageRequest / StorageResult / UiNotification queues.
    kernel::StaticQueue<kernel::StorageRequest, 2> stReqQ;
    kernel::StorageRequest req{};
    req.op = kernel::StorageOp::AviChunkWrite;
    req.length = kernel::kAviPacedChunkBytes;
    req.requestId = 42;
    assert(stReqQ.push(req));
    kernel::StorageRequest reqOut{};
    assert(stReqQ.pop(reqOut) && reqOut.length == 4096u && reqOut.requestId == 42u);

    kernel::StaticQueue<kernel::UiNotification, 2> uiQ;
    kernel::UiNotification note{};
    note.kind = kernel::UiNotificationKind::VoiceReplyReady;
    note.sourceActor = static_cast<uint8_t>(kernel::tasks::ActorId::Net);
    note.value = 7;
    assert(uiQ.push(note));
    kernel::UiNotification noteOut{};
    assert(uiQ.pop(noteOut) && noteOut.value == 7u);
}

void testAtomicSnapshotCoherence() {
    kernel::AtomicSnapshot<kernel::NetSnapshot> netSnap;
    assert(!netSnap.hasValue());
    assert(netSnap.sequence() == 0u);

    kernel::NetSnapshot v1{};
    v1.wifi = kernel::WifiState::Connected;
    v1.ws = kernel::WsState::Ready;
    v1.rssiDbm = -54;
    v1.seq = 1;
    netSnap.publish(v1);
    assert(netSnap.hasValue());
    assert(netSnap.sequence() == 2u);

    uint32_t lastSeq = 0u;
    kernel::NetSnapshot readOut{};
    assert(netSnap.readIfChanged(lastSeq, readOut));
    assert(lastSeq == 2u);
    assert(readOut.wifi == kernel::WifiState::Connected);
    assert(readOut.ws == kernel::WsState::Ready);
    assert(readOut.rssiDbm == -54);
    assert(!netSnap.readIfChanged(lastSeq, readOut));

    // Concurrent seqlock coherence stress test.
    struct CoherencePayload {
        uint32_t a = 0;
        uint32_t b = 0;
        uint32_t c = 0;
        uint32_t d = 0;
    };
    kernel::AtomicSnapshot<CoherencePayload> snap;
    std::atomic<bool> done{false};
    constexpr uint32_t kIterations = 25000u;

    std::thread writer([&] {
        for (uint32_t i = 1; i <= kIterations; ++i) {
            CoherencePayload p{i, i * 3u, i ^ 0xA5A5A5A5u, ~i};
            snap.publish(p);
        }
        done.store(true, std::memory_order_release);
    });

    uint32_t prevA = 0u;
    uint32_t reads = 0u;
    while (!done.load(std::memory_order_acquire)) {
        const CoherencePayload p = snap.load();
        if (p.a != 0u) {
            assert(p.b == p.a * 3u);
            assert(p.c == (p.a ^ 0xA5A5A5A5u));
            assert(p.d == ~p.a);
            assert(p.a >= prevA);
            prevA = p.a;
            ++reads;
        }
    }
    writer.join();
    const CoherencePayload finalVal = snap.load();
    assert(finalVal.a == kIterations);
    assert(finalVal.b == kIterations * 3u);
    assert(finalVal.c == (kIterations ^ 0xA5A5A5A5u));
    assert(finalVal.d == ~kIterations);
    assert(snap.sequence() == kIterations * 2u);
    (void)reads;
}

class MockEyeRenderer final : public ui::IEyeRenderer {
public:
    void enterMode(ui::EyeMode mode) override {
        lastMode = mode;
        ++enterCount;
    }
    void update(const ui::EyeRenderState& state, uint32_t dtMs) override {
        lastMode = state.mode;
        accumulatedMs += dtMs;
    }
    bool render(const ui::EyeRenderState& state) override {
        lastPath = state.renderPath;
        ++renderCount;
        return state.screenW > 0 && state.screenH > 0;
    }
    const char* name() const override { return "mock_eye_renderer"; }

    ui::EyeMode       lastMode      = ui::EyeMode::Boot;
    ui::EyeRenderPath lastPath      = ui::EyeRenderPath::Framebuffer;
    uint32_t          enterCount    = 0;
    uint32_t          renderCount   = 0;
    uint32_t          accumulatedMs = 0;
};

class MockReplyRenderer final : public ui::IReplyRenderer {
public:
    int16_t measureHeight(const ui::ReplyModel& model, int16_t maxWidth) const override {
        if (maxWidth <= 0 || !model.bodyText) return 0;
        return model.kind == ui::ReplyKind::InlineLuaArtifactCard ? 120 : 64;
    }
    bool render(const ui::ReplyModel& model,
                int16_t /*x*/, int16_t /*y*/, int16_t w, int16_t h) override {
        lastKind = model.kind;
        ++renderCount;
        return w > 0 && h > 0;
    }
    bool handleScroll(int16_t delta) override {
        const int16_t next = static_cast<int16_t>(scrollPos + delta);
        const int16_t clamped = next < 0 ? 0 : (next > 100 ? 100 : next);
        if (clamped == scrollPos) return false;
        scrollPos = clamped;
        return true;
    }
    const char* name() const override { return "mock_reply_renderer"; }

    ui::ReplyKind lastKind    = ui::ReplyKind::Answer;
    int16_t       scrollPos   = 0;
    uint32_t      renderCount = 0;
};

void testUiContracts() {
    MockEyeRenderer mockEye;
    ui::setEyeRenderer(&mockEye);
    assert(ui::eyeRenderer() == &mockEye);
    assert(std::strcmp(ui::eyeRenderer()->name(), "mock_eye_renderer") == 0);

    const ui::EyeMode allEyeModes[ui::kEyeModeCount] = {
        ui::EyeMode::Boot,
        ui::EyeMode::Sleep,
        ui::EyeMode::Leap,
        ui::EyeMode::Home,
        ui::EyeMode::Agent,
        ui::EyeMode::Avatar,
        ui::EyeMode::Alarms,
    };
    for (uint8_t i = 0; i < ui::kEyeModeCount; ++i) {
        const ui::EyeMode mode = allEyeModes[i];
        assert(std::strcmp(ui::eyeModeName(mode), "Unknown") != 0);
        ui::EyeRenderState st{};
        st.mode = mode;
        st.renderPath = (i % 2 == 0) ? ui::EyeRenderPath::DirectBand
                                     : ui::EyeRenderPath::Framebuffer;
        mockEye.enterMode(mode);
        mockEye.update(st, 16u);
        assert(mockEye.render(st));
    }
    assert(mockEye.enterCount == 7u);
    assert(mockEye.renderCount == 7u);
    assert(mockEye.accumulatedMs == 7u * 16u);
    ui::setEyeRenderer(nullptr);
    assert(ui::eyeRenderer() == nullptr);

    MockReplyRenderer mockReply;
    ui::setReplyRenderer(&mockReply);
    assert(ui::replyRenderer() == &mockReply);

    const ui::ReplyKind allReplyKinds[ui::kReplyKindCount] = {
        ui::ReplyKind::Answer,
        ui::ReplyKind::Streaming,
        ui::ReplyKind::Document,
        ui::ReplyKind::InlineLuaArtifactCard,
    };
    for (ui::ReplyKind kind : allReplyKinds) {
        assert(std::strcmp(ui::replyKindName(kind), "Unknown") != 0);
        ui::ReplyModel m{};
        m.kind = kind;
        m.title = "Kami";
        m.bodyText = "Hello from frozen contract";
        m.streamingActive = (kind == ui::ReplyKind::Streaming);
        if (kind == ui::ReplyKind::InlineLuaArtifactCard) {
            m.artifactId = 101;
            m.luaPayload = "return {}";
            m.luaPayloadBytes = 9;
        }
        assert(mockReply.measureHeight(m, 232) > 0);
        assert(mockReply.render(m, 24, 84, 232, 120));
    }
    assert(mockReply.renderCount == 4u);
    assert(mockReply.handleScroll(12));
    assert(mockReply.scrollPos == 12);
    assert(!mockReply.handleScroll(-20) || mockReply.scrollPos == 0);
    assert(!mockReply.handleScroll(-5));
    ui::setReplyRenderer(nullptr);
    assert(ui::replyRenderer() == nullptr);
}

}  // namespace

int main() {
    testSystemMode();
    testStaticQueueSemantics();
    testAtomicSnapshotCoherence();
    testUiContracts();
    return 0;
}
'''


FREERTOS_SIM_TEST = r'''
#include "kernel/system_mode.h"
#include "kernel/ipc.h"
#include "kernel/static_tasks.h"
#include "ui/eye_renderer.h"
#include "ui/reply_renderer.h"

#include <cassert>

static void dummyActorFn(void*) {}

int main() {
    kernel::StaticQueue<kernel::SysHwCommand, 2> cmdQ;
    assert(cmdQ.init());
    assert(cmdQ.ready());
    kernel::SysHwCommand cmd{};
    cmd.kind = kernel::SysHwCommandKind::HapticPulse;
    cmd.durationMs = 40;
    assert(cmdQ.push(cmd));
    assert(cmdQ.pushFront(cmd));
    assert(cmdQ.overwrite(cmd));
    kernel::SysHwCommand out{};
    assert(cmdQ.pop(out));

    kernel::StaticQueue<kernel::ModeSnapshot, 1> modeQ;
    assert(modeQ.init());
    kernel::ModeSnapshot ms{};
    ms.mode = kernel::SystemMode::VoicePtt;
    assert(modeQ.overwrite(ms));

    kernel::AtomicSnapshot<kernel::ModeSnapshot> snap;
    snap.publish(ms);
    assert(snap.load().mode == kernel::SystemMode::VoicePtt);

    kernel::tasks::StaticActorStorage<kernel::tasks::kSysHwTaskStackBytes> sysHwStorage;
    auto handle = sysHwStorage.create(
        kernel::tasks::actorSpec(kernel::tasks::ActorId::SysHw), dummyActorFn, nullptr);
    assert(handle != nullptr);
    return 0;
}
'''


def _strip_cpp_line_comments(text: str) -> str:
    return re.sub(r"//[^\n]*", "", text)


def _parse_hal_task_constants() -> dict[str, int]:
    header = _strip_cpp_line_comments((ROOT / "include/hal/hal_tasks.h").read_text(encoding="utf-8"))
    constants: dict[str, int] = {}
    for match in re.finditer(
        r"static\s+constexpr\s+(?:UBaseType_t|BaseType_t|int8_t|uint8_t)\s+"
        r"((?:PRIO|CORE)_[A-Z_]+)\s*=\s*(-?\d+)\s*;",
        header,
    ):
        constants[match.group(1)] = int(match.group(2))
    required = {
        "CORE_UI",
        "CORE_SVC",
        "PRIO_BACKGROUND",
        "PRIO_SERVICE",
        "PRIO_NETWORK",
        "PRIO_REALTIME",
        "PRIO_HARDWARE",
    }
    missing = required - set(constants)
    if missing:
        raise AssertionError(f"Missing HAL task constants in include/hal/hal_tasks.h: {sorted(missing)}")
    return constants


def _parse_hal_kspecs() -> dict[str, tuple[str, str, str]]:
    source = _strip_cpp_line_comments((ROOT / "src/hal/hal_tasks.cpp").read_text(encoding="utf-8"))
    block_match = re.search(
        r"static\s+constexpr\s+Spec\s+kSpecs\s*\[\s*\]\s*=\s*\{(.*?)\}\s*;",
        source,
        flags=re.S,
    )
    if not block_match:
        raise AssertionError("Unable to locate kSpecs[] table in src/hal/hal_tasks.cpp")

    rows: dict[str, tuple[str, str, str]] = {}
    for row_match in re.finditer(r"\{([^{}]+)\}", block_match.group(1)):
        parts = [p.strip() for p in row_match.group(1).split(",")]
        if len(parts) != 4:
            continue
        name_match = re.fullmatch(r'"([^"]+)"', parts[0])
        if not name_match:
            continue
        rows[name_match.group(1)] = (parts[1], parts[2], parts[3])
    return rows


def run_hal_parity_proof(cxx: str, temp: Path) -> None:
    """Positive proof: static_tasks.h and hal_tasks.cpp agree on core, priority,
    and stackBytes for all 6 frozen kernel actors."""
    constants = _parse_hal_task_constants()
    hal_specs = _parse_hal_kspecs()

    actor_to_hal_rows = (
        ("Ui", ("ui_task",)),
        ("SysHw", ("sys_hw_task",)),
        ("Storage", ("storage_task",)),
        ("Net", ("net_task",)),
        ("AudioRt", ("mp3_play", "wav_play", "camera_audio")),
        ("CamCap", ("video_capture",)),
    )

    lines = [
        '#include "kernel/static_tasks.h"',
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        "// Constants parsed verbatim from include/hal/hal_tasks.h",
    ]
    for name, value in sorted(constants.items()):
        ctype = "int8_t" if name.startswith("CORE_") else "uint8_t"
        lines.append(f"static constexpr {ctype} {name} = {value};")
    lines.extend([
        "static constexpr size_t kAudioRtStackBytes = kernel::tasks::kAudioRtTaskStackBytes;",
        "static constexpr size_t kCamCapStackBytes  = kernel::tasks::kCamCapTaskStackBytes;",
        "",
        "// Verify HAL core & priority constants match kernel/static_tasks.h",
        'static_assert(CORE_UI == kernel::tasks::kCoreUi, "CORE_UI mismatch");',
        'static_assert(CORE_SVC == kernel::tasks::kCoreSvc, "CORE_SVC mismatch");',
        'static_assert(PRIO_BACKGROUND == kernel::tasks::kPrioBackground, "PRIO_BACKGROUND mismatch");',
        'static_assert(PRIO_SERVICE == kernel::tasks::kPrioService, "PRIO_SERVICE mismatch");',
        'static_assert(PRIO_NETWORK == kernel::tasks::kPrioNetwork, "PRIO_NETWORK mismatch");',
        'static_assert(PRIO_REALTIME == kernel::tasks::kPrioRealtime, "PRIO_REALTIME mismatch");',
        'static_assert(PRIO_HARDWARE == kernel::tasks::kPrioHardware, "PRIO_HARDWARE mismatch");',
        "",
        "// Compile-time parity checks parsed verbatim from src/hal/hal_tasks.cpp kSpecs[]",
    ])

    checked_rows = 0
    for actor_id, task_names in actor_to_hal_rows:
        for task_name in task_names:
            if task_name not in hal_specs:
                raise AssertionError(
                    f"Missing '{task_name}' (ActorId::{actor_id}) in src/hal/hal_tasks.cpp kSpecs[]"
                )
            core_expr, prio_expr, stack_expr = hal_specs[task_name]
            spec_ref = f"kernel::tasks::actorSpec(kernel::tasks::ActorId::{actor_id})"
            lines.append(
                f'static_assert(static_cast<int8_t>({core_expr}) == {spec_ref}.core, '
                f'"HAL {task_name} core mismatch vs ActorId::{actor_id}");'
            )
            lines.append(
                f'static_assert(static_cast<uint8_t>({prio_expr}) == {spec_ref}.priority, '
                f'"HAL {task_name} priority mismatch vs ActorId::{actor_id}");'
            )
            lines.append(
                f'static_assert(static_cast<uint32_t>({stack_expr}) == {spec_ref}.stackBytes, '
                f'"HAL {task_name} stackBytes mismatch vs ActorId::{actor_id}");'
            )
            checked_rows += 1

    if checked_rows != 8:
        raise AssertionError(f"Expected 8 HAL actor rows across 6 actors, checked {checked_rows}")

    lines.append(
        "int main() { (void)kAudioRtStackBytes; (void)kCamCapStackBytes; return 0; }"
    )
    parity_src = temp / "test_hal_parity.cpp"
    parity_src.write_text("\n".join(lines) + "\n", encoding="utf-8")

    for std_flag in ("-std=c++17", "-std=gnu++11"):
        subprocess.run(
            [
                cxx,
                std_flag,
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsyntax-only",
                f"-I{ROOT / 'include'}",
                str(parity_src),
            ],
            check=True,
        )


def run_negative_drift_proofs(cxx: str, temp: Path) -> None:
    """Negative / adversarial proof: synthetic core-pinning drift for CamCap
    (either on the HAL side or inside static_tasks.h) MUST fail compilation."""
    # 1. HAL-side drift: synthetic HAL claims kCoreUi while actorSpec(CamCap) locks kCoreSvc.
    hal_drift_src = temp / "test_neg_camcap_hal_drift.cpp"
    hal_drift_src.write_text(
        '#include "kernel/static_tasks.h"\n'
        "\n"
        "static constexpr int8_t hal_core = kernel::tasks::kCoreUi;\n"
        "static_assert(hal_core == kernel::tasks::actorSpec(kernel::tasks::ActorId::CamCap).core,\n"
        '              "HAL video_capture core must match ActorId::CamCap");\n'
        "\n"
        "int main() { return 0; }\n",
        encoding="utf-8",
    )
    proc_hal = subprocess.run(
        [
            cxx,
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsyntax-only",
            f"-I{ROOT / 'include'}",
            str(hal_drift_src),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc_hal.returncode == 0:
        raise AssertionError(
            "Adversarial HAL CamCap core-drift test unexpectedly compiled! "
            "Expected static_assert failure."
        )
    if "static_assert" not in proc_hal.stderr and "HAL video_capture core" not in proc_hal.stderr:
        raise AssertionError(
            f"Adversarial HAL CamCap drift failed for unexpected reason:\n{proc_hal.stderr}"
        )

    # 2. Header-side drift: mutating cam_cap_task to kCoreUi in static_tasks.h itself
    #    must trip static_tasks.h's internal static_assert.
    orig_header = (ROOT / "include/kernel/static_tasks.h").read_text(encoding="utf-8")
    mutated_header, count = re.subn(
        r'(\{\s*"cam_cap_task"\s*,\s*kCamCapTaskStackBytes\s*,\s*kPrioService\s*,\s*)kCoreSvc(\s*\})',
        r"\1kCoreUi\2",
        orig_header,
        count=1,
    )
    if count != 1:
        raise AssertionError("Failed to inject synthetic kCoreUi drift into static_tasks.h copy")

    mutated_inc = temp / "mutated_include"
    (mutated_inc / "kernel").mkdir(parents=True, exist_ok=True)
    (mutated_inc / "kernel" / "static_tasks.h").write_text(mutated_header, encoding="utf-8")

    hdr_drift_src = temp / "test_neg_camcap_header_drift.cpp"
    hdr_drift_src.write_text(
        '#include "kernel/static_tasks.h"\n'
        "int main() { return 0; }\n",
        encoding="utf-8",
    )
    proc_hdr = subprocess.run(
        [
            cxx,
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsyntax-only",
            f"-I{mutated_inc}",
            str(hdr_drift_src),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc_hdr.returncode == 0:
        raise AssertionError(
            "Adversarial static_tasks.h CamCap core-drift test unexpectedly compiled! "
            "Expected static_assert failure."
        )
    if "cam_cap_task must be pinned to kCoreSvc" not in proc_hdr.stderr and "static_assert" not in proc_hdr.stderr:
        raise AssertionError(
            f"Adversarial header CamCap drift failed for unexpected reason:\n{proc_hdr.stderr}"
        )


def run_host_tests() -> None:
    cxx = shutil.which("c++") or "c++"
    with tempfile.TemporaryDirectory() as directory:
        temp = Path(directory)

        # 1. Host C++17 build & execution
        host_src = temp / "test_host.cpp"
        host_bin = temp / "test_host"
        host_src.write_text(HOST_CPP_TEST, encoding="utf-8")
        subprocess.run(
            [
                cxx,
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pthread",
                f"-I{ROOT / 'include'}",
                str(host_src),
                "-o",
                str(host_bin),
            ],
            check=True,
        )
        subprocess.run([str(host_bin)], check=True)

        # 2. Positive cross-file parity proof (static_tasks.h <-> hal_tasks.cpp for all 6 actors)
        run_hal_parity_proof(cxx, temp)

        # 3. Negative / adversarial compile-fail drift proofs (HAL side + header side)
        run_negative_drift_proofs(cxx, temp)

        # 2. Simulated ESP32 FreeRTOS gnu++11 build & execution
        stubs = temp / "stubs"
        (stubs / "freertos").mkdir(parents=True, exist_ok=True)
        (stubs / "freertos" / "FreeRTOS.h").write_text(
            "#pragma once\n"
            "#include <cstdint>\n"
            "#include <cstddef>\n"
            "using BaseType_t = int;\n"
            "using UBaseType_t = unsigned int;\n"
            "using TickType_t = uint32_t;\n"
            "using StackType_t = uint8_t;\n"
            "struct StaticQueue_t { uint8_t dummy[16]; };\n"
            "struct StaticTask_t { uint8_t dummy[16]; };\n"
            "#define pdTRUE 1\n"
            "#define pdFALSE 0\n"
            "#define pdMS_TO_TICKS(ms) (ms)\n",
            encoding="utf-8",
        )
        (stubs / "freertos" / "portmacro.h").write_text(
            "#pragma once\n"
            "#include <mutex>\n"
            "using portMUX_TYPE = std::mutex;\n"
            "#define portMUX_INITIALIZER_UNLOCKED {}\n"
            "#define portENTER_CRITICAL(p) (p)->lock()\n"
            "#define portEXIT_CRITICAL(p) (p)->unlock()\n",
            encoding="utf-8",
        )
        (stubs / "freertos" / "queue.h").write_text(
            "#pragma once\n"
            "#include <freertos/FreeRTOS.h>\n"
            "#include <cstring>\n"
            "struct FakeQueue { size_t cap; size_t sz; uint8_t* buf; size_t count; };\n"
            "using QueueHandle_t = FakeQueue*;\n"
            "inline QueueHandle_t xQueueCreateStatic(UBaseType_t len, UBaseType_t sz, uint8_t* buf, StaticQueue_t*) {\n"
            "  static FakeQueue pool[8]; static size_t idx = 0;\n"
            "  FakeQueue& q = pool[idx++ % 8]; q = {len, sz, buf, 0}; return &q;\n"
            "}\n"
            "inline BaseType_t xQueueSend(QueueHandle_t q, const void* item, TickType_t) {\n"
            "  if (!q || q->count >= q->cap) return pdFALSE;\n"
            "  std::memcpy(q->buf + q->count * q->sz, item, q->sz); ++q->count; return pdTRUE;\n"
            "}\n"
            "inline BaseType_t xQueueSendToFront(QueueHandle_t q, const void* item, TickType_t) {\n"
            "  if (!q || q->count >= q->cap) return pdFALSE;\n"
            "  std::memmove(q->buf + q->sz, q->buf, q->count * q->sz);\n"
            "  std::memcpy(q->buf, item, q->sz); ++q->count; return pdTRUE;\n"
            "}\n"
            "inline BaseType_t xQueueSendFromISR(QueueHandle_t q, const void* item, BaseType_t*) { return xQueueSend(q, item, 0); }\n"
            "inline BaseType_t xQueueOverwrite(QueueHandle_t q, const void* item) {\n"
            "  if (!q || q->cap != 1) return pdFALSE;\n"
            "  std::memcpy(q->buf, item, q->sz); q->count = 1; return pdTRUE;\n"
            "}\n"
            "inline BaseType_t xQueueReceive(QueueHandle_t q, void* out, TickType_t) {\n"
            "  if (!q || q->count == 0) return pdFALSE;\n"
            "  std::memcpy(out, q->buf, q->sz);\n"
            "  if (q->count > 1) std::memmove(q->buf, q->buf + q->sz, (q->count - 1) * q->sz);\n"
            "  --q->count; return pdTRUE;\n"
            "}\n"
            "inline BaseType_t xQueuePeek(QueueHandle_t q, void* out, TickType_t) {\n"
            "  if (!q || q->count == 0) return pdFALSE;\n"
            "  std::memcpy(out, q->buf, q->sz); return pdTRUE;\n"
            "}\n"
            "inline UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q) { return q ? (UBaseType_t)q->count : 0; }\n"
            "inline UBaseType_t uxQueueSpacesAvailable(QueueHandle_t q) { return q ? (UBaseType_t)(q->cap - q->count) : 0; }\n"
            "inline BaseType_t xQueueReset(QueueHandle_t q) { if (q) q->count = 0; return pdTRUE; }\n",
            encoding="utf-8",
        )
        (stubs / "freertos" / "task.h").write_text(
            "#pragma once\n"
            "#include <freertos/FreeRTOS.h>\n"
            "using TaskHandle_t = void*;\n"
            "using TaskFunction_t = void (*)(void*);\n"
            "inline TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t, const char*, uint32_t, void*, UBaseType_t, StackType_t*, StaticTask_t* tcb, BaseType_t) {\n"
            "  return static_cast<TaskHandle_t>(tcb);\n"
            "}\n",
            encoding="utf-8",
        )

        esp_src = temp / "test_esp_sim.cpp"
        esp_bin = temp / "test_esp_sim"
        esp_src.write_text(FREERTOS_SIM_TEST, encoding="utf-8")
        subprocess.run(
            [
                cxx,
                "-std=gnu++11",
                "-DESP_PLATFORM=1",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pthread",
                f"-I{stubs}",
                f"-I{ROOT / 'include'}",
                str(esp_src),
                "-o",
                str(esp_bin),
            ],
            check=True,
        )
        subprocess.run([str(esp_bin)], check=True)


def main() -> int:
    check_dependencies()
    run_host_tests()
    print(
        "PASS kernel & UX frozen contract headers: 46 KiB 6-actor stack budget "
        "(CamCap Core 0 P2), static_tasks.h <-> hal_tasks.cpp 6-actor parity, "
        "negative compile-fail core-drift proofs (HAL + header), "
        "trivially-copyable IPC payloads, StaticQueue & AtomicSnapshot seqlock "
        "(host C++17 + simulated FreeRTOS gnu++11), 7 EyeModes, 4 ReplyKinds, "
        "zero forbidden dependencies"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
