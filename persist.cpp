#include "persist.hpp"
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <set>
#include <stdexcept>
#include <unistd.h>
#include <zlib.h>
using namespace std;
namespace fs = std::filesystem;

// ---- POSIX wrapper ---------------------------------------------------------
int Io::open(const char *p, int f, int m) { return ::open(p, f, m); }
ssize_t Io::write(int fd, const void *b, size_t n) { return ::write(fd, b, n); }
int Io::fsync(int fd) { return ::fsync(fd); }
int Io::fdatasync(int fd) { return ::fdatasync(fd); }
int Io::rename(const char *a, const char *b) { return ::rename(a, b); }
int Io::ftruncate(int fd, off_t n) { return ::ftruncate(fd, n); }
int Io::unlink(const char *p) { return ::unlink(p); }
int Io::close(int fd) { return ::close(fd); }
Io &Io::system() {
  static Io io;
  return io;
}

// ---- Encoding --------------------------------------------------------------
// All integers are little-endian. Formats (see docs/DURABILITY.md):
//   segment  : "FKVLOG2\0" u64 segment u32 crc(previous 16 bytes), records
//   record   : u32 len, u32 ~len, u32 crc(body), body[len]
//   body     : u64 lsn, u8 type ('S' set, 'D' delete, 'E' end), i64 expiry,
//              u32 keylen, key, value
//   snapshot : "FKVSNP2\0" u64 gen u64 cutLsn u32 crc, 'S' records with lsn 0,
//              then one 'E' record whose expiry field holds the entry count
//   manifest : "FKVMAN2\0" u64 gen u64 prev u32 crc
namespace {
constexpr size_t kRecHeader = 12, kBodyMin = 21, kBodyMax = 1 << 20;
constexpr size_t kSegHeader = 20, kSnapHeader = 28, kManifest = 28;
const char kSegMagic[8] = {'F', 'K', 'V', 'L', 'O', 'G', '2', 0};
const char kSnapMagic[8] = {'F', 'K', 'V', 'S', 'N', 'P', '2', 0};
const char kManMagic[8] = {'F', 'K', 'V', 'M', 'A', 'N', '2', 0};

void put32(string &s, uint32_t v) {
  for (int i = 0; i < 4; i++)
    s += char(v >> (8 * i));
}
void put64(string &s, uint64_t v) {
  for (int i = 0; i < 8; i++)
    s += char(v >> (8 * i));
}
uint32_t get32(const char *p) {
  uint32_t v = 0;
  for (int i = 3; i >= 0; i--)
    v = v << 8 | uint8_t(p[i]);
  return v;
}
uint64_t get64(const char *p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--)
    v = v << 8 | uint8_t(p[i]);
  return v;
}

void encode(string &out, uint64_t lsn, char type, const Mutation &m) {
  string body;
  body.reserve(kBodyMin + m.key.size() + m.value.size());
  put64(body, lsn);
  body += type;
  put64(body, uint64_t(m.expiry));
  put32(body, m.key.size());
  body += m.key;
  body += m.value;
  put32(out, body.size());
  put32(out, ~uint32_t(body.size()));
  put32(out, fkv::crc(body.data(), body.size()));
  out += body;
}

struct Parsed {
  uint64_t lsn;
  char type;
  Mutation m;
};
enum class End { Clean, Torn, Corrupt };
struct Scan {
  End end = End::Clean;
  size_t stop = 0; // offset of first byte not consumed
  string why;
};

// After a power cut, sectors that were written but not yet synced can read
// back as they were before (zeros past the old end of file), even ahead of
// later sectors that did reach the disk. A bad record at `off` is treated as
// such a tear if, in some 512-byte sector it overlaps, every byte from the
// record (or the sector start, if later) to the sector end or end of file is
// zero. A completed fdatasync makes everything before it durable, so every
// acknowledged record lies before the first such hole and truncating there
// loses none of them. Non-zero garbage is still reported as corruption.
bool zeroSectorTear(const string &d, size_t off, size_t end) {
  constexpr size_t kSector = 512;
  end = std::min(end, d.size());
  for (size_t s = off / kSector * kSector; s < end; s += kSector) {
    size_t stop = std::min(s + kSector, d.size());
    bool zero = true;
    for (size_t i = std::max(s, off); i < stop && zero; i++)
      zero = d[i] == 0;
    if (zero)
      return true;
  }
  return false;
}

bool allZero(const string &d, size_t from) {
  for (size_t i = from; i < d.size(); i++)
    if (d[i])
      return false;
  return true;
}

// Walks records from `off`. A record that is incomplete at end of file, or an
// all-zero tail, is reported as Torn; anything else that fails a check is
// Corrupt. Torn handling is decided by the caller.
Scan scan(const string &d, size_t off, const function<bool(Parsed &)> &each) {
  Scan s;
  while (off < d.size()) {
    s.stop = off;
    size_t left = d.size() - off;
    if (allZero(d, off))
      return s.end = End::Torn, s.why = "zero tail", s;
    if (left < kRecHeader)
      return s.end = End::Torn, s.why = "short header", s;
    uint32_t len = get32(&d[off]), inv = get32(&d[off + 4]),
             sum = get32(&d[off + 8]);
    if (inv != ~len || len < kBodyMin || len > kBodyMax)
      return s.end = End::Corrupt, s.why = "bad header", s;
    if (left < kRecHeader + len)
      return s.end = End::Torn, s.why = "short body", s;
    const char *b = &d[off + kRecHeader];
    if (fkv::crc(b, len) != sum)
      return s.end = End::Corrupt, s.why = "checksum", s;
    Parsed p;
    p.lsn = get64(b);
    p.type = b[8];
    p.m.expiry = (long long)get64(b + 9);
    uint32_t klen = get32(b + 17);
    if (klen > len - kBodyMin ||
        (p.type != 'S' && p.type != 'D' && p.type != 'E'))
      return s.end = End::Corrupt, s.why = "bad body", s;
    p.m.key.assign(b + kBodyMin, klen);
    p.m.value.assign(b + kBodyMin + klen, len - kBodyMin - klen);
    p.m.del = p.type == 'D';
    off += kRecHeader + len;
    if (!each(p))
      return s.end = End::Corrupt, s.why = "rejected record", s.stop = off, s;
  }
  s.stop = off;
  return s;
}

bool writeAll(Io &io, int fd, const string &s) {
  const char *p = s.data();
  size_t n = s.size();
  while (n) {
    auto k = io.write(fd, p, n);
    if (k < 0 && errno == EINTR)
      continue;
    if (k <= 0)
      return false;
    p += k;
    n -= size_t(k);
  }
  return true;
}

// Loads and fully validates a snapshot before anything is applied.
bool loadSnapshot(const string &path, uint64_t gen, vector<Mutation> &out,
                  uint64_t &cut, string &why) {
  string d;
  if (!fkv::readFile(path, d))
    return why = "missing", false;
  if (d.size() < kSnapHeader || memcmp(d.data(), kSnapMagic, 8) ||
      get32(&d[24]) != fkv::crc(d.data(), 24) || get64(&d[8]) != gen)
    return why = "bad header", false;
  cut = get64(&d[16]);
  bool ended = false;
  uint64_t count = 0;
  auto s = scan(d, kSnapHeader, [&](Parsed &p) {
    if (ended || p.lsn)
      return false;
    if (p.type == 'E')
      return ended = true, uint64_t(p.m.expiry) == count;
    if (p.type != 'S')
      return false;
    ++count;
    out.push_back(std::move(p.m));
    return true;
  });
  if (s.end != End::Clean || !ended)
    return why = s.end == End::Clean ? "no footer" : s.why, out.clear(), false;
  return true;
}

// Read-only import of the version 1 format (native-endian header, text
// payload "key expiry value", optional "<base>.snap" whose first record is
// "@ offset"). An incomplete tail is ignored; the legacy files are untouched.
struct V1Rec {
  string key, value;
  long long expiry;
};
vector<V1Rec> parseLegacy(const string &d, size_t off) {
  struct V1 {
    uint32_t n, inv, crc;
  };
  vector<V1Rec> out;
  while (d.size() - off >= sizeof(V1)) {
    V1 h;
    memcpy(&h, &d[off], sizeof h);
    if (h.inv != ~h.n || h.n > 70000)
      throw runtime_error("legacy log: corrupt header");
    if (d.size() - off - sizeof h < h.n)
      break;
    string s = d.substr(off + sizeof h, h.n);
    if (fkv::crc(s.data(), s.size()) != h.crc)
      throw runtime_error("legacy log: checksum");
    auto a = s.find(' ');
    if (a == string::npos)
      throw runtime_error("legacy log: record");
    auto b = s.find(' ', a + 1);
    V1Rec r;
    r.key = s.substr(0, a);
    r.expiry = stoll(s.substr(a + 1, b == string::npos ? b : b - a - 1));
    r.value = b == string::npos ? "" : s.substr(b + 1);
    out.push_back(std::move(r));
    off += sizeof h + h.n;
  }
  return out;
}

void importLegacy(const string &base, vector<Mutation> &out) {
  map<string, Mutation> state;
  auto apply = [&](const V1Rec &r) {
    if (r.value.empty())
      state.erase(r.key);
    else
      state[r.key] = Mutation{false, r.key, r.value, r.expiry};
  };
  string snap, log;
  size_t start = 0;
  if (fkv::readFile(base + ".snap", snap) && !snap.empty()) {
    auto recs = parseLegacy(snap, 0);
    if (recs.empty() || recs[0].key != "@" || recs[0].expiry < 0)
      throw runtime_error("legacy snapshot: offset");
    start = size_t(recs[0].expiry);
    for (size_t i = 1; i < recs.size(); i++)
      apply(recs[i]);
  }
  fkv::readFile(base, log);
  if (start > log.size())
    throw runtime_error("legacy snapshot: offset past log");
  for (auto &r : parseLegacy(log, start))
    apply(r);
  for (auto &[k, m] : state)
    out.push_back(m);
}
} // namespace

uint32_t fkv::crc(const void *p, size_t n) {
  return uint32_t(crc32(0, (const Bytef *)p, uInt(n)));
}
bool fkv::readFile(const string &path, string &out) {
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  out.clear();
  char buf[1 << 16];
  for (;;) {
    auto k = ::read(fd, buf, sizeof buf);
    if (k < 0 && errno == EINTR)
      continue;
    if (k < 0) {
      ::close(fd);
      throw runtime_error("read " + path);
    }
    if (!k)
      break;
    out.append(buf, size_t(k));
  }
  ::close(fd);
  return true;
}

// ---- Log -------------------------------------------------------------------
Log::Log(string base, Mode mode, Io &io, Apply apply, Hook hook,
         size_t groupMaxBatch, int groupMaxWaitUs)
    : base_(std::move(base)), mode_(mode), io_(io), hook_(std::move(hook)),
      maxBatch_(groupMaxBatch), maxWaitUs_(groupMaxWaitUs) {
  auto parent = fs::path(base_).parent_path();
  dir_ = parent.empty() ? "." : parent.string();
  recover(apply);
}

Log::~Log() {
  if (fd_ >= 0)
    io_.close(fd_);
}

string Log::name(const char *kind, uint64_t n) const {
  return base_ + "." + kind + "." + to_string(n);
}

bool Log::syncDir() {
  int d = ::open(dir_.c_str(), O_RDONLY | O_DIRECTORY);
  if (d < 0)
    return false;
  bool ok = io_.fsync(d) == 0;
  ::close(d);
  return ok;
}

void Log::timedSync(int fd, bool &ok) {
  auto t = chrono::steady_clock::now();
  ok = io_.fdatasync(fd) == 0;
  uint64_t ns = uint64_t(chrono::duration_cast<chrono::nanoseconds>(
                             chrono::steady_clock::now() - t)
                             .count());
  syncs++;
  syncNanos += ns;
  uint64_t m = syncMaxNanos.load();
  while (ns > m && !syncMaxNanos.compare_exchange_weak(m, ns)) {
  }
}

// Creates and durably publishes an empty segment; returns its descriptor.
// The caller installs it (rotate() does so under syncMu_, so a group-commit
// leader never syncs the new segment believing it is the old one).
int Log::createSegment(uint64_t n) {
  string path = name("log", n);
  int fd = io_.open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_APPEND, 0600);
  if (fd < 0)
    throw runtime_error("create " + path);
  string h(kSegMagic, 8);
  put64(h, n);
  put32(h, fkv::crc(h.data(), 16));
  if (!writeAll(io_, fd, h) || io_.fsync(fd) || !syncDir()) {
    io_.close(fd);
    io_.unlink(path.c_str());
    throw runtime_error("create " + path);
  }
  return fd;
}

static set<uint64_t> numbered(const string &dir, const string &prefix) {
  set<uint64_t> out;
  std::error_code ec;
  for (auto &e : fs::directory_iterator(dir, ec)) {
    auto f = e.path().filename().string();
    if (f.size() <= prefix.size() || f.compare(0, prefix.size(), prefix))
      continue;
    auto rest = f.substr(prefix.size());
    if (rest.find_first_not_of("0123456789") == string::npos)
      out.insert(stoull(rest));
  }
  return out;
}

void Log::recover(const Apply &apply) {
  string stem = fs::path(base_).filename().string();
  auto logs = numbered(dir_, stem + ".log.");
  auto snaps = numbered(dir_, stem + ".snap.");
  string man;
  if (!fkv::readFile(base_ + ".manifest", man)) {
    if (!logs.empty() || !snaps.empty())
      throw runtime_error("generation files without manifest; refusing to "
                          "guess (remove them or restore the manifest)");
    vector<Mutation> imported;
    if (fs::exists(base_)) {
      importLegacy(base_, imported);
      info_.importedLegacy = true;
    }
    for (auto &m : imported)
      apply(m);
    fd_ = createSegment(1);
    seg_ = 1;
    segBytes_ = kSegHeader;
    size_t i = 0;
    string err;
    if (!writeSnapshot(
            1, 0,
            [&](vector<Mutation> &batch) {
              for (; i < imported.size() && batch.size() < 1024; i++)
                batch.push_back(imported[i]);
              return i < imported.size();
            },
            err) ||
        !publish(1, err))
      throw runtime_error("initialize: " + err);
    info_.manifestGen = info_.snapshotGen = 1;
    info_.created = true;
    info_.snapshotEntries = imported.size();
    info_.segments = 1;
    return;
  }
  if (man.size() != kManifest || memcmp(man.data(), kManMagic, 8) ||
      get32(&man[24]) != fkv::crc(man.data(), 24))
    throw runtime_error("manifest: corrupt");
  gen_ = get64(&man[8]);
  uint64_t prev = get64(&man[16]);
  info_.manifestGen = gen_;

  vector<Mutation> entries;
  uint64_t cut = 0, start = gen_;
  string why;
  if (!loadSnapshot(name("snap", gen_), gen_, entries, cut, why)) {
    string why2;
    if (!prev || !loadSnapshot(name("snap", prev), prev, entries, cut, why2))
      throw runtime_error(
          "snapshot " + to_string(gen_) + ": " + why +
          (prev ? "; fallback " + to_string(prev) + ": " + why2 : ""));
    start = prev;
    info_.usedFallback = true;
  }
  if (!logs.count(gen_) || !logs.count(start))
    throw runtime_error("missing log segment");
  for (auto &m : entries)
    apply(m);
  info_.snapshotGen = start;
  info_.snapshotEntries = entries.size();

  uint64_t expect = cut + 1, k = start;
  for (; logs.count(k); ++k) {
    bool last = !logs.count(k + 1);
    string path = name("log", k), d;
    fkv::readFile(path, d);
    size_t off = kSegHeader;
    if (d.size() < kSegHeader) {
      // Crash while the segment was being created; nothing was acknowledged.
      if (!last)
        throw runtime_error(path + ": short header");
      off = d.size();
    } else if (memcmp(d.data(), kSegMagic, 8) || get64(&d[8]) != k ||
               get32(&d[16]) != fkv::crc(d.data(), 16)) {
      throw runtime_error(path + ": bad segment header");
    }
    auto s = scan(d, off, [&](Parsed &p) {
      if (p.lsn != expect || p.type == 'E')
        return false;
      ++expect;
      ++info_.records;
      apply(p.m);
      return true;
    });
    if (s.end == End::Corrupt && last &&
        (s.why == "bad header" || s.why == "checksum")) {
      size_t end = s.stop + kRecHeader;
      if (s.why == "checksum")
        end += get32(&d[s.stop]);
      if (zeroSectorTear(d, s.stop, end)) {
        s.end = End::Torn;
        info_.zeroSectorTear = true;
      }
    }
    if (s.end == End::Corrupt)
      throw runtime_error(path + ": " + s.why + " at offset " +
                          to_string(s.stop) + " (lsn " + to_string(expect) +
                          ")");
    if (s.end == End::Torn) {
      if (!last)
        throw runtime_error(path + ": incomplete record before later segment");
      info_.truncatedTail = true;
      info_.truncatedBytes = d.size() - s.stop;
    }
    info_.segments++;
    if (last) {
      int fd = io_.open(path.c_str(), O_WRONLY | O_APPEND, 0600);
      if (fd < 0)
        throw runtime_error("open " + path);
      if (d.size() < kSegHeader) {
        string h(kSegMagic, 8);
        put64(h, k);
        put32(h, fkv::crc(h.data(), 16));
        if (io_.ftruncate(fd, 0) || !writeAll(io_, fd, h) || io_.fsync(fd)) {
          io_.close(fd);
          throw runtime_error("rewrite header " + path);
        }
        s.stop = kSegHeader;
      } else if (s.end == End::Torn &&
                 (io_.ftruncate(fd, off_t(s.stop)) || io_.fsync(fd))) {
        io_.close(fd);
        throw runtime_error("truncate " + path);
      }
      fd_ = fd;
      seg_ = k;
      segBytes_ = s.stop;
    }
  }
  for (auto n : logs)
    if (n >= k)
      throw runtime_error("log segment gap before " + name("log", n));
  if (k <= gen_)
    throw runtime_error("log ends before manifest generation");
  written_ = durable_ = info_.lastLsn = expect - 1;
  prev_ = start;
  cleanup(prev ? min(prev, start) : start);
}

void Log::cleanup(uint64_t keepFrom) {
  string stem = fs::path(base_).filename().string();
  std::error_code ec;
  for (auto &e : fs::directory_iterator(dir_, ec)) {
    auto f = e.path().filename().string();
    if (f.compare(0, stem.size() + 1, stem + ".") == 0 && f.size() > 4 &&
        f.compare(f.size() - 4, 4, ".tmp") == 0)
      io_.unlink(e.path().c_str());
  }
  for (auto n : numbered(dir_, stem + ".snap."))
    if (n < keepFrom || (n != gen_ && n != prev_ && n != keepFrom))
      io_.unlink(name("snap", n).c_str());
  for (auto n : numbered(dir_, stem + ".log."))
    if (n < keepFrom)
      io_.unlink(name("log", n).c_str());
}

uint64_t Log::append(const Mutation &m) {
  string rec;
  uint64_t lsn = written_.load() + 1;
  encode(rec, lsn, m.del ? 'D' : 'S', m);
  if (!writeAll(io_, fd_, rec))
    return 0;
  segBytes_ += rec.size();
  written_ = lsn;
  return lsn;
}

bool Log::syncSerial() {
  bool ok;
  timedSync(fd_, ok);
  if (ok) {
    lock_guard g(gmu_);
    batched += written_.load() - durable_;
    durable_ = written_.load();
  }
  return ok;
}

bool Log::waitDurable(uint64_t lsn) {
  unique_lock lk(gmu_);
  ++waiting_;
  if (maxBatch_ && waiting_ >= maxBatch_)
    gcv_.notify_all();
  while (durable_ < lsn && !failed_) {
    if (syncing_) {
      gcv_.wait(lk);
      continue;
    }
    syncing_ = true;
    if (maxWaitUs_ > 0)
      gcv_.wait_for(lk, chrono::microseconds(maxWaitUs_), [&] {
        return durable_ >= lsn || (maxBatch_ && waiting_ >= maxBatch_);
      });
    uint64_t target = written_.load(), seen = fdGen_;
    lk.unlock();
    bool ok = true;
    {
      lock_guard s(syncMu_);
      // If a rotation happened, it already synced the old segment.
      if (seen == fdGen_)
        timedSync(fd_, ok);
    }
    lk.lock();
    syncing_ = false;
    if (ok && target > durable_) {
      batched += target - durable_;
      durable_ = target;
    }
    if (!ok)
      failed_ = true;
    gcv_.notify_all();
  }
  --waiting_;
  return durable_ >= lsn;
}

int64_t Log::rotate() {
  uint64_t n = seg_ + 1;
  // Sync the old segment before the new one exists on disk: otherwise a power
  // cut between the two could leave a torn record in a segment that is no
  // longer the newest, which recovery must refuse.
  bool ok;
  {
    lock_guard s(syncMu_);
    timedSync(fd_, ok);
  }
  {
    lock_guard g(gmu_);
    if (ok)
      durable_ = written_.load();
    else
      failed_ = true;
    gcv_.notify_all();
  }
  if (!ok)
    return -1;
  int fresh;
  try {
    fresh = createSegment(n);
  } catch (exception &) {
    return 0; // still appending to the old segment
  }
  {
    lock_guard s(syncMu_);
    io_.close(fd_);
    fd_ = fresh;
    ++fdGen_;
  }
  seg_ = n;
  segBytes_ = kSegHeader;
  if (hook_)
    hook_("rotated");
  return int64_t(n);
}

bool Log::writeSnapshot(uint64_t gen, uint64_t cutLsn,
                        const function<bool(vector<Mutation> &)> &emit,
                        string &error) {
  string final = name("snap", gen), tmp = final + ".tmp";
  int fd =
      io_.open(tmp.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_NOFOLLOW, 0600);
  if (fd < 0)
    return error = "open " + tmp, false;
  string buf(kSnapMagic, 8);
  put64(buf, gen);
  put64(buf, cutLsn);
  put32(buf, fkv::crc(buf.data(), 24));
  uint64_t count = 0;
  bool ok = true, more = true;
  vector<Mutation> batch;
  while (ok && more) {
    batch.clear();
    more = emit(batch);
    for (auto &m : batch) {
      encode(buf, 0, 'S', m);
      ++count;
    }
    if (buf.size() > (1 << 20)) {
      ok = writeAll(io_, fd, buf);
      buf.clear();
    }
  }
  Mutation end;
  end.expiry = (long long)count;
  encode(buf, 0, 'E', end);
  ok = ok && writeAll(io_, fd, buf) && io_.fsync(fd) == 0;
  io_.close(fd);
  if (!ok) {
    io_.unlink(tmp.c_str());
    return error = "write snapshot", false;
  }
  if (hook_)
    hook_("snapshot-written");
  if (io_.rename(tmp.c_str(), final.c_str())) {
    io_.unlink(tmp.c_str());
    return error = "rename snapshot", false;
  }
  if (hook_)
    hook_("snapshot-renamed");
  if (!syncDir())
    return error = "sync directory", false;
  if (hook_)
    hook_("snapshot-dir-synced");
  // Validate what is actually on disk before it can be referenced.
  vector<Mutation> check;
  uint64_t cut;
  string why;
  if (!loadSnapshot(final, gen, check, cut, why) || cut != cutLsn ||
      check.size() != count)
    return error = "snapshot verification: " + why, false;
  return true;
}

bool Log::publish(uint64_t gen, string &error) {
  string path = base_ + ".manifest", tmp = path + ".tmp";
  string m(kManMagic, 8);
  put64(m, gen);
  put64(m, prev_);
  put32(m, fkv::crc(m.data(), 24));
  int fd =
      io_.open(tmp.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_NOFOLLOW, 0600);
  if (fd < 0)
    return error = "open manifest", false;
  bool ok = writeAll(io_, fd, m) && io_.fsync(fd) == 0;
  io_.close(fd);
  if (!ok) {
    io_.unlink(tmp.c_str());
    return error = "write manifest", false;
  }
  if (hook_)
    hook_("manifest-written");
  if (io_.rename(tmp.c_str(), path.c_str())) {
    io_.unlink(tmp.c_str());
    return error = "rename manifest", false;
  }
  if (hook_)
    hook_("manifest-renamed");
  if (!syncDir())
    return error = "sync directory", false;
  uint64_t keep = prev_ ? prev_ : gen;
  gen_ = gen;
  prev_ = gen; // the newest verified snapshot becomes the next fallback
  cleanup(keep);
  if (hook_)
    hook_("cleaned");
  return true;
}
