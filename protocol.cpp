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

// ---- RESP
bool RespDecoder::line(size_t from, size_t &end) const {
  auto p = buf_.find("\r\n", from);
  if (p == std::string::npos)
    return false;
  end = p;
  return true;
}

static bool parseCount(const std::string &s, size_t a, size_t b, long long lo,
                       long long hi, long long &out) {
  if (a >= b || b - a > 10)
    return false;
  bool neg = s[a] == '-';
  long long v = 0;
  for (size_t i = a + neg; i < b; i++) {
    if (s[i] < '0' || s[i] > '9')
      return false;
    v = v * 10 + (s[i] - '0');
  }
  if (neg && b == a + 1)
    return false;
  out = neg ? -v : v;
  return out >= lo && out <= hi;
}

RespDecoder::Status RespDecoder::next(std::vector<std::string> &args) {
  constexpr long long kMaxArgs = 1024;
  if (buffered() == 0)
    return Status::NeedMore;
  args.clear();
  size_t p = pos_, end;
  if (buf_[p] != '*') { // inline command: one line, split on spaces
    end = buf_.find('\n', p);
    if (end == std::string::npos)
      return buffered() > kMaxFrame ? Status::Bad : Status::NeedMore;
    if (end - p > kMaxFrame)
      return Status::Bad;
    std::string text = buf_.substr(p, end - p);
    for (size_t i = 0; i < text.size();) {
      while (i < text.size() && space(text[i]))
        i++;
      size_t j = i;
      while (j < text.size() && !space(text[j]))
        j++;
      if (j > i)
        args.emplace_back(text, i, j - i);
      i = j;
    }
    pos_ = end + 1;
  } else {
    if (!line(p, end))
      return buffered() > 64 ? Status::Bad : Status::NeedMore;
    long long n;
    if (!parseCount(buf_, p + 1, end, 1, kMaxArgs, n))
      return Status::Bad;
    p = end + 2;
    for (long long i = 0; i < n; i++) {
      if (p >= buf_.size())
        return Status::NeedMore;
      if (buf_[p] != '$')
        return Status::Bad;
      if (!line(p, end))
        return buf_.size() - p > 64 ? Status::Bad : Status::NeedMore;
      long long len;
      if (!parseCount(buf_, p + 1, end, 0, kMaxFrame, len))
        return Status::Bad;
      p = end + 2;
      if (buf_.size() - p < size_t(len) + 2)
        return Status::NeedMore;
      if (buf_.compare(p + size_t(len), 2, "\r\n") != 0)
        return Status::Bad;
      args.emplace_back(buf_, p, size_t(len));
      p += size_t(len) + 2;
    }
    pos_ = p;
  }
  if (pos_ > 65536 && pos_ * 2 > buf_.size()) {
    buf_.erase(0, pos_);
    pos_ = 0;
  }
  return Status::Ok;
}

static std::string upper(std::string s) {
  for (auto &c : s)
    c = char(std::toupper((unsigned char)c));
  return s;
}

RespCall respTranslate(const std::vector<std::string> &args) {
  RespCall c;
  if (args.empty())
    return c.reply = "-ERR empty command\r\n", c;
  std::string op = upper(args[0]);
  if (op == "PING")
    return c.reply = args.size() > 1 ? "$" + std::to_string(args[1].size()) +
                                           "\r\n" + args[1] + "\r\n"
                                     : "+PONG\r\n",
           c;
  if (op == "COMMAND" || op == "CONFIG") // redis-cli / redis-benchmark probes
    return c.reply = "*0\r\n", c;
  static const struct {
    const char *name;
    char kind;
    int minArgs, maxArgs;
  } table[] = {
      {"GET", 'b', 2, 2},     {"SET", 's', 3, 3},      {"DEL", 'i', 2, 2},
      {"TTL", 'i', 2, 2},     {"INCR", 'i', 2, 2},     {"EXPIRE", 'i', 3, 3},
      {"MGET", 'a', 2, 1024}, {"SNAPSHOT", 's', 1, 1}, {"STATS", 't', 1, 1}};
  for (auto &t : table) {
    if (op != t.name)
      continue;
    int n = int(args.size());
    if (n < t.minArgs || n > t.maxArgs)
      return c.reply = "-ERR wrong number of arguments for '" + op +
                       "' (FlashKV supports the basic form only)\r\n",
             c;
    c.native = op;
    for (size_t i = 1; i < args.size(); i++) {
      for (char ch : args[i])
        if (space(ch) || ch == '\0')
          return c.reply = "-ERR FlashKV keys and values cannot contain "
                           "whitespace\r\n",
                 c;
      if (args[i].empty())
        return c.reply = "-ERR empty argument\r\n", c;
      c.native += " " + args[i];
    }
    c.kind = t.kind;
    return c;
  }
  return c.reply = "-ERR unknown command '" + args[0] + "'\r\n", c;
}

static std::string bulk(const std::string &v) {
  return v == "(nil)" ? "$-1\r\n"
                      : "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
}

std::string respReply(char kind, const std::string &r) {
  if (r.rfind("ERR", 0) == 0)
    return "-" + r + "\r\n";
  switch (kind) {
  case 's':
    return "+" + r + "\r\n";
  case 'i':
    return ":" + r + "\r\n";
  case 'a': {
    std::vector<std::string> items;
    for (size_t i = 0; i <= r.size();) {
      size_t j = r.find(' ', i);
      if (j == std::string::npos)
        j = r.size();
      items.push_back(r.substr(i, j - i));
      i = j + 1;
    }
    std::string out = "*" + std::to_string(items.size()) + "\r\n";
    for (auto &v : items)
      out += bulk(v);
    return out;
  }
  case 't':
    return "$" + std::to_string(r.size()) + "\r\n" + r + "\r\n";
  default:
    return bulk(r);
  }
}
