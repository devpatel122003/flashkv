#include "store.hpp"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <thread>
#include <unistd.h>
using namespace std;
bool transfer(int s, void *buf, size_t n, bool output) {
  while (n) {
    auto k = output ? send(s, buf, n, MSG_NOSIGNAL) : recv(s, buf, n, 0);
    if (k <= 0)
      return false;
    buf = (char *)buf + k;
    n -= k;
  }
  return true;
}
void serve(int client, Store &store) {
  int one = 1;
  setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  timeval timeout{2, 0};
  for (int opt : {SO_RCVTIMEO, SO_SNDTIMEO})
    setsockopt(client, SOL_SOCKET, opt, &timeout, sizeof timeout);
  uint32_t len;
  while (transfer(client, &len, 4, false)) {
    auto n = ntohl(len);
    if (!n || n > 65536)
      break;
    string msg(n, 0);
    if (!transfer(client, msg.data(), n, false))
      break;
    auto result = msg == "SNAPSHOT" ? store.snapshot() : store.run(msg);
    len = htonl(result.size());
    if (!transfer(client, &len, 4, true) ||
        !transfer(client, result.data(), result.size(), true))
      break;
  }
  close(client);
}
int main(int argc, char **argv) {
  Store db(argc > 1 ? stoi(argv[1]) : 1, argc > 2 ? argv[2] : "", argc < 4);
  int s = socket(AF_INET, SOCK_STREAM, 0);
  int yes = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(16379);
  if (bind(s, (sockaddr *)&addr, sizeof addr) || listen(s, 64))
    return 1;
  atomic<int> count = 0;
  thread([&] {
    for (;;) {
      this_thread::sleep_for(chrono::milliseconds(250));
      db.clean();
    }
  }).detach();
  for (;;) {
    int c = accept(s, nullptr, nullptr);
    if (c < 0)
      continue;
    if (count >= 64) {
      close(c);
      continue;
    }
    ++count;
    thread([&, c] {
      serve(c, db);
      --count;
    }).detach();
  }
}
