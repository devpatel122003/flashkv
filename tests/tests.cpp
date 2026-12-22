// Version 1 characterization test, kept as a regression suite. Behaviour is
// unchanged; only the on-disk file names moved to the generation layout
// (<path>.log.N, <path>.snap.N, <path>.manifest), and assert() became CHECK()
// so the test still runs in optimized builds.
#include "store.hpp"
#include "tests/check.hpp"
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>
using namespace std;
static void wipe(const string &base) {
  for (auto &e : filesystem::directory_iterator("."))
    if (e.path().filename().string().rfind(base, 0) == 0)
      filesystem::remove_all(e.path());
}
int main() {
  long long now = 100;
  auto clock = [&] { return now; };
  Store db(16, "", false, clock);
  vector<thread> pool;
  for (int i = 0; i < 8; i++)
    pool.emplace_back([&, i] {
      for (int n = 0; n < 1000; n++) {
        db.run("INCR k");
        db.run(i % 2 ? "MGET k a" : "MGET a k");
      }
    });
  for (auto &t : pool)
    t.join();
  CHECK_EQ(db.run("MGET k k"), "8000 8000");
  mt19937 rng(7);
  unordered_map<string, int> ref;
  for (int i = 0; i < 5000; i++) {
    string k = to_string(rng() % 100);
    if (rng() % 3 == 0) {
      ref.erase(k);
      db.run("DEL " + k);
    } else {
      CHECK_EQ(db.run("INCR " + k), to_string(++ref[k]));
    }
    CHECK_EQ(db.run("GET " + k), (ref.count(k) ? to_string(ref[k]) : "(nil)"));
  }
  string log = "test.aof";
  wipe(log);
  {
    Store s(1, log, true, clock);
    s.run("SET a 7");
    s.run("EXPIRE a 2");
    // First compaction rotates to segment 2 and writes snap.2.tmp.
    filesystem::create_directory(log + ".snap.2.tmp");
    CHECK_EQ(s.snapshot(), "ERR snapshot");
    filesystem::remove(log + ".snap.2.tmp");
    CHECK_EQ(s.snapshot(), "OK"); // generation 3
    s.run("INCR b");
  }
  now += 3;
  ofstream(log + ".log.3", ios::app) << "ab"; // torn tail
  {
    Store s(1, log, true, clock);
    CHECK_EQ(s.run("MGET a b"), "(nil) 1");
  }
  // A complete record with a damaged header must refuse to start.
  fstream(log + ".log.3", ios::in | ios::out).seekp(24).put('!');
  try {
    Store s(1, log);
    CHECK(false);
  } catch (runtime_error &) {
  }
  db.run("SET x xx");
  CHECK_EQ(db.run("INCR x"), "ERR type");
  db.run("SET x 9223372036854775807");
  CHECK_EQ(db.run("INCR x"), "ERR overflow");
  Store small(1, "", false, clock, 2);
  CHECK_EQ(small.run("SET a 11"), "ERR capacity");
  wipe(log);
  DONE("characterization");
}
