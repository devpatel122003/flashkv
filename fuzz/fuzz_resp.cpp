// Fuzzes the RESP decoder and translation. Properties: no crash or UB; the
// commands decoded do not depend on how the bytes were chunked; every command
// translates to either a reply or a native request the parser accepts, and
// every reply is a well-formed RESP value ending in CRLF.
#include "protocol.hpp"
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

static void require(bool ok) {
  if (!ok)
    abort();
}

using Cmds = std::vector<std::vector<std::string>>;

static Cmds decode(const uint8_t *data, size_t size, size_t chunk, bool &bad) {
  Cmds out;
  RespDecoder d;
  bad = false;
  for (size_t off = 0; off < size && !bad;) {
    size_t n = std::min(chunk, size - off);
    d.feed(reinterpret_cast<const char *>(data + off), n);
    off += n;
    std::vector<std::string> args;
    for (;;) {
      auto st = d.next(args);
      if (st == RespDecoder::Status::Ok)
        out.push_back(args);
      else {
        bad = st == RespDecoder::Status::Bad;
        break;
      }
    }
  }
  return out;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size == 0)
    return 0;
  size_t chunk = 1 + data[0] % 13;
  ++data, --size;
  bool bad1, bad2;
  Cmds whole = decode(data, size, size ? size : 1, bad1);
  Cmds split = decode(data, size, chunk, bad2);
  // A chunked feed can only see the same commands; a "Bad" verdict on a
  // partial header may come earlier with small chunks, so compare the prefix.
  size_t n = std::min(whole.size(), split.size());
  require(std::equal(whole.begin(), whole.begin() + n, split.begin()));
  if (!bad1 && !bad2)
    require(whole == split);
  for (auto &args : whole) {
    auto call = respTranslate(args);
    if (call.reply.empty()) {
      require(call.kind != 0);
      Command c;
      if (call.native != "STATS" && call.native != "SNAPSHOT")
        require(parseCommand(call.native, c) == nullptr);
      for (const char *native : {"OK", "(nil)", "12", "a (nil) b", "ERR x"}) {
        auto r = respReply(call.kind, native);
        require(r.size() >= 3 && r.compare(r.size() - 2, 2, "\r\n") == 0);
      }
    } else {
      require(call.reply.size() >= 3 &&
              call.reply.compare(call.reply.size() - 2, 2, "\r\n") == 0);
    }
  }
  return 0;
}
