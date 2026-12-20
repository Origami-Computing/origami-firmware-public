#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core { namespace store {
    // Writes return true only when Preferences reports the complete value saved.
    uint32_t getU32(const char* ns, const char* key, uint32_t def = 0);
    bool     putU32(const char* ns, const char* key, uint32_t val);
    uint16_t getU16(const char* ns, const char* key, uint16_t def = 0);
    bool     putU16(const char* ns, const char* key, uint16_t val);
    uint8_t  getU8 (const char* ns, const char* key, uint8_t  def = 0);
    bool     putU8 (const char* ns, const char* key, uint8_t  val);
    int8_t   getI8 (const char* ns, const char* key, int8_t   def = 0);
    bool     putI8 (const char* ns, const char* key, int8_t   val);
    bool     getBool(const char* ns, const char* key, bool def = false);
    bool     putBool(const char* ns, const char* key, bool val);
    bool     getBlob(const char* ns, const char* key, void* data, size_t len);
    bool     putBlob(const char* ns, const char* key, const void* data, size_t len);
    bool     getBlobRw(const char* ns, const char* key, void* data, size_t len);
    size_t   blobLength(const char* ns, const char* key, bool readOnly = true);

    // Read-only scalar queries (never create missing namespaces).
    uint32_t getU32Ro(const char* ns, const char* key, uint32_t def = 0);
    uint16_t getU16Ro(const char* ns, const char* key, uint16_t def = 0);
    uint8_t  getU8Ro (const char* ns, const char* key, uint8_t  def = 0);
    int8_t   getI8Ro (const char* ns, const char* key, int8_t   def = 0);
    bool     getBoolRo(const char* ns, const char* key, bool def = false);

    // String helpers. getString returns true iff the namespace opened and key
    // exists (an empty stored string writes "" and returns true).
    bool     getString(const char* ns, const char* key, char* out, size_t outCap, bool readOnly = true);
    bool     putString(const char* ns, const char* key, const char* val);

    // Namespace and key management.
    bool     namespaceExists(const char* ns);
    bool     ensureNamespace(const char* ns);
    bool     hasKey(const char* ns, const char* key, bool readOnly = true);
    bool     removeKey(const char* ns, const char* key);
    bool     removeKeyIfPresent(const char* ns, const char* key);
    bool     clearNamespace(const char* ns);
    size_t   freeEntries(const char* ns);

    // RAM-cached NVS shadow & async write-back hooks (installed by storage_actor).
    // Before registration (early boot and host direct-write tests), writes commit
    // synchronously to Preferences. After registration, reads serve instantaneously
    // from the PSRAM shadow cache and writes commit asynchronously on storage_task.
    struct AsyncWriterHooks {
        void (*scheduleDrain)();              // Non-blocking wakeup for storage_task.
        bool (*flushSync)(uint32_t timeoutMs); // Synchronous FIFO barrier on storage_task.
    };

    void   registerAsyncWriter(const AsyncWriterHooks* hooks);
    // Called exclusively by storage_task (or inline before task startup).
    // Commits pending dirty shadow entries to NVS flash. maxOps==0 drains all.
    size_t drainPendingWrites(size_t maxOps = 0);
    // Synchronous durability barrier for sleep, restart, account wipe, and OTA commit.
    bool   flushSync(uint32_t timeoutMs = 3000u);
    // Clears clean cached entries (e.g. after raw nvs_erase_all during device scrub).
    void   invalidateShadow();

    struct ShadowStats {
        uint32_t hits;
        uint32_t misses;
        uint32_t asyncEnqueued;
        uint32_t asyncCommitted;
        uint32_t asyncErrors;
        uint32_t cachedEntries;
        uint32_t dirtyEntries;
    };
    ShadowStats shadowStats();
}}
