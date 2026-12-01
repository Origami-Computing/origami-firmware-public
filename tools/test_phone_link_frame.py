"""Execute the Kami Link frame/reassembly/blob/fragment helpers on the host.

Uses the production header (include/core/phone_link_frame.h) unchanged. This
covers framing arithmetic only; BLE delivery, NimBLE buffers, request dispatch
and radio policy are not exercised here.
"""
from pathlib import Path
import os, shlex, subprocess, tempfile

ROOT = Path(__file__).resolve().parents[1]
CXX = shlex.split(os.environ.get('CXX', 'c++'))
SOURCE = r'''
#include "core/phone_link_frame.h"
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>
using namespace core::phone_link;

static std::vector<std::vector<uint8_t>> fragment(uint8_t type, const std::string& json, uint16_t mtu) {
  std::vector<std::vector<uint8_t>> frames; Fragmenter f; f.total = json.size(); uint16_t seq = 0;
  while (!f.done()) {
    const size_t at = f.position; bool more = false; const size_t n = f.next(jsonChunk(mtu), more);
    std::vector<uint8_t> frame(kHeaderBytes + n); writeHeader(frame.data(), type, more ? kMore : 0, seq++);
    memcpy(frame.data() + kHeaderBytes, json.data() + at, n);
    assert(frame.size() <= frameCapacity(mtu));
    frames.push_back(frame);
  }
  return frames;
}

int main() {
  // Header round trip and size limits.
  uint8_t h[4]; writeHeader(h, BlobOut, kMore, 0xBEEF); Header header;
  assert(parseHeader(h, 4, header) && header.type == BlobOut && header.flags == kMore && header.seq == 0xBEEF);
  assert(!parseHeader(h, 3, header) && !parseHeader(nullptr, 4, header));
  assert(frameCapacity(0) == 20 && frameCapacity(517) == 514 && frameCapacity(9000) == 514);
  assert(jsonChunk(23) == 16 && blobChunk(517) == 506);
  uint8_t u[4]; writeU32(u, 0x01020304); assert(readU32(u) == 0x01020304 && u[0] == 4);

  // Reassembly across MTUs, including the 2048-byte bound.
  static char buffer[kMaxJson + 1]; Reassembler rx(buffer, sizeof(buffer));
  for (uint16_t mtu : {23, 185, 517}) {
    for (size_t size : {1u, 16u, 17u, 513u, 2048u}) {
      std::string json(size, 'x'); json[0] = '{';
      auto frames = fragment(Request, json, mtu);
      for (size_t i = 0; i < frames.size(); ++i) {
        Header fh; assert(parseHeader(frames[i].data(), frames[i].size(), fh));
        auto r = rx.feed(fh.type, fh.flags & kMore, frames[i].data() + kHeaderBytes, frames[i].size() - kHeaderBytes);
        assert(r == (i + 1 == frames.size() ? Reassembler::Result::Complete : Reassembler::Result::Partial));
      }
      assert(rx.length() == size && json == rx.message() && !rx.active());
    }
  }
  // 2049 bytes overflows once, then the next message is intact.
  { std::string big(2049, 'y'); auto frames = fragment(Request, big, 517); Reassembler::Result r{};
    for (auto& f : frames) r = rx.feed(Request, f[1] & kMore, f.data() + 4, f.size() - 4);
    assert(r == Reassembler::Result::Overflow);
    const char ok[] = "{\"id\":1}"; assert(rx.feed(Request, false, (const uint8_t*)ok, 8) == Reassembler::Result::Complete);
    assert(!strcmp(rx.message(), ok)); }
  // A different type mid-message discards the partial message.
  { const char a[] = "{\"a\""; const char b[] = "{}";
    assert(rx.feed(Request, true, (const uint8_t*)a, 4) == Reassembler::Result::Partial);
    assert(rx.feed(Event, false, (const uint8_t*)b, 2) == Reassembler::Result::Complete && !strcmp(rx.message(), "{}")); }
  // Too-small caller buffer reports overflow rather than writing past it.
  { char tiny[8]; Reassembler small(tiny, sizeof(tiny)); const char m[] = "{\"abcdef\"}";
    assert(small.feed(Request, false, (const uint8_t*)m, 10) == Reassembler::Result::Overflow); }

  // Strictly sequential inbound blob.
  BlobProgress blob; assert(blob.accept(0, 1) == BlobProgress::Result::Inactive);
  blob.begin(1000);
  assert(blob.accept(0, 506) == BlobProgress::Result::Accepted); blob.received += 506;
  assert(blob.accept(0, 10) == BlobProgress::Result::Gap);          // replay
  assert(blob.accept(600, 10) == BlobProgress::Result::Gap);        // hole
  assert(blob.accept(506, 495) == BlobProgress::Result::Overrun);
  assert(blob.accept(506, 494) == BlobProgress::Result::Accepted); blob.received += 494;
  assert(blob.complete()); blob.end(); assert(!blob.active && !blob.complete());

  // Digest hex parsing.
  uint8_t d[32]; char hex[65];
  const char* text = "00112233445566778899aabbccddeeffFFEEDDCCBBAA99887766554433221100";
  assert(hexDigest(text, d) && d[0] == 0 && d[15] == 0xff && d[16] == 0xff && d[31] == 0);
  digestHex(d, hex); assert(!strcmp(hex, "00112233445566778899aabbccddeeffffeeddccbbaa99887766554433221100"));
  assert(!hexDigest("12", d) && !hexDigest("zz112233445566778899aabbccddeeffFFEEDDCCBBAA99887766554433221100", d));

  // JPEG SOF after an APP1 segment; truncation and non-JPEG are rejected.
  const uint8_t jpeg[] = {0xFF,0xD8, 0xFF,0xE1,0x00,0x06,'E','x','i','f', 0xFF,0xC0,0x00,0x11,0x08,0x04,0xB0,0x06,0x40,0x03};
  uint16_t w = 0, hgt = 0;
  assert(jpegSize(jpeg, sizeof(jpeg), w, hgt) && w == 1600 && hgt == 1200);
  assert(!jpegSize(jpeg, 14, w, hgt));
  const uint8_t png[] = {0x89,'P','N','G'}; assert(!jpegSize(png, 4, w, hgt));
  puts("PASS Kami Link header/MTU arithmetic, MORE reassembly at 23/185/517, 2048 bound, type reset, blob gaps/overrun, digest hex, JPEG SOF");
}
'''

def main():
    with tempfile.TemporaryDirectory(prefix='kami-phone-link-') as folder:
        path = Path(folder); src = path / 'check.cpp'; binary = path / 'check'
        src.write_text(SOURCE)
        subprocess.run(CXX + ['-std=c++11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                              '-I' + str(ROOT / 'include'), str(src), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, timeout=30)

if __name__ == '__main__':
    main()
