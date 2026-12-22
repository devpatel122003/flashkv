// Power-loss simulation. A recording Io tracks what a power cut could leave
// behind: file bytes count as durable only after fsync/fdatasync of that file,
// and directory changes (create, rename, unlink) only after an fsync of the
// directory. At every Io call during a workload (including compaction), the
// test builds several disk states that a power cut at that moment could leave
// and recovers each one with the real code:
//
//   * directory: the last synced directory plus any prefix of the directory
//     changes made since (journaled file systems commit metadata in order);
//   * each file: its last synced bytes, plus, for an unsynced append, any
//     length up to what was written, with each 512-byte sector of the
//     unsynced part either written or still zero (no stale data, as on ext4
//     with data=ordered). Unsynced non-append changes keep the old or the new
//     content.
//
// Checks: recovery never refuses to start (a power cut is a normal event),
// and the recovered contents equal the state after some prefix of the
// workload that includes every acknowledged write (sync and group modes) or
// any prefix at all (buffered mode, which only promises process crashes).
#include "store.hpp"
#include "tests/check.hpp"
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
using namespace std;
namespace fs = std::filesystem;
using Dump = map<string, pair<string, long long>>;

static string readPath(const string &p) {
  ifstream f(p, ios::binary);
  return string(istreambuf_iterator<char>(f), {});
}
static void writePath(const string &p, const string &d) {
  ofstream(p, ios::binary | ios::trunc) << d;
}
static uint64_t inodeOf(const string &p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0 ? uint64_t(st.st_ino) : 0;
}
static Dump dump(Store &db) {
  Dump out;
  for (auto &sh : db.shards)
    for (auto &[k, e] : sh.data)
      out[k] = {e.value, e.expiry};
  return out;
}

struct PowerIo : Io {
  string dir;
  map<string, uint64_t> durableDir; // name -> inode as of the last dir fsync
  struct DirOp {
    enum { Link, Unlink } kind;
    string name;
    uint64_t ino;
  };
  vector<DirOp> pending;                // directory changes since then
  map<uint64_t, string> durable;        // inode -> bytes as of its last sync
  map<uint64_t, string> lastSeen;       // inode -> latest bytes we read
  map<int, pair<string, uint64_t>> fds; // fd -> (name, inode)
  function<void()> onCall;              // called before each Io call
  bool inCall = false;

  void before() {
    if (onCall && !inCall) {
      inCall = true;
      onCall();
      inCall = false;
    }
  }
  string fname(const char *p) { return fs::path(p).filename().string(); }

  int open(const char *p, int flags, int mode) override {
    before();
    string n = fname(p);
    bool existed = fs::exists(p);
    int fd = Io::open(p, flags, mode);
    if (fd >= 0) {
      uint64_t ino = inodeOf(p);
      fds[fd] = {n, ino};
      if (!existed) { // a new file; the kernel may have reused an old inode
        pending.push_back({DirOp::Link, n, ino});
        durable[ino] = "";
        lastSeen.erase(ino);
      } else if (!durable.count(ino)) {
        durable[ino] = readPath(p);
      }
    }
    return fd;
  }
  ssize_t write(int fd, const void *b, size_t n) override {
    before();
    return Io::write(fd, b, n);
  }
  int ftruncate(int fd, off_t len) override {
    before();
    return Io::ftruncate(fd, len);
  }
  void syncFile(int fd) {
    auto it = fds.find(fd);
    if (it != fds.end())
      durable[it->second.second] = readPath("/proc/self/fd/" + to_string(fd));
  }
  int fdatasync(int fd) override {
    before();
    int r = Io::fdatasync(fd);
    if (!r)
      syncFile(fd);
    return r;
  }
  int fsync(int fd) override {
    before();
    int r = Io::fsync(fd);
    if (r)
      return r;
    if (fds.count(fd)) {
      syncFile(fd);
    } else { // a directory descriptor (Log::syncDir opens it directly)
      for (auto &op : pending)
        applyOp(durableDir, op);
      pending.clear();
    }
    return 0;
  }
  int rename(const char *a, const char *b) override {
    before();
    uint64_t ino = inodeOf(a);
    int r = Io::rename(a, b);
    if (!r) {
      pending.push_back({DirOp::Unlink, fname(a), ino});
      pending.push_back({DirOp::Link, fname(b), ino});
    }
    return r;
  }
  int unlink(const char *p) override {
    before();
    uint64_t ino = inodeOf(p);
    if (ino)
      lastSeen[ino] = readPath(p);
    int r = Io::unlink(p);
    if (!r)
      pending.push_back({DirOp::Unlink, fname(p), ino});
    return r;
  }
  int close(int fd) override {
    fds.erase(fd);
    return Io::close(fd);
  }
  static void applyOp(map<string, uint64_t> &d, const DirOp &op) {
    if (op.kind == DirOp::Link)
      d[op.name] = op.ino;
    else
      d.erase(op.name);
  }

  // Writes one possible post-power-cut disk into `out`.
  void materialize(const string &out, mt19937_64 &rng, int variant) {
    fs::remove_all(out);
    fs::create_directories(out);
    map<uint64_t, string> current; // inode -> bytes now
    for (auto &e : fs::directory_iterator(dir)) {
      uint64_t ino = inodeOf(e.path().string());
      current[ino] = lastSeen[ino] = readPath(e.path().string());
    }
    // variant 0: nothing unsynced survives; 1: everything does; else random.
    size_t k = variant == 0   ? 0
               : variant == 1 ? pending.size()
                              : size_t(rng() % (pending.size() + 1));
    auto names = durableDir;
    for (size_t i = 0; i < k; i++)
      applyOp(names, pending[i]);
    for (auto &[name, ino] : names) {
      string d = durable.count(ino) ? durable[ino] : "";
      string c = current.count(ino)    ? current[ino]
                 : lastSeen.count(ino) ? lastSeen[ino]
                                       : d;
      string body;
      if (variant == 0 || c == d) {
        body = d;
      } else if (c.size() > d.size() && c.compare(0, d.size(), d) == 0) {
        size_t len = variant == 1
                         ? c.size()
                         : d.size() + rng() % (c.size() - d.size() + 1);
        body = c.substr(0, len);
        if (variant >= 2)
          for (size_t s = d.size() / 512 * 512; s < len; s += 512)
            if (rng() % 2)
              for (size_t i = max(s, d.size()); i < min(s + 512, len); i++)
                body[i] = 0;
      } else {
        body = variant == 1 || rng() % 2 ? c : d;
      }
      writePath(out + "/" + name, body);
    }
  }
};

static StoreOptions opts(const string &path, Durability mode, Io *io,
                         long long *now) {
  StoreOptions o;
  o.shards = 4;
  o.path = path;
  o.mode = mode;
  o.io = io;
  o.clock = [now] { return *now; };
  return o;
}

static size_t g_states = 0, g_refused = 0, g_lost = 0;
static map<string, size_t> g_reasons;

static void run(Durability mode, uint64_t seed) {
  long long now = 1000;
  char t[] = "/tmp/flashkv-power-XXXXXX";
  string root = mkdtemp(t), live = root + "/live", sim = root + "/sim";
  fs::create_directories(live);
  PowerIo io;
  io.dir = live;
  mt19937_64 rng(seed);

  vector<Dump> history{{}}; // history[i] = state after i workload commands
  size_t acked = 0;         // commands whose reply was returned
  Store model(opts("", Durability::Memory, nullptr, &now));
  bool ready = false;
  io.onCall = [&] {
    if (!ready)
      return;
    for (int variant = 0; variant < 4; variant++) {
      io.materialize(sim, rng, variant);
      ++g_states;
      Dump got;
      try {
        Store db(opts(sim + "/db", Durability::Buffered, nullptr, &now));
        got = dump(db);
      } catch (const exception &e) {
        ++g_refused;
        string why = e.what();
        why = why.substr(why.find("sim/") + 4);
        why = why.substr(0, why.find(" at offset"));
        const char *mn = mode == Durability::Sync    ? "sync"
                         : mode == Durability::Group ? "group"
                                                     : "buffered";
        ++g_reasons[string(mn) + ": " + why + " (variant " +
                    to_string(variant) + ")"];
        continue;
      }
      // The command in flight (history.size()-1 .. ) may or may not be there.
      size_t from = mode == Durability::Buffered ? 0 : acked;
      bool match = false;
      for (size_t j = from; j < history.size() && !match; j++)
        match = got == history[j];
      if (!match && ++g_lost <= 3)
        fprintf(stderr, "power cut lost acknowledged data (acked %zu)\n",
                acked);
    }
  };
  {
    Store db(opts(live + "/db", mode, &io, &now));
    ready = true;
    vector<string> keys{"a", "b", "c", "d", "e", "f"};
    for (int i = 0; i < 120; i++) {
      string k = keys[rng() % keys.size()], cmd;
      switch (rng() % 5) {
      case 0:
      case 1:
        cmd = "SET " + k + " v" + to_string(i) + string(rng() % 300, 'x');
        break;
      case 2:
        cmd = "INCR n" + to_string(rng() % 2);
        break;
      case 3:
        cmd = "DEL " + k;
        break;
      default:
        cmd = "EXPIRE " + k + " 500";
      }
      model.run(cmd);
      history.push_back(dump(model)); // in flight: may or may not survive
      db.run(cmd);
      ++acked;
      if (i % 40 == 39)
        db.snapshot();
    }
    ready = false;
  }
  fs::remove_all(root);
}

int main() {
  for (uint64_t seed = 1; seed <= 3; seed++) {
    run(Durability::Sync, seed);
    run(Durability::Group, seed);
    run(Durability::Buffered, seed);
  }
  for (auto &[why, n] : g_reasons)
    fprintf(stderr, "  %5zu  refused: %s\n", n, why.c_str());
  printf("powerloss: %zu simulated disks, %zu refused, %zu lost data\n",
         g_states, g_refused, g_lost);
  fflush(stdout);
  CHECK(g_refused == 0);
  CHECK(g_lost == 0);
  return 0;
}
