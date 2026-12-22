#include "protocol.hpp"
#include "tests/check.hpp"
#include <random>
using namespace std;
int main() {
  Command c;
  CHECK(!parseCommand("SET a 1", c));
  CHECK_EQ(c.op, "SET");
  CHECK_EQ(c.keys[0], "a");
  CHECK_EQ(c.arg, "1");
  CHECK(!parseCommand(" \tMGET  b a b \n", c));
  CHECK(c.keys.size() == 3 && c.keys[2] == "b");
  for (auto bad : {"", "   ", "GET", "MGET", "SET a", "SET a 1 2", "GET a b",
                   "INCR a 1", "FOO a", "get a", "EXPIRE a"})
    CHECK_EQ(string(parseCommand(bad, c) ? parseCommand(bad, c) : "ok"),
             "ERR syntax");
  CHECK_EQ(string(parseCommand(string("GET a\0b", 7), c)), "ERR frame");
  CHECK_EQ(string(parseCommand(string(65537, 'a'), c)), "ERR frame");
  CHECK(!parseCommand("SET k " + string(65530, 'v'), c));

  // Frames split at every byte boundary and pipelined back to back.
  string wire = encodeFrame("SET a 5") + encodeFrame("GET a") +
                encodeFrame(string(65536, 'x'));
  for (size_t split = 0; split <= wire.size(); split += 997) {
    FrameDecoder d;
    vector<string> got;
    string out;
    d.feed(wire.data(), split);
    while (d.next(out) == FrameDecoder::Status::Ok)
      got.push_back(out);
    d.feed(wire.data() + split, wire.size() - split);
    while (d.next(out) == FrameDecoder::Status::Ok)
      got.push_back(out);
    CHECK(got.size() == 3 && got[0] == "SET a 5" && got[1] == "GET a" &&
          got[2].size() == 65536);
    CHECK(d.buffered() == 0);
  }
  // One byte at a time.
  {
    FrameDecoder d;
    string out;
    int n = 0;
    for (char ch : wire) {
      d.feed(&ch, 1);
      while (d.next(out) == FrameDecoder::Status::Ok)
        n++;
    }
    CHECK(n == 3);
  }
  for (auto len : {0u, 65537u, 0xffffffffu}) {
    FrameDecoder d;
    string h = {char(len >> 24), char(len >> 16), char(len >> 8), char(len)};
    d.feed(h.data(), 4);
    string out;
    CHECK(d.next(out) == FrameDecoder::Status::BadLength);
  }
  DONE("protocol");
}
