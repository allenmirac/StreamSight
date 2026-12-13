#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "net/Logger.h"
#include "support/test_temp_dir.h"

namespace {

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream oss;
  oss << in.rdbuf();
  return oss.str();
}

// Redirects the process's stderr fd into a file for the lifetime of the
// object, so log output produced by the background writer can be asserted on.
class StderrCapture {
 public:
  explicit StderrCapture(const std::string& path) {
    std::fflush(stderr);
    saved_fd_ = ::dup(STDERR_FILENO);
    file_ = std::fopen(path.c_str(), "w");
    if (file_ != nullptr) {
      ::dup2(::fileno(file_), STDERR_FILENO);
    }
  }

  ~StderrCapture() {
    std::fflush(stderr);
    if (saved_fd_ >= 0) {
      ::dup2(saved_fd_, STDERR_FILENO);
      ::close(saved_fd_);
    }
    if (file_ != nullptr) {
      std::fclose(file_);
    }
  }

  StderrCapture(const StderrCapture&) = delete;
  StderrCapture& operator=(const StderrCapture&) = delete;

 private:
  int saved_fd_ = -1;
  FILE* file_ = nullptr;
};

}  // namespace

TEST(Logger, InitWithNullPathDoesNotCrash) {
  streamsight::test::TempDir dir;
  StderrCapture capture(dir.Path("null_stderr.txt"));

  auto& logger = streamsight::net::Logger::Instance();
  logger.Init(nullptr);
  LOG_INFO("null-path-marker");
  logger.Exit();

  EXPECT_NE(ReadFile(dir.Path("null_stderr.txt")).find("null-path-marker"),
            std::string::npos);
}

TEST(Logger, UnopenablePathFallsBackToStderr) {
  streamsight::test::TempDir dir;
  const std::string captured_path = dir.Path("stderr.txt");

  {
    StderrCapture capture(captured_path);
    auto& logger = streamsight::net::Logger::Instance();
    logger.Init("/nonexistent-directory-streamsight/streamsight.log");
    LOG_INFO("fallback-marker");
    logger.Exit();
  }

  EXPECT_NE(ReadFile(captured_path).find("fallback-marker"), std::string::npos);
}
