#include "store.hpp"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>
using namespace std;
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
  assert(db.run("MGET k k") == "8000 8000");
  mt19937 rng(7);
  unordered_map<string, int> ref;
  for (int i = 0; i < 5000; i++) {
    string k = to_string(rng() % 100);
    if (rng() % 3 == 0) {
      ref.erase(k);
      db.run("DEL " + k);
    } else {
      assert(db.run("INCR " + k) == to_string(++ref[k]));
    }
    assert(db.run("GET " + k) == (ref.count(k) ? to_string(ref[k]) : "(nil)"));
  }
  string log = "test.aof";
  filesystem::remove(log);
  filesystem::remove(log + ".snap");
  {
    Store s(1, log, true, clock);
    s.run("SET a 7");
    s.run("EXPIRE a 2");
    filesystem::create_directory(log + ".snap.tmp");
    assert(s.snapshot() == "ERR snapshot");
    filesystem::remove(log + ".snap.tmp");
    assert(s.snapshot() == "OK");
    s.run("INCR b");
  }
  now += 3;
  ofstream(log, ios::app) << "ab";
  {
    Store s(1, log, true, clock);
    assert(s.run("MGET a b") == "(nil) 1");
  }
  filesystem::remove(log + ".snap");
  fstream(log, ios::in | ios::out).seekp(12).put('!');
  try {
    Store s(1, log);
    assert(false);
  } catch (runtime_error &) {
  }
  db.run("SET x xx");
  assert(db.run("INCR x") == "ERR type");
  db.run("SET x 9223372036854775807");
  assert(db.run("INCR x") == "ERR overflow");
  Store small(1, "", false, clock, 2);
  assert(small.run("SET a 11") == "ERR capacity");
}
