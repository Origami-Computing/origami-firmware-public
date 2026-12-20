#include "core/store.h"
#include <Preferences.h>
#include <atomic>
#include <cstdlib>
#include <cstring>

#if defined(ESP_PLATFORM) || defined(ARDUINO)
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/semphr.h>
#else
#include <mutex>
#endif

namespace core { namespace store {

namespace {

// NVS names and keys are capped at 15 chars + NUL by ESP-IDF.
constexpr size_t kNameCap       = 16u;
constexpr size_t kMaxEntries    = 192u;
constexpr size_t kMaxNamespaces = 32u;

enum class ValueKind : uint8_t {
    None = 0,
    U32,
    U16,
    U8,
    I8,
    Bool,
    String,
    Blob
};

struct ShadowEntry {
    bool      inUse;
    bool      knownPresent;
    bool      dirty;
    bool      dirtyDelete;
    ValueKind kind;
    char      ns[kNameCap];
    char      key[kNameCap];
    uint32_t  scalarVal;
    uint8_t*  dynData;
    uint16_t  dynLen;
    uint16_t  dynCap;
    uint32_t  writeGen;
    uint32_t  lastAccess;
};

struct NsEntry {
    bool     inUse;
    bool     exists;
    bool     dirtyClear;
    bool     dirtyEnsure;
    char     ns[kNameCap];
    uint32_t clearGen;
    uint32_t ensureGen;
};

// ── Allocator (PSRAM-first on ESP32 so internal DRAM stays minimal) ──────────

void* shadowAlloc(size_t bytes) {
    if (bytes == 0u) return nullptr;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    void* p = heap_caps_calloc(1u, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(1u, bytes);
    return p;
#else
    return calloc(1u, bytes);
#endif
}

void shadowFree(void* ptr) {
    if (!ptr) return;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

// ── Static Mutex (zero internal-heap allocation on ESP32) ────────────────────

#if defined(ESP_PLATFORM) || defined(ARDUINO)
portMUX_TYPE      s_initMux = portMUX_INITIALIZER_UNLOCKED;
StaticSemaphore_t s_mutexBuf;
std::atomic<SemaphoreHandle_t> s_mutex{nullptr};

SemaphoreHandle_t ensureMutex() {
    SemaphoreHandle_t h = s_mutex.load(std::memory_order_acquire);
    if (h) return h;
    portENTER_CRITICAL(&s_initMux);
    h = s_mutex.load(std::memory_order_relaxed);
    if (!h) {
        h = xSemaphoreCreateMutexStatic(&s_mutexBuf);
        s_mutex.store(h, std::memory_order_release);
    }
    portEXIT_CRITICAL(&s_initMux);
    return h;
}

struct StoreLock {
    SemaphoreHandle_t h;
    bool locked;
    StoreLock() : h(ensureMutex()), locked(false) {
        if (h) locked = (xSemaphoreTake(h, portMAX_DELAY) == pdTRUE);
    }
    ~StoreLock() {
        if (locked && h) xSemaphoreGive(h);
    }
    StoreLock(const StoreLock&) = delete;
    StoreLock& operator=(const StoreLock&) = delete;
};
#else
std::mutex s_hostMutex;
struct StoreLock {
    std::unique_lock<std::mutex> guard;
    StoreLock() : guard(s_hostMutex) {}
    StoreLock(const StoreLock&) = delete;
    StoreLock& operator=(const StoreLock&) = delete;
};
#endif

// ── Shadow State ─────────────────────────────────────────────────────────────

ShadowEntry* s_entries    = nullptr;
NsEntry*     s_namespaces = nullptr;
bool         s_allocFailed = false;
uint32_t     s_accessSeq  = 0u;
uint32_t     s_hits       = 0u;
uint32_t     s_misses     = 0u;
uint32_t     s_enqueued   = 0u;
uint32_t     s_committed  = 0u;
uint32_t     s_errors     = 0u;

std::atomic<const AsyncWriterHooks*> s_asyncHooks{nullptr};

bool validName(const char* s) {
    if (!s || !s[0]) return false;
    return strnlen(s, kNameCap) < kNameCap;
}

void copyName(char (&dst)[kNameCap], const char* src) {
    const size_t n = strnlen(src, kNameCap - 1u);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

bool ensureTablesUnlocked() {
    if (s_entries && s_namespaces) return true;
    if (s_allocFailed) return false;
    if (!s_entries) {
        s_entries = static_cast<ShadowEntry*>(shadowAlloc(sizeof(ShadowEntry) * kMaxEntries));
    }
    if (!s_namespaces) {
        s_namespaces = static_cast<NsEntry*>(shadowAlloc(sizeof(NsEntry) * kMaxNamespaces));
    }
    if (!s_entries || !s_namespaces) {
        s_allocFailed = true;
        return false;
    }
    return true;
}

NsEntry* findNsUnlocked(const char* ns) {
    if (!s_namespaces || !validName(ns)) return nullptr;
    for (size_t i = 0; i < kMaxNamespaces; ++i) {
        if (s_namespaces[i].inUse && strcmp(s_namespaces[i].ns, ns) == 0) {
            return &s_namespaces[i];
        }
    }
    return nullptr;
}

NsEntry* getOrCreateNsUnlocked(const char* ns) {
    if (!ensureTablesUnlocked() || !validName(ns)) return nullptr;
    if (NsEntry* existing = findNsUnlocked(ns)) return existing;
    for (size_t i = 0; i < kMaxNamespaces; ++i) {
        if (!s_namespaces[i].inUse) {
            memset(&s_namespaces[i], 0, sizeof(NsEntry));
            s_namespaces[i].inUse = true;
            copyName(s_namespaces[i].ns, ns);
            return &s_namespaces[i];
        }
    }
    // Evict a clean namespace entry if full.
    for (size_t i = 0; i < kMaxNamespaces; ++i) {
        if (!s_namespaces[i].dirtyClear && !s_namespaces[i].dirtyEnsure) {
            memset(&s_namespaces[i], 0, sizeof(NsEntry));
            s_namespaces[i].inUse = true;
            copyName(s_namespaces[i].ns, ns);
            return &s_namespaces[i];
        }
    }
    return nullptr;
}

ShadowEntry* findEntryUnlocked(const char* ns, const char* key) {
    if (!s_entries || !validName(ns) || !validName(key)) return nullptr;
    for (size_t i = 0; i < kMaxEntries; ++i) {
        if (s_entries[i].inUse &&
            strcmp(s_entries[i].ns, ns) == 0 &&
            strcmp(s_entries[i].key, key) == 0) {
            return &s_entries[i];
        }
    }
    return nullptr;
}

void releaseEntryDataUnlocked(ShadowEntry& e) {
    if (e.dynData) {
        shadowFree(e.dynData);
        e.dynData = nullptr;
    }
    e.dynLen = 0u;
    e.dynCap = 0u;
}

ShadowEntry* getOrCreateEntryUnlocked(const char* ns, const char* key) {
    if (!ensureTablesUnlocked() || !validName(ns) || !validName(key)) return nullptr;
    if (ShadowEntry* existing = findEntryUnlocked(ns, key)) return existing;

    ShadowEntry* freeSlot = nullptr;
    ShadowEntry* lruClean = nullptr;
    for (size_t i = 0; i < kMaxEntries; ++i) {
        if (!s_entries[i].inUse) {
            freeSlot = &s_entries[i];
            break;
        }
        if (!s_entries[i].dirty && !s_entries[i].dirtyDelete) {
            if (!lruClean || s_entries[i].lastAccess < lruClean->lastAccess) {
                lruClean = &s_entries[i];
            }
        }
    }
    ShadowEntry* slot = freeSlot ? freeSlot : lruClean;
    if (!slot) return nullptr;

    releaseEntryDataUnlocked(*slot);
    memset(slot, 0, sizeof(ShadowEntry));
    slot->inUse = true;
    copyName(slot->ns, ns);
    copyName(slot->key, key);
    return slot;
}

bool setEntryDynUnlocked(ShadowEntry& e, const void* data, size_t len) {
    if (len > 0xFFFEu) return false;
    if (len == 0u) {
        e.dynLen = 0u;
        if (e.dynData && e.dynCap > 0u) e.dynData[0] = '\0';
        return true;
    }
    const size_t needed = len + 1u;  // Always reserve NUL terminator for strings.
    if (e.dynCap < needed) {
        uint8_t* next = static_cast<uint8_t*>(shadowAlloc(needed));
        if (!next) return false;
        shadowFree(e.dynData);
        e.dynData = next;
        e.dynCap  = static_cast<uint16_t>(needed);
    }
    memcpy(e.dynData, data, len);
    e.dynData[len] = '\0';
    e.dynLen = static_cast<uint16_t>(len);
    return true;
}

// ── Direct Preferences Primitives (used before storage_task & inside drain) ──

bool directPutScalar(const char* ns, const char* key, ValueKind kind, uint32_t val) {
    Preferences p;
    if (!p.begin(ns, false)) return false;
    bool ok = false;
    switch (kind) {
        case ValueKind::U32:  ok = p.putUInt(key, val) == sizeof(uint32_t); break;
        case ValueKind::U16:  ok = p.putUShort(key, static_cast<uint16_t>(val)) == sizeof(uint16_t); break;
        case ValueKind::U8:   ok = p.putUChar(key, static_cast<uint8_t>(val)) == sizeof(uint8_t); break;
        case ValueKind::I8:   ok = p.putChar(key, static_cast<int8_t>(val)) == sizeof(int8_t); break;
        case ValueKind::Bool: ok = p.putBool(key, val != 0u) == sizeof(bool); break;
        default: break;
    }
    p.end();
    return ok;
}

bool directPutString(const char* ns, const char* key, const char* val) {
    if (!val) return false;
    Preferences p;
    if (!p.begin(ns, false)) return false;
    bool ok = false;
    const size_t len = strlen(val);
    if (len > 0u) {
        ok = p.putString(key, val) == len;
    } else {
        p.putString(key, "");
        char check[2] = {'x', '\0'};
        ok = p.isKey(key) && p.getString(key, check, sizeof(check)) == 1u && check[0] == '\0';
    }
    p.end();
    return ok;
}

bool directPutBlob(const char* ns, const char* key, const void* data, size_t len) {
    if (!data || len == 0u) return false;
    Preferences p;
    if (!p.begin(ns, false)) return false;
    const bool ok = p.putBytes(key, data, len) == len;
    p.end();
    return ok;
}

void scheduleAsyncDrain() {
    const AsyncWriterHooks* hooks = s_asyncHooks.load(std::memory_order_acquire);
    if (hooks && hooks->scheduleDrain) hooks->scheduleDrain();
}

// ── Shared Scalar Read/Write Implementation ──────────────────────────────────

uint32_t readScalarImpl(const char* ns, const char* key, ValueKind kind,
                        uint32_t def, bool readOnly) {
    if (!validName(ns) || !validName(key)) return def;

    {
        StoreLock lock;
        if (ShadowEntry* e = findEntryUnlocked(ns, key)) {
            if (!e->knownPresent) {
                ++s_hits;
                e->lastAccess = ++s_accessSeq;
                return def;
            }
            if (e->kind == kind) {
                ++s_hits;
                e->lastAccess = ++s_accessSeq;
                return e->scalarVal;
            }
            if (e->dirty) {
                ++s_hits;
                return def;
            }
        }
        ++s_misses;
    }

    // Cache miss: perform Preferences read WITHOUT holding the store mutex.
    Preferences p;
    if (!p.begin(ns, readOnly)) return def;
    const bool present = p.isKey(key);
    uint32_t value = def;
    if (present) {
        switch (kind) {
            case ValueKind::U32:  value = p.getUInt(key, def); break;
            case ValueKind::U16:  value = p.getUShort(key, static_cast<uint16_t>(def)); break;
            case ValueKind::U8:   value = p.getUChar(key, static_cast<uint8_t>(def)); break;
            case ValueKind::I8:   value = static_cast<uint8_t>(p.getChar(key, static_cast<int8_t>(def))); break;
            case ValueKind::Bool: value = p.getBool(key, def != 0u) ? 1u : 0u; break;
            default: break;
        }
    }
    p.end();

    {
        StoreLock lock;
        if (NsEntry* nse = getOrCreateNsUnlocked(ns)) {
            nse->exists = true;
        }
        if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
            // Never overwrite a concurrent async write that arrived during NVS read.
            if (!e->dirty && !e->dirtyDelete && e->writeGen == 0u) {
                e->knownPresent = present;
                e->kind         = present ? kind : ValueKind::None;
                e->scalarVal    = present ? value : 0u;
                e->lastAccess   = ++s_accessSeq;
            }
        }
    }
    return value;
}

bool writeScalarImpl(const char* ns, const char* key, ValueKind kind, uint32_t val) {
    const AsyncWriterHooks* hooks = s_asyncHooks.load(std::memory_order_acquire);
    if (!hooks) {
        // Boot / direct-write path: execute Preferences first, preserve exact return contract.
        const bool ok = directPutScalar(ns, key, kind, val);
        if (ok && validName(ns) && validName(key)) {
            StoreLock lock;
            if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
            if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
                releaseEntryDataUnlocked(*e);
                e->knownPresent = true;
                e->dirty        = false;
                e->dirtyDelete  = false;
                e->kind         = kind;
                e->scalarVal    = val;
                ++e->writeGen;
                e->lastAccess   = ++s_accessSeq;
            }
        }
        return ok;
    }

    if (!validName(ns) || !validName(key)) return false;

    for (int attempt = 0; attempt < 2; ++attempt) {
        bool queued = false;
        {
            StoreLock lock;
            if (NsEntry* nse = getOrCreateNsUnlocked(ns)) {
                nse->exists = true;
            }
            if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
                releaseEntryDataUnlocked(*e);
                e->knownPresent = true;
                e->dirty        = true;
                e->dirtyDelete  = false;
                e->kind         = kind;
                e->scalarVal    = val;
                ++e->writeGen;
                e->lastAccess   = ++s_accessSeq;
                ++s_enqueued;
                queued = true;
            }
        }
        if (queued) {
            scheduleAsyncDrain();
            return true;
        }
        // Shadow table completely filled with dirty entries: flush and retry once.
        if (attempt == 0) (void)flushSync(2000u);
    }
    return directPutScalar(ns, key, kind, val);
}

}  // namespace

// ── Public Scalar API ────────────────────────────────────────────────────────

uint32_t getU32(const char* ns, const char* key, uint32_t def) {
    return readScalarImpl(ns, key, ValueKind::U32, def, false);
}

bool putU32(const char* ns, const char* key, uint32_t val) {
    return writeScalarImpl(ns, key, ValueKind::U32, val);
}

uint16_t getU16(const char* ns, const char* key, uint16_t def) {
    return static_cast<uint16_t>(readScalarImpl(ns, key, ValueKind::U16, def, false));
}

bool putU16(const char* ns, const char* key, uint16_t val) {
    return writeScalarImpl(ns, key, ValueKind::U16, val);
}

uint8_t getU8(const char* ns, const char* key, uint8_t def) {
    return static_cast<uint8_t>(readScalarImpl(ns, key, ValueKind::U8, def, false));
}

bool putU8(const char* ns, const char* key, uint8_t val) {
    return writeScalarImpl(ns, key, ValueKind::U8, val);
}

int8_t getI8(const char* ns, const char* key, int8_t def) {
    return static_cast<int8_t>(readScalarImpl(ns, key, ValueKind::I8,
                                              static_cast<uint8_t>(def), false));
}

bool putI8(const char* ns, const char* key, int8_t val) {
    return writeScalarImpl(ns, key, ValueKind::I8, static_cast<uint8_t>(val));
}

bool getBool(const char* ns, const char* key, bool def) {
    return readScalarImpl(ns, key, ValueKind::Bool, def ? 1u : 0u, false) != 0u;
}

bool putBool(const char* ns, const char* key, bool val) {
    return writeScalarImpl(ns, key, ValueKind::Bool, val ? 1u : 0u);
}

uint32_t getU32Ro(const char* ns, const char* key, uint32_t def) {
    return readScalarImpl(ns, key, ValueKind::U32, def, true);
}

uint16_t getU16Ro(const char* ns, const char* key, uint16_t def) {
    return static_cast<uint16_t>(readScalarImpl(ns, key, ValueKind::U16, def, true));
}

uint8_t getU8Ro(const char* ns, const char* key, uint8_t def) {
    return static_cast<uint8_t>(readScalarImpl(ns, key, ValueKind::U8, def, true));
}

int8_t getI8Ro(const char* ns, const char* key, int8_t def) {
    return static_cast<int8_t>(readScalarImpl(ns, key, ValueKind::I8,
                                              static_cast<uint8_t>(def), true));
}

bool getBoolRo(const char* ns, const char* key, bool def) {
    return readScalarImpl(ns, key, ValueKind::Bool, def ? 1u : 0u, true) != 0u;
}

// ── Public Blob API ──────────────────────────────────────────────────────────

static bool getBlobImpl(const char* ns, const char* key, void* data, size_t len, bool readOnly) {
    if (!data || len == 0u || !validName(ns) || !validName(key)) return false;

    {
        StoreLock lock;
        if (ShadowEntry* e = findEntryUnlocked(ns, key)) {
            if (!e->knownPresent) {
                ++s_hits;
                e->lastAccess = ++s_accessSeq;
                return false;
            }
            if (e->kind == ValueKind::Blob) {
                ++s_hits;
                e->lastAccess = ++s_accessSeq;
                if (e->dynLen != len || !e->dynData) return false;
                memcpy(data, e->dynData, len);
                return true;
            }
            if (e->dirty) {
                ++s_hits;
                return false;
            }
        }
        ++s_misses;
    }

    Preferences p;
    if (!p.begin(ns, readOnly)) return false;
    const size_t storedLen = p.getBytesLength(key);
    const bool ok = (storedLen == len) && (p.getBytes(key, data, len) == len);
    const bool absent = (storedLen == 0u && !p.isKey(key));
    p.end();

    if (ok || absent) {
        StoreLock lock;
        if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
        if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
            if (!e->dirty && !e->dirtyDelete && e->writeGen == 0u) {
                if (ok) {
                    if (setEntryDynUnlocked(*e, data, len)) {
                        e->knownPresent = true;
                        e->kind         = ValueKind::Blob;
                        e->lastAccess   = ++s_accessSeq;
                    }
                } else {
                    releaseEntryDataUnlocked(*e);
                    e->knownPresent = false;
                    e->kind         = ValueKind::None;
                    e->lastAccess   = ++s_accessSeq;
                }
            }
        }
    }
    return ok;
}

bool getBlob(const char* ns, const char* key, void* data, size_t len) {
    return getBlobImpl(ns, key, data, len, true);
}

bool getBlobRw(const char* ns, const char* key, void* data, size_t len) {
    return getBlobImpl(ns, key, data, len, false);
}

bool putBlob(const char* ns, const char* key, const void* data, size_t len) {
    if (!data || len == 0u) return false;
    const AsyncWriterHooks* hooks = s_asyncHooks.load(std::memory_order_acquire);
    if (!hooks) {
        const bool ok = directPutBlob(ns, key, data, len);
        if (ok && validName(ns) && validName(key)) {
            StoreLock lock;
            if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
            if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
                if (setEntryDynUnlocked(*e, data, len)) {
                    e->knownPresent = true;
                    e->dirty        = false;
                    e->dirtyDelete  = false;
                    e->kind         = ValueKind::Blob;
                    ++e->writeGen;
                    e->lastAccess   = ++s_accessSeq;
                }
            }
        }
        return ok;
    }

    if (!validName(ns) || !validName(key) || len > 0xFFFEu) return false;

    for (int attempt = 0; attempt < 2; ++attempt) {
        bool queued = false;
        {
            StoreLock lock;
            if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
            if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
                if (setEntryDynUnlocked(*e, data, len)) {
                    e->knownPresent = true;
                    e->dirty        = true;
                    e->dirtyDelete  = false;
                    e->kind         = ValueKind::Blob;
                    ++e->writeGen;
                    e->lastAccess   = ++s_accessSeq;
                    ++s_enqueued;
                    queued = true;
                }
            }
        }
        if (queued) {
            scheduleAsyncDrain();
            return true;
        }
        if (attempt == 0) (void)flushSync(2000u);
    }
    return directPutBlob(ns, key, data, len);
}

size_t blobLength(const char* ns, const char* key, bool readOnly) {
    if (!validName(ns) || !validName(key)) return 0u;
    {
        StoreLock lock;
        if (ShadowEntry* e = findEntryUnlocked(ns, key)) {
            if (!e->knownPresent) {
                ++s_hits;
                e->lastAccess = ++s_accessSeq;
                return 0u;
            }
            if (e->kind == ValueKind::Blob) {
                ++s_hits;
                e->lastAccess = ++s_accessSeq;
                return e->dynLen;
            }
        }
        ++s_misses;
    }
    Preferences p;
    if (!p.begin(ns, readOnly)) return 0u;
    const size_t len = p.getBytesLength(key);
    p.end();
    return len;
}

// ── Public String API ────────────────────────────────────────────────────────

bool getString(const char* ns, const char* key, char* out, size_t outCap, bool readOnly) {
    if (!out || outCap == 0u) return false;
    out[0] = '\0';
    if (!validName(ns) || !validName(key)) return false;

    {
        StoreLock lock;
        if (ShadowEntry* e = findEntryUnlocked(ns, key)) {
            if (!e->knownPresent) {
                ++s_hits;
                e->lastAccess = ++s_accessSeq;
                return false;
            }
            if (e->kind == ValueKind::String) {
                ++s_hits;
                e->lastAccess = ++s_accessSeq;
                const size_t copyLen = e->dynLen < (outCap - 1u) ? e->dynLen : (outCap - 1u);
                if (copyLen > 0u && e->dynData) {
                    memcpy(out, e->dynData, copyLen);
                }
                out[copyLen] = '\0';
                return true;
            }
            if (e->dirty) {
                ++s_hits;
                return false;
            }
        }
        ++s_misses;
    }

    Preferences p;
    if (!p.begin(ns, readOnly)) return false;
    if (!p.isKey(key)) {
        p.end();
        StoreLock lock;
        if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
        if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
            if (!e->dirty && !e->dirtyDelete && e->writeGen == 0u) {
                releaseEntryDataUnlocked(*e);
                e->knownPresent = false;
                e->kind         = ValueKind::None;
                e->lastAccess   = ++s_accessSeq;
            }
        }
        return false;
    }
    const size_t got = p.getString(key, out, outCap);
    p.end();
    if (got == 0u) {
        out[0] = '\0';
        return false;
    }
    out[outCap - 1u] = '\0';
    // Cache only untruncated string reads (Preferences returns strlen + 1).
    if (got < outCap) {
        const size_t strLen = strlen(out);
        StoreLock lock;
        if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
        if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
            if (!e->dirty && !e->dirtyDelete && e->writeGen == 0u) {
                if (setEntryDynUnlocked(*e, out, strLen)) {
                    e->knownPresent = true;
                    e->kind         = ValueKind::String;
                    e->lastAccess   = ++s_accessSeq;
                }
            }
        }
    }
    return true;
}

bool putString(const char* ns, const char* key, const char* val) {
    if (!val) return false;
    const AsyncWriterHooks* hooks = s_asyncHooks.load(std::memory_order_acquire);
    const size_t len = strlen(val);
    if (!hooks) {
        const bool ok = directPutString(ns, key, val);
        if (ok && validName(ns) && validName(key)) {
            StoreLock lock;
            if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
            if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
                if (setEntryDynUnlocked(*e, val, len)) {
                    e->knownPresent = true;
                    e->dirty        = false;
                    e->dirtyDelete  = false;
                    e->kind         = ValueKind::String;
                    ++e->writeGen;
                    e->lastAccess   = ++s_accessSeq;
                }
            }
        }
        return ok;
    }

    if (!validName(ns) || !validName(key) || len > 0xFFFEu) return false;

    for (int attempt = 0; attempt < 2; ++attempt) {
        bool queued = false;
        {
            StoreLock lock;
            if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
            if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
                if (setEntryDynUnlocked(*e, val, len)) {
                    e->knownPresent = true;
                    e->dirty        = true;
                    e->dirtyDelete  = false;
                    e->kind         = ValueKind::String;
                    ++e->writeGen;
                    e->lastAccess   = ++s_accessSeq;
                    ++s_enqueued;
                    queued = true;
                }
            }
        }
        if (queued) {
            scheduleAsyncDrain();
            return true;
        }
        if (attempt == 0) (void)flushSync(2000u);
    }
    return directPutString(ns, key, val);
}

// ── Namespace & Key Management ───────────────────────────────────────────────

bool namespaceExists(const char* ns) {
    if (!validName(ns)) return false;
    {
        StoreLock lock;
        if (NsEntry* nse = findNsUnlocked(ns)) {
            ++s_hits;
            return nse->exists;
        }
        ++s_misses;
    }
    Preferences p;
    const bool ok = p.begin(ns, true);
    if (ok) p.end();
    {
        StoreLock lock;
        if (NsEntry* nse = getOrCreateNsUnlocked(ns)) {
            if (!nse->dirtyClear && !nse->dirtyEnsure) {
                nse->exists = ok;
            }
        }
    }
    return ok;
}

bool ensureNamespace(const char* ns) {
    if (!validName(ns)) return false;
    const AsyncWriterHooks* hooks = s_asyncHooks.load(std::memory_order_acquire);
    if (!hooks) {
        Preferences p;
        if (!p.begin(ns, false)) return false;
        p.end();
        StoreLock lock;
        if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
        return true;
    }
    {
        StoreLock lock;
        NsEntry* nse = getOrCreateNsUnlocked(ns);
        if (!nse) return false;
        if (nse->exists && !nse->dirtyClear) {
            ++s_hits;
            return true;
        }
        nse->exists      = true;
        nse->dirtyEnsure = true;
        ++nse->ensureGen;
        ++s_enqueued;
    }
    scheduleAsyncDrain();
    return true;
}

bool hasKey(const char* ns, const char* key, bool readOnly) {
    if (!validName(ns) || !validName(key)) return false;
    {
        StoreLock lock;
        if (ShadowEntry* e = findEntryUnlocked(ns, key)) {
            ++s_hits;
            e->lastAccess = ++s_accessSeq;
            return e->knownPresent;
        }
        ++s_misses;
    }
    Preferences p;
    if (!p.begin(ns, readOnly)) return false;
    const bool present = p.isKey(key);
    p.end();
    if (!present) {
        StoreLock lock;
        if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
        if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
            if (!e->dirty && !e->dirtyDelete && e->writeGen == 0u) {
                releaseEntryDataUnlocked(*e);
                e->knownPresent = false;
                e->kind         = ValueKind::None;
                e->lastAccess   = ++s_accessSeq;
            }
        }
    }
    return present;
}

static bool removeKeyImpl(const char* ns, const char* key, bool onlyIfPresent) {
    const AsyncWriterHooks* hooks = s_asyncHooks.load(std::memory_order_acquire);
    if (!hooks) {
        Preferences p;
        if (!p.begin(ns, false)) return false;
        const bool ok = onlyIfPresent ? (!p.isKey(key) || p.remove(key)) : p.remove(key);
        p.end();
        if (ok && validName(ns) && validName(key)) {
            StoreLock lock;
            if (ShadowEntry* e = getOrCreateEntryUnlocked(ns, key)) {
                releaseEntryDataUnlocked(*e);
                e->knownPresent = false;
                e->dirty        = false;
                e->dirtyDelete  = false;
                e->kind         = ValueKind::None;
                ++e->writeGen;
                e->lastAccess   = ++s_accessSeq;
            }
        }
        return ok;
    }

    if (!validName(ns) || !validName(key)) return false;
    {
        StoreLock lock;
        if (NsEntry* nse = getOrCreateNsUnlocked(ns)) nse->exists = true;
        ShadowEntry* e = getOrCreateEntryUnlocked(ns, key);
        if (!e) return false;
        releaseEntryDataUnlocked(*e);
        e->knownPresent = false;
        e->dirty        = false;
        e->dirtyDelete  = true;
        e->kind         = ValueKind::None;
        ++e->writeGen;
        e->lastAccess   = ++s_accessSeq;
        ++s_enqueued;
    }
    scheduleAsyncDrain();
    return true;
}

bool removeKey(const char* ns, const char* key) {
    return removeKeyImpl(ns, key, false);
}

bool removeKeyIfPresent(const char* ns, const char* key) {
    return removeKeyImpl(ns, key, true);
}

bool clearNamespace(const char* ns) {
    const AsyncWriterHooks* hooks = s_asyncHooks.load(std::memory_order_acquire);
    if (!hooks) {
        Preferences p;
        if (!p.begin(ns, false)) return false;
        const bool ok = p.clear();
        p.end();
        if (ok && validName(ns)) {
            StoreLock lock;
            if (s_entries) {
                for (size_t i = 0; i < kMaxEntries; ++i) {
                    if (s_entries[i].inUse && strcmp(s_entries[i].ns, ns) == 0) {
                        releaseEntryDataUnlocked(s_entries[i]);
                        s_entries[i].knownPresent = false;
                        s_entries[i].dirty        = false;
                        s_entries[i].dirtyDelete  = false;
                        s_entries[i].kind         = ValueKind::None;
                        ++s_entries[i].writeGen;
                    }
                }
            }
            if (NsEntry* nse = getOrCreateNsUnlocked(ns)) {
                nse->exists      = true;
                nse->dirtyClear  = false;
                ++nse->clearGen;
            }
        }
        return ok;
    }

    if (!validName(ns)) return false;
    {
        StoreLock lock;
        if (!ensureTablesUnlocked()) return false;
        // Mark all cached keys in this namespace absent & clean so no pre-clear
        // dirty writes survive past the namespace clear.
        for (size_t i = 0; i < kMaxEntries; ++i) {
            if (s_entries[i].inUse && strcmp(s_entries[i].ns, ns) == 0) {
                releaseEntryDataUnlocked(s_entries[i]);
                s_entries[i].knownPresent = false;
                s_entries[i].dirty        = false;
                s_entries[i].dirtyDelete  = false;
                s_entries[i].kind         = ValueKind::None;
                ++s_entries[i].writeGen;
            }
        }
        NsEntry* nse = getOrCreateNsUnlocked(ns);
        if (!nse) return false;
        nse->exists      = true;
        nse->dirtyClear  = true;
        nse->dirtyEnsure = false;
        ++nse->clearGen;
        ++s_enqueued;
    }
    scheduleAsyncDrain();
    return true;
}

size_t freeEntries(const char* ns) {
    Preferences p;
    if (!p.begin(ns, false)) return 0u;
    const size_t entries = p.freeEntries();
    p.end();
    return entries;
}

// ── Async Write-Back Engine (storage_task) ───────────────────────────────────

void registerAsyncWriter(const AsyncWriterHooks* hooks) {
    s_asyncHooks.store(hooks, std::memory_order_release);
}

size_t drainPendingWrites(size_t maxOps) {
    size_t completed = 0u;

    for (;;) {
        if (maxOps > 0u && completed >= maxOps) break;

        // Phase 1: Pending namespace clears MUST execute before subsequent key writes.
        {
            char ns[kNameCap] = {};
            uint32_t gen = 0u;
            bool found = false;
            {
                StoreLock lock;
                if (s_namespaces) {
                    for (size_t i = 0; i < kMaxNamespaces; ++i) {
                        if (s_namespaces[i].inUse && s_namespaces[i].dirtyClear) {
                            copyName(ns, s_namespaces[i].ns);
                            gen = s_namespaces[i].clearGen;
                            found = true;
                            break;
                        }
                    }
                }
            }
            if (found) {
                Preferences p;
                bool ok = false;
                if (p.begin(ns, false)) {
                    ok = p.clear();
                    p.end();
                }
                StoreLock lock;
                if (NsEntry* nse = findNsUnlocked(ns)) {
                    if (nse->clearGen == gen) nse->dirtyClear = false;
                }
                if (ok) ++s_committed;
                else ++s_errors;
                ++completed;
                continue;
            }
        }

        // Phase 2: Pending namespace ensures.
        {
            char ns[kNameCap] = {};
            uint32_t gen = 0u;
            bool found = false;
            {
                StoreLock lock;
                if (s_namespaces) {
                    for (size_t i = 0; i < kMaxNamespaces; ++i) {
                        if (s_namespaces[i].inUse && s_namespaces[i].dirtyEnsure) {
                            copyName(ns, s_namespaces[i].ns);
                            gen = s_namespaces[i].ensureGen;
                            found = true;
                            break;
                        }
                    }
                }
            }
            if (found) {
                Preferences p;
                bool ok = p.begin(ns, false);
                if (ok) p.end();
                StoreLock lock;
                if (NsEntry* nse = findNsUnlocked(ns)) {
                    if (nse->ensureGen == gen) nse->dirtyEnsure = false;
                }
                if (ok) ++s_committed;
                else ++s_errors;
                ++completed;
                continue;
            }
        }

        // Phase 3: Pending key deletions.
        {
            char ns[kNameCap] = {};
            char key[kNameCap] = {};
            uint32_t gen = 0u;
            bool found = false;
            {
                StoreLock lock;
                if (s_entries) {
                    for (size_t i = 0; i < kMaxEntries; ++i) {
                        if (s_entries[i].inUse && s_entries[i].dirtyDelete) {
                            copyName(ns, s_entries[i].ns);
                            copyName(key, s_entries[i].key);
                            gen = s_entries[i].writeGen;
                            found = true;
                            break;
                        }
                    }
                }
            }
            if (found) {
                Preferences p;
                bool ok = false;
                if (p.begin(ns, false)) {
                    ok = !p.isKey(key) || p.remove(key);
                    p.end();
                }
                StoreLock lock;
                if (ShadowEntry* e = findEntryUnlocked(ns, key)) {
                    if (e->writeGen == gen) e->dirtyDelete = false;
                }
                if (ok) ++s_committed;
                else ++s_errors;
                ++completed;
                continue;
            }
        }

        // Phase 4: Pending scalar / string / blob writes.
        {
            char ns[kNameCap] = {};
            char key[kNameCap] = {};
            ValueKind kind = ValueKind::None;
            uint32_t scalarVal = 0u;
            uint32_t gen = 0u;
            uint8_t* dynCopy = nullptr;
            uint16_t dynLen = 0u;
            bool found = false;
            bool allocError = false;
            {
                StoreLock lock;
                if (s_entries) {
                    for (size_t i = 0; i < kMaxEntries; ++i) {
                        if (s_entries[i].inUse && s_entries[i].dirty) {
                            copyName(ns, s_entries[i].ns);
                            copyName(key, s_entries[i].key);
                            kind      = s_entries[i].kind;
                            scalarVal = s_entries[i].scalarVal;
                            gen       = s_entries[i].writeGen;
                            dynLen    = s_entries[i].dynLen;
                            if (kind == ValueKind::String || kind == ValueKind::Blob) {
                                dynCopy = static_cast<uint8_t*>(shadowAlloc(dynLen + 1u));
                                if (!dynCopy) {
                                    allocError = true;
                                    // Clear dirty flag to avoid spinning forever on OOM.
                                    s_entries[i].dirty = false;
                                    ++s_errors;
                                } else {
                                    if (dynLen > 0u && s_entries[i].dynData) {
                                        memcpy(dynCopy, s_entries[i].dynData, dynLen);
                                    }
                                    dynCopy[dynLen] = '\0';
                                }
                            }
                            found = true;
                            break;
                        }
                    }
                }
            }
            if (!found) break;
            if (allocError) {
                ++completed;
                continue;
            }

            bool ok = false;
            if (kind == ValueKind::String) {
                ok = directPutString(ns, key, reinterpret_cast<const char*>(dynCopy));
            } else if (kind == ValueKind::Blob) {
                ok = directPutBlob(ns, key, dynCopy, dynLen);
            } else {
                ok = directPutScalar(ns, key, kind, scalarVal);
            }
            shadowFree(dynCopy);

            {
                StoreLock lock;
                if (ShadowEntry* e = findEntryUnlocked(ns, key)) {
                    // Only clear dirty if no newer write raced with our flash commit.
                    if (e->writeGen == gen) e->dirty = false;
                }
                if (ok) ++s_committed;
                else ++s_errors;
            }
            ++completed;
            continue;
        }
    }

    return completed;
}

bool flushSync(uint32_t timeoutMs) {
    const AsyncWriterHooks* hooks = s_asyncHooks.load(std::memory_order_acquire);
    if (hooks && hooks->flushSync) {
        return hooks->flushSync(timeoutMs);
    }
    (void)drainPendingWrites(0u);
    return true;
}

void invalidateShadow() {
    StoreLock lock;
    if (s_entries) {
        for (size_t i = 0; i < kMaxEntries; ++i) {
            if (s_entries[i].inUse && !s_entries[i].dirty && !s_entries[i].dirtyDelete) {
                releaseEntryDataUnlocked(s_entries[i]);
                memset(&s_entries[i], 0, sizeof(ShadowEntry));
            }
        }
    }
    if (s_namespaces) {
        for (size_t i = 0; i < kMaxNamespaces; ++i) {
            if (s_namespaces[i].inUse && !s_namespaces[i].dirtyClear && !s_namespaces[i].dirtyEnsure) {
                memset(&s_namespaces[i], 0, sizeof(NsEntry));
            }
        }
    }
}

ShadowStats shadowStats() {
    ShadowStats st{};
    StoreLock lock;
    st.hits           = s_hits;
    st.misses         = s_misses;
    st.asyncEnqueued  = s_enqueued;
    st.asyncCommitted = s_committed;
    st.asyncErrors    = s_errors;
    if (s_entries) {
        for (size_t i = 0; i < kMaxEntries; ++i) {
            if (s_entries[i].inUse) {
                ++st.cachedEntries;
                if (s_entries[i].dirty || s_entries[i].dirtyDelete) ++st.dirtyEntries;
            }
        }
    }
    if (s_namespaces) {
        for (size_t i = 0; i < kMaxNamespaces; ++i) {
            if (s_namespaces[i].inUse &&
                (s_namespaces[i].dirtyClear || s_namespaces[i].dirtyEnsure)) {
                ++st.dirtyEntries;
            }
        }
    }
    return st;
}

}}  // namespace core::store
