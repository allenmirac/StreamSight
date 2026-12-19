#include "RtpConnection.h"

#include <arpa/inet.h>

#include <cerrno>

#include "RtcpMessage.h"
#include "RtspConnection.h"
#include "net/SocketUtil.h"
#include "observe/LatencyTracer.h"
#include "observe/MetricsRegistry.h"

using namespace std;
using namespace streamsight::rtsp;
using namespace streamsight::net;

// RTCP SR interval in milliseconds
static const uint32_t kRtcpIntervalMs = 5000;

// Rate-sampling interval in milliseconds
static const uint32_t kStatsIntervalMs = 1000;

// Kick the client when its write queue stays at or above 90% of capacity for
// 5 consecutive sample ticks.
static constexpr size_t kWatermarkKickPercent = 90;
static constexpr int kWatermarkKickTicks = 5;

RtpConnection::RtpConnection(std::weak_ptr<TcpConnection> rtsp_connection)
    : rtsp_connection_(rtsp_connection) {
  std::random_device rd;

  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
    rtpfd_[chn] = 0;
    rtcpfd_[chn] = 0;
    rtcp_channels_[chn] = nullptr;
    memset(&media_channel_info_[chn], 0, sizeof(media_channel_info_[chn]));
    media_channel_info_[chn].rtp_header.version = RTP_VERSION;
    media_channel_info_[chn].packet_seq = rd() & 0xffff;
    media_channel_info_[chn].rtp_header.seq = 0;  // htons(1);
    media_channel_info_[chn].rtp_header.ts = htonl(rd());
    media_channel_info_[chn].rtp_header.ssrc = htonl(rd());
  }

  // A null weak_ptr yields a bare instance (used by unit tests); ip/port
  // stay empty in that case.
  auto conn = rtsp_connection_.lock();
  if (conn) {
    rtsp_ip_ = conn->GetIp();
    rtsp_port_ = conn->GetPort();
  }
}

RtpConnection::~RtpConnection() {
  StopRtcpTimer();
  StopStatsTimer();

  // Drop this connection's RTCP gauges. Keys embed the object address, so
  // leaving them behind would leak one set per client and serve stale values
  // when the allocator reuses the address.
  streamsight::observe::MetricsRegistry& metrics =
      streamsight::observe::MetricsRegistry::Instance();
  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
    metrics.RemovePrefix("rtcp." + RtcpMetricPrefix(chn) + "_");
  }
  // Drop this connection's session stats gauges (same key convention as
  // OnStatsTimer: scope "session", name "<sid>.client.<ip>_<port>.").
  // The prefix is cached because rtsp_connection_ is already expired here;
  // guarding on empty also prevents wiping every session's gauges.
  if (!stats_prefix_.empty()) {
    metrics.RemovePrefix("session." + stats_prefix_);
  }

  // Detach the RTCP Channels before closing their fds; an fd must never
  // remain registered with epoll after it has been closed.
  RemoveRtcpChannels();

  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
    if (rtpfd_[chn] > 0) {
      SocketUtil::Close(rtpfd_[chn]);
    }

    if (rtcpfd_[chn] > 0) {
      SocketUtil::Close(rtcpfd_[chn]);
    }
  }
}

int RtpConnection::GetId() const {
  auto conn = rtsp_connection_.lock();
  if (!conn) {
    return -1;
  }
  RtspConnection* rtspConn = (RtspConnection*)conn.get();
  return rtspConn->GetId();
}

bool RtpConnection::ShouldDropUntilKeyFrame(uint8_t frame_type) {
  if (!drop_until_key_frame_) {
    return false;
  }
  // Only video I frames clear the gate. Audio frames (and any other packet
  // type) never do, so recovery is bounded by the video GOP rather than by
  // an audio packet slipping through.
  if (frame_type == VIDEO_FRAME_I) {
    drop_until_key_frame_ = false;
    return false;
  }
  backpressure_drop_count_ += 1;
  return true;
}

RtpConnection::RateStats RtpConnection::SampleRates(MediaChannelId channel_id) {
  RateStats out;
  const auto& info = media_channel_info_[channel_id];
  out.kbps = (info.octet_count - last_octets_[channel_id]) * 8 / 1000;
  out.pps = info.packet_count - last_packets_[channel_id];
  out.fps = frame_count_[channel_id] - last_frames_[channel_id];
  last_octets_[channel_id] = info.octet_count;
  last_packets_[channel_id] = info.packet_count;
  last_frames_[channel_id] = frame_count_[channel_id];
  return out;
}

void RtpConnection::InjectStatsForTest(MediaChannelId channel_id,
                                       uint64_t octets, uint64_t packets,
                                       uint64_t frames) {
  media_channel_info_[channel_id].octet_count += octets;
  media_channel_info_[channel_id].packet_count += packets;
  frame_count_[channel_id] += frames;
}

bool RtpConnection::CheckWatermarkKick(size_t pending, int capacity) {
  if (capacity <= 0 ||
      pending * 100 < static_cast<size_t>(capacity) * kWatermarkKickPercent) {
    high_watermark_ticks_ = 0;
    return false;
  }
  high_watermark_ticks_ += 1;
  if (high_watermark_ticks_ >= kWatermarkKickTicks) {
    Teardown();
    auto conn = rtsp_connection_.lock();
    if (conn) {
      conn->Disconnect();
    }
    return true;
  }
  return false;
}

bool RtpConnection::SetupRtpOverTcp(MediaChannelId channel_id,
                                    uint16_t rtp_channel,
                                    uint16_t rtcp_channel) {
  auto conn = rtsp_connection_.lock();
  if (!conn) {
    return false;
  }

  media_channel_info_[channel_id].rtp_channel = rtp_channel;
  media_channel_info_[channel_id].rtcp_channel = rtcp_channel;
  rtpfd_[channel_id] = conn->GetSocket();
  rtcpfd_[channel_id] = conn->GetSocket();
  media_channel_info_[channel_id].is_setup = true;
  transport_mode_ = RTP_OVER_TCP;

  return true;
}

bool RtpConnection::SetupRtpOverUdp(MediaChannelId channel_id,
                                    uint16_t rtp_port, uint16_t rtcp_port) {
  auto conn = rtsp_connection_.lock();
  if (!conn) {
    return false;
  }

  if (SocketUtil::GetPeerAddr(conn->GetSocket(), &peer_addr_) < 0) {
    return false;
  }

  media_channel_info_[channel_id].rtp_port = rtp_port;
  media_channel_info_[channel_id].rtcp_port = rtcp_port;

  std::random_device rd;
  for (int n = 0; n <= 10; n++) {
    if (n == 10) {
      return false;
    }

    local_rtp_port_[channel_id] = rd() & 0xfffe;
    local_rtcp_port_[channel_id] = local_rtp_port_[channel_id] + 1;

    rtpfd_[channel_id] = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (!SocketUtil::Bind(rtpfd_[channel_id], "0.0.0.0",
                          local_rtp_port_[channel_id])) {
      SocketUtil::Close(rtpfd_[channel_id]);
      continue;
    }

    rtcpfd_[channel_id] = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (!SocketUtil::Bind(rtcpfd_[channel_id], "0.0.0.0",
                          local_rtcp_port_[channel_id])) {
      SocketUtil::Close(rtpfd_[channel_id]);
      SocketUtil::Close(rtcpfd_[channel_id]);
      continue;
    }

    break;
  }

  SocketUtil::SetSendBufSize(rtpfd_[channel_id], 50 * 1024);

  peer_rtp_addr_[channel_id].sin_family = AF_INET;
  peer_rtp_addr_[channel_id].sin_addr.s_addr = peer_addr_.sin_addr.s_addr;
  peer_rtp_addr_[channel_id].sin_port =
      htons(media_channel_info_[channel_id].rtp_port);

  peer_rtcp_sddr_[channel_id].sin_family = AF_INET;
  peer_rtcp_sddr_[channel_id].sin_addr.s_addr = peer_addr_.sin_addr.s_addr;
  peer_rtcp_sddr_[channel_id].sin_port =
      htons(media_channel_info_[channel_id].rtcp_port);

  media_channel_info_[channel_id].is_setup = true;
  transport_mode_ = RTP_OVER_UDP;

  // The RTCP socket is receive-only on this server; own its read Channel
  // here alongside the fd instead of leaving it with RtspConnection.
  RegisterRtcpChannel(channel_id);

  return true;
}

bool RtpConnection::SetupRtpOverMulticast(MediaChannelId channel_id,
                                          std::string ip, uint16_t port) {
  std::random_device rd;
  for (int n = 0; n <= 10; n++) {
    if (n == 10) {
      return false;
    }

    local_rtp_port_[channel_id] = rd() & 0xfffe;
    rtpfd_[channel_id] = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (!SocketUtil::Bind(rtpfd_[channel_id], "0.0.0.0",
                          local_rtp_port_[channel_id])) {
      SocketUtil::Close(rtpfd_[channel_id]);
      continue;
    }

    break;
  }

  media_channel_info_[channel_id].rtp_port = port;

  peer_rtp_addr_[channel_id].sin_family = AF_INET;
  peer_rtp_addr_[channel_id].sin_addr.s_addr = inet_addr(ip.c_str());
  peer_rtp_addr_[channel_id].sin_port = htons(port);

  media_channel_info_[channel_id].is_setup = true;
  transport_mode_ = RTP_OVER_MULTICAST;
  is_multicast_ = true;
  return true;
}

void RtpConnection::Play() {
  PlayWithReplay({});
}

void RtpConnection::PlayWithReplay(const std::vector<CachedPacket>& replay) {
  auto conn = rtsp_connection_.lock();
  if (!conn) return;

  RtspConnection* rtsp_conn = static_cast<RtspConnection*>(conn.get());
  rtsp_conn->GetTaskScheduler()->AddTriggerEvent([this, replay]() {
    if (is_closed_) return;
    // Enable sending before replay so the cached packets pass the is_play
    // gate. Live packets queued before this event already saw is_play ==
    // false and were dropped; those queued after will send normally.
    for (int chn = 0; chn < MAX_MEDIA_CHANNEL; ++chn) {
      if (media_channel_info_[chn].is_setup) {
        media_channel_info_[chn].is_play = true;
      }
    }
    for (const CachedPacket& item : replay) {
      if (media_channel_info_[item.channel].is_setup) {
        DoSendRtpPacket(item.channel, item.pkt);
      }
    }
    StartRtcpTimer();
    StartStatsTimer();
  });
}

void RtpConnection::Record() {
  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
    if (media_channel_info_[chn].is_setup) {
      media_channel_info_[chn].is_record = true;
      media_channel_info_[chn].is_play = true;
    }
  }
  StartRtcpTimer();
  StartStatsTimer();
}

void RtpConnection::Teardown() {
  if (!is_closed_) {
    is_closed_ = true;
    StopRtcpTimer();
    StopStatsTimer();
    // Stop receiving RTCP immediately; the fds stay open until destruction.
    RemoveRtcpChannels();
    // Drop per-session gauges immediately; otherwise a torn-down client's
    // output_kbps stays visible to admission control until destruction.
    if (!stats_prefix_.empty()) {
      streamsight::observe::MetricsRegistry::Instance().RemovePrefix(
          "session." + stats_prefix_);
    }
    for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
      media_channel_info_[chn].is_play = false;
      media_channel_info_[chn].is_record = false;
    }
  }
}

string RtpConnection::GetMulticastIp(MediaChannelId channel_id) const {
  return std::string(inet_ntoa(peer_rtp_addr_[channel_id].sin_addr));
}

string RtpConnection::GetRtpInfo(const std::string& rtsp_url) {
  char buf[2048] = {0};
  snprintf(buf, 1024, "RTP-Info: ");

  int num_channel = 0;

  auto time_point = chrono::time_point_cast<chrono::milliseconds>(
      chrono::steady_clock::now());
  auto ts = time_point.time_since_epoch().count();
  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
    uint32_t rtpTime =
        (uint32_t)(ts * media_channel_info_[chn].clock_rate / 1000);
    if (media_channel_info_[chn].is_setup) {
      if (num_channel != 0) {
        snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), ",");
      }

      snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf),
               "url=%s/track%d;seq=0;rtptime=%u", rtsp_url.c_str(), chn,
               rtpTime);
      num_channel++;
    }
  }

  return std::string(buf);
}

void RtpConnection::SetFrameType(uint8_t frame_type) {
  frame_type_ = frame_type;
  if (!has_key_frame_ && (frame_type == 0 || frame_type == VIDEO_FRAME_I ||
                          frame_type == AUDIO_FRAME)) {
    has_key_frame_ = true;
  }
}

void RtpConnection::SetRtpHeader(MediaChannelId channel_id, RtpPacket pkt) {
  if ((media_channel_info_[channel_id].is_play ||
       media_channel_info_[channel_id].is_record) &&
      has_key_frame_) {
    media_channel_info_[channel_id].rtp_header.marker = pkt.last;
    media_channel_info_[channel_id].rtp_header.ts = htonl(pkt.timestamp);
    media_channel_info_[channel_id].rtp_header.seq =
        htons(media_channel_info_[channel_id].packet_seq++);
    memcpy(pkt.data.get() + 4, &media_channel_info_[channel_id].rtp_header,
           RTP_HEADER_SIZE);
  }
}

void RtpConnection::DoSendRtpPacket(MediaChannelId channel_id, RtpPacket pkt) {
  if ((media_channel_info_[channel_id].is_play ||
       media_channel_info_[channel_id].is_record) &&
      has_key_frame_) {
    if (ShouldDropUntilKeyFrame(pkt.type)) {
      return;  // shedding: skip until the next key frame
    }
  }

  SetFrameType(pkt.type);
  SetRtpHeader(channel_id, pkt);
  if ((media_channel_info_[channel_id].is_play ||
       media_channel_info_[channel_id].is_record) &&
      has_key_frame_) {
    int sent = -1;
    if (transport_mode_ == RTP_OVER_TCP) {
      sent = SendRtpOverTcp(channel_id, pkt);
    } else {
      sent = SendRtpOverUdp(channel_id, pkt);
    }

    // Counters describe packets that actually left (or were queued); a
    // backpressure/failure return of -1 must not inflate the rate.
    if (sent >= 0) {
      media_channel_info_[channel_id].octet_count +=
          (pkt.size - 4);  // payload only
      media_channel_info_[channel_id].packet_count += 1;
      if (pkt.last != 0) {
        // Marker packet terminates an access unit: count one frame.
        frame_count_[channel_id] += 1;
      }
    }
  }
}

int RtpConnection::SendRtpPacket(MediaChannelId channel_id, RtpPacket pkt) {
  if (is_closed_) {
    return -1;
  }

  auto conn = rtsp_connection_.lock();
  if (!conn) {
    return -1;
  }

  RtspConnection* rtsp_conn = static_cast<RtspConnection*>(conn.get());
  const bool ret = rtsp_conn->GetTaskScheduler()->AddTriggerEvent(
      [this, channel_id, pkt]() { DoSendRtpPacket(channel_id, pkt); });
  return ret ? 0 : -1;
}

int RtpConnection::SendRtpOverTcp(MediaChannelId channel_id, RtpPacket pkt) {
  auto conn = rtsp_connection_.lock();
  if (!conn) {
    return -1;
  }

  uint8_t* rtpPktPtr = pkt.data.get();
  rtpPktPtr[0] = '$';
  rtpPktPtr[1] = (char)media_channel_info_[channel_id].rtp_channel;
  rtpPktPtr[2] = (char)(((pkt.size - 4) & 0xFF00) >> 8);
  rtpPktPtr[3] = (char)((pkt.size - 4) & 0xFF);

  const auto result = conn->SendWithStatus((char*)rtpPktPtr, pkt.size);
  if (result == TcpConnection::SendResult::kBackpressure) {
    SetDropUntilKeyFrame();
    return -1;
  }
  if (result == TcpConnection::SendResult::kClosed) {
    return -1;
  }
  return pkt.size;
}

RtpConnection::UdpSendOutcome RtpConnection::ClassifyUdpSendResult(int rc,
                                                                   int err) {
  if (rc >= 0) {
    return UdpSendOutcome::kSent;
  }
  if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR) {
    return UdpSendOutcome::kTransientDrop;
  }
  return UdpSendOutcome::kFatal;
}

int RtpConnection::SendRtpOverUdp(MediaChannelId channel_id, RtpPacket pkt) {
  STREAMSIGHT_LATENCY_SCOPE("rtsp", "rtp_send");
  int ret =
      sendto(rtpfd_[channel_id], (const char*)pkt.data.get() + 4, pkt.size - 4,
             0, (struct sockaddr*)&(peer_rtp_addr_[channel_id]),
             sizeof(struct sockaddr_in));

  switch (ClassifyUdpSendResult(ret, errno)) {
  case UdpSendOutcome::kSent:
    return ret;
  case UdpSendOutcome::kTransientDrop:
    // Kernel UDP buffer full: transient congestion, count and drop this
    // packet instead of tearing down the session.
    udp_drop_count_ += 1;
    SetDropUntilKeyFrame();
    return -1;
  case UdpSendOutcome::kFatal:
    Teardown();
    return -1;
  }
  return -1;
}

// ─── RTCP reception ─────────────────────────────────────────────────────

void RtpConnection::RegisterRtcpChannel(MediaChannelId channel_id) {
  auto conn = rtsp_connection_.lock();
  if (!conn) {
    return;
  }

  TaskScheduler* scheduler = conn->GetTaskScheduler();
  if (!scheduler) {
    return;
  }

  // Cache the scheduler for teardown/destruction, where the weak_ptr can
  // no longer be locked.
  scheduler_ = scheduler;

  auto channel = std::make_shared<Channel>(rtcpfd_[channel_id]);
  channel->Tie(shared_from_this());
  channel->SetReadCallback(
      [this, channel_id]() { this->HandleRtcpRecv(channel_id); });
  channel->EnableReading();
  scheduler->UpdateChannel(channel);
  rtcp_channels_[channel_id] = channel;
}

void RtpConnection::RemoveRtcpChannels() {
  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
    if (rtcp_channels_[chn] && scheduler_) {
      scheduler_->RemoveChannel(rtcp_channels_[chn]);
    }
    rtcp_channels_[chn].reset();
  }
}

void RtpConnection::HandleRtcpRecv(MediaChannelId channel_id) {
  uint8_t buf[1500];
  const ssize_t n = recv(rtcpfd_[channel_id], buf, sizeof(buf), 0);
  if (n <= 0) {
    return;
  }

  if (auto conn = rtsp_connection_.lock()) {
    static_cast<RtspConnection*>(conn.get())->KeepAlive();
  }

  if (IsRtcp(buf, static_cast<size_t>(n))) {
    OnRtcpPacket(channel_id, buf, static_cast<size_t>(n));
  }
}

void RtpConnection::OnRtcpPacket(MediaChannelId channel_hint,
                                 const uint8_t* data, size_t len) {
  RtcpParseResult result;
  if (!ParseRtcpCompound(data, len, result)) return;

  streamsight::observe::MetricsRegistry& metrics =
      streamsight::observe::MetricsRegistry::Instance();
  metrics.IncCounter("rtcp", "packets_rx");
  metrics.IncCounter("rtcp", "rr_blocks_rx",
                     static_cast<double>(result.report_blocks.size()));
  if (result.report_blocks.empty()) return;

  const uint32_t now_middle = static_cast<uint32_t>(GetNtpTimestamp() >> 16);
  for (const RtcpReportBlock& rb : result.report_blocks) {
    MediaChannelId channel = channel_hint;
    bool matched = false;
    for (int c = 0; c < MAX_MEDIA_CHANNEL; ++c) {
      if (ntohl(media_channel_info_[c].rtp_header.ssrc) == rb.ssrc) {
        channel = static_cast<MediaChannelId>(c);
        matched = true;
        break;
      }
    }
    if (!matched && rb.ssrc != 0) continue;

    RtcpStats& stats = rtcp_stats_[channel];
    stats.fraction_lost = rb.fraction_lost;
    stats.cumulative_lost = rb.cumulative_lost;
    stats.jitter = rb.jitter;
    stats.rtt_us = ComputeRttUs(rb.lsr, rb.dlsr, now_middle);
    stats.last_report_middle = now_middle;
    stats.valid = true;

    const std::string prefix = RtcpMetricPrefix(static_cast<uint8_t>(channel));
    metrics.SetGauge("rtcp", prefix + "_fraction_lost", stats.fraction_lost);
    metrics.SetGauge("rtcp", prefix + "_cumulative_lost",
                     stats.cumulative_lost);
    metrics.SetGauge("rtcp", prefix + "_jitter", stats.jitter);
    metrics.SetGauge("rtcp", prefix + "_rtt_us", stats.rtt_us);
  }
}

// ─── RTCP Sender Report ──────────────────────────────────────────────────

TimerId RtpConnection::StartRepeatingTimer(int interval_ms,
                                           std::function<bool()> cb) {
  // A teardown can happen mid-PLAY (e.g. a fatal send error during GOP
  // replay); do not resurrect timers for a closed connection.
  if (is_closed_) return 0;

  auto conn = rtsp_connection_.lock();
  if (!conn) return 0;

  RtspConnection* rtsp_conn = (RtspConnection*)conn.get();
  scheduler_ = rtsp_conn->GetTaskScheduler();
  if (scheduler_ == nullptr) return 0;

  // Periodic timer: repeats as long as the callback returns true.
  return scheduler_->AddTimer(std::move(cb), interval_ms);
}

void RtpConnection::StopTimer(TimerId& timer_id) {
  if (timer_id == 0) return;

  // During ~RtspConnection the weak_ptr can no longer be locked; use the
  // scheduler cached at start time so the timer (and its raw `this`) is
  // always removed.
  if (scheduler_ != nullptr) {
    scheduler_->RemoveTimer(timer_id);
  } else if (auto conn = rtsp_connection_.lock()) {
    RtspConnection* rtsp_conn = (RtspConnection*)conn.get();
    rtsp_conn->GetTaskScheduler()->RemoveTimer(timer_id);
  }
  timer_id = 0;
}

void RtpConnection::StartRtcpTimer() {
  if (rtcp_timer_id_ != 0) return;  // already running

  rtcp_timer_id_ = StartRepeatingTimer(kRtcpIntervalMs, [this]() -> bool {
    this->OnRtcpTimer();
    return !this->is_closed_;  // keep repeating while alive
  });
}

void RtpConnection::StopRtcpTimer() {
  StopTimer(rtcp_timer_id_);
}

// ─── 1s rate sampling and watermark gauges ────────────────────────────────

void RtpConnection::StartStatsTimer() {
  if (stats_timer_id_ != 0) return;  // already running
  // Do not start sampling for a connection already torn down mid-PLAY.
  if (is_closed_) return;

  auto conn = rtsp_connection_.lock();
  if (!conn) return;

  RtspConnection* rtsp_conn = (RtspConnection*)conn.get();

  // Cache the full metric prefix: teardown/destruction cannot lock the
  // weak_ptr, and the session id is unavailable then.
  stats_prefix_ = std::to_string(rtsp_conn->GetMediaSessionId()) + ".client." +
                  rtsp_ip_ + "_" + std::to_string(rtsp_port_) + ".";

  // Prime the baselines so the first tick reports only live traffic rather
  // than the GOP replay burst.
  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; ++chn) {
    last_octets_[chn] = media_channel_info_[chn].octet_count;
    last_packets_[chn] = media_channel_info_[chn].packet_count;
    last_frames_[chn] = frame_count_[chn];
  }

  stats_timer_id_ = StartRepeatingTimer(kStatsIntervalMs, [this]() -> bool {
    this->OnStatsTimer();
    return !this->is_closed_;
  });
}

void RtpConnection::StopStatsTimer() {
  StopTimer(stats_timer_id_);
}

void RtpConnection::OnStatsTimer() {
  streamsight::observe::MetricsRegistry& metrics =
      streamsight::observe::MetricsRegistry::Instance();

  auto conn = rtsp_connection_.lock();

  // SetGauge key = scope + "." + name (MetricsRegistry::MakeKey), so with
  // scope "session" the name must NOT repeat the leading "session.".
  // Underscore joins ip and port so the key splits unambiguously on '.'
  // (IPv4 addresses contain dots).
  const std::string& name_prefix = stats_prefix_;

  uint64_t total_kbps = 0;
  RateStats video_rates;  // channel_0 only; zeros when it is not set up
  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
    if (!media_channel_info_[chn].is_setup) continue;
    RateStats rates = SampleRates(static_cast<MediaChannelId>(chn));
    total_kbps += rates.kbps;
    if (chn == channel_0) {
      video_rates = rates;
    }
  }

  // Audio (channel_1) must never overwrite the video fps/pps, and writing
  // zeros every tick prevents stale values on an idle channel.
  metrics.SetGauge("session", name_prefix + "fps", video_rates.fps);
  metrics.SetGauge("session", name_prefix + "pps", video_rates.pps);

  metrics.SetGauge("session", name_prefix + "output_kbps", total_kbps);
  metrics.SetGauge("session", name_prefix + "backpressure_drops",
                   (double)backpressure_drop_count_);
  metrics.SetGauge("session", name_prefix + "udp_drops",
                   (double)udp_drop_count_);
  if (conn && transport_mode_ == RTP_OVER_TCP) {
    const size_t pending = conn->GetPendingWritePackets();
    const int capacity = conn->GetWriteQueueCapacity();
    if (capacity > 0) {
      metrics.SetGauge("session", name_prefix + "watermark",
                       pending * 100.0 / capacity);
    }
    CheckWatermarkKick(pending, capacity);
  }
  if (rtcp_stats_[channel_0].valid) {
    metrics.SetGauge("session", name_prefix + "fraction_lost",
                     rtcp_stats_[channel_0].fraction_lost);
    metrics.SetGauge("session", name_prefix + "rtt_us",
                     rtcp_stats_[channel_0].rtt_us);
  }
}

void RtpConnection::OnRtcpTimer() {
  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
    if (media_channel_info_[chn].is_play ||
        media_channel_info_[chn].is_record) {
      // Build and send RTCP SR for this channel
      uint8_t buf[RTCP_SR_SIZE];
      uint32_t ssrc = ntohl(media_channel_info_[chn].rtp_header.ssrc);
      uint32_t rtp_ts = ntohl(media_channel_info_[chn].rtp_header.ts);
      uint32_t pkt_cnt = (uint32_t)media_channel_info_[chn].packet_count;
      uint32_t oct_cnt = (uint32_t)media_channel_info_[chn].octet_count;

      BuildRtcpSR(buf, ssrc, rtp_ts, pkt_cnt, oct_cnt);

      // Send via current transport mode
      if (transport_mode_ == RTP_OVER_TCP) {
        auto conn = rtsp_connection_.lock();
        if (!conn) return;

        // TCP interleaved format: $ + channel + length + RTCP data
        uint8_t tcp_buf[4 + RTCP_SR_SIZE];
        tcp_buf[0] = '$';
        tcp_buf[1] = (uint8_t)media_channel_info_[chn].rtcp_channel;
        tcp_buf[2] = (RTCP_SR_SIZE & 0xFF00) >> 8;
        tcp_buf[3] = (RTCP_SR_SIZE & 0xFF);
        memcpy(tcp_buf + 4, buf, RTCP_SR_SIZE);

        conn->Send((char*)tcp_buf, 4 + RTCP_SR_SIZE);
      } else {
        // UDP mode
        if (rtcpfd_[chn] > 0) {
          sendto(rtcpfd_[chn], (const char*)buf, RTCP_SR_SIZE, 0,
                 (struct sockaddr*)&(peer_rtcp_sddr_[chn]),
                 sizeof(struct sockaddr_in));
        }
      }
    }
  }
}
