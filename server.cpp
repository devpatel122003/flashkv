// FlashKV loopback TCP server.
//
//   server [shards] [path] [buffered]          (version 1 positional form)
//   server --shards N --path FILE --mode memory|buffered|sync|group
//          [--port 16379] [--max-conns 64] [--idle-ms 2000]
//          [--evict reject|lru|lfu] [--maxmemory BYTES]
//          [--group-batch N] [--group-wait-us N] [--compact-bytes N]
//          [--event-loop] [--fsync-delay-us N  (experiment: slower disk)]
//
// Default connection model: one thread per client, at most --max-conns, one
// reply in flight per connection. --event-loop selects a single-threaded
// epoll prototype with bounded per-connection output (for experiments).
#include "protocol.hpp"
#include "store.hpp"
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/tcp.h>
#include <poll.h>
#include <set>
#include <signal.h>
#include <sys/epoll.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
using namespace std;

// Set by the signal handler, read by every event-loop thread. A lock-free
// atomic is safe in a handler; volatile sig_atomic_t only covers one thread,
// and ThreadSanitizer reported it once --loops added more.
static std::atomic<bool> stopping{false};
static_assert(std::atomic<bool>::is_always_lock_free);
static void onSignal(int) { stopping = true; }

// Experiment knob: emulate a slower disk by sleeping after each successful
// fdatasync. Used to test the "slow fsync makes sharding hurt" hypothesis.
struct DelayIo : Io {
  int us;
  explicit DelayIo(int d) : us(d) {}
  int fdatasync(int fd) override {
    int r = Io::fdatasync(fd);
    this_thread::sleep_for(chrono::microseconds(us));
    return r;
  }
};

struct Config {
  StoreOptions store;
  int fsyncDelayUs = 0;
  int port = 16379, maxConns = 64, idleMs = 2000;
  uint64_t compactBytes = 64ull << 20;
  bool eventLoop = false;
  int loops = 1; // event-loop threads sharing the listening socket
};

static bool transfer(int s, void *buf, size_t n, bool output) {
  while (n) {
    auto k = output ? send(s, buf, n, MSG_NOSIGNAL) : recv(s, buf, n, 0);
    if (k < 0 && errno == EINTR)
      continue;
    if (k <= 0)
      return false;
    buf = (char *)buf + k;
    n -= size_t(k);
  }
  return true;
}

// Pipelined requests that arrived together go to Store::runBatch, so in group
// mode one connection's writes share an fsync. --no-pipeline-batch runs them
// one at a time instead (the version 1 behaviour), for comparison.
static bool g_batch = true;
constexpr size_t kMaxBatch = 1024;
// Bounds the replies one batch can produce: a read may return a full frame,
// a write returns a few bytes. Keeps a client that never reads from making
// the server queue more than about this much per connection.
constexpr size_t kBatchReplyBudget = 1 << 20;
static size_t replyCost(const string &req) {
  bool read = req.rfind("GET", 0) == 0 || req.rfind("MGET", 0) == 0 ||
              req.rfind("STATS", 0) == 0;
  return read ? kMaxFrame + 16 : 64;
}

static vector<string> runAll(Store &store, const vector<string> &reqs) {
  if (g_batch)
    return store.runBatch(reqs);
  vector<string> out;
  for (auto &r : reqs)
    out.push_back(store.handle(r));
  return out;
}

// Runs every complete command in `in` (up to kMaxBatch), appending RESP
// replies to `out`. Returns false on a protocol error (the caller closes the
// connection after sending what is in `out`).
static bool runResp(RespDecoder &in, Store &store, string &out) {
  vector<string> args, natives;
  vector<RespCall> calls;
  bool ok = true;
  size_t budget = 0;
  while (calls.size() < kMaxBatch && budget < kBatchReplyBudget) {
    auto st = in.next(args);
    if (st == RespDecoder::Status::NeedMore)
      break;
    if (st == RespDecoder::Status::Bad) {
      ok = false;
      break;
    }
    if (args.empty())
      continue; // blank inline line
    calls.push_back(respTranslate(args));
    if (calls.back().reply.empty()) {
      natives.push_back(calls.back().native);
      budget += replyCost(natives.back());
    }
  }
  auto replies = runAll(store, natives);
  size_t next = 0;
  for (auto &c : calls)
    out += c.reply.empty() ? respReply(c.kind, replies[next++]) : c.reply;
  if (!ok)
    out += "-ERR Protocol error\r\n";
  return ok;
}

// Native frames: everything complete in `in` (up to kMaxBatch) runs as one
// batch. Returns false on a bad frame length.
static bool runNative(FrameDecoder &in, Store &store, string &out) {
  vector<string> reqs;
  string req;
  bool ok = true;
  size_t budget = 0;
  while (reqs.size() < kMaxBatch && budget < kBatchReplyBudget) {
    auto st = in.next(req);
    if (st == FrameDecoder::Status::NeedMore)
      break;
    if (st == FrameDecoder::Status::BadLength) {
      ok = false;
      break;
    }
    reqs.push_back(req);
    budget += replyCost(req);
  }
  for (auto &r : runAll(store, reqs))
    out += encodeFrame(r);
  return ok;
}

// Thread-per-connection loop for a decoder: read what is available, run all
// complete requests, send all replies with one send().
template <class Decoder, class Run>
static void serveBuffered(int client, Store &store, Run run) {
  Decoder in;
  char buf[1 << 16];
  string out;
  for (;;) {
    auto k = recv(client, buf, sizeof buf, 0);
    if (k < 0 && errno == EINTR)
      continue;
    if (k <= 0)
      break;
    in.feed(buf, size_t(k));
    bool ok = true;
    do { // more than kMaxBatch requests may be buffered
      out.clear();
      ok = run(in, store, out);
      if (!out.empty() && !transfer(client, out.data(), out.size(), true))
        ok = false;
    } while (ok && !out.empty() && in.buffered());
    if (!ok)
      break;
  }
}

// Thread-per-connection handler. RESP clients are detected by their first
// byte. Native clients get the version 1 I/O pattern (exact reads, one
// request at a time) with --no-pipeline-batch, and batched reads otherwise.
// The caller closes the socket.
static void serve(int client, Store &store, int idleMs) {
  int one = 1;
  setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  timeval timeout{idleMs / 1000, (idleMs % 1000) * 1000};
  for (int opt : {SO_RCVTIMEO, SO_SNDTIMEO})
    setsockopt(client, SOL_SOCKET, opt, &timeout, sizeof timeout);
  char first;
  ssize_t peeked;
  do
    peeked = recv(client, &first, 1, MSG_PEEK);
  while (peeked < 0 && errno == EINTR);
  if (peeked == 1 && looksLikeResp(first)) {
    serveBuffered<RespDecoder>(client, store, runResp);
    return;
  }
  if (g_batch) {
    serveBuffered<FrameDecoder>(client, store, runNative);
    return;
  }
  uint32_t len;
  while (transfer(client, &len, 4, false)) {
    auto n = ntohl(len);
    if (!n || n > kMaxFrame)
      break;
    string msg(n, 0);
    if (!transfer(client, msg.data(), n, false))
      break;
    auto result = store.handle(msg);
    len = htonl(uint32_t(result.size()));
    if (!transfer(client, &len, 4, true) ||
        !transfer(client, result.data(), result.size(), true))
      break;
  }
}

static int runThreads(int s, Store &db, const Config &cfg) {
  // Shared with detached handlers by value so it outlives this function.
  struct Live {
    mutex mu;
    condition_variable done;
    set<int> clients;
    int count = 0;
  };
  auto live = make_shared<Live>();
  while (!stopping) {
    pollfd p{s, POLLIN, 0};
    if (poll(&p, 1, 200) <= 0)
      continue;
    int c = accept(s, nullptr, nullptr);
    if (c < 0)
      continue;
    lock_guard g(live->mu);
    if (live->count >= cfg.maxConns) {
      close(c);
      continue;
    }
    ++live->count;
    live->clients.insert(c);
    int idle = cfg.idleMs;
    thread([live, &db, c, idle] {
      serve(c, db, idle);
      // Close under the lock, after the erase. Closing first let accept()
      // hand the same fd number to a new client, whose insert was then undone
      // by this erase; at shutdown that client was never woken and the server
      // waited out its idle timeout (exit 3; seen under ThreadSanitizer).
      lock_guard g2(live->mu);
      live->clients.erase(c);
      close(c);
      --live->count;
      live->done.notify_all();
    }).detach();
  }
  // Graceful stop: wake blocked readers, then wait for handlers to finish so
  // the store outlives every request that is still running.
  unique_lock g(live->mu);
  for (int c : live->clients)
    shutdown(c, SHUT_RDWR);
  live->done.wait_for(g, chrono::seconds(5), [&] { return live->count == 0; });
  return live->count == 0 ? 0 : 3;
}

// ---- Event-loop prototype
// ----------------------------------------------------
struct Conn {
  enum class Proto { Unknown, Native, Resp } proto = Proto::Unknown;
  FrameDecoder in;
  RespDecoder resp;
  string out;
  size_t sent = 0;
  uint32_t mask = EPOLLIN; // events currently registered
  chrono::steady_clock::time_point active;
};

// Connections across all event loops, for the --max-conns cap.
static atomic<int> g_loopConns{0};

// A listening socket on 127.0.0.1:port, or -1 after printing why not. With
// reusePort, several sockets share the port and the kernel spreads new
// connections across them by hashing the client address and port.
static int listenOn(int port, bool reusePort) {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  int yes = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
  if (reusePort)
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof yes);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(uint16_t(port));
  if (bind(s, (sockaddr *)&addr, sizeof addr) || listen(s, 64)) {
    cerr << "flashkv: cannot listen on 127.0.0.1:" << port << ": "
         << strerror(errno) << "\n";
    close(s);
    return -1;
  }
  return s;
}

static int runEventLoop(int s, Store &db, const Config &cfg) {
  constexpr size_t kOutCap = 1 << 20; // stop reading while this much is queued
  int ep = epoll_create1(0);
  fcntl(s, F_SETFL, O_NONBLOCK);
  epoll_event ev{EPOLLIN, {.fd = s}};
  epoll_ctl(ep, EPOLL_CTL_ADD, s, &ev);
  unordered_map<int, Conn> conns;
  auto drop = [&](int fd) {
    epoll_ctl(ep, EPOLL_CTL_DEL, fd, nullptr);
    close(fd);
    conns.erase(fd);
    --g_loopConns;
  };
  auto want = [&](int fd, Conn &c) {
    uint32_t m = (c.out.size() - c.sent < kOutCap ? EPOLLIN : 0u) |
                 (c.sent < c.out.size() ? EPOLLOUT : 0u);
    if (m == c.mask)
      return; // no syscall when interest is unchanged
    epoll_event e{};
    e.data.fd = fd;
    e.events = c.mask = m;
    epoll_ctl(ep, EPOLL_CTL_MOD, fd, &e);
  };
  // Runs complete requests until the output cap is reached. Returns false on
  // a bad frame length.
  auto process = [&](Conn &c) {
    while (c.out.size() - c.sent < kOutCap) {
      size_t before = c.out.size();
      bool ok = c.proto == Conn::Proto::Resp ? runResp(c.resp, db, c.out)
                                             : runNative(c.in, db, c.out);
      if (!ok)
        return false;
      if (c.out.size() == before)
        break; // nothing complete left
    }
    return true;
  };
  auto flush = [&](int fd, Conn &c) {
    while (c.sent < c.out.size()) {
      auto k =
          send(fd, c.out.data() + c.sent, c.out.size() - c.sent, MSG_NOSIGNAL);
      if (k < 0 && errno == EINTR)
        continue;
      if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        break;
      if (k <= 0)
        return false;
      c.sent += size_t(k);
      c.active = chrono::steady_clock::now();
    }
    if (c.sent == c.out.size())
      c.out.clear(), c.sent = 0;
    return true;
  };
  epoll_event events[256];
  char buf[1 << 16];
  auto lastSweep = chrono::steady_clock::now();
  while (!stopping) {
    int n = epoll_wait(ep, events, 256, 100);
    auto now = chrono::steady_clock::now();
    for (int i = 0; i < n; i++) {
      int fd = events[i].data.fd;
      if (fd == s) {
        for (;;) {
          int c = accept4(s, nullptr, nullptr, SOCK_NONBLOCK);
          if (c < 0)
            break;
          if (++g_loopConns > cfg.maxConns) {
            --g_loopConns;
            close(c);
            continue;
          }
          int one = 1;
          setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
          conns[c].active = now;
          epoll_event e{EPOLLIN, {.fd = c}};
          epoll_ctl(ep, EPOLL_CTL_ADD, c, &e);
        }
        continue;
      }
      auto it = conns.find(fd);
      if (it == conns.end())
        continue;
      Conn &c = it->second;
      bool ok = true;
      if (events[i].events & (EPOLLERR | EPOLLHUP))
        ok = false;
      if (ok && (events[i].events & EPOLLIN)) {
        auto k = recv(fd, buf, sizeof buf, 0);
        if (k == 0 || (k < 0 && errno != EAGAIN && errno != EINTR))
          ok = false;
        else if (k > 0) {
          if (c.proto == Conn::Proto::Unknown)
            c.proto =
                looksLikeResp(buf[0]) ? Conn::Proto::Resp : Conn::Proto::Native;
          if (c.proto == Conn::Proto::Resp)
            c.resp.feed(buf, size_t(k));
          else
            c.in.feed(buf, size_t(k));
          c.active = now;
        }
      }
      // Process, flush, and process again: frames left behind by the output
      // cap run once the client has drained some replies.
      if (ok)
        ok = process(c) && flush(fd, c) && process(c) && flush(fd, c);
      if (!ok)
        drop(fd);
      else
        want(fd, c);
    }
    // Idle and slow-reader timeout, checked at most every 100 ms.
    if (now - lastSweep < chrono::milliseconds(100))
      continue;
    lastSweep = now;
    vector<int> idle;
    for (auto &[fd, c] : conns)
      if (now - c.active > chrono::milliseconds(cfg.idleMs))
        idle.push_back(fd);
    for (int fd : idle)
      drop(fd);
  }
  for (auto &[fd, c] : conns)
    close(fd), --g_loopConns;
  close(ep);
  return 0;
}

static int runEventLoops(int s, Store &db, const Config &cfg) {
  if (cfg.loops <= 1)
    return runEventLoop(s, db, cfg);
  // One listening socket per loop (SO_REUSEPORT). A first version shared one
  // socket with EPOLLEXCLUSIVE, but the kernel kept waking the same loop and
  // one thread served every connection.
  vector<int> socks{s};
  for (int i = 1; i < cfg.loops; i++) {
    int extra = listenOn(cfg.port, true);
    if (extra < 0) {
      for (int fd : socks)
        if (fd != s)
          close(fd);
      return 1;
    }
    socks.push_back(extra);
  }
  vector<thread> pool;
  for (int fd : socks)
    pool.emplace_back([&, fd] { runEventLoop(fd, db, cfg); });
  for (auto &t : pool)
    t.join();
  for (int fd : socks)
    if (fd != s)
      close(fd);
  return 0;
}

static bool parseArgs(int argc, char **argv, Config &cfg) {
  vector<string> pos;
  bool buffered = false, modeSet = false;
  for (int i = 1; i < argc; i++) {
    string a = argv[i];
    auto val = [&]() -> string {
      if (i + 1 >= argc)
        throw invalid_argument(a + " needs a value");
      return argv[++i];
    };
    if (a == "--shards")
      cfg.store.shards = stoi(val());
    else if (a == "--path")
      cfg.store.path = val();
    else if (a == "--port")
      cfg.port = stoi(val());
    else if (a == "--max-conns")
      cfg.maxConns = stoi(val());
    else if (a == "--idle-ms")
      cfg.idleMs = stoi(val());
    else if (a == "--maxmemory")
      cfg.store.maxBytes = stoull(val());
    else if (a == "--group-batch")
      cfg.store.groupMaxBatch = stoull(val());
    else if (a == "--group-wait-us")
      cfg.store.groupMaxWaitUs = stoi(val());
    else if (a == "--compact-bytes")
      cfg.compactBytes = stoull(val());
    else if (a == "--fsync-delay-us")
      cfg.fsyncDelayUs = stoi(val());
    else if (a == "--event-loop")
      cfg.eventLoop = true;
    else if (a == "--loops")
      cfg.loops = stoi(val());
    else if (a == "--no-pipeline-batch")
      g_batch = false;
    else if (a == "--evict") {
      auto v = val();
      cfg.store.evict = v == "lru"      ? Evict::Lru
                        : v == "lfu"    ? Evict::Lfu
                        : v == "reject" ? Evict::Reject
                                        : throw invalid_argument("evict: " + v);
    } else if (a == "--mode") {
      auto v = val();
      modeSet = true;
      cfg.store.mode = v == "memory"     ? Durability::Memory
                       : v == "buffered" ? Durability::Buffered
                       : v == "sync"     ? Durability::Sync
                       : v == "group"    ? Durability::Group
                                         : throw invalid_argument("mode: " + v);
    } else if (a.rfind("--", 0) == 0)
      throw invalid_argument("unknown option " + a);
    else
      pos.push_back(a);
  }
  if (pos.size() > 0)
    cfg.store.shards = stoi(pos[0]);
  if (pos.size() > 1)
    cfg.store.path = pos[1];
  if (pos.size() > 2)
    buffered = true;
  if (!modeSet)
    cfg.store.mode = cfg.store.path.empty() ? Durability::Memory
                     : buffered             ? Durability::Buffered
                                            : Durability::Sync;
  if (cfg.loops < 1 || cfg.loops > 256)
    throw invalid_argument("--loops must be 1-256");
  if (cfg.loops > 1 && !cfg.eventLoop)
    throw invalid_argument("--loops needs --event-loop");
  if (cfg.store.mode == Durability::Memory && !cfg.store.path.empty())
    throw invalid_argument("--mode memory takes no path");
  if (cfg.store.mode != Durability::Memory && cfg.store.path.empty())
    throw invalid_argument("durable modes need a path");
  return true;
}

int main(int argc, char **argv) {
  Config cfg;
  try {
    parseArgs(argc, argv, cfg);
  } catch (exception &e) {
    cerr << "flashkv: " << e.what() << "\n";
    return 2;
  }
  unique_ptr<DelayIo> slow;
  if (cfg.fsyncDelayUs > 0) {
    slow = make_unique<DelayIo>(cfg.fsyncDelayUs);
    cfg.store.io = slow.get();
  }
  unique_ptr<Store> db;
  try {
    db = make_unique<Store>(cfg.store);
  } catch (exception &e) {
    cerr << "flashkv: recovery failed: " << e.what() << "\n";
    return 1;
  }
  auto r = db->recovery();
  if (r && r->created && !r->importedLegacy)
    cerr << "flashkv: initialized a new store at " << cfg.store.path << "\n";
  else if (r)
    cerr << "flashkv: recovered generation " << r->snapshotGen << " ("
         << r->snapshotEntries << " snapshot entries, " << r->records
         << " log records, " << r->segments << " segments"
         << (r->usedFallback ? ", used previous generation" : "")
         << (r->truncatedTail
                 ? ", truncated " + to_string(r->truncatedBytes) +
                       " tail bytes" +
                       (r->zeroSectorTear ? " after a zero-filled sector" : "")
                 : "")
         << (r->importedLegacy ? ", imported version 1 log" : "") << ")\n";
  bool shared = cfg.eventLoop && cfg.loops > 1;
  if (shared) {
    // SO_REUSEPORT would let this server bind beside another FlashKV that
    // also uses it, silently splitting connections between the two. Probe
    // with a plain socket first so a port already in use is refused.
    int probe = listenOn(cfg.port, false);
    if (probe < 0)
      return 1;
    close(probe);
  }
  int s = listenOn(cfg.port, shared);
  if (s < 0)
    return 1;
  struct sigaction sa {};
  sa.sa_handler = onSignal;
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  signal(SIGPIPE, SIG_IGN);
  atomic<bool> quit = false;
  thread maintenance([&] {
    while (!quit) {
      this_thread::sleep_for(chrono::milliseconds(250));
      db->clean();
      if (db->compactionDue(cfg.compactBytes)) {
        auto r = db->snapshot();
        if (r != "OK")
          cerr << "flashkv: background compaction: " << r << "\n";
      }
    }
  });
  int rc = cfg.eventLoop ? runEventLoops(s, *db, cfg) : runThreads(s, *db, cfg);
  close(s);
  quit = true;
  maintenance.join();
  if (rc)
    _exit(rc); // handlers still running; do not destroy the store under them
  return 0;
}
