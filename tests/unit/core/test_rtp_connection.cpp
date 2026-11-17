#include <gtest/gtest.h>

#include <cerrno>
#include <memory>

#include "net/TcpConnection.h"
#include "rtsp/RtpConnection.h"
#include "rtsp/rtp.h"

using streamsight::rtsp::RtpConnection;

namespace {

std::shared_ptr<RtpConnection> MakeBareRtpConnection() {
  return std::make_shared<RtpConnection>(
      std::weak_ptr<streamsight::net::TcpConnection>());
}

}  // namespace

TEST(RtpConnectionBackpressure, DropsUntilKeyFrameThenRecovers) {
  auto conn = MakeBareRtpConnection();

  // Initially nothing is dropped.
  EXPECT_FALSE(conn->ShouldDropUntilKeyFrame(streamsight::rtsp::VIDEO_FRAME_P));

  conn->SetDropUntilKeyFrame();
  // While shedding, non-key frames are dropped...
  EXPECT_TRUE(conn->ShouldDropUntilKeyFrame(streamsight::rtsp::VIDEO_FRAME_P));
  EXPECT_TRUE(conn->ShouldDropUntilKeyFrame(streamsight::rtsp::VIDEO_FRAME_B));
  // ...and the first key frame clears the drop state (recovery).
  EXPECT_FALSE(conn->ShouldDropUntilKeyFrame(streamsight::rtsp::VIDEO_FRAME_I));
  EXPECT_FALSE(conn->ShouldDropUntilKeyFrame(streamsight::rtsp::VIDEO_FRAME_P));
}

TEST(RtpConnectionBackpressure, DropCounterAccumulates) {
  auto conn = MakeBareRtpConnection();
  conn->SetDropUntilKeyFrame();
  conn->ShouldDropUntilKeyFrame(streamsight::rtsp::VIDEO_FRAME_P);
  conn->ShouldDropUntilKeyFrame(streamsight::rtsp::VIDEO_FRAME_P);
  EXPECT_EQ(2u, conn->GetBackpressureDropCount());
}

TEST(RtpConnectionStats, SampleRatesComputesDelta) {
  auto conn = MakeBareRtpConnection();

  // Prime the baseline: first sample reports zeros.
  auto first = conn->SampleRates(streamsight::rtsp::channel_0);
  EXPECT_EQ(0u, first.kbps);

  // Simulate one sample window of traffic.
  conn->InjectStatsForTest(streamsight::rtsp::channel_0,
                           /*octets=*/100000, /*packets=*/100, /*frames=*/25);

  auto second = conn->SampleRates(streamsight::rtsp::channel_0);
  EXPECT_EQ(25u, second.fps);
  EXPECT_EQ(100u, second.pps);
  EXPECT_EQ(800u, second.kbps);  // 100000 bytes/s = 800 kbit/s
}

TEST(RtpConnectionStats, WatermarkKickAfterSustainedHighWater) {
  const int kCapacity = 500;

  // 4 consecutive ticks at >=90%: not enough, still alive.
  auto conn = MakeBareRtpConnection();
  for (int i = 0; i < 4; ++i) {
    EXPECT_FALSE(conn->CheckWatermarkKick(460, kCapacity));
  }
  // 5th consecutive tick at >=90%: kicked.
  EXPECT_TRUE(conn->CheckWatermarkKick(460, kCapacity));
  EXPECT_TRUE(conn->IsClosed());

  // A tick below the watermark clears the streak.
  auto conn2 = MakeBareRtpConnection();
  for (int i = 0; i < 4; ++i) conn2->CheckWatermarkKick(460, kCapacity);
  EXPECT_FALSE(conn2->CheckWatermarkKick(100, kCapacity));
  EXPECT_FALSE(conn2->CheckWatermarkKick(460, kCapacity));  // streak restarted
  EXPECT_FALSE(conn2->IsClosed());
}

TEST(RtpConnectionUdpSend, NonNegativeResultIsSent) {
  EXPECT_EQ(RtpConnection::UdpSendOutcome::kSent,
            RtpConnection::ClassifyUdpSendResult(0, EAGAIN));
  EXPECT_EQ(RtpConnection::UdpSendOutcome::kSent,
            RtpConnection::ClassifyUdpSendResult(1400, 0));
}

TEST(RtpConnectionUdpSend, TransientErrorsAreDroppable) {
  EXPECT_EQ(RtpConnection::UdpSendOutcome::kTransientDrop,
            RtpConnection::ClassifyUdpSendResult(-1, EAGAIN));
  EXPECT_EQ(RtpConnection::UdpSendOutcome::kTransientDrop,
            RtpConnection::ClassifyUdpSendResult(-1, EWOULDBLOCK));
  EXPECT_EQ(RtpConnection::UdpSendOutcome::kTransientDrop,
            RtpConnection::ClassifyUdpSendResult(-1, EINTR));
}

TEST(RtpConnectionUdpSend, OtherErrorsAreFatal) {
  EXPECT_EQ(RtpConnection::UdpSendOutcome::kFatal,
            RtpConnection::ClassifyUdpSendResult(-1, ECONNREFUSED));
  EXPECT_EQ(RtpConnection::UdpSendOutcome::kFatal,
            RtpConnection::ClassifyUdpSendResult(-1, EPIPE));
}
