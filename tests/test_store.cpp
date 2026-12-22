// Command semantics, concurrency and memory policy.
#include "store.hpp"
#include "tests/check.hpp"
#include <atomic>
#include <charconv>
#include <filesystem>
#include <limits>
#include <map>
#include <random>
#include <thread>
using namespace std;
namespace fs = std::filesystem;
using I = long long;

static string tempDir() {
  char t[] = "/tmp/flashkv-test-XXXXXX";
  return mkdtemp(t);
}

// Single-threaded reference model of the documented semantics.
struct Model {
  struct E {
    string v;
    I e;
  };
  map<string, E> m;
  I *now;
  E *find(const string &k) {
    auto it = m.find(k);
    if (it == m.end())
      return nullptr;
    if (it->second.e && it->second.e <= *now) {
      m.erase(it);
      return nullptr;
    }
    return &it->second;
  }
  static bool num(const string &s, I &n) {
    auto [p, err] = from_chars(s.data(), s.data() + s.size(), n);
    return err == errc{} && p == s.data() + s.size();
  }
  string run(const string &op, const string &k, const string &x,
             const vector<string> &keys) {
    if (op == "MGET") {
      string r;
      for (auto &key : keys) {
        auto e = find(key);
        r += (r.empty() ? "" : " ") + (e ? e->v : string("(nil)"));
      }
      return r;
    }
    E *e = find(k);
    if (op == "GET")
      return e ? e->v : "(nil)";
    if (op == "TTL")
      return !e ? "-2" : e->e ? to_string(e->e - *now) : "-1";
    if (op == "SET")
      return m[k] = {x, 0}, "OK";
    if (op == "DEL")
      return e ? (m.erase(k), "1") : "0";
    if (op == "EXPIRE") {
      I s;
      if (!num(x, s) || s < 0 || s > numeric_limits<I>::max() - *now)
        return "ERR ttl";
      if (!e)
        return "0";
      if (!s)
        m.erase(k);
      else
        e->e = *now + s;
      return "1";
    }
    if (op == "INCR") {
      I n = 0;
      if (e && !num(e->v, n))
        return "ERR type";
      if (n == numeric_limits<I>::max())
        return "ERR overflow";
      I keep = e ? e->e : 0;
      m[k] = {to_string(n + 1), keep};
      return to_string(n + 1);
    }
    return "?";
  }
};

static void modelTest(Durability mode, int shards, uint32_t seed) {
  string dir = mode == Durability::Memory ? "" : tempDir();
  I now = 1000;
  auto open = [&] {
    StoreOptions o;
    o.shards = shards;
    o.mode = mode;
    o.path = dir.empty() ? "" : dir + "/db";
    o.clock = [&] { return now; };
    return make_unique<Store>(o);
  };
  auto db = open();
  Model ref{{}, &now};
  mt19937 rng(seed);
  const char *values[] = {"0",   "1",   "-5", "9223372036854775806",
                          "abc", "007", "+1", "9223372036854775807"};
  const char *ops[] = {"SET", "GET", "DEL", "EXPIRE", "TTL", "INCR", "MGET"};
  vector<string> batch, want;
  bool batching = false;
  size_t target = 1;
  auto flush = [&] {
    if (batch.size() == 1) {
      CHECK_EQ(db->run(batch[0]), want[0]);
    } else if (!batch.empty()) {
      auto got = db->runBatch(batch);
      CHECK(got.size() == want.size());
      for (size_t n = 0; n < got.size(); n++)
        CHECK_EQ(got[n], want[n]);
    }
    batch.clear(), want.clear();
    batching = rng() % 2;
    target = 2 + rng() % 12;
  };
  for (int i = 0; i < 20000; i++) {
    string op = ops[rng() % 7], k = "k" + to_string(rng() % 24), x;
    vector<string> keys;
    string req = op + " " + k;
    if (op == "SET")
      req += " " + (x = values[rng() % 8]);
    if (op == "EXPIRE") {
      int r = rng() % 10;
      x = r == 0 ? "-1" : r == 1 ? "x" : r == 2 ? "0" : to_string(rng() % 5);
      req += " " + x;
    }
    if (op == "MGET") {
      req = "MGET";
      for (int n = 1 + rng() % 5; n--;) {
        keys.push_back("k" + to_string(rng() % 24));
        req += " " + keys.back();
      }
    }
    // Half the time requests are queued and sent as one pipelined batch
    // (Store::runBatch), which must give exactly the one-at-a-time replies.
    if (rng() % 9 == 0)
      req = "BOGUS " + k; // a parse error inside a batch
    batch.push_back(req);
    want.push_back(req.rfind("BOGUS", 0) == 0 ? "ERR syntax"
                                              : ref.run(op, k, x, keys));
    if (!batching || batch.size() >= target)
      flush();
    if (rng() % 50 == 0)
      flush(), now += rng() % 3;
    if (rng() % 200 == 0)
      flush(), db->clean();
    if (!dir.empty() && rng() % 1500 == 0) {
      flush();
      CHECK_EQ(db->snapshot(), "OK");
    }
    if (!dir.empty() && rng() % 1000 == 0) {
      flush();
      db.reset(); // restart; expired keys must not come back
      now += rng() % 3;
      db = open();
    }
  }
  flush();
  if (!dir.empty()) {
    db.reset();
    db = open();
    for (int i = 0; i < 24; i++) {
      string k = "k" + to_string(i);
      CHECK_EQ(db->run("GET " + k), ref.run("GET", k, "", {}));
      CHECK_EQ(db->run("TTL " + k), ref.run("TTL", k, "", {}));
    }
    db.reset();
    fs::remove_all(dir);
  }
}

static void concurrency(Durability mode, int shards) {
  string dir = mode == Durability::Memory ? "" : tempDir();
  StoreOptions o;
  o.shards = shards;
  o.mode = mode;
  o.path = dir.empty() ? "" : dir + "/db";
  auto db = make_unique<Store>(o);
  atomic<bool> stop = false, bad = false;
  // Writer: INCR x then INCR y. A consistent MGET y x sees x - y in {0, 1}.
  thread order([&] {
    for (int i = 0; i < 3000; i++) {
      db->run("INCR x");
      db->run("INCR y");
    }
    stop = true;
  });
  vector<thread> pool;
  for (int t = 0; t < 6; t++)
    pool.emplace_back([&, t] {
      int n = 0;
      while (!stop || n < 500) {
        ++n;
        db->run("INCR c" + to_string(n % 4));
        // Reversed key orders in concurrent MGETs must not deadlock.
        string r = db->run(t % 2 ? "MGET y x a b c0 c1 c2 c3 y"
                                 : "MGET c3 c2 c1 c0 b a x y");
        if (t % 2) {
          I y = 0, x = 0;
          sscanf(r.c_str(), "%lld %lld", &y, &x);
          if (r.rfind("(nil)", 0) != 0 && (x - y < 0 || x - y > 1))
            bad = true;
        }
        if (n >= 500 && stop)
          break;
      }
    });
  order.join();
  for (auto &t : pool)
    t.join();
  CHECK(!bad);
  I total = 0;
  for (int i = 0; i < 4; i++)
    total += stoll(db->run("GET c" + to_string(i)));
  CHECK(total >= 6 * 500);
  CHECK_EQ(db->run("MGET x y x"), "3000 3000 3000");
  if (!dir.empty()) {
    string before = db->run("MGET x y c0 c1 c2 c3");
    db.reset();
    db = make_unique<Store>(o);
    CHECK_EQ(db->run("MGET x y c0 c1 c2 c3"), before);
    db.reset();
    fs::remove_all(dir);
  }
}

static void semantics() {
  I now = 50;
  Store db(4, "", false, [&] { return now; });
  CHECK_EQ(db.run("GET none"), "(nil)");
  CHECK_EQ(db.run("DEL none"), "0");
  CHECK_EQ(db.run("TTL none"), "-2");
  CHECK_EQ(db.run("EXPIRE none 5"), "0");
  CHECK_EQ(db.run("EXPIRE none -1"), "ERR ttl"); // validated before lookup
  CHECK_EQ(db.run("INCR n"), "1");
  CHECK_EQ(db.run("SET n -9223372036854775808"), "OK");
  CHECK_EQ(db.run("INCR n"), "-9223372036854775807");
  CHECK_EQ(db.run("SET n 9223372036854775807"), "OK");
  CHECK_EQ(db.run("INCR n"), "ERR overflow");
  CHECK_EQ(db.run("GET n"), "9223372036854775807"); // unchanged on error
  CHECK_EQ(db.run("SET n 92233720368547758070"), "OK");
  CHECK_EQ(db.run("INCR n"), "ERR type");
  CHECK_EQ(db.run("SET t v"), "OK");
  CHECK_EQ(db.run("TTL t"), "-1");
  CHECK_EQ(db.run("EXPIRE t 10"), "1");
  CHECK_EQ(db.run("TTL t"), "10");
  now += 4;
  CHECK_EQ(db.run("TTL t"), "6");
  CHECK_EQ(db.run("INCR t"), "ERR type");
  CHECK_EQ(db.run("SET t w"), "OK"); // SET clears the TTL
  CHECK_EQ(db.run("TTL t"), "-1");
  CHECK_EQ(db.run("EXPIRE t 9223372036854775807"), "ERR ttl");
  CHECK_EQ(db.run("EXPIRE t 0"), "1");
  CHECK_EQ(db.run("GET t"), "(nil)");
  CHECK_EQ(db.run("SET c 1"), "OK");
  CHECK_EQ(db.run("EXPIRE c 3"), "1");
  CHECK_EQ(db.run("INCR c"), "2"); // INCR keeps the TTL
  CHECK_EQ(db.run("TTL c"), "3");
  CHECK_EQ(db.run("MGET c missing c"), "2 (nil) 2");
  // Background cleanup removes expired keys that are never read.
  for (int i = 0; i < 100; i++) {
    db.run("SET e" + to_string(i) + " v");
    db.run("EXPIRE e" + to_string(i) + " 1");
  }
  size_t before = db.keys();
  now += 2;
  for (int i = 0; i < 20; i++)
    db.clean();
  CHECK(db.keys() <= before - 100);
  // Byte limits.
  string big(65500, 'v');
  CHECK_EQ(db.run("SET big " + big), "OK");
  CHECK_EQ(db.run("GET big"), big);
  CHECK_EQ(db.run("MGET big big"), "ERR output");
  CHECK_EQ(db.run(string(65537, 'a')), "ERR frame");
  CHECK(db.handle("STATS").rfind("shards=4 ", 0) == 0);
  CHECK_EQ(db.handle("SNAPSHOT"), "ERR memory");
}

static void capacity() {
  // Reject (default): the write that would exceed the cap fails, nothing is
  // evicted, and shrinking or deleting still works.
  {
    Store db(4, "", false, [] { return 1LL; }, 10);
    CHECK_EQ(db.run("SET a 1234"), "OK"); // 5 bytes
    CHECK_EQ(db.run("SET b 1234"), "OK"); // 10 bytes
    CHECK_EQ(db.run("SET c 1"), "ERR capacity");
    CHECK_EQ(db.run("SET a 12345"), "ERR capacity");
    CHECK_EQ(db.run("SET a 1"), "OK");
    CHECK_EQ(db.run("DEL b"), "1");
    CHECK_EQ(db.run("SET c 1"), "OK");
  }
  for (Evict policy : {Evict::Lru, Evict::Lfu}) {
    StoreOptions o;
    o.shards = 4;
    o.maxBytes = 6; // three 2-byte entries
    o.evict = policy;
    o.evictSamples = 64; // with 3 keys this examines every entry
    o.clock = [] { return 1LL; };
    Store db(o);
    db.run("SET a 1");
    db.run("SET b 1");
    db.run("SET c 1");
    for (int i = 0; i < 3; i++)
      db.run("GET a");
    db.run("GET b");
    db.run("GET c");
    // LRU victim: a (read before b and c). LFU victim: b (one read like c,
    // but older), while a has three reads.
    CHECK_EQ(db.run("SET d 1"), "OK");
    string left = db.run("MGET a b c d");
    if (policy == Evict::Lru)
      CHECK_EQ(left, "(nil) 1 1 1");
    else
      CHECK_EQ(left, "1 (nil) 1 1");
    CHECK(db.stats().find("evictions=1") != string::npos);
    // A value larger than the whole cap can never fit.
    CHECK_EQ(db.run("SET big 123456"), "ERR capacity");
  }
  // Evictions are logged, so recovery reproduces the post-eviction state.
  string dir = tempDir();
  StoreOptions o;
  o.path = dir + "/db";
  o.maxBytes = 4;
  o.evict = Evict::Lru;
  o.evictSamples = 64;
  {
    Store db(o);
    db.run("SET a 1");
    db.run("SET b 1");
    db.run("GET a");
    CHECK_EQ(db.run("SET c 1"), "OK");
    CHECK_EQ(db.run("MGET a b c"), "1 (nil) 1");
  }
  {
    Store db(o);
    CHECK_EQ(db.run("MGET a b c"), "1 (nil) 1");
  }
  fs::remove_all(dir);
}

int main() {
  semantics();
  capacity();
  for (uint32_t seed : {1u, 2u, 3u}) {
    modelTest(Durability::Memory, 1, seed);
    modelTest(Durability::Memory, 16, seed);
  }
  modelTest(Durability::Buffered, 4, 11);
  modelTest(Durability::Sync, 16, 12);
  modelTest(Durability::Group, 16, 13);
  for (int shards : {1, 16}) {
    concurrency(Durability::Memory, shards);
    concurrency(Durability::Group, shards);
  }
  concurrency(Durability::Sync, 16);
  DONE("store");
}
