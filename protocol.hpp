#pragma once
// Wire protocol. Each request and reply is a frame: a 4-byte big-endian
// length followed by 1-65536 bytes. A request is whitespace-separated tokens.
#include <cstdint>
#include <string>
#include <vector>

constexpr size_t kMaxFrame = 65536;

struct Command {
  std::string op;
  std::vector<std::string> keys; // MGET may have many; others exactly one
  std::string arg;               // SET value or EXPIRE seconds
};

// Returns nullptr on success or the error reply ("ERR frame", "ERR syntax").
// Rules (unchanged from version 1): the first token is the operation, MGET
// takes one or more keys, SET and EXPIRE take a key and one argument, GET,
// DEL, TTL and INCR take one key, and any extra token is a syntax error.
const char *parseCommand(const std::string &request, Command &out);

// Incremental frame decoder: feed arbitrary byte chunks (partial reads,
// several pipelined frames) and pop complete requests in order.
class FrameDecoder {
public:
  enum class Status { Ok, NeedMore, BadLength };
  void feed(const char *p, size_t n) { buf_.append(p, n); }
  Status next(std::string &out);
  size_t buffered() const { return buf_.size() - pos_; }

private:
  std::string buf_;
  size_t pos_ = 0;
};

std::string encodeFrame(const std::string &payload);
