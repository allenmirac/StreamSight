// TimeExpr.cpp

#include "TimeExpr.h"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <vector>

namespace streamsight::effect {

namespace {

std::string Trim(const std::string& s) {
  size_t begin = 0;
  size_t end = s.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(s[begin]))) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(s[end - 1]))) {
    --end;
  }
  return s.substr(begin, end - begin);
}

bool ParseDouble(const std::string& s, double* out) {
  if (s.empty()) return false;
  char* end = nullptr;
  const double v = std::strtod(s.c_str(), &end);
  if (end == s.c_str() || *end != '\0') return false;
  *out = v;
  return true;
}

std::vector<std::string> SplitArgs(const std::string& inner) {
  std::vector<std::string> args;
  std::string current;
  for (char c : inner) {
    if (c == ',') {
      args.push_back(Trim(current));
      current.clear();
    } else {
      current += c;
    }
  }
  if (!current.empty() || !args.empty()) args.push_back(Trim(current));
  return args;
}

void SetError(std::string* error, const std::string& msg) {
  if (error) *error = msg;
}

}  // namespace

bool TimeExpr::Evaluate(int64_t rel_us) const {
  const double t = static_cast<double>(rel_us) / 1000000.0;
  switch (kind) {
    case Kind::Always:
      return true;
    case Kind::None:
      return false;
    case Kind::Between:
      return t >= a && t <= b;
    case Kind::After:
      return t >= a;
    case Kind::Before:
      return t < a;
    case Kind::Period: {
      if (t < a || period <= 0.0) return false;
      const double phase = std::fmod(t - a, period);
      // Consider the first half of each period "on".
      return phase < period * 0.5;
    }
  }
  return true;
}

bool TimeExpr::Parse(const std::string& text, TimeExpr* out,
                     std::string* error) {
  const std::string s = Trim(text);
  if (s.empty() || s == "always") {
    out->kind = Kind::Always;
    return true;
  }
  if (s == "none") {
    out->kind = Kind::None;
    return true;
  }

  const size_t open = s.find('(');
  const size_t close = s.rfind(')');
  if (open == std::string::npos || close == std::string::npos ||
      close < open || close != s.size() - 1) {
    SetError(error, "invalid enable expression: " + s);
    return false;
  }
  const std::string fn = Trim(s.substr(0, open));
  const std::string inner = s.substr(open + 1, close - open - 1);
  const std::vector<std::string> args = SplitArgs(inner);

  auto expect_t = [&](size_t index) -> bool {
    if (index >= args.size() || args[index] != "t") {
      SetError(error, "enable expression expects 't' argument: " + s);
      return false;
    }
    return true;
  };

  if (fn == "between") {
    if (args.size() != 3 || !expect_t(0) ||
        !ParseDouble(args[1], &out->a) || !ParseDouble(args[2], &out->b) ||
        out->a > out->b) {
      SetError(error, "invalid between() expression: " + s);
      return false;
    }
    out->kind = Kind::Between;
    return true;
  }
  if (fn == "after") {
    if (args.size() != 2 || !expect_t(0) || !ParseDouble(args[1], &out->a)) {
      SetError(error, "invalid after() expression: " + s);
      return false;
    }
    out->kind = Kind::After;
    return true;
  }
  if (fn == "before") {
    if (args.size() != 2 || !expect_t(0) || !ParseDouble(args[1], &out->a)) {
      SetError(error, "invalid before() expression: " + s);
      return false;
    }
    out->kind = Kind::Before;
    return true;
  }
  if (fn == "period") {
    if (args.size() != 3 || !expect_t(0) || !ParseDouble(args[1], &out->a) ||
        !ParseDouble(args[2], &out->period) || out->period <= 0.0) {
      SetError(error, "invalid period() expression: " + s);
      return false;
    }
    out->kind = Kind::Period;
    return true;
  }

  SetError(error, "unknown enable function: " + fn);
  return false;
}

}  // namespace streamsight::effect
