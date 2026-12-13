#include "AsyncLogger.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
#include <utility>

namespace streamsight::net {

AsyncLogger::~AsyncLogger() {
  Stop();
}

void AsyncLogger::Start(const std::string& path) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (running_) return;

  current_.clear();
  ready_.clear();
  write_failed_ = false;
  stderr_mode_ = path.empty();

  if (!stderr_mode_) {
    ofs_.open(path, std::ios::out | std::ios::app | std::ios::binary);
    if (!ofs_.is_open()) {
      std::cerr << "[Logger] open log file failed: " << path << ": "
                << std::strerror(errno) << " (falling back to stderr)"
                << std::endl;
      stderr_mode_ = true;
    }
  }

  running_ = true;
  if (!stderr_mode_) {
    worker_ = std::thread(&AsyncLogger::Loop, this);
  }
}

void AsyncLogger::Stop() {
  std::thread worker;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return;
    running_ = false;

    if (!current_.empty()) {
      if (ready_.empty()) {
        ready_.swap(current_);
      } else {
        ready_.append(current_);
        current_.clear();
      }
    }
    cv_.notify_all();
    worker = std::move(worker_);
  }

  if (worker.joinable()) worker.join();

  std::lock_guard<std::mutex> lock(mutex_);
  if (ofs_.is_open()) ofs_.close();
  stderr_mode_ = false;
}

void AsyncLogger::Append(const std::string& msg) {
  std::lock_guard<std::mutex> lock(mutex_);

  if (!running_ || stderr_mode_) {
    std::cerr << msg << std::flush;
    return;
  }

  if (current_.size() + msg.size() > kBufSize) {
    if (!ready_.empty()) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    current_.swap(ready_);
    cv_.notify_one();
  }
  current_.append(msg);
}

void AsyncLogger::Flush() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!running_ || stderr_mode_) {
    std::cerr.flush();
    return;
  }
  if (!current_.empty() && ready_.empty()) {
    current_.swap(ready_);
    cv_.notify_one();
  }
}

void AsyncLogger::Loop() {
  while (true) {
    std::string block;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait_for(lock, std::chrono::seconds(1), [this] {
        return !ready_.empty() || !current_.empty() || !running_;
      });

      if (ready_.empty() && !current_.empty()) current_.swap(ready_);
      if (ready_.empty()) {
        if (!running_) break;
        continue;
      }
      block.swap(ready_);
    }
    WriteBlock(block);
  }
}

void AsyncLogger::WriteBlock(const std::string& block) {
  if (block.empty()) return;

  ofs_.write(block.data(), static_cast<std::streamsize>(block.size()));
  ofs_.flush();
  if (ofs_) return;

  if (!write_failed_) {
    write_failed_ = true;
    std::cerr << "[Logger] log write failed: " << std::strerror(errno)
              << " (switching to stderr)" << std::endl;
  }
  std::cerr << block << std::flush;
  ofs_.clear();
}

}  // namespace streamsight::net
