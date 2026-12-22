// Memory-policy comparison on cache-style workloads (in process, one thread,
// deterministic seeds). Each access is GET key; on a miss the client SETs it.
// The cap holds 20% of the keyspace. Reported hit rate excludes warmup.
//
//   bench_evict [accesses=1000000] [seeds=5]
//
// Patterns
//   hot90    : 90% of accesses go to a fixed 10% of keys
//   shifting : like hot90, but the hot 10% moves every 250,000 accesses
//   zipf     : Zipf(s=0.99) over the keyspace
#include "store.hpp"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>
using namespace std;

int main(int argc, char **argv) {
  long accesses = argc > 1 ? atol(argv[1]) : 1000000;
  int seeds = argc > 2 ? atoi(argv[2]) : 5;
  const int keys = 10000;
  const long warmup = 100000;
  const string value(32, 'v');
  // Key bytes "k" + up to 4 digits; entry = key + 32-byte value.
  const size_t cap = size_t(keys / 5) * (5 + value.size());
  vector<double> zipfCdf(keys);
  double norm = 0;
  for (int i = 0; i < keys; i++)
    norm += 1.0 / pow(i + 1, 0.99);
  double acc = 0;
  for (int i = 0; i < keys; i++)
    zipfCdf[size_t(i)] = (acc += 1.0 / pow(i + 1, 0.99) / norm);
  for (string pattern : {"hot90", "shifting", "zipf"})
    for (auto [policy, name] :
         {pair{Evict::Reject, "reject"}, pair{Evict::Lru, "lru"},
          pair{Evict::Lfu, "lfu"}})
      for (int seed = 1; seed <= seeds; seed++) {
        StoreOptions o;
        o.shards = 16;
        o.maxBytes = cap;
        o.evict = policy;
        o.seed = uint64_t(seed);
        o.clock = [] { return 1LL; };
        Store db(o);
        mt19937_64 rng(uint64_t(seed) * 7919);
        uniform_real_distribution<double> u(0, 1);
        long hits = 0, misses = 0, rejected = 0;
        auto t0 = chrono::steady_clock::now();
        for (long i = 0; i < accesses + warmup; i++) {
          int k;
          if (pattern == "zipf") {
            k = int(lower_bound(zipfCdf.begin(), zipfCdf.end(), u(rng)) -
                    zipfCdf.begin());
            k = min(k, keys - 1);
          } else {
            int hot = keys / 10;
            int base = pattern == "shifting" ? int((i / 250000) % 10) * hot : 0;
            k = u(rng) < 0.9 ? base + int(rng() % uint64_t(hot))
                             : int(rng() % uint64_t(keys));
          }
          string key = "k" + to_string(k);
          bool hit = db.run("GET " + key) != "(nil)";
          if (!hit && db.run("SET " + key + " " + value) == "ERR capacity" &&
              i >= warmup)
            rejected++;
          if (i >= warmup)
            (hit ? hits : misses)++;
        }
        double secs =
            chrono::duration<double>(chrono::steady_clock::now() - t0).count();
        printf("{\"pattern\": \"%s\", \"policy\": \"%s\", \"seed\": %d, "
               "\"keys\": %d, \"cap_bytes\": %zu, \"accesses\": %ld, "
               "\"warmup\": %ld, \"hit_rate\": %.4f, \"rejected_sets\": %ld, "
               "\"ops_sec\": %.0f}\n",
               pattern.c_str(), name, seed, keys, cap, accesses, warmup,
               double(hits) / double(hits + misses), rejected,
               double(2 * (accesses + warmup) - hits) / secs);
        fflush(stdout);
      }
}
