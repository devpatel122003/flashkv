#include "store.hpp"
#include <charconv>
#include <fcntl.h>
#include <limits>
#include <set>
#include <sstream>
#include <sys/file.h>
#include <unistd.h>
#include <zlib.h>
using namespace std;
using S = string;
using I = long long;
struct Header {
  uint32_t n, inv, crc;
};
static bool writeall(int fd, const void *p, size_t n) {
  while (n) {
    auto k = write(fd, p, n);
    if (k < 0 && errno == EINTR)
      continue;
    if (k <= 0)
      return false;
    n -= k;
    p = (const char *)p + k;
  }
  return true;
}
static bool appendRecord(int fd, const S &s) {
  uint32_t n = s.size();
  Header h{n, ~n, (uint32_t)crc32(0, (const Bytef *)s.data(), n)};
  return writeall(fd, &h, sizeof h) && writeall(fd, s.data(), n);
}
static S record(const S &k, const S &v, I e) {
  return k + " " + to_string(e) + " " + v;
}
static bool number(const S &s, I &n) {
  auto [end, err] = from_chars(s.data(), s.data() + s.size(), n);
  return err == errc{} && end == s.data() + s.size();
}
Store::Store(int count, S path, bool durable, function<I()> now, size_t cap)
    : shards(count), clock(now), file(path), sync(durable), limit(cap) {
  if (!count)
    throw invalid_argument("shards");
  if (path.empty())
    return;
  fd = open(path.c_str(), O_CREAT | O_RDWR | O_APPEND, 0600);
  if (fd < 0)
    throw runtime_error("open");
  try {
    if (flock(fd, LOCK_EX | LOCK_NB))
      throw runtime_error("locked");
    auto replay = [&](int in, bool snap) {
      off_t pos = 0;
      while (true) {
        Header h{};
        auto n = read(in, &h, sizeof h);
        if (!n)
          break;
        if (n < 0)
          throw runtime_error("read");
        if (n == sizeof h && (h.inv != ~h.n || h.n > 70000))
          throw runtime_error("corrupt header");
        S s(h.n <= 70000 ? h.n : 0, ' ');
        auto got = n == sizeof h ? read(in, s.data(), s.size()) : 0;
        if (got < 0)
          throw runtime_error("read");
        if (n != sizeof h || got != h.n) {
          if (snap || ftruncate(in, pos))
            throw runtime_error("truncated");
          break;
        }
        if (crc32(0, (const Bytef *)s.data(), h.n) != h.crc)
          throw runtime_error("checksum");
        istringstream stream(s);
        S k, v;
        I e;
        if (!(stream >> k >> e))
          throw runtime_error("record");
        if (snap && pos == 0) {
          if (k != "@" || e < 0 || e > lseek(fd, 0, SEEK_END) ||
              lseek(fd, e, SEEK_SET) < 0)
            throw runtime_error("offset");
        } else {
          stream >> v;
          auto &m = shards[shard(k)].data;
          if (m.contains(k))
            used -= k.size() + m.at(k).value.size();
          m.erase(k);
          if (!v.empty() && (!e || e > clock())) {
            m[k] = {v, e};
            used += k.size() + v.size();
          }
        }
        pos = lseek(in, 0, SEEK_CUR);
      }
      if (snap && !pos)
        throw runtime_error("empty snapshot");
    };
    int sn = open((file + ".snap").c_str(), O_RDONLY);
    if (sn >= 0) {
      try {
        replay(sn, true);
      } catch (...) {
        close(sn);
        throw;
      }
      close(sn);
    }
    replay(fd, false);
  } catch (...) {
    close(fd);
    throw;
  }
}
Store::~Store() {
  if (fd >= 0)
    close(fd);
}
S Store::snapshot() {
  if (fd < 0)
    return "ERR memory";
  vector<unique_lock<mutex>> locks;
  for (auto &sh : shards)
    locks.emplace_back(sh.lock);
  lock_guard guard(loglock);
  if (failed || fsync(fd))
    return "ERR storage";
  S name = file + ".snap", tmp = name + ".tmp";
  int out = open(tmp.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_NOFOLLOW, 0600);
  if (out < 0)
    return "ERR snapshot";
  bool ok = appendRecord(out, "@ " + to_string(lseek(fd, 0, SEEK_END)));
  for (auto &sh : shards)
    for (auto &[k, e] : sh.data)
      ok = ok && appendRecord(out, record(k, e.value, e.expiry));
  ok = ok && fsync(out) == 0;
  close(out);
  return ok && rename(tmp.c_str(), name.c_str()) == 0 ? "OK" : "ERR snapshot";
}
void Store::clean() {
  for (auto &sh : shards) {
    lock_guard guard(sh.lock);
    auto &m = sh.data;
    size_t count = min<size_t>(64, m.bucket_count());
    while (count--) {
      sh.cursor %= m.bucket_count();
      vector<S> expired;
      for (auto it = m.begin(sh.cursor); it != m.end(sh.cursor); ++it)
        if (it->second.expiry && it->second.expiry <= clock())
          expired.push_back(it->first);
      ++sh.cursor;
      if (!expired.empty()) {
        lock_guard g(loglock);
        for (auto &key : expired) {
          used -= key.size() + m.at(key).value.size();
          m.erase(key);
        }
      }
    }
  }
}
S Store::run(S request) {
  if (request.size() > 65536 || request.find(char(0)) != S::npos)
    return "ERR frame";
  istringstream input(request);
  S op, k, x;
  input >> op;
  vector<S> keys;
  set<size_t> order;
  while (input >> k) {
    keys.push_back(k);
    order.insert(shard(k));
    if (op != "MGET")
      break;
  }
  if (keys.empty())
    return "ERR syntax";
  if (op == "SET" || op == "EXPIRE") {
    if (!(input >> x))
      return "ERR syntax";
  }
  S extra;
  if (input >> extra)
    return "ERR syntax";
  vector<unique_lock<mutex>> locks;
  for (auto i : order)
    locks.emplace_back(shards[i].lock);
  I now = clock();
  auto get = [&](const S &key) -> Entry {
    auto &m = shards[shard(key)].data;
    auto it = m.find(key);
    if (it == m.end())
      return {};
    if (it->second.expiry && it->second.expiry <= now) {
      lock_guard g(loglock);
      used -= key.size() + it->second.value.size();
      m.erase(it);
      return {};
    }
    return it->second;
  };
  if (op == "MGET") {
    S result;
    for (auto &key : keys) {
      auto e = get(key);
      if (!result.empty())
        result += " ";
      result += e.value.empty() ? "(nil)" : e.value;
      if (result.size() > 65536)
        return "ERR output";
    }
    return result;
  }
  auto [v, e] = get(k);
  auto before = v.size() ? k.size() + v.size() : 0;
  if (op == "GET")
    return v.empty() ? "(nil)" : v;
  if (op == "TTL")
    return v.empty() ? "-2" : e ? to_string(e - now) : "-1";
  S reply = "OK";
  if (op == "SET") {
    v = x;
    e = 0;
  } else if (op == "DEL") {
    if (!before)
      return "0";
    v.clear();
    reply = "1";
  } else if (op == "EXPIRE") {
    I seconds;
    if (!number(x, seconds) || seconds < 0 ||
        seconds > numeric_limits<I>::max() - now)
      return "ERR ttl";
    if (!before)
      return "0";
    e = now + seconds;
    if (!seconds)
      v.clear();
    reply = "1";
  } else if (op == "INCR") {
    I n = 0;
    if (before && !number(v, n))
      return "ERR type";
    if (n == numeric_limits<I>::max())
      return "ERR overflow";
    reply = v = to_string(n + 1);
  } else
    return "ERR syntax";
  lock_guard g(loglock);
  if (failed)
    return "ERR storage";
  size_t total = used - before + (v.empty() ? 0 : k.size() + v.size());
  if (total > limit)
    return "ERR capacity";
  if (fd >= 0 &&
      (!appendRecord(fd, record(k, v, e)) || (sync && fdatasync(fd)))) {
    failed = true;
    return "ERR storage";
  }
  auto &m = shards[shard(k)].data;
  if (v.empty())
    m.erase(k);
  else
    m[k] = {v, e};
  used = total;
  return reply;
}
