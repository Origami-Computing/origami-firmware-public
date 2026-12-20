#pragma once
#include <stdint.h>
namespace services { namespace video_upload {
enum class Step {
    Complete, Progress, Retry, Deferred, Cancelled, Rejected,
    LocalFault,  // the card or the saved record failed: counts as an attempt
    SignIn,      // Kami refused this account or device: not the video's fault
    Restarted,   // unusable saved record replaced by an empty one; the queue allows this once
};
struct Result {
    Step step;unsigned httpStatus;uint32_t waitMs;
    const char* reason; // Static, credential-free message; never a server payload.
    const char* stage;
    uint32_t size;
    uint32_t offset;
    uint32_t chunkBytes;
    uint32_t elapsedMs;
    int tlsErr;
    bool madeProgress;
    bool sessionRetry;
    Result(Step s=Step::Rejected,unsigned status=0,uint32_t wait=0,
           const char* msg="",const char* st="none",uint32_t sz=0,
           uint32_t off=0,uint32_t chunk=0,uint32_t elapsed=0,
           int tls=0,bool prog=false,bool sess=false)
        : step(s),httpStatus(status),waitMs(wait),reason(msg),stage(st),
          size(sz),offset(off),chunkBytes(chunk),elapsedMs(elapsed),
          tlsErr(tls),madeProgress(prog),sessionRetry(sess) {}
};
// Runs one bounded upload turn on the admitted UploadQ worker. Owns orchestration
// of saved identity/session, credential renewal, provider transfer and verified
// receipt. A new identity/admission/empty creation may proceed to the first
// PATCH in the same turn, only after durable state saves; at most one PATCH per
// turn. Queue owns scheduling, lifetime attempts and final removal. Never
// deletes media. A missing, damaged or mismatched record is replaced by an empty
// one (Restarted); source remains immutable until this item leaves the queue.
// checkpoint executes synchronously outside SPI locks; caller feeds/yields and
// returns false on stop/cancellation. Resources remain owned until return.
// progress (optional) reports item bytes on the same task and context as
// checkpoint: the storage-confirmed offset, then bytes submitted in this PATCH.
using ProgressFn = void (*)(void* context, uint32_t sent, uint32_t total);
Result advance(const char* queueId,const char* path,bool (*checkpoint)(void*),void* context,
               ProgressFn progress=nullptr);
} }
