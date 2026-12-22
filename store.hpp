#pragma once
// Sharded key/value state and command execution. The wire protocol is in
// protocol.hpp; files on disk are handled by persist.hpp.
#include "persist.hpp"
#include <atomic>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

enum class Durability {
  Memory,   // no log
  Buffered, // write() before acknowledging; survives a process crash only
  Sync,     // write() + fdatasync() under the log lock before acknowledging
  Group     // write() under the log lock, shared fdatasync, then acknowledge
};
enum class Evict { Reject, Lru, Lfu };

struct StoreOptions {
  int shards = 1;
  std::string path; // empty means memory only
  Durability mode = Durability::Sync;
  std::function<long long()> clock = [] { return (long long)time(nullptr); };
  size_t maxBytes = 64u << 20; // key + value bytes, excluding overhead
  Evict evict = Evict::Reject;
  size_t evictSamples = 5;
  size_t groupMaxBatch = 0; // 0 = no batch cap
  int groupMaxWaitUs = 0;   // 0 = sync as soon as a leader is free
  Io *io = nullptr;         // nullptr = real system calls
  uint64_t seed = 1;        // eviction sampling
};

struct Store {
  using S = std::string;
  using I = long long;
  struct Entry {
    S value;
    I expiry = 0;
    // 32-bit logical access time for LRU, compared with wraparound-safe
    // subtraction (approximate LRU only needs recent order). Paired with the
    // 32-bit hit count this keeps a map node at 104 bytes, one malloc size
    // class (112) below the 128 it needed with a 64-bit clock.
    uint32_t touched = 0;
    uint32_t hits = 0; // access count (LFU)
    uint64_t lsn = 0;  // log record of the last write (0: recovered)
  };
  struct Shard {
    size_t cursor = 0;
    std::mutex lock;
    std::unordered_map<S, Entry> data;
    uint64_t lastLsn = 0; // newest write to this shard, deletes included
  };

  // Original constructor: durable=true is sync mode, false is buffered.
  Store(
      int count = 1, S path = "", bool durable = true,
      std::function<I()> now = []() { return (I)time(nullptr); },
      size_t cap = 67108864);
  explicit Store(StoreOptions options);
  ~Store();
  Store(const Store &) = delete;
  Store &operator=(const Store &) = delete;

  size_t shard(const S &k) const { return std::hash<S>{}(k) % shards.size(); }
  S run(S request);       // one data command
  S handle(const S &msg); // run() plus SNAPSHOT and STATS
  // Several requests from one connection, replies in order. In group mode the
  // whole batch waits once for an fsync covering its writes and everything it
  // read, so its writes share one fsync and no reply reveals unsynced data.
  std::vector<S> runBatch(const std::vector<S> &requests);
  void clean(); // bounded expiry sweep
  S snapshot(); // compaction: rotate, snapshot, publish
  bool compactionDue(uint64_t segmentBytes) const;
  S stats();
  size_t keys();
  const RecoveryInfo *recovery() const {
    return log ? &log->recovery() : nullptr;
  }

  // Called at named points during compaction; tests throw to simulate a crash.
  std::function<void(const char *)> crashHook;

  std::vector<Shard> shards;
  std::function<I()> clock;

private:
  enum class Outcome { Done, NeedEviction };
  Outcome attempt(const struct Command &cmd, bool allShards, S &reply);
  Outcome execute(const struct Command &cmd, bool allShards, S &reply,
                  uint64_t &waitFor);
  bool durableBy(uint64_t lsn);
  bool evictFor(size_t need, const S &keep, std::vector<Mutation> &evicted);
  void applyRecovered(const Mutation &m);
  std::unique_lock<std::mutex> lockLog();

  StoreOptions opt;
  std::mutex loglock, compactMu;
  std::unique_ptr<Log> log;
  bool failed = false;
  size_t used = 0, limit;
  std::atomic<uint64_t> tick{0};
  std::mt19937_64 rng;
  // Contention counters (nanoseconds spent waiting for a contended mutex).
  std::atomic<uint64_t> shardWaitNs{0}, shardContended{0}, logWaitNs{0},
      logContended{0}, ops{0}, evictions{0}, compactions{0}, batches{0},
      batchedWrites{0};
};
