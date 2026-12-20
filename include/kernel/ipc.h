#pragma once

/**
 * @file ipc.h
 * @brief Frozen typed IPC primitives and 6-actor message payloads.
 *
 * Provides static-storage FreeRTOS queues (ring buffer on host), lock-free
 * seqlock snapshots for O(1) non-blocking UI reads, and trivially-copyable
 * message structs for the 6 KamiOS actors.
 *
 * Compile-safe on both ESP32-S3 FreeRTOS and host C++17 unit tests.
 * Zero presentation, service, or app imports.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "kernel/system_mode.h"

#if defined(ESP_PLATFORM) || defined(ARDUINO)
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/queue.h>
#else
#include <mutex>
#endif

namespace kernel {

// ── StaticQueue<T, Capacity> ────────────────────────────────────────────────
/**
 * Fixed-capacity, heap-free typed message queue.
 *
 * - On ESP32 FreeRTOS: backed by StaticQueue_t + aligned byte storage.
 *   Call init() once before first push/pop (safe to call redundantly).
 * - On host tests: backed by a mutex-guarded fixed ring buffer, usable
 *   immediately on construction or after init().
 */
template <typename T, size_t Capacity>
class StaticQueue {
    static_assert(Capacity > 0u, "StaticQueue Capacity must be > 0");
    static_assert(std::is_trivially_copyable<T>::value,
                  "StaticQueue element T must be trivially copyable");

public:
    using value_type = T;
    static constexpr size_t kCapacity = Capacity;

    StaticQueue() = default;
    StaticQueue(const StaticQueue&) = delete;
    StaticQueue& operator=(const StaticQueue&) = delete;

    static constexpr size_t capacity() { return Capacity; }

#if defined(ESP_PLATFORM) || defined(ARDUINO)
    bool init() {
        if (handle_ != nullptr) return true;
        handle_ = xQueueCreateStatic(
            static_cast<UBaseType_t>(Capacity),
            static_cast<UBaseType_t>(sizeof(T)),
            storage_,
            &queueControl_);
        return handle_ != nullptr;
    }

    bool ready() const { return handle_ != nullptr; }

    bool push(const T& item, uint32_t timeoutMs = 0u) {
        if (!handle_) return false;
        const TickType_t ticks =
            timeoutMs == 0u ? 0u : pdMS_TO_TICKS(timeoutMs);
        return xQueueSend(handle_, &item, ticks) == pdTRUE;
    }

    bool pushFront(const T& item, uint32_t timeoutMs = 0u) {
        if (!handle_) return false;
        const TickType_t ticks =
            timeoutMs == 0u ? 0u : pdMS_TO_TICKS(timeoutMs);
        return xQueueSendToFront(handle_, &item, ticks) == pdTRUE;
    }

    bool pushFromIsr(const T& item, BaseType_t* higherPriorityWoken = nullptr) {
        if (!handle_) return false;
        return xQueueSendFromISR(handle_, &item, higherPriorityWoken) == pdTRUE;
    }

    /**
     * Enqueue `item`, dropping the oldest queued element if full.
     * Uses xQueueOverwrite when Capacity == 1.
     */
    bool overwrite(const T& item) {
        if (!handle_) return false;
        if (Capacity == 1u) {
            xQueueOverwrite(handle_, &item);
            return true;
        }
        if (xQueueSend(handle_, &item, 0u) == pdTRUE) return true;
        T dropped{};
        (void)xQueueReceive(handle_, &dropped, 0u);
        return xQueueSend(handle_, &item, 0u) == pdTRUE;
    }

    bool pop(T& out, uint32_t timeoutMs = 0u) {
        if (!handle_) return false;
        const TickType_t ticks =
            timeoutMs == 0u ? 0u : pdMS_TO_TICKS(timeoutMs);
        return xQueueReceive(handle_, &out, ticks) == pdTRUE;
    }

    bool peek(T& out) const {
        if (!handle_) return false;
        return xQueuePeek(handle_, &out, 0u) == pdTRUE;
    }

    size_t count() const {
        return handle_ ? static_cast<size_t>(uxQueueMessagesWaiting(handle_)) : 0u;
    }

    size_t spacesAvailable() const {
        return handle_ ? static_cast<size_t>(uxQueueSpacesAvailable(handle_)) : 0u;
    }

    bool empty() const { return count() == 0u; }
    bool full() const { return spacesAvailable() == 0u; }

    void reset() {
        if (handle_) xQueueReset(handle_);
    }

    QueueHandle_t nativeHandle() const { return handle_; }

private:
    StaticQueue_t            queueControl_{};
    alignas(alignof(T)) uint8_t storage_[Capacity * sizeof(T)]{};
    QueueHandle_t            handle_ = nullptr;

#else
    bool init() {
        std::lock_guard<std::mutex> lock(mutex_);
        initialized_ = true;
        return true;
    }

    bool ready() const { return true; }

    bool push(const T& item, uint32_t /*timeoutMs*/ = 0u) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ >= Capacity) return false;
        ring_[tail_] = item;
        tail_ = (tail_ + 1u) % Capacity;
        ++count_;
        return true;
    }

    bool pushFront(const T& item, uint32_t /*timeoutMs*/ = 0u) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ >= Capacity) return false;
        head_ = (head_ + Capacity - 1u) % Capacity;
        ring_[head_] = item;
        ++count_;
        return true;
    }

    /**
     * Enqueue `item`, dropping the oldest queued element if full.
     */
    bool overwrite(const T& item) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ >= Capacity) {
            head_ = (head_ + 1u) % Capacity;
            --count_;
        }
        ring_[tail_] = item;
        tail_ = (tail_ + 1u) % Capacity;
        ++count_;
        return true;
    }

    bool pop(T& out, uint32_t /*timeoutMs*/ = 0u) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ == 0u) return false;
        out = ring_[head_];
        head_ = (head_ + 1u) % Capacity;
        --count_;
        return true;
    }

    bool peek(T& out) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ == 0u) return false;
        out = ring_[head_];
        return true;
    }

    size_t count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return count_;
    }

    size_t spacesAvailable() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return Capacity - count_;
    }

    bool empty() const { return count() == 0u; }
    bool full() const { return count() >= Capacity; }

    void reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        head_  = 0u;
        tail_  = 0u;
        count_ = 0u;
    }

private:
    mutable std::mutex mutex_{};
    T                  ring_[Capacity]{};
    size_t             head_        = 0u;
    size_t             tail_        = 0u;
    size_t             count_       = 0u;
    bool               initialized_ = true;
#endif
};

// ── AtomicSnapshot<T> ───────────────────────────────────────────────────────
/**
 * Seqlock / portMUX_TYPE double-read snapshot.
 *
 * Writers serialize briefly via portMUX_TYPE (ESP32) or std::mutex (host) and
 * bracket the payload copy with odd/even sequence transitions. Readers (such
 * as ui_task) never take a lock or block on I/O: they perform a bounded O(1)
 * double-read retry only if a concurrent write overlapped the copy.
 */
template <typename T>
class AtomicSnapshot {
    static_assert(std::is_trivially_copyable<T>::value,
                  "AtomicSnapshot payload T must be trivially copyable");

public:
    using value_type = T;

    AtomicSnapshot() = default;
    explicit AtomicSnapshot(const T& initial) : data_(initial), seq_(2u) {}

    AtomicSnapshot(const AtomicSnapshot&) = delete;
    AtomicSnapshot& operator=(const AtomicSnapshot&) = delete;

    /** Publish a new complete snapshot value (serialized across writers). */
    void publish(const T& value) {
#if defined(ESP_PLATFORM) || defined(ARDUINO)
        portENTER_CRITICAL(&mux_);
#else
        std::lock_guard<std::mutex> lock(writeMutex_);
#endif
        const uint32_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1u, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(&data_, &value, sizeof(T));
        std::atomic_thread_fence(std::memory_order_release);
        seq_.store(s + 2u, std::memory_order_release);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
        portEXIT_CRITICAL(&mux_);
#endif
    }

    /** Alias for publish() matching std::atomic vocabulary. */
    void store(const T& value) { publish(value); }

    /** Non-blocking O(1) coherent read of the latest snapshot. */
    T load() const {
        T copy{};
        for (;;) {
            const uint32_t s1 = seq_.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u) {
                continue;
            }
            std::memcpy(&copy, &data_, sizeof(T));
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint32_t s2 = seq_.load(std::memory_order_acquire);
            if (s1 == s2) {
                return copy;
            }
        }
    }

    /** Non-blocking coherent read into `out`. */
    void read(T& out) const { out = load(); }

    /**
     * Read into `out` and update `lastSeq` only when a newer snapshot has been
     * published. Returns true if `out` was updated.
     */
    bool readIfChanged(uint32_t& lastSeq, T& out) const {
        const uint32_t current = seq_.load(std::memory_order_acquire);
        if ((current & 1u) == 0u && current == lastSeq) {
            return false;
        }
        T copy{};
        uint32_t stable = 0u;
        for (;;) {
            const uint32_t s1 = seq_.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u) {
                continue;
            }
            std::memcpy(&copy, &data_, sizeof(T));
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint32_t s2 = seq_.load(std::memory_order_acquire);
            if (s1 == s2) {
                stable = s2;
                break;
            }
        }
        if (stable == lastSeq) {
            return false;
        }
        lastSeq = stable;
        out     = copy;
        return true;
    }

    /** Even sequence counter (0 before first publish, incremented by 2 per publish). */
    uint32_t sequence() const { return seq_.load(std::memory_order_acquire); }

    bool hasValue() const { return sequence() >= 2u; }

private:
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
#else
    std::mutex   writeMutex_{};
#endif
    T                     data_{};
    std::atomic<uint32_t> seq_{0u};
};

// ── Actor 1 / SysHw payloads ────────────────────────────────────────────────

enum class SysHwEventKind : uint8_t {
    None = 0,
    Button,
    Rotary,
    BatteryTelemetry,  // Published at <= 1 Hz
    ImuSample,
    CameraSccbAck,     // Handshake ack that I2C/IMU polling is paused/resumed for camera SCCB
    PowerKey
};

struct SysHwEvent {
    SysHwEventKind kind             = SysHwEventKind::None;
    uint8_t        inputEventType   = 0;     // Matches hal::input::EventType
    uint8_t        buttonMask       = 0;     // bit0=A, bit1=B, bit2=C
    uint8_t        batteryPercent   = 0xFF;  // 0..100, 0xFF = unknown
    uint8_t        chargerState     = 0;     // 0=Off, 1=Charging, 2=Done, 3=Unknown
    uint8_t        flags            = 0;     // bit0=sccbPaused, bit1=batteryEstimated, bit2=rotaryUndo
    int16_t        delta            = 0;     // Rotary detents / scroll delta
    uint16_t       batteryMv        = 0;
    int16_t        batteryCurrentMa = 0;
    int16_t        accelMg[3]       = {0, 0, 0};
    int16_t        gyroDpsX10[3]    = {0, 0, 0};
    uint32_t       token            = 0;     // Correlation token for CameraSccbAck
    uint32_t       timestampMs      = 0;
    uint32_t       seq              = 0;
};

enum class SysHwCommandKind : uint8_t {
    None = 0,
    HapticPulse,
    HapticStop,
    HapticEffect,
    SetImuSampleRate,
    PauseForCameraSccb,
    ResumeAfterCameraSccb,
    RequestBatterySample,
    SetBacklight
};

struct SysHwCommand {
    SysHwCommandKind kind       = SysHwCommandKind::None;
    uint8_t          ownerId    = 0;
    uint8_t          intensity  = 0;  // 0..255 haptic intensity or backlight level
    uint8_t          effectId   = 0;
    uint16_t         durationMs = 0;
    uint16_t         param      = 0;  // e.g., IMU Hz
    uint32_t         token      = 0;  // Camera SCCB pause/resume handshake token
};

// ── Actor 2 / Storage payloads ──────────────────────────────────────────────

static constexpr size_t   kStoragePathMax     = 96u;
static constexpr size_t   kStorageKeyMax      = 32u;
static constexpr uint32_t kAviPacedChunkBytes = 4096u;  // 4 KiB SPI-yielding AVI chunk

enum class StorageOp : uint8_t {
    None = 0,
    NvsShadowWrite,
    NvsShadowFlush,
    SdRead,
    SdWrite,
    SdDelete,
    SdRename,
    OutboxAppend,
    OutboxAck,
    AviChunkWrite,
    AviFinalize
};

enum class StorageStatus : uint8_t {
    Ok = 0,
    Busy,
    NotFound,
    IoError,
    NoSpace,
    InvalidArg,
    Cancelled
};

struct StorageRequest {
    StorageOp op           = StorageOp::None;
    uint8_t   flags        = 0;
    uint16_t  slotIndex    = 0;  // PSRAM ring / AVI chunk slot index
    uint32_t  requestId    = 0;
    uint32_t  offset       = 0;
    uint32_t  length       = 0;  // <= kAviPacedChunkBytes for paced AVI writes
    uint32_t  valueU32     = 0;  // Scalar payload for NVS shadow writes
    uintptr_t psramBufAddr = 0;  // Non-owning PSRAM buffer valid until StorageResult
    char      path[kStoragePathMax] = {};
    char      key[kStorageKeyMax]   = {};
};

struct StorageResult {
    StorageOp     op               = StorageOp::None;
    StorageStatus status           = StorageStatus::Ok;
    uint16_t      slotIndex        = 0;
    uint32_t      requestId        = 0;
    uint32_t      bytesTransferred = 0;
    int32_t       errorCode        = 0;
};

// ── Actor 3 / Network payloads ──────────────────────────────────────────────

enum class NetCommandKind : uint8_t {
    None = 0,
    VoicePttBegin,       // Highest priority foreground voice turn
    VoicePttEnd,
    VoicePttCancel,
    Heartbeat,           // Periodic fleet health / telemetry check-in
    OutboxFlushChat,     // Flush queued /api/chat items
    OutboxFlushTusInit,  // 2-stage TUS stage 1 (session init / receipt)
    OutboxFlushTusChunk, // 2-stage TUS stage 2 (resumable media chunk)
    WifiReconnect,
    WifiSuspend,
    WifiResume,
    OtaCheck,
    OtaStart,
    OtaAbort
};

enum class NetPriority : uint8_t {
    Background = 0,
    Normal     = 1,
    VoicePtt   = 2
};

struct NetCommand {
    NetCommandKind kind         = NetCommandKind::None;
    NetPriority    priority     = NetPriority::Normal;
    uint8_t        flags        = 0;
    uint8_t        retryCount   = 0;
    uint32_t       requestId    = 0;
    uint32_t       sessionEpoch = 0;
    uint32_t       param        = 0;  // Outbox item ID or TUS byte offset
};

enum class WifiState : uint8_t {
    Off = 0,
    Disconnected,
    Connecting,
    Connected,
    Suspended
};

enum class WsState : uint8_t {
    Disconnected = 0,
    Connecting,
    Ready,
    ActiveTurn,
    Paused,
    Error
};

struct NetSnapshot {
    WifiState wifi               = WifiState::Disconnected;
    WsState   ws                 = WsState::Disconnected;
    bool      voicePttActive     = false;
    bool      outboxFlushing     = false;
    bool      tusStage2Active    = false;
    bool      otaAvailable       = false;
    int8_t    rssiDbm            = 0;
    uint8_t   outboxPendingCount = 0;
    uint16_t  lastHttpStatus     = 0;
    uint32_t  lastHeartbeatMs    = 0;
    uint32_t  lastSyncEpochSec   = 0;
    uint32_t  updatedMs          = 0;
    uint32_t  seq                = 0;
};

// ── Upward UI notification payload ──────────────────────────────────────────

enum class UiNotificationKind : uint8_t {
    None = 0,
    ModeChanged,
    NetStateChanged,
    VoiceReplyReady,
    VoiceStreamChunk,
    VoiceTurnDone,
    VoiceError,
    StorageOpDone,
    BatteryAlert,
    CameraFrameReady,
    CameraError,
    OtaProgress,
    OtaReady,
    AudioPlaybackEvent,
    AlarmTrigger
};

struct UiNotification {
    UiNotificationKind kind          = UiNotificationKind::None;
    uint8_t            sourceActor   = 0;  // kernel::tasks::ActorId
    uint8_t            severity      = 0;  // 0=info, 1=warn, 2=error
    uint8_t            flags         = 0;
    uint32_t           correlationId = 0;
    int32_t            code          = 0;
    uint32_t           value         = 0;
    uint32_t           timestampMs   = 0;
};

// ── Compile-time IPC contract invariants ────────────────────────────────────

static_assert(std::is_trivially_copyable<SysHwEvent>::value,
              "SysHwEvent must be trivially copyable");
static_assert(std::is_trivially_copyable<SysHwCommand>::value,
              "SysHwCommand must be trivially copyable");
static_assert(std::is_trivially_copyable<StorageRequest>::value,
              "StorageRequest must be trivially copyable");
static_assert(std::is_trivially_copyable<StorageResult>::value,
              "StorageResult must be trivially copyable");
static_assert(std::is_trivially_copyable<NetCommand>::value,
              "NetCommand must be trivially copyable");
static_assert(std::is_trivially_copyable<NetSnapshot>::value,
              "NetSnapshot must be trivially copyable");
static_assert(std::is_trivially_copyable<UiNotification>::value,
              "UiNotification must be trivially copyable");

}  // namespace kernel
