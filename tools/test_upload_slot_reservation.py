#!/usr/bin/env python3
"""Per-kind upload slot reservation: held videos never block photos.

Compiles the real UploadQueue::videoSlotsUsedUnlocked() and hasSlotFor() from
src/upload_queue.cpp against a minimal queue, with the real capacity macros
from include/upload_queue.h, and checks that the admission paths use them.
"""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / "src/upload_queue.cpp").read_text()
header = (ROOT / "include/upload_queue.h").read_text()


def function(signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


macros = "\n".join(re.findall(r"^#define UPLOAD_QUEUE_[A-Z_]+ .*$", header, re.M))
code = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
''' + macros + r'''
struct QueueItem { char id[32]; char type[8]; };
struct MutexGuard { bool taken = true; explicit MutexGuard(int) {} };
class UploadQueue {
public:
  QueueItem* m_items = storage;
  int m_count = 0;
  int m_mutex = 0;
  QueueItem storage[UPLOAD_QUEUE_CAPACITY] = {};
  int videoSlotsUsedUnlocked() const;
  bool hasSlotFor(bool video);
  void add(const char* type) { assert(m_count < UPLOAD_QUEUE_CAPACITY); strcpy(m_items[m_count++].type, type); }
};
''' + function("int UploadQueue::videoSlotsUsedUnlocked() const") + "\n" + \
    function("bool UploadQueue::hasSlotFor(bool video)") + r'''
int main() {
  static_assert(UPLOAD_QUEUE_CAPACITY == UPLOAD_QUEUE_MAX_ITEMS + UPLOAD_QUEUE_RESERVED_SLOTS, "capacity");
  static_assert(UPLOAD_QUEUE_RESERVED_SLOTS >= 1, "photos keep at least one slot");
  UploadQueue q;
  // The board's state: every video slot taken by held videos.
  for (int i = 0; i < UPLOAD_QUEUE_MAX_ITEMS; ++i) q.add("video");
  assert(!q.hasSlotFor(true));                 // no more videos in RAM
  for (int i = 0; i < UPLOAD_QUEUE_RESERVED_SLOTS; ++i) {
    assert(q.hasSlotFor(false));               // photos/voice notes still enter
    q.add(i % 2 ? "audio" : "image");
  }
  assert(!q.hasSlotFor(false) && !q.hasSlotFor(true));   // full
  // Photos alone may use every slot; then videos wait (durable overflow).
  UploadQueue p;
  for (int i = 0; i < UPLOAD_QUEUE_CAPACITY - 1; ++i) p.add("image");
  assert(p.hasSlotFor(true) && p.hasSlotFor(false));
  p.add("video");
  assert(!p.hasSlotFor(true) && !p.hasSlotFor(false));
  // Mixed: video share counts only videos.
  UploadQueue m;
  for (int i = 0; i < UPLOAD_QUEUE_MAX_ITEMS - 1; ++i) m.add("video");
  m.add("image");
  assert(m.hasSlotFor(true) && m.videoSlotsUsedUnlocked() == UPLOAD_QUEUE_MAX_ITEMS - 1);
  puts("PASS slot reservation: 20 held videos leave 4 photo/voice slots; photos may fill all; videos capped at their share");
}
'''

# Admission paths must apply the reservation.
video = function("UploadQueue::VideoEnqueue UploadQueue::enqueueVideo(const char* filePath)")
assert "videoSlotsUsedUnlocked()>=UPLOAD_QUEUE_MAX_ITEMS" in video, "enqueueVideo must cap the video share"
assert "m_count >= UPLOAD_QUEUE_CAPACITY" in function("bool UploadQueue::enqueue("), "photo enqueue uses full capacity"
backlog = (ROOT / "src/services/photo_upload_backlog.cpp").read_text()
assert "queue.hasSlotFor(folder!=0)" in backlog, "backlog admission must ask per kind"

with tempfile.TemporaryDirectory() as directory:
    cpp = Path(directory) / "test.cpp"
    cpp.write_text(code)
    binary = Path(directory) / "test"
    subprocess.run(["c++", "-std=c++17", "-fsanitize=address,undefined", str(cpp), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
