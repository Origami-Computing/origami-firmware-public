#include "services/ota_access.h"
#include "core/store.h"
#include <cstring>
namespace services { namespace ota_access {
namespace {
char confirmedKey[kKeySize] = {};
Role confirmedRole = Role::Unknown;
bool valid(const char* key) {
    if (!key || strlen(key) != kKeySize - 1) return false;
    for (const char* c = key; *c; ++c)
        if (!(*c >= '0' && *c <= '9') && !(*c >= 'a' && *c <= 'f')) return false;
    return true;
}
}
bool read(char (&key)[kKeySize]) {
    key[0] = 0;
    // Shares the factory-reset namespace; no baked fallback or persisted role.
    // Unprovisioned devices are normal. Avoid NVS error logs on every
    // menu availability query without caching credentials or changing NVS.
    char value[kKeySize] = {};
    if (!core::store::getString("secrets", "ota_access", value, sizeof(value), /*readOnly=*/true)) return false;
    if (!valid(value)) return false;
    memcpy(key, value, kKeySize);
    return true;
}
bool store(const char* key) {
    if (!key || (*key && !valid(key))) return false;
    const bool ok = *key ? core::store::putString("secrets", "ota_access", key)
                         : core::store::removeKeyIfPresent("secrets", "ota_access");
    if (ok) { memset(confirmedKey, 0, sizeof(confirmedKey)); confirmedRole = Role::Unknown; }
    return ok;
}
void confirm(const char* key, Role role) {
    memset(confirmedKey, 0, sizeof(confirmedKey));
    confirmedRole = Role::Unknown;
    char current[kKeySize];
    if (key && read(current) && strcmp(current, key) == 0) {
        memcpy(confirmedKey, current, kKeySize);
        confirmedRole = role;
    }
}
Role role() {
    char current[kKeySize];
    return read(current) && strcmp(current, confirmedKey) == 0 ? confirmedRole : Role::Unknown;
}
} }
