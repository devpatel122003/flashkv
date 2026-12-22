// Native load generator. Same workload as `client.py bench` (100 keys,
// optional 90% hot key 0, optional 20% INCR, seed 42 + client index), without
// Python's interpreter and GIL in the measurement path.
//
//   loadgen --port 16379 --clients 50 --ops 10000 [--hot] [--mixed]
//           [--pipeline 1] [--keys 100] [--seed 42] [--preload] [--resp]
//
// Prints one JSON object. Latency is per request: from the send of the batch
// that carried it to the arrival of its reply.
#include "protocol.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <netinet/tcp.h>
#include <random>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#include <vector>
using namespace std;
using Clock = chrono::steady_clock;

struct Args {
  int port = 16379, clients = 1, pipeline = 1, keys = 100;
  long ops = 10000;
  bool hot = false, mixed = false, preload = false;
  uint64_t seed = 42;
};

static int dial(int port) {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(uint16_t(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (connect(s, (sockaddr *)&a, sizeof a)) {
    perror("connect");
    exit(2);
  }
  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  return s;
}

// --resp speaks the Redis protocol instead, so the same client and workload
// can drive redis-server for a like-for-like comparison.
static bool g_resp = false;

static string request(const vector<string> &words) {
  if (!g_resp) {
    string t;
    for (auto &w : words)
      t += (t.empty() ? "" : " ") + w;
    return encodeFrame(t);
  }
  string out = "*" + to_string(words.size()) + "\r\n";
  for (auto &w : words)
    out += "$" + to_string(w.size()) + "\r\n" + w + "\r\n";
  return out;
}

struct Conn {
  int fd;
  FrameDecoder dec;
  string rbuf;
  size_t rpos = 0;
  // Parses one RESP reply (+simple, -error, :integer, $bulk) from rbuf.
  int parseResp(string &out) {
    auto eol = rbuf.find("\r\n", rpos);
    if (eol == string::npos)
      return 0;
    char t = rbuf[rpos];
    string line = rbuf.substr(rpos + 1, eol - rpos - 1);
    if (t == '$') {
      long n = stol(line);
      if (n < 0) {
        out = "(nil)";
        rpos = eol + 2;
        return 1;
      }
      if (rbuf.size() < eol + 2 + size_t(n) + 2)
        return 0;
      out = rbuf.substr(eol + 2, size_t(n));
      rpos = eol + 2 + size_t(n) + 2;
    } else if (t == '+' || t == ':' || t == '-') {
      out = t == '-' ? "ERR " + line : line;
      rpos = eol + 2;
    } else
      return -1;
    if (rpos > 65536) {
      rbuf.erase(0, rpos);
      rpos = 0;
    }
    return 1;
  }
  bool sendAll(const string &d) {
    size_t off = 0;
    while (off < d.size()) {
      auto k = send(fd, d.data() + off, d.size() - off, MSG_NOSIGNAL);
      if (k <= 0)
        return false;
      off += size_t(k);
    }
    return true;
  }
  bool recvOne(string &out) {
    char buf[1 << 16];
    for (;;) {
      if (g_resp) {
        int r = parseResp(out);
        if (r < 0)
          return false;
        if (r > 0)
          return true;
        auto k = recv(fd, buf, sizeof buf, 0);
        if (k <= 0)
          return false;
        rbuf.append(buf, size_t(k));
        continue;
      }
      auto st = dec.next(out);
      if (st == FrameDecoder::Status::Ok)
        return true;
      if (st == FrameDecoder::Status::BadLength)
        return false;
      auto k = recv(fd, buf, sizeof buf, 0);
      if (k <= 0)
        return false;
      dec.feed(buf, size_t(k));
    }
  }
};

static bool digits(const string &s) {
  return !s.empty() && all_of(s.begin(), s.end(), ::isdigit);
}

int main(int argc, char **argv) {
  Args a;
  for (int i = 1; i < argc; i++) {
    string f = argv[i];
    auto next = [&] { return i + 1 < argc ? string(argv[++i]) : string("0"); };
    if (f == "--port")
      a.port = stoi(next());
    else if (f == "--clients")
      a.clients = stoi(next());
    else if (f == "--ops")
      a.ops = stol(next());
    else if (f == "--pipeline")
      a.pipeline = max(1, stoi(next()));
    else if (f == "--keys")
      a.keys = stoi(next());
    else if (f == "--seed")
      a.seed = stoull(next());
    else if (f == "--hot")
      a.hot = true;
    else if (f == "--mixed")
      a.mixed = true;
    else if (f == "--resp")
      g_resp = true;
    else if (f == "--preload")
      a.preload = true;
    else {
      fprintf(stderr, "unknown option %s\n", f.c_str());
      return 2;
    }
  }
  if (a.preload) {
    Conn c;
    c.fd = dial(a.port);
    string r;
    for (int i = 0; i < a.keys; i++)
      if (!c.sendAll(request({"SET", to_string(i), "0"})) || !c.recvOne(r) ||
          r != "OK") {
        fprintf(stderr, "preload failed: %s\n", r.c_str());
        return 2;
      }
    close(c.fd);
  }
  vector<vector<double>> lat(size_t(a.clients));
  vector<long> errors(size_t(a.clients), 0), done(size_t(a.clients), 0);
  atomic<int> ready = 0;
  atomic<bool> go = false;
  vector<thread> pool;
  for (int i = 0; i < a.clients; i++)
    pool.emplace_back([&, i] {
      Conn c;
      c.fd = dial(a.port);
      // Same per-client sequence as client.py: Python's Random differs from
      // mt19937, so operations match in distribution, not request by request.
      mt19937_64 rng(a.seed + uint64_t(i));
      uniform_real_distribution<double> u(0, 1);
      uniform_int_distribution<int> key(0, a.keys - 1);
      vector<string> reqs;
      for (long n = i; n < a.ops; n += a.clients) {
        string op = a.mixed && u(rng) < 0.2 ? "INCR" : "GET";
        int k = a.hot && u(rng) < 0.9 ? 0 : key(rng);
        reqs.push_back(request({op, to_string(k)}));
      }
      auto &mine = lat[size_t(i)];
      mine.reserve(reqs.size());
      ++ready;
      while (!go)
        this_thread::yield();
      string reply, batch;
      for (size_t at = 0; at < reqs.size();) {
        size_t end = min(reqs.size(), at + size_t(a.pipeline));
        batch.clear();
        for (size_t j = at; j < end; j++)
          batch += reqs[j];
        auto t = Clock::now();
        if (!c.sendAll(batch)) {
          errors[size_t(i)] += long(reqs.size() - at);
          break;
        }
        bool lost = false;
        for (size_t j = at; j < end; j++) {
          if (!c.recvOne(reply)) {
            errors[size_t(i)] += long(reqs.size() - j);
            lost = true;
            break;
          }
          mine.push_back(
              chrono::duration<double, micro>(Clock::now() - t).count());
          if (!digits(reply))
            errors[size_t(i)]++;
          done[size_t(i)]++;
        }
        if (lost)
          break;
        at = end;
      }
      close(c.fd);
    });
  while (ready < a.clients)
    this_thread::yield();
  rusage r0, r1;
  getrusage(RUSAGE_SELF, &r0);
  auto t0 = Clock::now();
  go = true;
  for (auto &t : pool)
    t.join();
  double elapsed = chrono::duration<double>(Clock::now() - t0).count();
  getrusage(RUSAGE_SELF, &r1);
  auto secs = [](timeval v) { return double(v.tv_sec) + v.tv_usec / 1e6; };
  double cpu = secs(r1.ru_utime) - secs(r0.ru_utime) + secs(r1.ru_stime) -
               secs(r0.ru_stime);
  vector<double> all;
  long errs = 0, completed = 0;
  for (int i = 0; i < a.clients; i++) {
    all.insert(all.end(), lat[size_t(i)].begin(), lat[size_t(i)].end());
    errs += errors[size_t(i)];
    completed += done[size_t(i)];
  }
  sort(all.begin(), all.end());
  auto q = [&](double p) {
    if (all.empty())
      return 0.0;
    size_t idx = size_t(p * double(all.size() - 1) + 0.5);
    return all[min(idx, all.size() - 1)];
  };
  printf("{\"clients\": %d, \"ops\": %ld, \"completed\": %ld, \"errors\": %ld, "
         "\"pipeline\": %d, \"hot\": %s, \"mixed\": %s, \"elapsed_s\": %.6f, "
         "\"ops_sec\": %.1f, \"p50_us\": %.1f, \"p95_us\": %.1f, "
         "\"p99_us\": %.1f, \"max_us\": %.1f, \"samples\": %zu, "
         "\"client_cpu_s\": %.4f}\n",
         a.clients, a.ops, completed, errs, a.pipeline,
         a.hot ? "true" : "false", a.mixed ? "true" : "false", elapsed,
         double(completed) / elapsed, q(0.50), q(0.95), q(0.99),
         all.empty() ? 0.0 : all.back(), all.size(), cpu);
  return errs ? 1 : 0;
}
