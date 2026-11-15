#include <gtest/gtest.h>

#include "rtsp/RtspConnection.h"
#include "rtsp/RtspServer.h"

using streamsight::rtsp::RtspConnection;
using streamsight::rtsp::RtspServer;

TEST(SessionReaper, IdleTimeoutArithmetic) {
  constexpr int64_t kLast = 100000;

  // Just under the timeout: alive.
  EXPECT_FALSE(
      RtspConnection::ShouldReapForTest(kLast + 59999, kLast, 60000, false,
                                        false));
  // Exactly at the timeout: reaped (>=).
  EXPECT_TRUE(RtspConnection::ShouldReapForTest(kLast + 60000, kLast, 60000,
                                                false, false));
  // Well past the timeout: reaped.
  EXPECT_TRUE(RtspConnection::ShouldReapForTest(kLast + 120000, kLast, 60000,
                                                false, false));
}

TEST(SessionReaper, DisabledMulticastAndClosedAreNeverReaped) {
  constexpr int64_t kLast = 0;
  constexpr int64_t kNow = 1000000000;

  // timeout_ms == 0 disables the reaper.
  EXPECT_FALSE(
      RtspConnection::ShouldReapForTest(kNow, kLast, 0, false, false));
  // Multicast connections are exempt.
  EXPECT_FALSE(
      RtspConnection::ShouldReapForTest(kNow, kLast, 60000, true, false));
  // Already-closed connections need no further action.
  EXPECT_FALSE(
      RtspConnection::ShouldReapForTest(kNow, kLast, 60000, false, true));
}

TEST(SessionAdmission, ClientCountAndBandwidthGates) {
  // Bandwidth unlimited (0), client count under limit: admit.
  EXPECT_TRUE(RtspServer::AdmitClient(3, 4, 99999, 0));
  // Client count at limit: reject.
  EXPECT_FALSE(RtspServer::AdmitClient(4, 4, 100, 0));
  // Bandwidth at limit: reject.
  EXPECT_FALSE(RtspServer::AdmitClient(0, 4, 5000, 5000));
  // Bandwidth limit of 0 means unlimited.
  EXPECT_TRUE(RtspServer::AdmitClient(0, 4, 9999999, 0));
}
