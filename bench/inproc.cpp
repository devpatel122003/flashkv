// Storage only, no network: T threads call Store::run directly with the
// benchmark workload (100 keys, uniform or 90% key 0, 20% INCR or reads).
// Separates shard-lock contention from loopback TCP and client overhead.
//
//   bench_inproc [ops_per_thread=1000000] [repeats=5]
#include "store.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>
using namespace std;

int main(int argc, char **argv) {
  long ops = argc > 1 ? atol(argv[1]) : 1000000;
  int repeats = argc > 2 ? atoi(argv[2]) : 5;
  for (int rep = 0; rep < repeats; rep++)
    for (int threads : {1, 4, 16})
      for (int hot : {0, 1})
        for (int mixed : {0, 1})
          for (int shards : rep % 2 ? vector<int>{16, 1} : vector<int>{1, 16}) {
            StoreOptions o;
            o.shards = shards;
            Store db(o);
            for (int i = 0; i < 100; i++)
              db.run("SET " + to_string(i) + " 0");
            // Pre-build requests so string formatting is not measured.
            vector<vector<string>> reqs(static_cast<size_t>(threads));
            for (int t = 0; t < threads; t++) {
              mt19937_64 rng(42 + uint64_t(t));
              uniform_real_distribution<double> u(0, 1);
              for (long i = 0; i < ops; i++) {
                string op = mixed && u(rng) < 0.2 ? "INCR " : "GET ";
                int k = hot && u(rng) < 0.9 ? 0 : int(rng() % 100);
                reqs[size_t(t)].push_back(op + to_string(k));
              }
            }
            atomic<int> ready = 0;
            atomic<bool> go = false;
            vector<thread> pool;
            for (int t = 0; t < threads; t++)
              pool.emplace_back([&, t] {
                ++ready;
                while (!go)
                  this_thread::yield();
                for (auto &r : reqs[size_t(t)])
                  db.run(r);
              });
            while (ready < threads)
              this_thread::yield();
            auto t0 = chrono::steady_clock::now();
            go = true;
            for (auto &t : pool)
              t.join();
            double s =
                chrono::duration<double>(chrono::steady_clock::now() - t0)
                    .count();
            string st = db.stats();
            auto field = [&](const char *name) {
              auto p = st.find(string(name) + "=");
              return p == string::npos
                         ? 0.0
                         : atof(st.c_str() + p + strlen(name) + 1);
            };
            printf("{\"repeat\": %d, \"threads\": %d, \"shards\": %d, \"hot\": "
                   "%s, \"mixed\": %s, \"ops\": %ld, \"ops_sec\": %.0f, "
                   "\"shard_contended\": %.0f, \"shard_wait_ms\": %.1f}\n",
                   rep, threads, shards, hot ? "true" : "false",
                   mixed ? "true" : "false", ops * threads,
                   double(ops * threads) / s, field("shard_contended"),
                   field("shard_wait_ns") / 1e6);
            fflush(stdout);
          }
}
