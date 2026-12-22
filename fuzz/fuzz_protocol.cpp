// Fuzzes the frame decoder and the command parser with arbitrary bytes fed in
// arbitrary chunk sizes. Properties: no crash or UB; every decoded frame is
// 1..kMaxFrame bytes; re-encoding the decoded frames reproduces exactly the
// bytes the decoder consumed; chunking does not change the result.
#include "protocol.hpp"
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

static void require(bool ok) {
  if (!ok)
    abort();
}

struct Result {
  std::vector<std::string> frames;
  bool bad = false;
};

static Result decode(const uint8_t *data, size_t size, size_t chunk) {
  Result r;
  FrameDecoder d;
  size_t off = 0;
  while (off < size && !r.bad) {
    size_t n = std::min(chunk, size - off);
    d.feed(reinterpret_cast<const char *>(data + off), n);
    off += n;
    std::string f;
    for (;;) {
      auto st = d.next(f);
      if (st == FrameDecoder::Status::Ok) {
        r.frames.push_back(f);
      } else {
        r.bad = st == FrameDecoder::Status::BadLength;
        break;
      }
    }
  }
  return r;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size == 0)
    return 0;
  size_t chunk = 1 + data[0] % 17; // first byte picks the read size
  ++data, --size;
  Result whole = decode(data, size, size ? size : 1);
  Result split = decode(data, size, chunk);
  require(whole.frames == split.frames && whole.bad == split.bad);
  std::string again;
  for (auto &f : whole.frames) {
    require(!f.empty() && f.size() <= kMaxFrame);
    again += encodeFrame(f);
    Command c;
    const char *err = parseCommand(f, c);
    if (!err) {
      require(!c.op.empty() && !c.keys.empty());
    }
  }
  require(again.size() <= size &&
          again ==
              std::string(reinterpret_cast<const char *>(data), again.size()));
  return 0;
}
