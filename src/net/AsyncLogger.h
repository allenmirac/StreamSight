#ifndef STREAMSIGHT_NET_ASYNC_LOGGER_H
#define STREAMSIGHT_NET_ASYNC_LOGGER_H

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

namespace streamsight::net {

// Single-worker asynchronous log writer.
//
// Callers only format a line and hand it to Append(); the worker thread owns
// the file I/O so a slow disk never stalls the business threads. A full queue
// drops the message (see DroppedCount()) instead of blocking. If no file is
// configured, or the file cannot be opened, messages are written to stderr
// synchronously so they are never silently lost.
class AsyncLogger {
 public:
  AsyncLogger() = default;
  ~AsyncLogger();

  AsyncLogger(const AsyncLogger&) = delete;
  AsyncLogger& operator=(const AsyncLogger&) = delete;

  void Start(const std::string& path);
  void Stop();

  void Append(const std::string& msg);

  void Flush();

  std::uint64_t DroppedCount() const {
    return dropped_.load(std::memory_order_relaxed);
  }

 private:
  void Loop();
  void WriteBlock(const std::string& block);

  static constexpr std::size_t kBufSize = 4 * 1024 * 1024;

  std::mutex mutex_;
  std::condition_variable cv_;
  std::thread worker_;
  std::ofstream ofs_;
  bool running_ = false;
  bool stderr_mode_ = false;
  bool write_failed_ = false;
  std::atomic<std::uint64_t> dropped_{0};
  std::string current_;
  std::string ready_;
};

}  // namespace streamsight::net

#endif
