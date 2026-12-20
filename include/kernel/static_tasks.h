#pragma once

/**
 * @file static_tasks.h
 * @brief Frozen 6-actor static .bss task stack specification (46 KiB total).
 *
 * Defines the fixed stack budget, core pinning, priorities, and static storage
 * template for the KamiOS 6-actor runtime. Instantiating StaticActorStorage is
 * deferred to Step 3 actor rollouts so this contract header adds 0 bytes of
 * static RAM on its own.
 *
 * Zero presentation, service, or app imports.
 */

#include <cstddef>
#include <cstdint>

#if defined(ESP_PLATFORM) || defined(ARDUINO)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

namespace kernel {
namespace tasks {

// ── Core pinning constants ───────────────────────────────────────────────────
static constexpr int8_t kCoreSvc = 0;  // Network, storage, realtime audio, cam_cap
static constexpr int8_t kCoreUi  = 1;  // UI display pipeline, sys_hw

// ── Priority levels (aligned with hal::tasks, <= 6 below ESP-IDF 19-24) ─────
static constexpr uint8_t kPrioBackground = 1;
static constexpr uint8_t kPrioService    = 2;
static constexpr uint8_t kPrioNetwork    = 4;
static constexpr uint8_t kPrioRealtime   = 5;
static constexpr uint8_t kPrioHardware   = 6;

// ── Frozen 6-actor stack sizes (exact 46 KiB = 47,104 B internal DRAM) ──────
static constexpr uint32_t kUiTaskStackBytes      = 12u * 1024u;  // Core 1
static constexpr uint32_t kNetTaskStackBytes     = 14u * 1024u;  // Core 0 (empirically raised +4 KiB for live TLS + widget-sync/custom_apps)
static constexpr uint32_t kStorageTaskStackBytes =  6u * 1024u;  // Core 0
static constexpr uint32_t kAudioRtTaskStackBytes =  6u * 1024u;  // Core 0
static constexpr uint32_t kSysHwTaskStackBytes   =  4u * 1024u;  // Core 1
static constexpr uint32_t kCamCapTaskStackBytes  =  4u * 1024u;  // Core 0

static constexpr uint32_t kTotalActorStackBytes =
    kUiTaskStackBytes + kNetTaskStackBytes + kStorageTaskStackBytes +
    kAudioRtTaskStackBytes + kSysHwTaskStackBytes + kCamCapTaskStackBytes;

static_assert(kTotalActorStackBytes == 46u * 1024u,
              "6-actor stack budget must equal 46 KiB");
static_assert(kTotalActorStackBytes == 47104u,
              "6-actor stack budget must equal 47,104 bytes");

// ── Actor identifiers ────────────────────────────────────────────────────────
enum class ActorId : uint8_t {
    Ui = 0,
    Net,
    Storage,
    AudioRt,
    SysHw,
    CamCap,
    _Count
};

static constexpr size_t kActorCount = static_cast<size_t>(ActorId::_Count);
static_assert(kActorCount == 6u, "KamiOS kernel defines exactly 6 actors");

// ── Actor specification table ────────────────────────────────────────────────
struct ActorSpec {
    const char* name;
    uint32_t    stackBytes;
    uint8_t     priority;
    int8_t      core;
};

static constexpr ActorSpec kActorSpecs[kActorCount] = {
    { "ui_task",       kUiTaskStackBytes,      kPrioRealtime, kCoreUi  },
    { "net_task",      kNetTaskStackBytes,     kPrioNetwork,  kCoreSvc },
    { "storage_task",  kStorageTaskStackBytes, kPrioService,  kCoreSvc },
    { "audio_rt_task", kAudioRtTaskStackBytes, kPrioRealtime, kCoreSvc },
    { "sys_hw_task",   kSysHwTaskStackBytes,   kPrioHardware, kCoreUi  },
    { "cam_cap_task",  kCamCapTaskStackBytes,  kPrioService,  kCoreSvc },
};

static_assert(sizeof(kActorSpecs) / sizeof(kActorSpecs[0]) == kActorCount,
              "kActorSpecs must contain exactly one entry per ActorId");
static_assert(kActorSpecs[0].stackBytes + kActorSpecs[1].stackBytes +
              kActorSpecs[2].stackBytes + kActorSpecs[3].stackBytes +
              kActorSpecs[4].stackBytes + kActorSpecs[5].stackBytes ==
                  kTotalActorStackBytes,
              "Sum of kActorSpecs stackBytes must equal 46 KiB");

constexpr const ActorSpec& actorSpec(ActorId id) {
    return kActorSpecs[static_cast<size_t>(id) < kActorCount
                           ? static_cast<size_t>(id)
                           : 0u];
}

static_assert(actorSpec(ActorId::Ui).core == kCoreUi,
              "ui_task must be pinned to kCoreUi (Core 1)");
static_assert(actorSpec(ActorId::SysHw).core == kCoreUi,
              "sys_hw_task must be pinned to kCoreUi (Core 1)");
static_assert(actorSpec(ActorId::Net).core == kCoreSvc,
              "net_task must be pinned to kCoreSvc (Core 0)");
static_assert(actorSpec(ActorId::Storage).core == kCoreSvc,
              "storage_task must be pinned to kCoreSvc (Core 0)");
static_assert(actorSpec(ActorId::AudioRt).core == kCoreSvc,
              "audio_rt_task must be pinned to kCoreSvc (Core 0)");
static_assert(actorSpec(ActorId::CamCap).core == kCoreSvc,
              "cam_cap_task must be pinned to kCoreSvc (Core 0)");
static_assert(actorSpec(ActorId::CamCap).priority == kPrioService,
              "cam_cap_task must run at kPrioService (P2)");

// ── Static .bss task storage template (instantiated per-actor in Step 3+) ───
template <uint32_t StackBytes>
struct StaticActorStorage {
    static_assert(StackBytes > 0u && (StackBytes % 16u) == 0u,
                  "Actor stack size must be a positive multiple of 16 bytes");

    static constexpr uint32_t kStackBytes = StackBytes;

#if defined(ESP_PLATFORM) || defined(ARDUINO)
    static constexpr uint32_t kStackDepth =
        static_cast<uint32_t>(StackBytes / sizeof(StackType_t));

    alignas(16) StackType_t stack[kStackDepth]{};
    StaticTask_t            tcb{};
    TaskHandle_t            handle = nullptr;

    TaskHandle_t create(const ActorSpec& spec, TaskFunction_t fn, void* arg = nullptr) {
        if (!fn || spec.stackBytes > StackBytes || handle != nullptr) {
            return nullptr;
        }
        const uint32_t depth =
            static_cast<uint32_t>(spec.stackBytes / sizeof(StackType_t));
        handle = xTaskCreateStaticPinnedToCore(
            fn, spec.name, depth, arg, spec.priority, stack, &tcb, spec.core);
        return handle;
    }
#else
    static constexpr uint32_t kStackDepth = StackBytes;

    alignas(16) uint8_t stack[StackBytes]{};
    void*               handle = nullptr;
#endif
};

}  // namespace tasks
}  // namespace kernel
