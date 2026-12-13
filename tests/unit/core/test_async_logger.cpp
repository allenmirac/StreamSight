#include <gtest/gtest.h>

#include <cstddef>
#include <fstream>
#include <sstream>
#include <string>

#include "net/AsyncLogger.h"
#include "support/test_temp_dir.h"

namespace {

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream oss;
  oss << in.rdbuf();
  return oss.str();
}

// Large enough to overflow the queue regardless of whether kBufSize is the
// documented 4 MB or the (buggy) 4 KB value.
constexpr std::size_t kChunk = 3 * 1024 * 1024;

}  // namespace

TEST(AsyncLogger, WritesBufferedDataOnStop) {
  streamsight::test::TempDir dir;

  streamsight::net::AsyncLogger logger;
  logger.Start(dir.Path("basic.log"));
  logger.Append("hello\n");
  logger.Stop();

  EXPECT_NE(ReadFile(dir.Path("basic.log")).find("hello"), std::string::npos);
}

TEST(AsyncLogger, RestartAfterStopWritesToNewFile) {
  streamsight::test::TempDir dir;
  const std::string one = dir.Path("one.log");
  const std::string two = dir.Path("two.log");

  streamsight::net::AsyncLogger logger;
  logger.Start(one);
  logger.Append("first\n");
  logger.Stop();

  logger.Start(two);
  logger.Append("second\n");
  logger.Stop();

  EXPECT_NE(ReadFile(two).find("second"), std::string::npos);
}

TEST(AsyncLogger, StopFlushesPendingBatchWithoutLoss) {
  streamsight::test::TempDir dir;
  const std::string a(kChunk, 'a');
  const std::string b(kChunk, 'b');

  // Two oversized appends leave both the active and the pending buffer
  // non-empty; stop() must drain both.
  for (int i = 0; i < 10; ++i) {
    const std::string path = dir.Path("pending_" + std::to_string(i) + ".log");
    streamsight::net::AsyncLogger logger;
    logger.Start(path);
    logger.Append(a);
    logger.Append(b);
    logger.Stop();

    EXPECT_EQ(ReadFile(path).size(), a.size() + b.size()) << "iteration " << i;
  }
}
