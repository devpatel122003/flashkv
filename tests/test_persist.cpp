// Recovery, corruption handling, compaction crash points and disk errors.
// "Crash" here means the process stops at a named point (an exception from
// the crash hook, then the Store is dropped). These tests cover process
// crashes; power loss is simulated separately in test_powerloss.cpp.
#include "store.hpp"
#include "tests/check.hpp"
#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
using namespace std;
namespace fs = std::filesystem;
using I = long long;

static string tempDir() {
  char t[] = "/tmp/flashkv-persist-XXXXXX";
  return mkdtemp(t);
}
static string slurp(const string &p) {
  ifstream f(p, ios::binary);
  return string(istreambuf_iterator<char>(f), {});
}
static void spit(const string &p, const string &d) {
  ofstream(p, ios::binary | ios::trunc) << d;
}
struct Crash {
  string point;
};

// Io that can fail the Nth call of a kind and tracks, per opened file (not
// per descriptor number, which the kernel reuses), how many bytes were
// written and how many a successful fdatasync covered.
struct FaultyIo : Io {
  mutex mu;
  map<int, uint64_t> fileOf;               // fd -> file id
  map<uint64_t, string> pathOf;            // file id -> path
  map<uint64_t, uint64_t> written, synced; // file id -> bytes
  uint64_t nextFile = 0;
  map<string, int> failAt; // kind -> call number (1-based) that fails
  map<string, int> calls;
  bool fail(const string &kind) {
    lock_guard g(mu);
    int n = ++calls[kind];
    return failAt.count(kind) && n == failAt[kind];
  }
  static thread_local uint64_t lastEnd, lastFile;
  ssize_t write(int fd, const void *b, size_t n) override {
    if (fail("write"))
      return errno = ENOSPC, -1;
    auto k = Io::write(fd, b, n);
    if (k > 0) {
      lock_guard g(mu);
      lastFile = fileOf[fd];
      lastEnd = written[lastFile] += uint64_t(k);
    }
    return k;
  }
  int fdatasync(int fd) override {
    uint64_t mark, file;
    {
      lock_guard g(mu);
      file = fileOf[fd];
      mark = written[file];
    }
    if (fail("fdatasync"))
      return errno = EIO, -1;
    int r = Io::fdatasync(fd);
    if (!r) {
      lock_guard g(mu);
      synced[file] = max(synced[file], mark);
    }
    return r;
  }
  int fsync(int fd) override {
    if (fail("fsync"))
      return errno = EIO, -1;
    return Io::fsync(fd);
  }
  int rename(const char *a, const char *b) override {
    if (fail("rename"))
      return errno = EIO, -1;
    return Io::rename(a, b);
  }
  int open(const char *p, int f, int m) override {
    int fd = Io::open(p, f, m);
    if (fd >= 0) {
      lock_guard g(mu);
      struct stat st;
      uint64_t id = ++nextFile;
      fileOf[fd] = id;
      pathOf[id] = p;
      written[id] = synced[id] = fstat(fd, &st) == 0 ? uint64_t(st.st_size) : 0;
    }
    return fd;
  }
  int close(int fd) override {
    {
      lock_guard g(mu);
      fileOf.erase(fd);
    }
    return Io::close(fd);
  }
  // Was the calling thread's most recent append covered by an fdatasync?
  bool ackedDurable() {
    lock_guard g(mu);
    return synced[lastFile] >= lastEnd;
  }
};
thread_local uint64_t FaultyIo::lastEnd = 0;
thread_local uint64_t FaultyIo::lastFile = 0;

static StoreOptions opts(const string &dir, Durability mode, I *now = nullptr,
                         Io *io = nullptr, int shards = 4) {
  StoreOptions o;
  o.shards = shards;
  o.path = dir + "/db";
  o.mode = mode;
  if (now)
    o.clock = [now] { return *now; };
  o.io = io;
  return o;
}

static void freshLayout() {
  string d = tempDir();
  {
    Store db(opts(d, Durability::Sync));
    CHECK(fs::exists(d + "/db.manifest") && fs::exists(d + "/db.snap.1") &&
          fs::exists(d + "/db.log.1"));
    CHECK_EQ(db.run("SET a 1"), "OK");
  }
  for (auto m : {Durability::Buffered, Durability::Sync, Durability::Group}) {
    Store db(opts(d, m));
    CHECK_EQ(db.run("INCR a"), m == Durability::Buffered ? "2"
                               : m == Durability::Sync   ? "3"
                                                         : "4");
  }
  // Generation files without a manifest are refused rather than guessed.
  fs::remove(d + "/db.manifest");
  try {
    Store db(opts(d, Durability::Sync));
    CHECK(false);
  } catch (runtime_error &e) {
    CHECK(string(e.what()).find("manifest") != string::npos);
  }
  fs::remove_all(d);
}

// Truncating the final record at every byte keeps all earlier records.
static void tornTail() {
  string d = tempDir();
  {
    Store db(opts(d, Durability::Sync));
    db.run("SET a 1");
    db.run("SET b 2");
  }
  string log = d + "/db.log.1", full = slurp(log);
  size_t lastRec = full.size() - (12 + 21 + 1 + 1); // "b" + "2"
  for (size_t cut = lastRec; cut < full.size(); cut++) {
    spit(log, full.substr(0, cut));
    {
      Store db(opts(d, Durability::Sync));
      CHECK_EQ(db.run("MGET a b"), "1 (nil)");
      CHECK(db.recovery()->truncatedTail == (cut != lastRec));
      CHECK_EQ(db.run("SET c 3"), "OK"); // appends after the truncation
    }
    Store db(opts(d, Durability::Sync));
    CHECK_EQ(db.run("MGET a b c"), "1 (nil) 3");
  }
  // A zero-filled tail (extended file, data never written) is also torn.
  spit(log, full + string(100, '\0'));
  {
    Store db(opts(d, Durability::Sync));
    CHECK_EQ(db.run("MGET a b"), "1 2");
    CHECK(db.recovery()->truncatedBytes == 100);
  }
  fs::remove_all(d);
}

// Damage to a complete record is never silently skipped, even the last one:
// a synced write may already have been acknowledged. The one exception is
// zeroTear() below: zero-filled sectors at the end of the newest segment.
// A power cut can leave unsynced sectors zero even ahead of later sectors
// that did reach the disk. A bad record in the newest segment that overlaps a
// zero-filled sector is truncated (with everything after it, which cannot
// have been acknowledged); the same record with non-zero damage still refuses.
static void zeroTear() {
  string d = tempDir();
  {
    Store db(opts(d, Durability::Sync));
    db.run("SET a 1");
    db.run("SET b " + string(1500, 'x')); // spans several 512-byte sectors
    db.run("SET c 3");
  }
  string log = d + "/db.log.1", good = slurp(log);
  CHECK(good.size() > 1536);
  for (int kind = 0; kind < 3; kind++) {
    string bad = good;
    if (kind == 0) // a whole sector inside b reads back as zeros
      fill(bad.begin() + 512, bad.begin() + 1024, '\0');
    else if (kind == 1) // zeros from inside b to the end of the file
      fill(bad.begin() + 600, bad.end(), '\0');
    else // one flipped bit inside b: corruption, not a tear
      bad[700] ^= 0x01;
    spit(log, bad);
    try {
      Store db(opts(d, Durability::Sync));
      CHECK(kind != 2);
      CHECK_EQ(db.run("MGET a b c"), "1 (nil) (nil)");
      CHECK(db.recovery()->truncatedTail && db.recovery()->zeroSectorTear);
      CHECK_EQ(db.run("SET d 4"), "OK");
    } catch (runtime_error &e) {
      CHECK(kind == 2);
      CHECK(string(e.what()).find("checksum") != string::npos);
    }
    if (kind != 2) {
      Store db(opts(d, Durability::Sync)); // the truncation itself is durable
      CHECK_EQ(db.run("MGET a b c d"), "1 (nil) (nil) 4");
    }
  }
  fs::remove_all(d);
}

static void interiorCorruption() {
  string d = tempDir();
  {
    Store db(opts(d, Durability::Sync));
    for (int i = 0; i < 10; i++)
      db.run("SET k" + to_string(i) + " v");
  }
  string log = d + "/db.log.1", good = slurp(log);
  for (size_t pos : {size_t(20), size_t(24), size_t(30), size_t(60),
                     good.size() / 2, good.size() - 1}) {
    string bad = good;
    bad[pos] ^= 0x40;
    spit(log, bad);
    try {
      Store db(opts(d, Durability::Sync));
      CHECK(false);
    } catch (runtime_error &e) {
      string w = e.what();
      CHECK(w.find("checksum") != string::npos ||
            w.find("header") != string::npos ||
            w.find("body") != string::npos ||
            w.find("rejected") != string::npos);
    }
  }
  spit(log, good); // restoring the bytes restores the store
  {
    Store db(opts(d, Durability::Sync));
    CHECK_EQ(db.run("GET k9"), "v");
  }
  fs::remove_all(d);
}

// A crash at each step of compaction loses nothing acknowledged, including
// writes made after the log rotated.
static void compactionCrashPoints() {
  const char *points[] = {"rotated",
                          "copy-started",
                          "snapshot-written",
                          "snapshot-renamed",
                          "snapshot-dir-synced",
                          "manifest-written",
                          "manifest-renamed",
                          "cleaned"};
  for (auto point : points) {
    for (int round = 0; round < 2; round++) {
      string d = tempDir();
      map<string, string> expect;
      {
        Store db(opts(d, Durability::Sync));
        for (int i = 0; i < 50; i++) {
          db.run("SET k" + to_string(i) + " " + to_string(i));
          expect["k" + to_string(i)] = to_string(i);
        }
        if (round == 1)
          CHECK_EQ(db.snapshot(), "OK"); // start from a later generation
        int extra = 0;
        db.crashHook = [&](const char *p) {
          if (string(p) != "rotated") { // writes between compaction steps
            string k = "after" + to_string(extra++);
            CHECK_EQ(db.run("SET " + k + " x"), "OK");
            expect[k] = "x";
            CHECK_EQ(db.run("DEL k0"), expect.count("k0") ? "1" : "0");
            expect.erase("k0");
          }
          if (string(p) == point)
            throw Crash{p};
        };
        try {
          db.snapshot();
          CHECK(false);
        } catch (Crash &) {
        }
      }
      Store db(opts(d, Durability::Sync));
      for (int i = 0; i < 50; i++) {
        string k = "k" + to_string(i);
        CHECK_EQ(db.run("GET " + k), expect.count(k) ? expect[k] : "(nil)");
      }
      for (auto &[k, v] : expect)
        CHECK_EQ(db.run("GET " + k), v);
      CHECK(db.keys() == expect.size());
      // The store keeps working and can compact again.
      CHECK_EQ(db.run("SET z 1"), "OK");
      CHECK_EQ(db.snapshot(), "OK");
      fs::remove_all(d);
    }
  }
}

static void corruptSnapshotFallsBack() {
  string d = tempDir();
  {
    Store db(opts(d, Durability::Sync));
    db.run("SET a 1");
    CHECK_EQ(db.snapshot(), "OK"); // gen 2
    db.run("SET b 2");
    CHECK_EQ(db.snapshot(), "OK"); // gen 3, prev 2
    db.run("SET c 3");
  }
  string snap = d + "/db.snap.3", good = slurp(snap);
  string bad = good;
  bad[bad.size() - 3] ^= 1;
  spit(snap, bad);
  {
    Store db(opts(d, Durability::Sync));
    CHECK(db.recovery()->usedFallback);
    CHECK(db.recovery()->snapshotGen == 2);
    CHECK_EQ(db.run("MGET a b c"), "1 2 3");
  }
  // Both snapshots damaged: refuse to start.
  {
    string s2 = slurp(d + "/db.snap.2");
    s2[s2.size() - 3] ^= 1;
    spit(d + "/db.snap.2", s2);
    spit(snap, bad);
    try {
      Store db(opts(d, Durability::Sync));
      CHECK(false);
    } catch (runtime_error &e) {
      CHECK(string(e.what()).find("snapshot") != string::npos);
    }
  }
  // A missing middle segment is a gap, not a clean end.
  fs::remove_all(d);
  d = tempDir();
  {
    Store db(opts(d, Durability::Sync));
    db.run("SET a 1");
    CHECK_EQ(db.snapshot(), "OK");
    db.run("SET b 1");
    db.crashHook = [](const char *p) {
      if (string(p) == "snapshot-written")
        throw Crash{p};
    };
    try {
      db.snapshot(); // rotates to segment 3, manifest stays at 2
    } catch (Crash &) {
    }
  }
  {
    Store db(opts(d, Durability::Sync));
    db.run("SET c 1");
  }
  fs::rename(d + "/db.log.3", d + "/db.log.4");
  try {
    Store db(opts(d, Durability::Sync));
    CHECK(false);
  } catch (runtime_error &e) {
    CHECK(string(e.what()).find("gap") != string::npos);
  }
  fs::remove_all(d);
}

static void expiryAcrossRestart() {
  string d = tempDir();
  I now = 1000;
  {
    Store db(opts(d, Durability::Sync, &now));
    db.run("SET short v");
    db.run("EXPIRE short 5");
    db.run("SET long v");
    db.run("EXPIRE long 100");
    CHECK_EQ(db.snapshot(), "OK"); // absolute expiry goes into the snapshot
    db.run("SET logged v");
    db.run("EXPIRE logged 5"); // and into the log
  }
  now += 3;
  {
    Store db(opts(d, Durability::Sync, &now));
    CHECK_EQ(db.run("TTL long"), "97");
    CHECK_EQ(db.run("TTL short"), "2");
    CHECK_EQ(db.run("TTL logged"), "2");
  }
  now += 3; // past both short expiries; never read before the restart
  {
    Store db(opts(d, Durability::Sync, &now));
    CHECK_EQ(db.run("MGET short logged long"), "(nil) (nil) v");
  }
  fs::remove_all(d);
}

static void diskErrors() {
  // fdatasync fails: the write is not acknowledged, later writes stop, reads
  // keep working, and acknowledged data survives a restart.
  for (auto mode : {Durability::Sync, Durability::Group}) {
    string d = tempDir();
    {
      FaultyIo io;
      Store db(opts(d, mode, nullptr, &io));
      CHECK_EQ(db.run("SET a 1"), "OK");
      io.failAt["fdatasync"] = io.calls["fdatasync"] + 1;
      CHECK_EQ(db.run("SET b 2"), "ERR storage");
      CHECK_EQ(db.run("SET c 3"), "ERR storage");
      CHECK_EQ(db.run("GET a"), "1");
      // Sync mode never applied b in memory. Group mode applied it before the
      // fsync, so reading it now reports the unknown outcome instead.
      CHECK_EQ(db.run("GET b"),
               mode == Durability::Sync ? "(nil)" : "ERR storage");
      CHECK(db.stats().find("failed=1") != string::npos);
      CHECK_EQ(db.snapshot(), "ERR storage");
    }
    {
      Store db(opts(d, Durability::Sync));
      CHECK_EQ(db.run("GET a"), "1");
      // b reached the file before fdatasync failed, so it may reappear:
      // ERR storage means "outcome unknown", not "not written".
      string b = db.run("GET b");
      CHECK(b == "2" || b == "(nil)");
    }
    fs::remove_all(d);
  }
  // Write error (disk full).
  {
    string d = tempDir();
    FaultyIo io;
    {
      Store db(opts(d, Durability::Buffered, nullptr, &io));
      CHECK_EQ(db.run("SET a 1"), "OK");
      io.failAt["write"] = io.calls["write"] + 1;
      CHECK_EQ(db.run("SET b 2"), "ERR storage");
      CHECK_EQ(db.run("SET c 3"), "ERR storage");
    }
    Store db(opts(d, Durability::Sync));
    CHECK_EQ(db.run("MGET a b c"), "1 (nil) (nil)");
    fs::remove_all(d);
  }
  // Compaction failures leave the store writable and recoverable.
  for (string kind : {"rename", "fsync"}) {
    string d = tempDir();
    {
      FaultyIo io;
      Store db(opts(d, Durability::Sync, nullptr, &io));
      db.run("SET a 1");
      // fsync #1 after this point is the new segment's header; fail the
      // snapshot's own fsync (#3: segment, directory, snapshot) instead.
      io.failAt[kind] = io.calls[kind] + (kind == "fsync" ? 3 : 1);
      CHECK_EQ(db.snapshot(), "ERR snapshot");
      CHECK_EQ(db.run("SET b 2"), "OK");
      io.failAt.clear();
      CHECK_EQ(db.snapshot(), "OK");
      CHECK_EQ(db.run("SET c 3"), "OK");
    }
    Store db(opts(d, Durability::Sync));
    CHECK_EQ(db.run("MGET a b c"), "1 2 3");
    fs::remove_all(d);
  }
}

// Sync and group modes acknowledge only after the record's bytes were
// covered by a successful fdatasync; buffered mode does not wait.
static void ackOrdering() {
  for (auto mode :
       {Durability::Sync, Durability::Group, Durability::Buffered}) {
    string d = tempDir();
    FaultyIo io;
    Store db(opts(d, mode, nullptr, &io, 16));
    atomic<int> early = 0;
    vector<thread> pool;
    for (int t = 0; t < 8; t++)
      pool.emplace_back([&, t] {
        for (int i = 0; i < 200; i++) {
          CHECK_EQ(db.run("INCR k" + to_string(t * 7 + i % 3)),
                   to_string(i / 3 + 1));
          if (!io.ackedDurable())
            early++;
        }
      });
    for (auto &t : pool)
      t.join();
    if (mode == Durability::Buffered)
      CHECK(early > 0);
    else
      CHECK(early == 0);
    if (mode == Durability::Group) {
      string s = db.stats();
      printf("group commit, 8 threads x 200 writes, 16 shards: %s\n",
             s.substr(s.find("syncs=")).c_str());
    }
    fs::remove_all(d);
  }
}

// Pipelined batches (Store::runBatch) in group mode: every reply comes after
// an fdatasync covering the whole batch; a failed fdatasync reports ERR
// storage for all of it and for later reads of what it touched; and no other
// client can read a batched value before it is durable.
static void pipelineBatch() {
  {
    string d = tempDir();
    FaultyIo io;
    Store db(opts(d, Durability::Group, nullptr, &io, 16));
    atomic<int> early = 0;
    vector<thread> pool;
    for (int t = 0; t < 8; t++)
      pool.emplace_back([&, t] {
        for (int i = 0; i < 50; i++) {
          vector<string> reqs;
          for (int n = 0; n < 8; n++)
            reqs.push_back("INCR t" + to_string(t) + "k" + to_string(n % 3));
          reqs.push_back("GET t" + to_string(t) + "k0");
          auto got = db.runBatch(reqs);
          CHECK_EQ(got[0], to_string(i * 3 + 1));
          CHECK_EQ(got[8], to_string(i * 3 + 3));
          if (!io.ackedDurable())
            early++;
        }
      });
    for (auto &t : pool)
      t.join();
    CHECK(early == 0);
    string st = db.stats();
    CHECK(st.find("pipeline_batches=400 ") != string::npos);
    CHECK(st.find("pipeline_batched_writes=3200") != string::npos);
    fs::remove_all(d);
  }
  {
    string d = tempDir();
    FaultyIo io;
    Store db(opts(d, Durability::Group, nullptr, &io));
    // z lives in a shard the failed batch does not touch.
    string z = "z";
    while (db.shard(z) == db.shard("a") || db.shard(z) == db.shard("b"))
      z += "z";
    CHECK_EQ(db.run("SET a 1"), "OK");
    CHECK_EQ(db.run("SET " + z + " 9"), "OK");
    io.failAt["fdatasync"] = io.calls["fdatasync"] + 1;
    auto got = db.runBatch({"SET a 2", "INCR a", "SET b 5", "GET a", "BOGUS"});
    for (auto &r : got)
      CHECK_EQ(r, "ERR storage");
    // a and b now hold values of unknown durability: reads say so rather
    // than reveal them. Durable data elsewhere stays readable.
    CHECK_EQ(db.run("MGET a b"), "ERR storage");
    CHECK_EQ(db.run("GET " + z), "9");
    CHECK_EQ(db.run("SET c 1"), "ERR storage");
    fs::remove_all(d);
  }
  {
    // A slow disk widens the window between append and fsync.
    struct SlowIo : FaultyIo {
      int fdatasync(int fd) override {
        this_thread::sleep_for(chrono::milliseconds(5));
        return FaultyIo::fdatasync(fd);
      }
    } io;
    string d = tempDir();
    Store db(opts(d, Durability::Group, nullptr, &io, 4));
    atomic<bool> done = false;
    atomic<int> seen = 0, dirty = 0;
    thread reader([&] {
      while (!done) {
        string v = db.run("GET x");
        if (v == "(nil)")
          continue;
        // Once a value is visible, its record must already be in the synced
        // prefix of the log (synced bytes only grow, so checking after the
        // read is conservative).
        uint64_t synced = 0;
        {
          lock_guard g(io.mu);
          for (auto &[id, n] : io.synced)
            if (io.pathOf[id].find("db.log.") != string::npos)
              synced = max(synced, n);
        }
        string log = slurp(d + "/db.log.1").substr(0, synced);
        seen++;
        if (log.find(v) == string::npos)
          dirty++;
      }
    });
    for (int i = 0; i < 40; i++)
      db.runBatch({"SET x v" + to_string(i) + "a", "SET y " + to_string(i),
                   "SET x v" + to_string(i) + "b"});
    done = true;
    reader.join();
    CHECK(seen > 0);
    CHECK(dirty == 0);

    // A pending delete: a reader must not report the key missing until the
    // delete is on disk. Only one writer, so "durable" means every byte
    // written to the log is synced when the reader's reply arrives.
    for (int i = 0; i < 20; i++) {
      CHECK_EQ(db.run("SET gone 1"), "OK");
      atomic<bool> started = false;
      thread writer([&] {
        started = true;
        CHECK_EQ(db.run("DEL gone"), "1");
      });
      while (!started)
        this_thread::yield();
      this_thread::sleep_for(chrono::milliseconds(1)); // inside the 5 ms fsync
      string v = db.run("GET gone");
      if (v == "(nil)") {
        lock_guard g(io.mu);
        for (auto &[id, n] : io.written)
          if (io.pathOf[id].find("db.log.") != string::npos)
            CHECK(io.synced[id] >= n);
      }
      writer.join();
    }
    fs::remove_all(d);
  }
  {
    // Compaction may copy a value whose record is not yet durable; it must
    // not publish the snapshot unless that record becomes durable. Here the
    // fsync covering it fails, so SNAPSHOT must not report success.
    string d = tempDir();
    FaultyIo io;
    Store db(opts(d, Durability::Group, nullptr, &io));
    CHECK_EQ(db.run("SET a 1"), "OK");
    thread writer;
    db.crashHook = [&](const char *p) {
      if (string(p) != "copy-started")
        return;
      io.failAt["fdatasync"] = io.calls["fdatasync"] + 1;
      writer = thread([&] { CHECK_EQ(db.run("SET k v"), "ERR storage"); });
      auto &sh = db.shards[db.shard("k")];
      for (bool there = false; !there; this_thread::yield()) {
        lock_guard g(sh.lock);
        there = sh.data.count("k") > 0; // applied in memory, fsync pending
      }
    };
    CHECK(db.snapshot() != "OK");
    writer.join();
    db.crashHook = nullptr;
    fs::remove_all(d);
  }
}

// Stress check of the acknowledgement invariant while segments rotate.
// Background: rotation used to install the new segment before taking the
// sync lock, so a group-commit leader could sync the new file and acknowledge
// writes still unsynced in the old one. ThreadSanitizer (sanitize.sh thread)
// found it and reports it on every run. This test did NOT catch that bug when
// it was reintroduced (3 runs, even with a widened window), because rotation
// syncs the old file before the check runs; it is kept as an invariant check,
// not as the regression test.
static void ackOrderingDuringRotation() {
  string d = tempDir();
  FaultyIo io;
  Store db(opts(d, Durability::Group, nullptr, &io, 16));
  atomic<bool> stop = false;
  atomic<int> early = 0, acks = 0;
  vector<thread> pool;
  for (int t = 0; t < 8; t++)
    pool.emplace_back([&, t] {
      for (int i = 0; !stop; i++) {
        if (db.run("SET k" + to_string(t * 1000 + i % 50) + " v") != "OK")
          continue;
        acks++;
        if (!io.ackedDurable())
          early++;
      }
    });
  for (int c = 0; c < 40; c++)
    CHECK_EQ(db.snapshot(), "OK");
  stop = true;
  for (auto &t : pool)
    t.join();
  CHECK(acks > 0);
  CHECK(early == 0);
  fs::remove_all(d);
}

// Compaction runs while writers continue; the recovered state matches the
// final in-memory state exactly.
static void concurrentCompaction() {
  for (auto mode : {Durability::Buffered, Durability::Group}) {
    string d = tempDir();
    string before;
    {
      Store db(opts(d, mode, nullptr, nullptr, 8));
      atomic<bool> stop = false;
      vector<thread> pool;
      for (int t = 0; t < 4; t++)
        pool.emplace_back([&, t] {
          for (int i = 0; !stop || i < 2000; i++) {
            string k = "k" + to_string((t * 131 + i) % 300);
            db.run(i % 5 == 0 ? "DEL " + k : "INCR " + k);
            if (i > 20000)
              break;
          }
        });
      for (int c = 0; c < 5; c++)
        CHECK_EQ(db.snapshot(), "OK");
      stop = true;
      for (auto &t : pool)
        t.join();
      for (int i = 0; i < 300; i++)
        before += db.run("GET k" + to_string(i)) + ",";
    }
    Store db(opts(d, Durability::Sync, nullptr, nullptr, 8));
    string after;
    for (int i = 0; i < 300; i++)
      after += db.run("GET k" + to_string(i)) + ",";
    CHECK_EQ(after, before);
    // Only the current and previous generations remain on disk.
    int snaps = 0;
    for (auto &e : fs::directory_iterator(d))
      snaps += e.path().filename().string().find(".snap.") != string::npos;
    CHECK(snaps <= 2);
    fs::remove_all(d);
  }
}

// Version 1 logs are imported read-only into a new generation layout.
static void legacyImport() {
  string d = tempDir();
  auto v1 = [](const string &payload) {
    struct {
      uint32_t n, inv, crc;
    } h{uint32_t(payload.size()), ~uint32_t(payload.size()),
        fkv::crc(payload.data(), payload.size())};
    return string((const char *)&h, sizeof h) + payload;
  };
  string log = v1("a 0 5") + v1("b 0 x") + v1("b 0 ") + v1("t 2000000000 7") +
               v1("gone 5 v") + "ab"; // torn tail is ignored
  spit(d + "/db", log);
  {
    Store db(opts(d, Durability::Sync));
    CHECK(db.recovery()->importedLegacy);
    CHECK_EQ(db.run("MGET a b t gone"), "5 (nil) 7 (nil)");
    CHECK_EQ(db.run("INCR a"), "6");
  }
  CHECK_EQ(slurp(d + "/db"), log); // untouched
  {
    Store db(opts(d, Durability::Sync));
    CHECK(!db.recovery()->importedLegacy);
    CHECK_EQ(db.run("GET a"), "6");
  }
  fs::remove_all(d);
}

int main() {
  freshLayout();
  tornTail();
  zeroTear();
  interiorCorruption();
  compactionCrashPoints();
  corruptSnapshotFallsBack();
  expiryAcrossRestart();
  diskErrors();
  ackOrdering();
  ackOrderingDuringRotation();
  pipelineBatch();
  concurrentCompaction();
  legacyImport();
  DONE("persist");
}
