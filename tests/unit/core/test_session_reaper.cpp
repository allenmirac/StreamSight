#include <gtest/gtest.h>

#include "rtsp/RtspServer.h"

using streamsight::rtsp::RtspServer;

TEST(SessionReaper, TwoPhaseDecision) {
  using RD = RtspServer::ReaperDecision;

  // Unarmed connections are only armed (reset counter), never kicked.
  const RD arm = RtspServer::EvaluateReap(false, false, true);
  EXPECT_TRUE(arm.arm);
  EXPECT_FALSE(arm.kick);

  // Armed + dead + in session -> kick.
  const RD kick = RtspServer::EvaluateReap(true, false, true);
  EXPECT_TRUE(kick.kick);
  EXPECT_FALSE(kick.arm);

  // Armed + dead + still handshaking (not in session) -> no kick, no re-arm.
  const RD idle = RtspServer::EvaluateReap(true, false, false);
  EXPECT_FALSE(idle.kick);
  EXPECT_FALSE(idle.arm);

  // Armed + alive -> stay armed (counter was reset; next tick re-checks).
  const RD alive = RtspServer::EvaluateReap(true, true, true);
  EXPECT_TRUE(alive.arm);
  EXPECT_FALSE(alive.kick);
}
