"""Upload-queue account gaps F-A..F-D, against the actual code.

F-A  phone_link hands the phone only items owned by the phone's (= Kami's)
     account: classify() like Wi-Fi; SentHere retired, Unowned claimed,
     Foreign/Declined/Unavailable held; the offer needs a signed-in, verified
     identity and the phone's same-account proof (static checks).
F-B  a phone receipt writes the receipt's "sent" line and retires the index.
F-C  uploadWithGalleryReceipt pins one backend request: doUpload gets it,
     and a revision change before the send aborts without sending.
F-D  device_reset::factoryReset clears bonds, the outbox journal, the account
     mapping and secrets, and never touches media.
"""
from pathlib import Path
import re, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
pl = (ROOT / 'src/services/phone_link.cpp').read_text()
uq = (ROOT / 'src/upload_queue.cpp').read_text()
dr = (ROOT / 'src/services/device_reset.cpp').read_text()
def fn(s, signature):
    a = s.index(signature); i = s.index('{', a) + 1; depth = 1
    while depth: depth += (s[i] == '{') - (s[i] == '}'); i += 1
    return s[a:i]

# ---- static contract checks (F-A gates, hello proof) -----------------------
gate = pl[pl.index('const bool mayOffer'):pl.index('uint32_t bytes = 0, modified = 0;', pl.index('const bool mayOffer'))]
assert 'accountLinked()' in gate and 'identityKnown()' in gate and 's_phoneSameAccount' in gate, gate
assert 'testBackendActive()' in gate
hello = pl[pl.index('if (!strcmp(op, "hello")) {'):pl.index('JsonDocument doc;', pl.index('if (!strcmp(op, "hello")) {'))]
assert 'args["account"]["owner"]' in hello and 'phoneIdentity' in hello and 'owner[0] && phoneOwner[0]' in hello
offer = pl[pl.index('const bool mayOffer'):pl.index('Serial.printf("[uplink] offer queue item')]
assert 'phoneMayCarry(' in offer and 'recordPhoneDelivery(' in offer
# Flow 6: a hotspot ap.receipt records the delivery with the same owner rule.
apr = pl[pl.index('if (!strcmp(op, "ap.receipt"))'):pl.index('} else if (!strcmp(op, "relay.status"))')]
assert 'phoneMayCarry(path' in apr and 'recordPhoneDelivery(path' in apr and 'markDeliveredByPhone(path)' in apr
assert 's_phoneSameAccount' in apr and 'identityKnown()' in apr and 'strchr(name, \'/\')' in apr

code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <atomic>
std::vector<std::string> calls;
struct { template<class... T> void printf(const char*, T...) {} void println(const char*) {} } Serial;
namespace hal { namespace sd { bool infoOk = true; bool fileInfo(const char*, size_t& b, uint32_t& m) { b = 1234; m = 77; return infoOk; } } }
namespace services { namespace gallery_receipt {
enum class Ownership { Unavailable, SentHere, Unowned, Mine, Declined, Foreign };
Ownership next = Ownership::Mine; bool claimOk = true, rememberOk = true;
bool tracked(const char* p) { return !strncmp(p, "/photos/", 8) || !strncmp(p, "/recordings/", 12); }
Ownership classify(const char*, bool upgrade) { assert(upgrade); calls.push_back("classify"); return next; }
bool claimUnowned(const char*) { calls.push_back("claim"); return claimOk; }
bool remember(const char*, uint32_t b, uint32_t m) { assert(b == 1234 && m == 77); calls.push_back("sent-line"); return rememberOk; }
}}
namespace services { namespace media_upload_index { bool forget(const char*) { calls.push_back("forget"); return true; } } }
''' + fn(pl, 'enum class PhoneCarry : uint8_t') if False else ''
# PhoneCarry is a one-line enum; take it with the two functions.
enum_line = re.search(r'enum class PhoneCarry : uint8_t \{[^}]*\};', pl).group(0)
code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
std::vector<std::string> calls;
namespace hal { namespace sd { bool infoOk = true; bool fileInfo(const char*, size_t& b, uint32_t& m) { b = 1234; m = 77; return infoOk; } } }
namespace services { namespace gallery_receipt {
enum class Ownership { Unavailable, SentHere, Unowned, Mine, Declined, Foreign };
Ownership next = Ownership::Mine; bool claimOk = true, rememberOk = true;
bool tracked(const char* p) { return !strncmp(p, "/photos/", 8) || !strncmp(p, "/recordings/", 12); }
Ownership classify(const char*, bool upgrade) { assert(upgrade); calls.push_back("classify"); return next; }
bool claimUnowned(const char*) { calls.push_back("claim"); return claimOk; }
bool remember(const char*, uint32_t b, uint32_t m) { assert(b == 1234 && m == 77); calls.push_back("sent-line"); return rememberOk; }
}}
namespace services { namespace media_upload_index { bool forget(const char*) { calls.push_back("forget"); return true; } } }
''' + enum_line + '\n' + fn(pl, 'PhoneCarry phoneMayCarry(const char* path, uint32_t& bytes, uint32_t& modified)') + '\n' + \
    fn(pl, 'bool recordPhoneDelivery(const char* path, uint32_t bytes, uint32_t modified)') + r'''
using O = services::gallery_receipt::Ownership;
int main() {
  uint32_t b, m;
  // F-A: ownership decides, exactly like a Wi-Fi upload.
  services::gallery_receipt::next = O::Mine; assert(phoneMayCarry("/photos/IMG_1.jpg", b, m) == PhoneCarry::Send && b == 1234);
  services::gallery_receipt::next = O::SentHere; assert(phoneMayCarry("/photos/IMG_1.jpg", b, m) == PhoneCarry::AlreadySent);
  for (O o : {O::Foreign, O::Declined, O::Unavailable}) { services::gallery_receipt::next = o; assert(phoneMayCarry("/photos/IMG_1.jpg", b, m) == PhoneCarry::Hold); }
  calls.clear(); services::gallery_receipt::next = O::Unowned; assert(phoneMayCarry("/photos/IMG_1.jpg", b, m) == PhoneCarry::Send);
  assert((calls == std::vector<std::string>{"classify", "claim"}));
  services::gallery_receipt::claimOk = false; assert(phoneMayCarry("/photos/IMG_1.jpg", b, m) == PhoneCarry::Hold);
  services::gallery_receipt::claimOk = true;
  hal::sd::infoOk = false; assert(phoneMayCarry("/photos/IMG_1.jpg", b, m) == PhoneCarry::Hold); hal::sd::infoOk = true;
  calls.clear(); assert(phoneMayCarry("/upload_queue/test-phone1.jpg", b, m) == PhoneCarry::Send && calls.empty());  // no owner record
  // F-B: a phone receipt writes the sent line and retires the index (so no Wi-Fi re-upload after reboot).
  calls.clear(); assert(recordPhoneDelivery("/photos/IMG_1.jpg", 1234, 77));
  assert((calls == std::vector<std::string>{"sent-line", "forget"}));
  services::gallery_receipt::rememberOk = false; calls.clear();
  assert(!recordPhoneDelivery("/photos/IMG_1.jpg", 1234, 77) && (calls == std::vector<std::string>{"sent-line"}));
  calls.clear(); assert(recordPhoneDelivery("/upload_queue/test-phone1.jpg", 0, 0) && (calls == std::vector<std::string>{"forget"}));
  puts("PASS F-A/F-B: phone gets only this account's items (SentHere retired, Unowned claimed, others held); receipt writes the sent line");
}
'''
with tempfile.TemporaryDirectory() as d:
    p = Path(d); (p / 'ab.cpp').write_text(code)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', str(p / 'ab.cpp'), '-o', str(p / 'ab')], check=True)
    subprocess.run([str(p / 'ab')], check=True)

# ---- Videos and backend changes (static contract checks) ---------------------
vu = (ROOT / 'src/services/video_upload.cpp').read_text()
adv = vu[vu.index('Result advance('):]
# A plain-http (dev override) backend defers videos instead of the HTTPS-only
# transfer's "Video binding invalid" permanent failure.
assert adv.index('"Video upload needs an https backend"') < adv.index('if(strcmp(fingerprint,w.record.backendBinding))')
# Same account with a new key/token re-binds (reauthorize) instead of failing.
assert 'reauthorize(id,w.backend.backend)' in adv and 'Access::SameAccount' in adv
up = (ROOT / 'src/services/uploads.cpp').read_text()
assert 'httpsBackend && queue->videoWorkWaiting()' in up
# ---- F-C: pinned backend request --------------------------------------------
body = fn(uq, 'UploadQueue::UploadResult UploadQueue::uploadWithGalleryReceipt(QueueItem& item)')
body = body.replace('UploadQueue::UploadResult UploadQueue::uploadWithGalleryReceipt', 'UploadResult Q::uploadWithGalleryReceipt')
c_code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#define ESP_PLATFORM_HOST_TEST

struct { template<class... T> void printf(const char*, T...) {} } Serial;
enum class UploadResultKind { HttpResponse, RetryableFailure, PermanentItemFailure, GlobalDeferral, Aborted, Progress, Withdrawn, SessionRetry };
struct UploadResult { UploadResultKind kind; int httpCode; bool attemptStarted; uint32_t deferMs; };
struct QueueItem { char type[8] = "image"; char filePath[64] = "/photos/IMG_1.jpg"; char id[24] = "IMG_1.jpg"; char lastError[64] = ""; bool deleteAfterUpload = false; };
namespace core { namespace secrets {
struct BackendConfig { char url[64] = "http://x"; char apiKey[64] = "k"; };
struct BackendRequest { BackendConfig backend; char token[8]; uint32_t revision; };
uint32_t revision = 5; int reads = 0, bumpAfterReads = -1;
BackendRequest backendRequest() { BackendRequest r{}; if (bumpAfterReads >= 0 && reads++ >= bumpAfterReads) revision = 6; r.revision = revision; return r; }
}}
namespace services { namespace media_upload { struct C { void set(int, int) {} }; C& current() { static C c; return c; } } }
namespace hal { namespace sd { bool fileInfo(const char*, size_t& b, uint32_t& m) { b = 10; m = 1; return true; } } }
namespace services { namespace gallery_receipt {
enum class Ownership { Unavailable, SentHere, Unowned, Mine, Declined, Foreign };
Ownership classify(const char*, bool) { return Ownership::Mine; }
Ownership adoptLegacyRequest(const char*, const char*) { return Ownership::Mine; }
bool claimUnowned(const char*) { return true; } bool remember(const char*, uint32_t, uint32_t) { return true; }
}}
namespace services { namespace media_upload_index { bool forget(const char*) { return true; } } }
namespace services { namespace video_upload { struct Resume { char backendBinding[65]; }; enum class Load { Ready, Missing }; Load load(const char*, Resume&) { return Load::Missing; } } }
static bool receiptBacked(const char*) { return true; }
int sends = 0; uint32_t sentRevision = 0;
struct Q {
  UploadResult doUpload(QueueItem&, const core::secrets::BackendRequest* pinned) { ++sends; sentRevision = pinned ? pinned->revision : 0; return {UploadResultKind::HttpResponse, 200, true, 0}; }
  UploadResult doVideoUpload(QueueItem&) { return {UploadResultKind::HttpResponse, 200, true, 0}; }
  UploadResult uploadWithGalleryReceipt(QueueItem& item);
};
''' + body + r'''
int main() {
  Q q; QueueItem item;
  // Unchanged account: the send carries the revision classify() ran against.
  auto r = q.uploadWithGalleryReceipt(item); assert(sends == 1 && sentRevision == 5 && r.httpCode == 200);
  // Account changes between classify and send: nothing is sent.
  core::secrets::revision = 5; core::secrets::reads = 0; core::secrets::bumpAfterReads = 1; sends = 0;
  r = q.uploadWithGalleryReceipt(item);
  assert(sends == 0 && r.kind == UploadResultKind::GlobalDeferral && strstr(item.lastError, "Account changed"));
  puts("PASS F-C: one pinned key/owner per send; an account change before the send aborts it");
}
'''
c_code = c_code.replace('#if defined(ESP_PLATFORM) || defined(ARDUINO)', '#if 0')
with tempfile.TemporaryDirectory() as d:
    p = Path(d); (p / 'c.cpp').write_text(c_code)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', '-Wno-unused-function', str(p / 'c.cpp'), '-o', str(p / 'c')], check=True)
    subprocess.run([str(p / 'c')], check=True)

# ---- F-D: factory reset owner -------------------------------------------------
d_code = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
std::vector<std::string> calls; bool bondsOk = true;
struct { template<class... T> void printf(const char*, T...) {} } Serial;
namespace core { namespace secrets { bool factoryReset() { calls.push_back("secrets"); return true; } } }
namespace core { namespace store { bool clearNamespace(const char* ns) { calls.push_back(std::string("nvs:") + ns); return true; } } }
namespace hal { namespace ble { bool deleteAllBonds() { calls.push_back("bonds"); return bondsOk; } int bondCount() { return bondsOk ? 0 : 1; } } }
namespace services { namespace outbox {
static constexpr size_t kMaxPendingTurns = 4u; struct PendingTurnData { char turnId[37]; char path[96]; unsigned samples, recordedAt; };
size_t listPendingTurns(PendingTurnData* out, size_t) { strcpy(out[0].path, "/kami/pending_turns/t1.pcm"); return 1; }
bool wipeForFactoryReset() { calls.push_back("outbox"); return true; } } }
namespace hal { namespace sd { bool removeFile(const char* p) { calls.push_back(std::string("rm:") + p); return true; }
bool removeDir(const char* p) { calls.push_back(std::string("rmdir:") + p); return true; } } }
namespace services { namespace device_reset { struct Result { bool secrets = false, bonds = false, outbox = false, accounts = false;
  bool ok() const { return secrets && bonds && outbox && accounts; } }; Result factoryReset(); } }
namespace services { namespace device_reset {
''' + dr[dr.index('namespace services { namespace device_reset {') + len('namespace services { namespace device_reset {'):dr.rindex('}}')] + r'''
}}
int main() {
  auto r = services::device_reset::factoryReset();
  assert(r.ok());
  assert((calls == std::vector<std::string>{"bonds", "outbox", "nvs:video_accounts", "secrets"}));
  for (auto& c : calls) assert(c.find("photos") == std::string::npos && c.find("videos") == std::string::npos &&
                               c.find("recordings") == std::string::npos);
  calls.clear(); bondsOk = false; r = services::device_reset::factoryReset(); assert(!r.ok() && !r.bonds && r.secrets);
  puts("PASS F-D: factory reset clears bonds, upload journal (queue/receipts/owner), account mapping and secrets; media untouched; failures reported");
}
'''
d_code = d_code.replace('#include "services/device_reset.h"', '').replace('#include "hal/hal_sd.h"', '')
with tempfile.TemporaryDirectory() as d:
    p = Path(d); (p / 'd.cpp').write_text(d_code)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', str(p / 'd.cpp'), '-o', str(p / 'd')], check=True)
    subprocess.run([str(p / 'd')], check=True)
