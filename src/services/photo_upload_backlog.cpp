#include "services/photo_upload_backlog.h"
#include "services/gallery_receipt.h"
#include "hal/hal_sd.h"
#include "hal/hal_photo_catalog.h"
#include "core/secrets.h"
#include "services/video_upload_accounts.h"
#include "core/exif_capture_time.h"
#include <Arduino.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#if __has_include(<esp_heap_caps.h>)
#include <esp_heap_caps.h>
#define SCAN_ALLOC(bytes) heap_caps_malloc((bytes), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#else
#define SCAN_ALLOC(bytes) malloc(bytes)
#endif

namespace services { namespace photo_upload_backlog {
namespace {
hal::sd::DirectoryReader directory;
std::atomic<uint32_t> revision{1};
std::atomic<bool> reconciliationRequested{true};
// One packed observation keeps count and completion baseline coherent for UI.
portMUX_TYPE observationMux=portMUX_INITIALIZER_UNLOCKED;
uint32_t cachedCount=0,cachedConfirmed=0;
Adoption cachedAdoption;
uint32_t scanCount=0,scanConfirmed=0,scanRevision=0,accountRevision=0,identityRevision=0,nextScan=0;
uint32_t scanForeign=0,scanDeclined=0;
bool scanning=false;
// Entry name and path for the scan. Not on the 6 KiB svc stack (a video enqueue
// below descends through the upload index into FatFS) and not in internal RAM,
// whose largest block admits the upload worker and TLS: PSRAM, allocated once.
struct ScanPaths {char name[256];char path[272];};
ScanPaths* scanPaths=nullptr;
uint8_t folder=0;  // 0 = /photos, 1 = /videos
constexpr const char* kFolders[2]={"/photos","/videos"};
// Adoption answer: requested by the UI, applied by the next full pass.
enum : uint8_t {NoAnswer,AnswerYes,AnswerNo};
std::atomic<uint8_t> requestedAnswer{NoAnswer};
std::atomic<bool> requestedIncludeDeclined{false};
uint8_t passAnswer=NoAnswer;bool passIncludeDeclined=false;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
std::atomic<bool> discoveryPaused{false};
std::atomic<uint32_t> discoveryTicks{0},discoveryEntries{0},discoveryMs{0},discoveryMaxMs{0};
struct DiscoveryTiming {
    uint32_t start=millis();
    ~DiscoveryTiming(){const uint32_t elapsed=millis()-start;discoveryTicks.fetch_add(1);discoveryMs.fetch_add(elapsed);
        uint32_t previous=discoveryMaxMs.load();while(elapsed>previous&&!discoveryMaxMs.compare_exchange_weak(previous,elapsed)){} }
};
#endif
bool close() {hal::sd::closeDirectory(directory);scanning=directory.handle!=nullptr;return !scanning;}
// Finished recordings only: an in-progress capture is still "<name>.avi.part".
bool isVideo(const char* name) {
    const size_t n=strlen(name);
    return n>4 && !strcasecmp(name+n-4,".avi");
}
}
// Not inlined: its 1 KiB EXIF prefix must not stay in the scan frame while a
// video enqueue descends through the upload index into FatFS (6 KiB svc stack).
__attribute__((noinline)) uint32_t capturedAt(const char* path) {
    // Our bounded EXIF block is at the start of the original JPEG. Preserve its
    // UTC capture time across overflow/reboot; never substitute the upload time.
    char prefix[1025];
    const size_t bytes=hal::sd::readFile(path,prefix,sizeof(prefix));
    core::exif::CaptureTime time{};
    if(!core::exif::readCaptureTime(reinterpret_cast<const uint8_t*>(prefix),bytes,time) || !time.hasOffset)return 0;
    const int64_t utc=core::exif::toUnix(time);
    return utc>0 && utc<=UINT32_MAX ? uint32_t(utc) : 0;
}
void changed(){
    portENTER_CRITICAL(&observationMux);
    revision.fetch_add(1);reconciliationRequested.store(true);
    portEXIT_CRITICAL(&observationMux);
}
void saved(const UploadQueue::Counts& queue) {
    portENTER_CRITICAL(&observationMux);
    const uint32_t completed=queue.confirmedPhotos>=cachedConfirmed ? queue.confirmedPhotos-cachedConfirmed : 0;
    const uint32_t remaining=completed<cachedCount ? cachedCount-completed : 0;
    cachedCount=(remaining>uint32_t(queue.photos) ? remaining : uint32_t(queue.photos))+1;
    cachedConfirmed=queue.confirmedPhotos;
    revision.fetch_add(1);
    portEXIT_CRITICAL(&observationMux);
}
uint32_t pending(const UploadQueue::Counts& queue) {
    portENTER_CRITICAL(&observationMux);
    const uint32_t completed=queue.confirmedPhotos>=cachedConfirmed ? queue.confirmedPhotos-cachedConfirmed : 0;
    const uint32_t count=completed<cachedCount ? cachedCount-completed : 0;
    portEXIT_CRITICAL(&observationMux);
    return count>uint32_t(queue.photos) ? count : uint32_t(queue.photos);
}
Adoption adoption(){
    portENTER_CRITICAL(&observationMux);const Adoption value=cachedAdoption;portEXIT_CRITICAL(&observationMux);
    return value;
}
void requestAdoption(bool yes,bool includeDeclined){
    requestedIncludeDeclined.store(includeDeclined);
    requestedAnswer.store(yes?AnswerYes:AnswerNo);
    changed();
}
bool adoptionPending(){return requestedAnswer.load()!=NoAnswer||passAnswer!=NoAnswer;}
void tick(UploadQueue& queue) {
    if(!hal::sd::mounted() || queue.uploadPaused() || queue.workerRunning())return;
    // Until the account identity is known, receipts naming another tag cannot be
    // classified (Unavailable): a scan would only read the card and decide nothing.
    // The identity change bumps video_upload_accounts::revision(), which rescans.
    if(!video_upload_accounts::identityKnown())return;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if(discoveryPaused.load())return;
    DiscoveryTiming timing;
#endif
    const auto counts=queue.counts();
    const auto configRevision=core::secrets::backendRequest().revision;
    // A newly verified (or changed) account identity reclassifies everything and
    // upgrades matching receipt lines to the stable owner tag in the background.
    const uint32_t identity=video_upload_accounts::revision();
    const uint32_t generation=revision.load();
    if(scanning && (scanRevision!=generation || scanConfirmed!=counts.confirmedPhotos ||
                    accountRevision!=configRevision || identityRevision!=identity) && !close())return;
    if(!scanning) {
        if(!reconciliationRequested.load() && accountRevision==configRevision && identityRevision==identity &&
           int32_t(millis()-nextScan)<0)return;
        scanCount=scanForeign=scanDeclined=0;scanConfirmed=counts.confirmedPhotos;scanRevision=generation;
        accountRevision=configRevision;identityRevision=identity;folder=0;
        // Take a newly requested adoption answer for this whole pass. An answer
        // already in flight is kept when a pass restarts part-way (e.g. the files
        // it just claimed finish uploading); it ends only with a completed pass.
        // A newer request replaces it: the latest decision wins.
        const uint8_t requested=requestedAnswer.exchange(NoAnswer);
        if(requested!=NoAnswer){passAnswer=requested;passIncludeDeclined=requestedIncludeDeclined.load();}
        nextScan=millis()+60000;
        // A failed lookup/open is unknown, not an empty gallery. Keep the last
        // complete observation during transient SD contention; only a completed
        // directory scan may replace it with zero.
        if(!hal::sd::openDirectory(kFolders[0],directory)) {
            if(passAnswer!=NoAnswer){requestedAnswer.store(passAnswer);passAnswer=NoAnswer;}
            return;
        }
        scanning=true;
    }
    if(!scanPaths && !(scanPaths=static_cast<ScanPaths*>(SCAN_ALLOC(sizeof(ScanPaths)))))return;
    char (&name)[256]=scanPaths->name;char (&path)[272]=scanPaths->path;
    // At most four entries per service tick; no library-sized array or UI I/O.
    for(unsigned step=0;step<4;++step) {
        bool isDirectory=false;
        const auto result=hal::sd::nextDirectoryEntry(directory,name,sizeof(name),isDirectory);
        if(result!=hal::sd::DirectoryResult::Entry) {
            // /photos done: continue with /videos (an absent folder means no videos).
            if(result==hal::sd::DirectoryResult::End && folder==0) {
                close();folder=1;
                if(hal::sd::exists(kFolders[1])) {
                    if(!hal::sd::openDirectory(kFolders[1],directory)) {
                        if(passAnswer!=NoAnswer){requestedAnswer.store(passAnswer);passAnswer=NoAnswer;}
                        nextScan=millis()+60000;return;
                    }
                    scanning=true;continue;
                }
            }
            if(result==hal::sd::DirectoryResult::End &&
               scanRevision==revision.load() && accountRevision==core::secrets::backendRequest().revision) {
                const auto latest=queue.counts();
                portENTER_CRITICAL(&observationMux);
                if(scanRevision==revision.load()){
                    cachedCount=scanCount;
                    cachedConfirmed=latest.confirmedPhotos;
                    cachedAdoption.foreign=scanForeign;cachedAdoption.declined=scanDeclined;++cachedAdoption.scans;
                    reconciliationRequested.store(false);
                }
                portEXIT_CRITICAL(&observationMux);
                Serial.printf("[photo-backlog] pending=%lu foreign=%lu declined=%lu scheduled=%d capacity=%u\n",
                              (unsigned long)scanCount,(unsigned long)scanForeign,(unsigned long)scanDeclined,
                              queue.counts().photos,UPLOAD_QUEUE_CAPACITY);
                // An applied answer changed receipts: count again from the new state.
                if(passAnswer!=NoAnswer){passAnswer=NoAnswer;changed();}
            } else if(passAnswer!=NoAnswer) {
                requestedAnswer.store(passAnswer);passAnswer=NoAnswer;  // retry on the next pass
            }
            close();nextScan=millis()+60000;return;
        }
        if(isDirectory || (folder==0 ? !hal::sd::photo_policy::isPhoto(name) : !isVideo(name)))continue;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
        discoveryEntries.fetch_add(1);
#endif
        snprintf(path,sizeof(path),"%s/%s",kFolders[folder],name);
        using Ownership=services::gallery_receipt::Ownership;
        const auto status=services::gallery_receipt::inspect(path,true);
        // Failed media waits in Settings > Upload Queue; failed_media retries it.
        if(status.suppressed || status.failed)continue;
        auto owner=status.owner;
        // Apply a requested adoption answer to this account's undecided files.
        if(passAnswer!=NoAnswer && (owner==Ownership::Foreign || (passIncludeDeclined && owner==Ownership::Declined))) {
            if(passAnswer==AnswerYes && services::gallery_receipt::claim(path))owner=Ownership::Mine;
            else if(passAnswer==AnswerNo && services::gallery_receipt::decline(path))owner=Ownership::Declined;
        }
        // The first account to see unowned media (saved signed out, or by older firmware) claims it.
        if(owner==Ownership::Unowned && services::gallery_receipt::claimUnowned(path))owner=Ownership::Mine;
        if(owner==Ownership::Foreign){++scanForeign;continue;}
        if(owner==Ownership::Declined){++scanDeclined;continue;}
        if(owner!=Ownership::Mine)continue;
        ++scanCount;
        // Full windows do not drop work: the original and absent delivery are
        // the durable backlog. Existing retry history is never overwritten.
        if(queue.hasSlotFor(folder!=0) && !queue.containsFile(path) &&
           strlen(path)<sizeof(QueueItem::filePath) && strlen(name)<sizeof(QueueItem::id)) {
            if(folder==0)queue.enqueue("image",path,"image/jpeg",false,capturedAt(path),true);
            else queue.enqueue("video",path,"video/x-msvideo",false,0,true);
        }
    }
}
#ifdef ORIGAMI_DEV_SERIAL_INPUT
void setDiscoveryPausedForDevelopment(bool paused){discoveryPaused.store(paused);}
DiscoveryStats discoveryStatsForDevelopment(){return {discoveryPaused.load(),discoveryTicks.load(),discoveryEntries.load(),discoveryMs.load(),discoveryMaxMs.load()};}
#endif
} }
