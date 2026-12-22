// Fuzzes command execution: the input is split on newlines into requests run
// against a small in-memory store with a tight byte cap and LRU eviction, on
// a fake clock that the input can advance. Properties: no crash or UB, and
// the store never holds more key+value bytes than its cap.
#include "store.hpp"
#include <cstdint>
#include <cstdlib>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  long long now = 1000;
  StoreOptions o;
  o.shards = 1 + (size ? data[0] % 4 : 0);
  o.path = "";
  o.mode = Durability::Memory;
  o.clock = [&] { return now; };
  o.maxBytes = 256;
  o.evict = size > 1 && data[1] & 1 ? Evict::Lru : Evict::Reject;
  Store db(o);
  std::string in(reinterpret_cast<const char *>(data), size);
  size_t pos = 0;
  while (pos < in.size()) {
    size_t nl = in.find('\n', pos);
    std::string req =
        in.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? in.size() : nl + 1;
    if (req == "TICK") {
      now += 1;
      continue;
    }
    if (req.size() > 300)
      continue;
    std::string reply = db.handle(req);
    if (reply.empty())
      abort();
    db.clean();
    size_t bytes = 0;
    for (auto &sh : db.shards)
      for (auto &[k, e] : sh.data)
        bytes += k.size() + e.value.size();
    if (bytes > o.maxBytes)
      abort();
  }
  return 0;
}
