#pragma once

/**
 * @file task_slot.h
 * @brief Lock-free ownership and 2-pass same-core idle quarantine state machine
 *        for statically allocated FreeRTOS task stack slots and the shared
 *        12 KiB Core 0 worker pool.
 *
 * Pure C++11 header with zero Arduino or FreeRTOS dependencies so host
 * ASan/UBSan tests exercise the exact production slot state machine alongside
 * full hal_tasks.cpp integration tests.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace hal {
namespace tasks {

enum class StackSlot : uint8_t { Free = 0, Active = 1, Retiring = 2, Quarantined = 3 };

/**
 * Single-slot state transitions:
 *   Free        --tryAcquire()-->       Active
 *   Active      --rollbackAcquire()-->  Free        (hook/size/create failure)
 *   Active      --retire()-->           Retiring    (deleteCurrent() before vTaskDelete)
 *   Retiring    --reclaimIdlePass()-->  Quarantined (1st Core 0 idle hook observation)
 *   Quarantined --reclaimIdlePass()-->  Free        (2nd Core 0 idle hook observation)
 */
struct RetainedSlotState {
    explicit RetainedSlotState(size_t bytes) : capacityBytes(bytes) {}

    size_t capacityBytes;
    std::atomic<StackSlot> state{StackSlot::Free};

    bool tryAcquire(size_t requestedBytes) {
        StackSlot expected = StackSlot::Free;
        if (!state.compare_exchange_strong(expected, StackSlot::Active)) {
            return false;
        }
        if (requestedBytes == 0u || requestedBytes > capacityBytes) {
            state.store(StackSlot::Free);
            return false;
        }
        return true;
    }

    void rollbackAcquire() {
        state.store(StackSlot::Free);
    }

    void retire() {
        state.store(StackSlot::Retiring);
    }

    void reclaimIdlePass() {
        StackSlot cur = state.load();
        if (cur == StackSlot::Retiring) {
            state.compare_exchange_strong(cur, StackSlot::Quarantined);
        } else if (cur == StackSlot::Quarantined) {
            state.compare_exchange_strong(cur, StackSlot::Free);
        }
    }

    StackSlot currentState() const {
        return state.load();
    }
};

/**
 * Partitioned 12 KiB Core 0 static worker pool state machine.
 *
 * Backing storage is a single 12 KiB static .bss union:
 *   - Split mode: AudioRt (6 KiB, [0..6143]) and CamCap (4 KiB, [6144..10239])
 *     may execute CONCURRENTLY (required for Video recording: camera_audio + video_capture).
 *   - Heavy mode: TransientHeavy (up to 12 KiB: ota_download 12K, qr_scan 8K, ggwave_rx 4K)
 *     atomically acquires BOTH halves, mutually excluding AudioRt and CamCap until two
 *     same-core idle observations clear quarantine on the full pool.
 */
enum class PoolLane : uint8_t { AudioRt, CamCap, TransientHeavy };

struct SharedWorkerPoolState {
    SharedWorkerPoolState(size_t audioBytes, size_t camBytes, size_t heavyBytes)
        : audioCapacityBytes(audioBytes),
          camCapacityBytes(camBytes),
          heavyCapacityBytes(heavyBytes) {}

    size_t audioCapacityBytes;
    size_t camCapacityBytes;
    size_t heavyCapacityBytes;

    // Bit layout:
    //   bits 0..1: audio half StackSlot (0..3)
    //   bits 2..3: cam half StackSlot   (0..3)
    //   bit  4:    heavyMode (1 = owned by TransientHeavy, 0 = split AudioRt/CamCap)
    std::atomic<uint32_t> bits{0u};

    static constexpr uint32_t kSlotMask  = 0x3u;
    static constexpr uint32_t kCamShift  = 2u;
    static constexpr uint32_t kHeavyBit  = 1u << 4u;

    static constexpr StackSlot decodeAudio(uint32_t v) {
        return static_cast<StackSlot>(v & kSlotMask);
    }
    static constexpr StackSlot decodeCam(uint32_t v) {
        return static_cast<StackSlot>((v >> kCamShift) & kSlotMask);
    }
    static constexpr bool decodeHeavy(uint32_t v) {
        return (v & kHeavyBit) != 0u;
    }
    static constexpr uint32_t encode(StackSlot audio, StackSlot cam, bool heavy) {
        return (static_cast<uint32_t>(audio) & kSlotMask) |
               ((static_cast<uint32_t>(cam) & kSlotMask) << kCamShift) |
               (heavy ? kHeavyBit : 0u);
    }
    static constexpr StackSlot advanceSlot(StackSlot s) {
        return (s == StackSlot::Retiring)
                   ? StackSlot::Quarantined
                   : (s == StackSlot::Quarantined ? StackSlot::Free : s);
    }

    size_t capacityFor(PoolLane lane) const {
        if (lane == PoolLane::AudioRt) return audioCapacityBytes;
        if (lane == PoolLane::CamCap) return camCapacityBytes;
        return heavyCapacityBytes;
    }

    bool tryAcquire(PoolLane lane, size_t requestedBytes) {
        if (requestedBytes == 0u || requestedBytes > capacityFor(lane)) {
            return false;
        }
        uint32_t cur = bits.load();
        for (;;) {
            const StackSlot a = decodeAudio(cur);
            const StackSlot c = decodeCam(cur);
            const bool h = decodeHeavy(cur);
            uint32_t next = cur;
            if (lane == PoolLane::AudioRt) {
                if (h || a != StackSlot::Free) return false;
                next = encode(StackSlot::Active, c, false);
            } else if (lane == PoolLane::CamCap) {
                if (h || c != StackSlot::Free) return false;
                next = encode(a, StackSlot::Active, false);
            } else {
                if (h || a != StackSlot::Free || c != StackSlot::Free) return false;
                next = encode(StackSlot::Active, StackSlot::Active, true);
            }
            if (bits.compare_exchange_weak(cur, next)) return true;
        }
    }

    void rollbackAcquire(PoolLane lane) {
        uint32_t cur = bits.load();
        for (;;) {
            const StackSlot a = decodeAudio(cur);
            const StackSlot c = decodeCam(cur);
            const bool h = decodeHeavy(cur);
            uint32_t next = cur;
            if (lane == PoolLane::AudioRt) {
                if (h || a != StackSlot::Active) return;
                next = encode(StackSlot::Free, c, false);
            } else if (lane == PoolLane::CamCap) {
                if (h || c != StackSlot::Active) return;
                next = encode(a, StackSlot::Free, false);
            } else {
                if (!h) return;
                next = encode(StackSlot::Free, StackSlot::Free, false);
            }
            if (bits.compare_exchange_weak(cur, next)) return;
        }
    }

    void retire(PoolLane lane) {
        uint32_t cur = bits.load();
        for (;;) {
            const StackSlot a = decodeAudio(cur);
            const StackSlot c = decodeCam(cur);
            const bool h = decodeHeavy(cur);
            uint32_t next = cur;
            if (lane == PoolLane::AudioRt) {
                next = encode(StackSlot::Retiring, c, h);
            } else if (lane == PoolLane::CamCap) {
                next = encode(a, StackSlot::Retiring, h);
            } else {
                next = encode(StackSlot::Retiring, StackSlot::Retiring, true);
            }
            if (bits.compare_exchange_weak(cur, next)) return;
        }
    }

    void reclaimIdlePass() {
        uint32_t cur = bits.load();
        for (;;) {
            const StackSlot nextA = advanceSlot(decodeAudio(cur));
            const StackSlot nextC = advanceSlot(decodeCam(cur));
            bool nextH = decodeHeavy(cur);
            if (nextH && nextA == StackSlot::Free && nextC == StackSlot::Free) {
                nextH = false;
            }
            const uint32_t next = encode(nextA, nextC, nextH);
            if (next == cur || bits.compare_exchange_weak(cur, next)) return;
        }
    }

    StackSlot laneState(PoolLane lane) const {
        const uint32_t cur = bits.load();
        const StackSlot a = decodeAudio(cur);
        const StackSlot c = decodeCam(cur);
        const bool h = decodeHeavy(cur);
        if (lane == PoolLane::AudioRt) return h ? a : a;
        if (lane == PoolLane::CamCap) return h ? c : c;
        if (h) return a;
        return (a == StackSlot::Free && c == StackSlot::Free) ? StackSlot::Free : StackSlot::Active;
    }

    bool isHeavyMode() const {
        return decodeHeavy(bits.load());
    }
};

}  // namespace tasks
}  // namespace hal
