#include "services/photo_upload_backlog.h"
#include "services/gallery_receipt.h"
#include "hal/hal_sd.h"
#include "hal/hal_photo_catalog.h"
#include "core/secrets.h"
#include "core/exif_capture_time.h"
#include <Arduino.h>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace services { namespace photo_upload_backlog {
namespace {
hal::sd::DirectoryReader directory;
std::atomic<uint32_t> revision{1};
std::atomic<bool> reconciliationRequested{true};
// One packed observation keeps count and completion baseline coherent for UI.
portMUX_TYPE observationMux=portMUX_INITIALIZER_UNLOCKED;
uint32_t cachedCount=0,cachedConfirmed=0;
uint32_t scanCount=0,scanConfirmed=0,scanRevision=0,accountRevision=0,nextScan=0;
bool scanning=false;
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
uint32_t captureTime(const char* path) {
    // Our bounded EXIF block is at the start of the original JPEG. Preserve its
    // UTC capture time across overflow/reboot; never substitute the upload time.
    char prefix[1025];
    const size_t bytes=hal::sd::readFile(path,prefix,sizeof(prefix));
    core::exif::CaptureTime time{};
    if(!core::exif::readCaptureTime(reinterpret_cast<const uint8_t*>(prefix),bytes,time) || !time.hasOffset)return 0;
    const int64_t utc=core::exif::toUnix(time);
    return utc>0 && utc<=UINT32_MAX ? uint32_t(utc) : 0;
}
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
void tick(UploadQueue& queue) {
    if(!hal::sd::mounted() || queue.uploadPaused() || queue.workerRunning())return;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if(discoveryPaused.load())return;
    DiscoveryTiming timing;
#endif
    const auto counts=queue.counts();
    const auto configRevision=core::secrets::backendRequest().revision;
    const uint32_t generation=revision.load();
    if(scanning && (scanRevision!=generation || scanConfirmed!=counts.confirmedPhotos || accountRevision!=configRevision) && !close())return;
    if(!scanning) {
        if(!reconciliationRequested.load() && accountRevision==configRevision &&
           int32_t(millis()-nextScan)<0)return;
        scanCount=0;scanConfirmed=counts.confirmedPhotos;scanRevision=generation;accountRevision=configRevision;
        nextScan=millis()+60000;
        // A failed lookup/open is unknown, not an empty gallery. Keep the last
        // complete observation during transient SD contention; only a completed
        // directory scan may replace it with zero.
        if(!hal::sd::openDirectory("/photos",directory))return;
        scanning=true;
    }
    // At most four entries per service tick; no library-sized array or UI I/O.
    for(unsigned step=0;step<4;++step) {
        char name[256];bool isDirectory=false;
        const auto result=hal::sd::nextDirectoryEntry(directory,name,sizeof(name),isDirectory);
        if(result!=hal::sd::DirectoryResult::Entry) {
            if(result==hal::sd::DirectoryResult::End &&
               scanRevision==revision.load() && accountRevision==core::secrets::backendRequest().revision) {
                const auto latest=queue.counts();
                portENTER_CRITICAL(&observationMux);
                if(scanRevision==revision.load()){
                    cachedCount=scanCount;
                    cachedConfirmed=latest.confirmedPhotos;
                    reconciliationRequested.store(false);
                }
                portEXIT_CRITICAL(&observationMux);
                Serial.printf("[photo-backlog] pending=%lu scheduled=%d capacity=%u\n",(unsigned long)scanCount,queue.counts().photos,UPLOAD_QUEUE_MAX_ITEMS);
            }
            close();nextScan=millis()+60000;return;
        }
        if(isDirectory || !hal::sd::photo_policy::isPhoto(name))continue;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
        discoveryEntries.fetch_add(1);
#endif
        char path[272];snprintf(path,sizeof(path),"/photos/%s",name);
        if(services::gallery_receipt::confirmed(path) || services::gallery_receipt::suppressed(path))continue;
        ++scanCount;
        // Full windows do not drop work: the original and absent receipt are
        // the durable backlog. Existing retry history is never overwritten.
        if(queue.size()<UPLOAD_QUEUE_MAX_ITEMS && !queue.containsFile(path) &&
           strlen(path)<sizeof(QueueItem::filePath) && strlen(name)<sizeof(QueueItem::id))
            queue.enqueue("image",path,"image/jpeg",false,captureTime(path),true);
    }
}
#ifdef ORIGAMI_DEV_SERIAL_INPUT
void setDiscoveryPausedForDevelopment(bool paused){discoveryPaused.store(paused);}
DiscoveryStats discoveryStatsForDevelopment(){return {discoveryPaused.load(),discoveryTicks.load(),discoveryEntries.load(),discoveryMs.load(),discoveryMaxMs.load()};}
#endif
} }
