#pragma once
// Durable storage for FlashKV: generation manifest, checksummed log segments
// with ordered log sequence numbers (LSNs), snapshots, and group commit.
// See docs/DURABILITY.md for the on-disk format and the recovery policy.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <vector>

// Thin wrapper over the POSIX calls that change files. Tests subclass it to
// inject disk errors (ENOSPC, EIO) at a chosen call.
struct Io {
  virtual ~Io() = default;
  virtual int open(const char *path, int flags, int mode);
  virtual ssize_t write(int fd, const void *buf, size_t n);
  virtual int fsync(int fd);
  virtual int fdatasync(int fd);
  virtual int rename(const char *from, const char *to);
  virtual int ftruncate(int fd, off_t len);
  virtual int unlink(const char *path);
  virtual int close(int fd);
  static Io &system();
};

// One resolved mutation: the key's full new state, or a deletion.
struct Mutation {
  bool del = false;
  std::string key, value;
  long long expiry = 0; // absolute seconds, 0 = none
};

struct RecoveryInfo {
  uint64_t manifestGen = 0, snapshotGen = 0, lastLsn = 0;
  size_t segments = 0, records = 0, snapshotEntries = 0;
  bool usedFallback = false, truncatedTail = false, importedLegacy = false;
  bool created = false; // no manifest existed: a new store was initialized
  bool zeroSectorTear = false; // the tail tear included zero-filled sectors
  uint64_t truncatedBytes = 0;
};

class Log {
public:
  enum class Mode { Buffered, Sync, Group };
  using Apply = std::function<void(const Mutation &)>;
  using Hook = std::function<void(const char *)>;

  // Recovers state from `base` (calls apply for each surviving record in
  // order) and opens the final segment for appending. Throws on corruption.
  Log(std::string base, Mode mode, Io &io, Apply apply, Hook hook,
      size_t groupMaxBatch, int groupMaxWaitUs);
  ~Log();
  Log(const Log &) = delete;
  Log &operator=(const Log &) = delete;

  // Caller holds the store's log lock for append/syncSerial/rotate.
  // Returns the assigned LSN, or 0 on a write error.
  uint64_t append(const Mutation &m);
  bool syncSerial();              // fdatasync now (serialized sync mode)
  bool waitDurable(uint64_t lsn); // group commit; caller holds no log lock
  // Starts a new segment: >0 its number, 0 not started (old one still in
  // use), -1 the old segment could not be synced (writes must stop).
  int64_t rotate();
  uint64_t lastLsn() const { return written_.load(); }
  uint64_t segmentBytes() const { return segBytes_; }
  uint64_t currentSegment() const { return seg_; }

  // Compaction steps (caller holds the compaction lock, not the log lock).
  // `emit` is called repeatedly; it fills a batch and returns false when done.
  bool writeSnapshot(uint64_t gen, uint64_t cutLsn,
                     const std::function<bool(std::vector<Mutation> &)> &emit,
                     std::string &error);
  bool publish(uint64_t gen, std::string &error);

  const RecoveryInfo &recovery() const { return info_; }
  Mode mode() const { return mode_; }

  // Counters for STATS.
  std::atomic<uint64_t> syncs{0}, syncNanos{0}, syncMaxNanos{0}, batched{0};

private:
  std::string name(const char *kind, uint64_t n) const;
  bool syncDir();
  int createSegment(uint64_t n); // throws
  void recover(const Apply &apply);
  void cleanup(uint64_t keepFrom);
  void timedSync(int fd, bool &ok);

  std::string base_, dir_;
  Mode mode_;
  Io &io_;
  Hook hook_;
  int fd_ = -1;
  std::atomic<uint64_t> seg_{0},
      segBytes_{0};             // read by STATS/compaction checks
  uint64_t gen_ = 0, prev_ = 0; // manifest generations
  std::atomic<uint64_t> written_{0};
  RecoveryInfo info_;
  // Group commit state. Lock order: store log lock -> syncMu_ -> gmu_.
  std::mutex syncMu_, gmu_;
  std::condition_variable gcv_;
  uint64_t durable_ = 0, fdGen_ = 0;
  bool syncing_ = false, failed_ = false;
  size_t waiting_ = 0, maxBatch_;
  int maxWaitUs_;
};

// Encoding helpers shared with tests and the legacy importer.
namespace fkv {
uint32_t crc(const void *p, size_t n);
bool readFile(const std::string &path, std::string &out);
} // namespace fkv
