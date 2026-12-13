
#if defined(WIN32) || defined(_WIN32)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif

#include "Logger.h"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <thread>

#include "Timestamp.h"

namespace streamsight::net {

const char* Logger::PriorityName(Priority p) {
  switch (p) {
  case LOG_DEBUG:
    return "DEBUG";
  case LOG_STATE:
    return "STATE";
  case LOG_INFO:
    return "INFO";
  case LOG_WARNING:
    return "WARN";
  case LOG_ERROR:
    return "ERROR";
  default:
    return "UNKNOWN";
  }
}

const char* Logger::BaseName(const char* path) {
  if (path == nullptr) return "";
  const char* last = std::strrchr(path, '/');
  const char* backslash = std::strrchr(path, '\\');
  if (backslash != nullptr && (last == nullptr || backslash > last)) {
    last = backslash;
  }
  return last != nullptr ? last + 1 : path;
}

Logger::Logger() = default;

Logger::~Logger() {
  Exit();
}

Logger& Logger::Instance() {
  static Logger s_logger;
  return s_logger;
}

void Logger::Init(const char* pathname) {
  async_.Start(pathname != nullptr ? std::string(pathname) : std::string());
}

void Logger::Exit() {
  async_.Stop();
}

void Logger::SetLevel(Priority p) {
  level_.store(p, std::memory_order_relaxed);
}

void Logger::Log(Priority priority, const char* file, const char* func,
                 int line, const char* fmt, ...) {
  if (priority < level_.load(std::memory_order_relaxed)) return;

  va_list ap;
  va_start(ap, fmt);
  LogV(priority, file, func, line, fmt, ap);
  va_end(ap);
}

void Logger::Log2(Priority priority, const char* fmt, ...) {
  if (priority < level_.load(std::memory_order_relaxed)) return;

  va_list ap;
  va_start(ap, fmt);
  LogV(priority, nullptr, nullptr, 0, fmt, ap);
  va_end(ap);
}

void Logger::LogV(Priority priority, const char* file, const char* func,
                  int line, const char* fmt, va_list ap) {
  va_list ap_copy;
  va_copy(ap_copy, ap);

  std::string msg;
  if (fmt != nullptr) {
    const int needed = std::vsnprintf(nullptr, 0, fmt, ap);
    if (needed >= 0) {
      msg.resize(static_cast<std::size_t>(needed) + 1);
      const int written = std::vsnprintf(msg.data(), msg.size(), fmt, ap_copy);
      if (written >= 0) {
        msg.resize(static_cast<std::size_t>(written));
      } else {
        msg = "[format error]";
      }
    } else {
      msg = "[format error]";
    }
  } else {
    msg = "[format error]";
  }
  va_end(ap_copy);

  std::ostringstream oss;
  oss << '[' << Timestamp::Localtime() << ']' << '[' << PriorityName(priority)
      << ']' << '[' << std::this_thread::get_id() << ']';
  if (file != nullptr) {
    oss << '[' << BaseName(file) << ':' << line << ' ' << func << ']';
  }
  oss << ' ' << msg << '\n';

  async_.Append(oss.str());
  if (priority >= LOG_ERROR) {
    async_.Flush();
  }
}

}  // namespace streamsight::net
