#pragma once
#include <stdint.h>
class UploadQueue;
namespace services { namespace media_upload_index {
// Durable pending requests, separate from the bounded scheduling window.
// Small checksummed records are serialized by this owner. Never holds its lock
// while calling UploadQueue. Saved originals/queue manifests remain recovery
// sources if power fails before a request record has been committed.
bool remember(const char* type,const char* path,const char* mime,bool owned,uint32_t captured);
bool forget(const char* path);
// Called under the queue's mutation reservation lock. Protects unscheduled
// requests too; removes them only when the caller requested cancellation.
bool prepareMutation(const char* path,bool removePending);
// Service task only, with no upload worker running. Bounded index refill.
void tick(UploadQueue& queue);
} }
