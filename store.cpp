#include "store.hpp"
#include "protocol.hpp"
#include <charconv>
#include <chrono>
#include <limits>
#include <set>
#include <stdexcept>
using namespace std;
using S = string;
using I = long long;

static bool number(const S &s, I &n) {
  auto [end, err] = from_chars(s.data(), s.data() + s.size(), n);
  return err == errc{} && end == s.data() + s.size();
}

// Locks `m`, adding the wait to the counters only when it was contended.
static unique_lock<mutex> timedLock(mutex &m, atomic<uint64_t> &waitNs,
                                    atomic<uint64_t> &contended) {
  if (m.try_lock())
    return unique_lock<mutex>(m, adopt_lock);
  auto t = chrono::steady_clock::now();
  m.lock();
  waitNs += uint64_t(chrono::duration_cast<chrono::nanoseconds>(
                         chrono::steady_clock::now() - t)
                         .count());
  contended++;
  return unique_lock<mutex>(m, adopt_lock);
}

static StoreOptions legacyOptions(int count, S path, bool durable,
                                  function<I()> now, size_t cap) {
  StoreOptions o;
  o.shards = count;
  o.path = std::move(path);
  o.mode = o.path.empty() ? Durability::Memory
           : durable      ? Durability::Sync
                          : Durability::Buffered;
  o.clock = std::move(now);
  o.maxBytes = cap;
  return o;
}

Store::Store(int count, S path, bool durable, function<I()> now, size_t cap)
    : Store(legacyOptions(count, std::move(path), durable, std::move(now),
                          cap)) {}

Store::Store(StoreOptions options)
    : shards(options.shards > 0 ? size_t(options.shards) : 0),
      clock(options.clock), opt(std::move(options)), limit(opt.maxBytes),
      rng(opt.seed) {
  if (shards.empty())
    throw invalid_argument("shards");
  if (opt.path.empty()) {
    opt.mode = Durability::Memory;
    return;
  }
  if (opt.mode == Durability::Memory)
    throw invalid_argument("memory mode takes no path");
  Log::Mode m = opt.mode == Durability::Buffered ? Log::Mode::Buffered
                : opt.mode == Durability::Sync   ? Log::Mode::Sync
                                                 : Log::Mode::Group;
  log = make_unique<Log>(
      opt.path, m, opt.io ? *opt.io : Io::system(),
      [this](const Mutation &mu) { applyRecovered(mu); },
      [this](const char *point) {
        if (crashHook)
          crashHook(point);
      },
      opt.groupMaxBatch, opt.groupMaxWaitUs);
}

Store::~Store() = default;

void Store::applyRecovered(const Mutation &m) {
  auto &map = shards[shard(m.key)].data;
  auto it = map.find(m.key);
  if (it != map.end()) {
    used -= m.key.size() + it->second.value.size();
    map.erase(it);
  }
  if (!m.del && !m.value.empty() && (!m.expiry || m.expiry > clock())) {
    map[m.key] = Entry{m.value, m.expiry, uint32_t(++tick), 0};
    used += m.key.size() + m.value.size();
  }
}

unique_lock<mutex> Store::lockLog() {
  return timedLock(loglock, logWaitNs, logContended);
}

S Store::handle(const S &msg) {
  if (msg == "SNAPSHOT")
    return snapshot();
  if (msg == "STATS")
    return stats();
  return run(msg);
}

S Store::run(S request) {
  Command cmd;
  if (auto err = parseCommand(request, cmd))
    return err;
  ops++;
  S reply;
  if (attempt(cmd, false, reply) == Outcome::NeedEviction)
    attempt(cmd, true, reply); // slow path: every shard locked, may evict
  return reply;
}

static_assert(sizeof(std::string) != 32 || sizeof(Store::Entry) == 56,
              "Entry grew: check memory per key (see BENCHMARKS.md)");

// a was touched before b, for 32-bit logical clocks that may wrap.
static bool older(uint32_t a, uint32_t b) { return int32_t(a - b) < 0; }

// Picks a victim among a few random entries (approximate LRU/LFU, as in
// Redis). Caller holds every shard lock and the log lock.
bool Store::evictFor(size_t need, const S &keep, vector<Mutation> &evicted) {
  for (int guard = 0; used + need > limit && guard < 100000; guard++) {
    Shard *best = nullptr;
    unordered_map<S, Entry>::iterator victim;
    for (size_t s = 0; s < opt.evictSamples * 4 && s < 64; s++) {
      auto &sh = shards[rng() % shards.size()];
      auto &m = sh.data;
      if (m.empty())
        continue;
      size_t b = rng() % m.bucket_count();
      for (size_t tries = 0; tries < m.bucket_count() && !m.bucket_size(b);
           tries++)
        b = (b + 1) % m.bucket_count();
      for (auto it = m.begin(b); it != m.end(b); ++it) {
        if (it->first == keep)
          continue;
        auto worse = [&](const Entry &a, const Entry &c) {
          return opt.evict == Evict::Lfu
                     ? (a.hits != c.hits ? a.hits < c.hits
                                         : older(a.touched, c.touched))
                     : older(a.touched, c.touched);
        };
        if (!best || worse(it->second, victim->second)) {
          best = &sh;
          victim = m.find(it->first);
        }
        break;
      }
      if (s + 1 >= opt.evictSamples && best)
        break;
    }
    if (!best)
      return false;
    used -= victim->first.size() + victim->second.value.size();
    evicted.push_back(Mutation{true, victim->first, "", 0});
    best->data.erase(victim);
    evictions++;
  }
  return used + need <= limit;
}

Store::Outcome Store::attempt(const Command &cmd, bool allShards, S &reply) {
  set<size_t> order;
  if (allShards)
    for (size_t i = 0; i < shards.size(); i++)
      order.insert(i);
  else
    for (auto &k : cmd.keys)
      order.insert(shard(k));
  // Ascending order, each shard once: reversed MGETs cannot deadlock.
  vector<unique_lock<mutex>> locks;
  for (auto i : order)
    locks.push_back(timedLock(shards[i].lock, shardWaitNs, shardContended));
  uint64_t waitFor = 0;
  auto out = execute(cmd, allShards, reply, waitFor);
  if (out == Outcome::NeedEviction)
    return out;
  locks.clear(); // never hold a shard lock while waiting for an fsync
  if (!durableBy(waitFor))
    reply = "ERR storage";
  return Outcome::Done;
}

// Group mode: true once everything up to `lsn` is on disk (immediately if it
// already is or lsn is 0). A failed fdatasync stops all writes.
bool Store::durableBy(uint64_t lsn) {
  if (!lsn || !log || opt.mode != Durability::Group)
    return true;
  if (log->waitDurable(lsn))
    return true;
  auto g = lockLog();
  failed = true;
  return false;
}

// Runs one command; the caller holds the shard locks for its keys (or all of
// them when allShards) and must not reply before durableBy(waitFor).
//
// Group commit visibility: a write is applied to memory at once, tagged with
// its LSN, and the writer waits for its fsync after releasing every lock. A
// reader that sees a value (or, for a missing key, the shard's latest write,
// which may be a pending delete) waits until that LSN is durable before it
// replies. So no client is ever told about a value that might not survive a
// crash, and nobody holds a shard lock during an fsync.
Store::Outcome Store::execute(const Command &cmd, bool allShards, S &reply,
                              uint64_t &waitFor) {
  const S &op = cmd.op;
  I now = clock();
  bool track = opt.evict != Evict::Reject;
  auto find = [&](const S &key) -> Entry * {
    auto &sh = shards[shard(key)];
    auto &m = sh.data;
    auto it = m.find(key);
    if (it == m.end()) {
      waitFor = max(waitFor, sh.lastLsn);
      return nullptr;
    }
    waitFor = max(waitFor, it->second.lsn);
    if (it->second.expiry && it->second.expiry <= now) {
      auto g = lockLog();
      used -= key.size() + it->second.value.size();
      m.erase(it);
      return nullptr;
    }
    if (track) {
      it->second.touched = uint32_t(++tick);
      if (it->second.hits < UINT32_MAX)
        it->second.hits++;
    }
    return &it->second;
  };
  if (op == "MGET") {
    S result;
    for (auto &key : cmd.keys) {
      auto e = find(key);
      if (!result.empty())
        result += " ";
      result += e ? e->value : "(nil)";
      if (result.size() > kMaxFrame)
        return reply = "ERR output", Outcome::Done;
    }
    return reply = result, Outcome::Done;
  }
  const S &k = cmd.keys[0];
  Entry *cur = find(k);
  S v = cur ? cur->value : "";
  I e = cur ? cur->expiry : 0;
  size_t before = cur ? k.size() + v.size() : 0;
  if (op == "GET")
    return reply = cur ? v : "(nil)", Outcome::Done;
  if (op == "TTL")
    return reply = !cur ? "-2" : e ? to_string(e - now) : "-1", Outcome::Done;
  S out = "OK";
  if (op == "SET") {
    v = cmd.arg;
    e = 0;
  } else if (op == "DEL") {
    if (!before)
      return reply = "0", Outcome::Done;
    v.clear();
    out = "1";
  } else if (op == "EXPIRE") {
    I seconds;
    if (!number(cmd.arg, seconds) || seconds < 0 ||
        seconds > numeric_limits<I>::max() - now)
      return reply = "ERR ttl", Outcome::Done;
    if (!before)
      return reply = "0", Outcome::Done;
    e = now + seconds;
    if (!seconds)
      v.clear();
    out = "1";
  } else if (op == "INCR") {
    I n = 0;
    if (before && !number(v, n))
      return reply = "ERR type", Outcome::Done;
    if (n == numeric_limits<I>::max())
      return reply = "ERR overflow", Outcome::Done;
    out = v = to_string(n + 1);
  } else {
    return reply = "ERR syntax", Outcome::Done;
  }

  auto g = lockLog();
  if (failed)
    return reply = "ERR storage", Outcome::Done;
  size_t after = v.empty() ? 0 : k.size() + v.size();
  vector<Mutation> evicted;
  if (used - before + after > limit) {
    if (opt.evict == Evict::Reject || after <= before)
      return reply = "ERR capacity", Outcome::Done;
    if (!allShards)
      return Outcome::NeedEviction;
    // The key being written is excluded; its old bytes are released first.
    used -= before;
    bool ok = evictFor(after, k, evicted);
    used += before;
    if (!ok)
      return reply = "ERR capacity", Outcome::Done;
  }
  Mutation mu{v.empty(), k, v, e};
  uint64_t lsn = 0;
  if (log) {
    for (auto &ev : evicted) {
      if (!(lsn = log->append(ev)))
        break;
      auto &vs = shards[shard(ev.key)]; // every shard is locked when evicting
      vs.lastLsn = max(vs.lastLsn, lsn);
    }
    if (evicted.empty() || lsn)
      lsn = log->append(mu);
    if (!lsn || (opt.mode == Durability::Sync && !log->syncSerial())) {
      failed = true;
      return reply = "ERR storage", Outcome::Done;
    }
  }
  used = used - before + after;
  auto &sh = shards[shard(k)];
  if (v.empty())
    sh.data.erase(k);
  else
    sh.data[k] =
        Entry{v, e, track ? uint32_t(++tick) : 0, cur ? cur->hits : 0, lsn};
  sh.lastLsn = max(sh.lastLsn, lsn);
  waitFor = max(waitFor, lsn); // in group mode, reply once this is durable
  return reply = out, Outcome::Done;
}

vector<S> Store::runBatch(const vector<S> &requests) {
  vector<S> replies;
  replies.reserve(requests.size());
  // Batching only changes anything when replies wait for a shared fsync.
  bool batchable = log && opt.mode == Durability::Group && requests.size() > 1;
  if (!batchable) {
    for (auto &r : requests)
      replies.push_back(handle(r));
    return replies;
  }
  size_t i = 0;
  while (i < requests.size()) {
    if (requests[i] == "SNAPSHOT" || requests[i] == "STATS") {
      replies.push_back(handle(requests[i++]));
      continue;
    }
    // A run of data commands up to the next SNAPSHOT/STATS.
    size_t j = i;
    while (j < requests.size() && requests[j] != "SNAPSHOT" &&
           requests[j] != "STATS")
      j++;
    vector<Command> cmds(j - i);
    vector<const char *> errs(j - i);
    set<size_t> order;
    bool all = opt.evict != Evict::Reject; // eviction needs every shard
    for (size_t n = 0; n < cmds.size(); n++) {
      errs[n] = parseCommand(requests[i + n], cmds[n]);
      if (!errs[n] && !all)
        for (auto &k : cmds[n].keys)
          order.insert(shard(k));
    }
    if (all)
      for (size_t n = 0; n < shards.size(); n++)
        order.insert(n);
    vector<unique_lock<mutex>> locks;
    for (auto n : order)
      locks.push_back(timedLock(shards[n].lock, shardWaitNs, shardContended));
    uint64_t waitFor = 0;
    size_t first = replies.size(), writes = 0;
    for (size_t n = 0; n < cmds.size(); n++) {
      if (errs[n]) {
        replies.push_back(errs[n]);
        continue;
      }
      ops++;
      S reply;
      execute(cmds[n], all, reply, waitFor);
      writes +=
          cmds[n].op != "GET" && cmds[n].op != "MGET" && cmds[n].op != "TTL";
      replies.push_back(reply);
    }
    locks.clear();
    if (writes) {
      batches++;
      batchedWrites += writes;
    }
    // One wait covers every write in the batch and everything it read.
    if (!durableBy(waitFor))
      for (size_t n = first; n < replies.size(); n++)
        replies[n] = "ERR storage";
    i = j;
  }
  return replies;
}

void Store::clean() {
  for (auto &sh : shards) {
    auto guard = timedLock(sh.lock, shardWaitNs, shardContended);
    auto &m = sh.data;
    size_t count = min<size_t>(64, m.bucket_count());
    while (count--) {
      sh.cursor %= m.bucket_count();
      vector<S> expired;
      I now = clock();
      for (auto it = m.begin(sh.cursor); it != m.end(sh.cursor); ++it)
        if (it->second.expiry && it->second.expiry <= now)
          expired.push_back(it->first);
      ++sh.cursor;
      if (!expired.empty()) {
        auto g = lockLog();
        for (auto &key : expired) {
          used -= key.size() + m.at(key).value.size();
          m.erase(key);
        }
      }
    }
  }
}

S Store::snapshot() {
  if (!log)
    return "ERR memory";
  lock_guard c(compactMu);
  uint64_t cut;
  int64_t gen;
  {
    auto g = lockLog();
    if (failed)
      return "ERR storage";
    gen = log->rotate();
    if (gen < 0) {
      failed = true;
      return "ERR storage";
    }
    if (gen == 0)
      return "ERR snapshot";
    cut = log->lastLsn();
  }
  // Fuzzy snapshot: shards are copied one at a time without the log lock, so
  // writes continue. Every record after `cut` is in the new segment and holds
  // the key's full resolved state, so replaying it over a copy that already
  // includes it gives the same result. Peak extra memory is one shard.
  if (crashHook)
    crashHook("copy-started");
  // In group mode the copy can include values whose records are not yet
  // durable; the snapshot is published only after they are, so a crash can
  // never recover a value that was never on disk in the log.
  size_t next = 0;
  uint64_t newest = 0;
  auto emit = [&](vector<Mutation> &batch) {
    auto &sh = shards[next++];
    auto guard = timedLock(sh.lock, shardWaitNs, shardContended);
    batch.reserve(sh.data.size());
    for (auto &[k, en] : sh.data) {
      batch.push_back(Mutation{false, k, en.value, en.expiry});
      newest = max(newest, en.lsn);
    }
    return next < shards.size();
  };
  S err;
  if (!log->writeSnapshot(uint64_t(gen), cut, emit, err))
    return "ERR snapshot";
  if (!durableBy(newest))
    return "ERR storage";
  if (!log->publish(uint64_t(gen), err))
    return "ERR snapshot";
  compactions++;
  return "OK";
}

bool Store::compactionDue(uint64_t segmentBytes) const {
  return log && segmentBytes && log->segmentBytes() >= segmentBytes;
}

size_t Store::keys() {
  size_t n = 0;
  for (auto &sh : shards) {
    lock_guard g(sh.lock);
    n += sh.data.size();
  }
  return n;
}

S Store::stats() {
  size_t k = keys();
  size_t u;
  bool f;
  {
    lock_guard g(loglock);
    u = used;
    f = failed;
  }
  static const char *modes[] = {"memory", "buffered", "sync", "group"};
  static const char *policies[] = {"reject", "lru", "lfu"};
  S s = "shards=" + to_string(shards.size()) + " keys=" + to_string(k) +
        " used_bytes=" + to_string(u) + " limit_bytes=" + to_string(limit) +
        " mode=" + modes[int(opt.mode)] + " evict=" + policies[int(opt.evict)] +
        " failed=" + (f ? "1" : "0") + " ops=" + to_string(ops.load()) +
        " evictions=" + to_string(evictions.load()) +
        " shard_wait_ns=" + to_string(shardWaitNs.load()) +
        " shard_contended=" + to_string(shardContended.load()) +
        " log_wait_ns=" + to_string(logWaitNs.load()) +
        " log_contended=" + to_string(logContended.load());
  if (log)
    s += " lsn=" + to_string(log->lastLsn()) +
         " segment=" + to_string(log->currentSegment()) +
         " segment_bytes=" + to_string(log->segmentBytes()) +
         " syncs=" + to_string(log->syncs.load()) +
         " sync_ns=" + to_string(log->syncNanos.load()) +
         " sync_max_ns=" + to_string(log->syncMaxNanos.load()) +
         " synced_records=" + to_string(log->batched.load()) +
         " compactions=" + to_string(compactions.load()) +
         " pipeline_batches=" + to_string(batches.load()) +
         " pipeline_batched_writes=" + to_string(batchedWrites.load());
  return s;
}
