#ifndef STREAMSIGHT_NET_LOGGER_H
#define STREAMSIGHT_NET_LOGGER_H

#include <atomic>
#include <cstdarg>
#include <mutex>

#include "AsyncLogger.h"

#if defined(__GNUC__) || defined(__clang__)
#define STREAMSIGHT_PRINTF_FORMAT(fmt_index, first_arg) \
  __attribute__((format(printf, fmt_index, first_arg)))
#else
#define STREAMSIGHT_PRINTF_FORMAT(fmt_index, first_arg)
#endif

namespace streamsight::net {

enum Priority {
  LOG_DEBUG,
  LOG_STATE,
  LOG_INFO,
  LOG_WARNING,
  LOG_ERROR,
};

class Logger {
 public:
  Logger& operator=(const Logger&) = delete;
  Logger(const Logger&) = delete;
  static Logger& Instance();
  ~Logger();

  void Init(const char* pathname = nullptr);
  void Exit();

  void Log(Priority priority, const char* file, const char* func, int line,
           const char* fmt, ...) STREAMSIGHT_PRINTF_FORMAT(6, 7);
  void Log2(Priority priority, const char* fmt, ...)
      STREAMSIGHT_PRINTF_FORMAT(3, 4);

  void SetLevel(Priority p);

 private:
  Logger();
  void LogV(Priority priority, const char* file, const char* func, int line,
            const char* fmt, va_list ap);
  static const char* PriorityName(Priority p);
  static const char* BaseName(const char* path);

  std::atomic<Priority> level_{LOG_DEBUG};
  AsyncLogger async_;
};

}  // namespace streamsight::net

#ifdef _DEBUG
#define LOG_DEBUG(fmt, ...)                                                  \
  streamsight::net::Logger::Instance().Log(streamsight::net::LOG_DEBUG,      \
                                           __FILE__, __FUNCTION__, __LINE__, \
                                           fmt, ##__VA_ARGS__)
#else
#define LOG_DEBUG(fmt, ...)
#endif

#define LOG_STATE(fmt, ...)                                                  \
  streamsight::net::Logger::Instance().Log(streamsight::net::LOG_STATE,      \
                                           __FILE__, __FUNCTION__, __LINE__, \
                                           fmt, ##__VA_ARGS__)
#define LOG_WARNING(fmt, ...)                                                \
  streamsight::net::Logger::Instance().Log(streamsight::net::LOG_WARNING,    \
                                           __FILE__, __FUNCTION__, __LINE__, \
                                           fmt, ##__VA_ARGS__)
#define LOG_INFO(fmt, ...)                                                   \
  streamsight::net::Logger::Instance().Log(streamsight::net::LOG_INFO,       \
                                           __FILE__, __FUNCTION__, __LINE__, \
                                           fmt, ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...)                                                  \
  streamsight::net::Logger::Instance().Log(streamsight::net::LOG_ERROR,      \
                                           __FILE__, __FUNCTION__, __LINE__, \
                                           fmt, ##__VA_ARGS__)

#endif
