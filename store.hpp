#pragma once
#include <atomic>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
struct Store {
  using S = std::string;
  using I = long long;
  struct Entry {
    S value;
    I expiry;
  };
  struct Shard {
    size_t cursor = 0;
    std::mutex lock;
    std::unordered_map<S, Entry> data;
  };
  std::vector<Shard> shards;
  std::function<I()> clock;
  std::mutex loglock;
  S file;
  int fd = -1;
  bool sync, failed = false;
  size_t used = 0, limit;
  Store(
      int count = 1, S path = "", bool durable = true,
      std::function<I()> now = []() { return time(nullptr); },
      size_t cap = 67108864);
  ~Store();
  size_t shard(const S &k) { return std::hash<S>{}(k) % shards.size(); }
  S run(S request);
  void clean();
  S snapshot();
};
