#include "protocol.hpp"
#include <cctype>

static bool space(char c) { return std::isspace((unsigned char)c); }

const char *parseCommand(const std::string &request, Command &out) {
  if (request.size() > kMaxFrame || request.find('\0') != std::string::npos)
    return "ERR frame";
  std::vector<std::string> tokens;
  for (size_t i = 0; i < request.size();) {
    while (i < request.size() && space(request[i]))
      i++;
    size_t j = i;
    while (j < request.size() && !space(request[j]))
      j++;
    if (j > i)
      tokens.emplace_back(request, i, j - i);
    i = j;
  }
  out = Command{};
  if (tokens.size() < 2)
    return "ERR syntax";
  out.op = tokens[0];
  const auto &op = out.op;
  if (op == "MGET") {
    out.keys.assign(tokens.begin() + 1, tokens.end());
    return nullptr;
  }
  bool withArg = op == "SET" || op == "EXPIRE";
  bool known =
      withArg || op == "GET" || op == "DEL" || op == "TTL" || op == "INCR";
  if (!known || tokens.size() != (withArg ? 3u : 2u))
    return "ERR syntax";
  out.keys.push_back(tokens[1]);
  if (withArg)
    out.arg = tokens[2];
  return nullptr;
}

FrameDecoder::Status FrameDecoder::next(std::string &out) {
  if (buffered() < 4)
    return Status::NeedMore;
  const auto *p = (const unsigned char *)buf_.data() + pos_;
  uint32_t n =
      uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  if (n == 0 || n > kMaxFrame)
    return Status::BadLength;
  if (buffered() < 4 + size_t(n))
    return Status::NeedMore;
  out.assign(buf_, pos_ + 4, n);
  pos_ += 4 + n;
  if (pos_ > 65536 && pos_ * 2 > buf_.size()) {
    buf_.erase(0, pos_);
    pos_ = 0;
  }
  return Status::Ok;
}

std::string encodeFrame(const std::string &payload) {
  uint32_t n = uint32_t(payload.size());
  std::string out;
  out.reserve(4 + payload.size());
  out += char(n >> 24);
  out += char(n >> 16);
  out += char(n >> 8);
  out += char(n);
  out += payload;
  return out;
}
