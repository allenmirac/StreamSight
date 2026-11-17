#include <gtest/gtest.h>

#include "rtsp/RtspServer.h"

using streamsight::rtsp::RtspServer;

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
