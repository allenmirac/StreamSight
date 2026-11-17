#include <gtest/gtest.h>

#include "rtsp/RtspConnection.h"

using streamsight::rtsp::RtspConnection;

TEST(SessionReaper, IdleTimeoutArithmetic) {
  constexpr int64_t kLast = 100000;

  // Just under the timeout: alive.
  EXPECT_FALSE(
      RtspConnection::ShouldReapAt(kLast + 59999, kLast, 60000, false, false));
  // Exactly at the timeout: reaped (>=).
  EXPECT_TRUE(
      RtspConnection::ShouldReapAt(kLast + 60000, kLast, 60000, false, false));
  // Well past the timeout: reaped.
  EXPECT_TRUE(
      RtspConnection::ShouldReapAt(kLast + 120000, kLast, 60000, false, false));
}

TEST(SessionReaper, DisabledMulticastAndClosedAreNeverReaped) {
  constexpr int64_t kLast = 0;
  constexpr int64_t kNow = 1000000000;

  // timeout_ms == 0 disables the reaper.
  EXPECT_FALSE(RtspConnection::ShouldReapAt(kNow, kLast, 0, false, false));
  // Multicast connections are exempt.
  EXPECT_FALSE(RtspConnection::ShouldReapAt(kNow, kLast, 60000, true, false));
  // Already-closed connections need no further action.
  EXPECT_FALSE(RtspConnection::ShouldReapAt(kNow, kLast, 60000, false, true));
}
