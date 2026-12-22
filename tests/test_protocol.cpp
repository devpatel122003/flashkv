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

  // RESP: arrays of bulk strings and inline commands, split at every byte.
  {
    string resp = "*3\r\n$3\r\nSET\r\n$1\r\na\r\n$5\r\nhello\r\n"
                  "PING\r\n"
                  "*2\r\n$3\r\nGET\r\n$1\r\na\r\n"
                  "get  b\n"
                  "*1\r\n$0\r\n\r\n";
    vector<vector<string>> want{{"SET", "a", "hello"}, {"PING"}, {"GET", "a"},
                                {"get", "b"}, {""}};
    for (size_t split = 0; split <= resp.size(); split++) {
      RespDecoder d;
      vector<vector<string>> got;
      vector<string> args;
      d.feed(resp.data(), split);
      while (d.next(args) == RespDecoder::Status::Ok)
        got.push_back(args);
      d.feed(resp.data() + split, resp.size() - split);
      while (d.next(args) == RespDecoder::Status::Ok)
        got.push_back(args);
      CHECK(got == want);
      CHECK(d.buffered() == 0);
    }
    for (string bad : {"*0\r\n", "*-1\r\n", "*2\r\n+OK\r\n",
                       "*1\r\n$3\r\nGETxx", "*1\r\n$70000\r\n",
                       "*abc\r\n", "*1025\r\n", "*1\r\n$-1\r\n"}) {
      RespDecoder d;
      vector<string> args;
      d.feed(bad.data(), bad.size());
      CHECK(d.next(args) == RespDecoder::Status::Bad);
    }
    RespDecoder partial; // an unterminated header is incomplete, not bad
    vector<string> args;
    partial.feed("*2\r\n$3", 7);
    CHECK(partial.next(args) == RespDecoder::Status::NeedMore);

    CHECK(looksLikeResp('*') && looksLikeResp('g') && looksLikeResp('P'));
    CHECK(!looksLikeResp('\0') && !looksLikeResp('\x01'));

    auto t = respTranslate({"set", "k", "v"});
    CHECK(t.reply.empty() && t.native == "SET k v" && t.kind == 's');
    CHECK_EQ(respTranslate({"PING"}).reply, "+PONG\r\n");
    CHECK_EQ(respTranslate({"ping", "hi"}).reply, "$2\r\nhi\r\n");
    CHECK_EQ(respTranslate({"COMMAND", "DOCS"}).reply, "*0\r\n");
    CHECK(respTranslate({"SET", "a b", "c"}).reply.find("whitespace") !=
          string::npos);
    CHECK(respTranslate({"SET", "k", "v", "EX", "10"}).reply.find("arguments") !=
          string::npos);
    CHECK(respTranslate({"LPUSH", "x", "y"}).reply.rfind("-ERR unknown", 0) == 0);
    CHECK(respTranslate({"GET", ""}).reply.find("empty") != string::npos);

    CHECK_EQ(respReply('s', "OK"), "+OK\r\n");
    CHECK_EQ(respReply('b', "v"), "$1\r\nv\r\n");
    CHECK_EQ(respReply('b', "(nil)"), "$-1\r\n");
    CHECK_EQ(respReply('i', "-2"), ":-2\r\n");
    CHECK_EQ(respReply('a', "1 (nil) 3"),
             "*3\r\n$1\r\n1\r\n$-1\r\n$1\r\n3\r\n");
    CHECK_EQ(respReply('i', "ERR type"), "-ERR type\r\n");
  }
  DONE("protocol");
}
