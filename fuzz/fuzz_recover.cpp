// Fuzzes recovery. A small store (two generations: manifest, two snapshots,
// two log segments) is written once; each input changes one of its files, then
// the store is opened. The first byte picks the file (byte % 5) and the change
// (byte / 5 % 4): replace it with the rest of the input, truncate it to the
// offset in the next two bytes, XOR bytes at (2-byte offset, value) pairs, or
// append the rest of the input (a garbage tail).
// Properties: opening either succeeds or throws (refuses to start); it never
// crashes, hangs or trips a sanitizer. If it succeeds, opening the same files
// again must also succeed and give exactly the same keys, values and expiries
// (recovery is idempotent, including any torn-tail truncation it did).
#include "store.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
static const char *kFiles[] = {"db.manifest", "db.log.1", "db.log.2",
                               "db.snap.1", "db.snap.2"};
static fs::path g_seed, g_work;
static std::string g_seedFiles[5]; // the seed store, read once

// libFuzzer's timer signal can interrupt a system call (EINTR). The harness
// must not mistake that for a finding: retry the directory operations, and
// rebuild the working copy with stream writes, which retry on their own.
// (FlashKV's own reads and writes already retry on EINTR.)
template <class F> static void retry(F op) {
  for (;;) {
    std::error_code ec;
    op(ec);
    if (!ec)
      return;
    if (ec != std::errc::interrupted)
      throw fs::filesystem_error("fuzz harness", ec);
  }
}

static void resetWork() {
  retry([](std::error_code &ec) { fs::remove_all(g_work, ec); });
  retry([](std::error_code &ec) { fs::create_directories(g_work, ec); });
  for (int i = 0; i < 5; i++) {
    std::ofstream o(g_work / kFiles[i], std::ios::binary);
    o.write(g_seedFiles[i].data(), std::streamsize(g_seedFiles[i].size()));
  }
}

static StoreOptions options(const fs::path &dir) {
  StoreOptions o;
  o.shards = 4;
  o.path = (dir / "db").string();
  o.mode = Durability::Buffered;
  o.clock = [] { return 1000LL; };
  return o;
}

static std::map<std::string, std::pair<std::string, long long>>
dump(Store &db) {
  std::map<std::string, std::pair<std::string, long long>> out;
  for (auto &sh : db.shards)
    for (auto &[k, e] : sh.data)
      out[k] = {e.value, e.expiry};
  return out;
}

static void setup() {
  fs::path base =
      fs::exists("/dev/shm") ? fs::path("/dev/shm") : fs::temp_directory_path();
  base /= "flashkv-fuzz-" + std::to_string(getpid());
  g_seed = base / "seed";
  g_work = base / "work";
  fs::create_directories(g_seed);
  static fs::path cleanup = base;
  atexit([] { fs::remove_all(cleanup); });
  {
    Store db(options(g_seed));
    db.handle("SET a 1");
    db.handle("SET b 2");
    db.handle("EXPIRE b 50");
    db.handle("SNAPSHOT");
    db.handle("SET c 3");
    db.handle("DEL a");
    db.handle("INCR c");
  }
  // The working copy is rebuilt from these five files only, so the seed store
  // must consist of exactly them.
  size_t entries = 0;
  for (auto &e : fs::directory_iterator(g_seed)) {
    (void)e;
    entries++;
  }
  for (int i = 0; i < 5; i++) {
    if (!fs::is_regular_file(g_seed / kFiles[i]))
      entries = 0;
    std::ifstream f(g_seed / kFiles[i], std::ios::binary);
    g_seedFiles[i].assign((std::istreambuf_iterator<char>(f)), {});
  }
  if (entries != 5) {
    fprintf(stderr, "fuzz_recover: seed store is not exactly the 5 files\n");
    abort();
  }
  if (getenv("FLASHKV_FUZZ_WRITE_SEEDS")) { // regenerate the seed corpus
    std::string dir = getenv("FLASHKV_FUZZ_WRITE_SEEDS");
    for (int i = 0; i < 5; i++) {
      std::ifstream f(g_seed / kFiles[i], std::ios::binary);
      std::string body((std::istreambuf_iterator<char>(f)), {});
      std::ofstream o(dir + "/seed-" + std::to_string(i), std::ios::binary);
      o.put(char(i));
      o << body;
    }
  }
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static bool ready = (setup(), true);
  (void)ready;
  if (size == 0)
    return 0;
  resetWork();
  fs::path target = g_work / kFiles[data[0] % 5];
  std::string body = g_seedFiles[data[0] % 5];
  const uint8_t *p = data + 1;
  size_t n = size - 1;
  switch (data[0] / 5 % 4) {
  case 0:
    body.assign(reinterpret_cast<const char *>(p), n);
    break;
  case 1:
    if (n >= 2)
      body.resize(std::min(body.size(), size_t(p[0] | p[1] << 8)));
    break;
  case 2:
    for (size_t i = 0; i + 3 <= n && !body.empty(); i += 3)
      body[(p[i] | p[i + 1] << 8) % body.size()] ^= char(p[i + 2]);
    break;
  default:
    body.append(reinterpret_cast<const char *>(p), n);
  }
  {
    std::ofstream f(target, std::ios::binary | std::ios::trunc);
    f.write(body.data(), std::streamsize(body.size()));
  }
  std::map<std::string, std::pair<std::string, long long>> first;
  try {
    Store db(options(g_work));
    first = dump(db);
  } catch (const std::exception &) {
    return 0; // refused to start: allowed
  }
  try {
    Store db(options(g_work));
    if (dump(db) != first)
      abort();
  } catch (const std::exception &e) {
    fprintf(stderr, "second open refused after first succeeded: %s\n",
            e.what());
    abort();
  }
  return 0;
}
