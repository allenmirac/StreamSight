#ifndef STREAMSIGHT_RTSP_RTP_CONNECTION_H
#define STREAMSIGHT_RTSP_RTP_CONNECTION_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "GopCache.h"
#include "RtcpMessage.h"
#include "media.h"
#include "net/Channel.h"
#include "net/Socket.h"
#include "net/TcpConnection.h"
#include "rtp.h"

namespace streamsight::rtsp {

class RtspConnection;

class RtpConnection : public std::enable_shared_from_this<RtpConnection> {
 public:
  RtpConnection(std::weak_ptr<streamsight::net::TcpConnection> rtsp_connection);
  virtual ~RtpConnection();

  void SetClockRate(MediaChannelId channel_id, uint32_t clock_rate) {
    media_channel_info_[channel_id].clock_rate = clock_rate;
  }

  void SetPayloadType(MediaChannelId channel_id, uint32_t payload) {
    media_channel_info_[channel_id].rtp_header.payload = payload;
  }

  bool SetupRtpOverTcp(MediaChannelId channel_id, uint16_t rtp_channel,
                       uint16_t rtcp_channel);
  bool SetupRtpOverUdp(MediaChannelId channel_id, uint16_t rtp_port,
                       uint16_t rtcp_port);
  bool SetupRtpOverMulticast(MediaChannelId channel_id, std::string ip,
                             uint16_t port);

  uint32_t GetRtpSessionId() const { return (uint32_t)((size_t)(this)); }

  uint16_t GetRtpPort(MediaChannelId channel_id) const {
    return local_rtp_port_[channel_id];
  }

  uint16_t GetRtcpPort(MediaChannelId channel_id) const {
    return local_rtcp_port_[channel_id];
  }

  SOCKET GetRtpSocket(MediaChannelId channel_id) const {
    return rtpfd_[channel_id];
  }

  SOCKET GetRtcpSocket(MediaChannelId channel_id) const {
    return rtcpfd_[channel_id];
  }

  std::string GetIp() { return rtsp_ip_; }

  uint16_t GetPort() { return rtsp_port_; }

  bool IsMulticast() const { return is_multicast_; }

  bool IsSetup(MediaChannelId channel_id) const {
    return media_channel_info_[channel_id].is_setup;
  }

  std::string GetMulticastIp(MediaChannelId channel_id) const;

  void Play();
  // Replay cached packets in one trigger event, then resume live sending.
  void PlayWithReplay(const std::vector<CachedPacket>& replay);
  void Record();
  void Teardown();

  std::string GetRtpInfo(const std::string& rtsp_url);
  int SendRtpPacket(MediaChannelId channel_id, RtpPacket pkt);

  bool IsClosed() const { return is_closed_; }

  // Backpressure shedding gate: true when this packet should be skipped
  // because the write queue was full. The first key frame clears the state.
  bool ShouldDropUntilKeyFrame(uint8_t frame_type);
  void SetDropUntilKeyFrame() { drop_until_key_frame_ = true; }
  uint64_t GetBackpressureDropCount() const { return backpressure_drop_count_; }
  uint64_t GetUdpDropCount() const { return udp_drop_count_; }

  // Classification of a `sendto` result for UDP RTP sends. Transient errors
  // (kernel buffer full / interrupted syscall) drop one packet; any other
  // failure is fatal and tears the session down.
  enum class UdpSendOutcome { kSent, kTransientDrop, kFatal };
  static UdpSendOutcome ClassifyUdpSendResult(int rc, int err);

  // Per-channel derived rates over the last sample window. Counters are
  // 64-bit on the wire, so keep the deltas 64-bit as well.
  struct RateStats {
    uint64_t kbps = 0;
    uint64_t fps = 0;
    uint64_t pps = 0;
  };

  // Compute rates from counter deltas since the previous call and refresh
  // the baseline. First call after (re)start reports zeros.
  RateStats SampleRates(MediaChannelId channel_id);

  // Test hook: add raw counters as if traffic had flown.
  void InjectStatsForTest(MediaChannelId channel_id, uint64_t octets,
                          uint64_t packets, uint64_t frames);

  // Returns true (and marks closed) when the write queue has been at >=90%
  // capacity for 5 consecutive checks. Each below-threshold call resets the
  // streak.
  bool CheckWatermarkKick(size_t pending_packets, int capacity);

  int GetId() const;

  bool HasKeyFrame() const { return has_key_frame_; }

  // Latest RTCP receiver-report statistics for one media channel.
  struct RtcpStats {
    uint32_t fraction_lost = 0;
    int32_t cumulative_lost = 0;
    uint32_t jitter = 0;
    uint32_t rtt_us = 0;
    uint32_t last_report_middle = 0;
    bool valid = false;
  };

  // Consume a compound RTCP packet received for a media channel.
  void OnRtcpPacket(MediaChannelId channel_hint, const uint8_t* data,
                    size_t len);
  const RtcpStats& GetRtcpStats(MediaChannelId channel_id) const {
    return rtcp_stats_[channel_id];
  }
  uint16_t GetRtcpChannel(MediaChannelId channel_id) const {
    return media_channel_info_[channel_id].rtcp_channel;
  }

 private:
  friend class RtspConnection;
  friend class MediaSession;
  void SetFrameType(uint8_t frameType = 0);
  void SetRtpHeader(MediaChannelId channel_id, RtpPacket pkt);
  void DoSendRtpPacket(MediaChannelId channel_id, RtpPacket pkt);
  int SendRtpOverTcp(MediaChannelId channel_id, RtpPacket pkt);
  int SendRtpOverUdp(MediaChannelId channel_id, RtpPacket pkt);

  // Registers a read Channel for the UDP RTCP socket on the owning
  // connection's scheduler. The Channel is tied to this object so an event
  // can never fire after the RtpConnection has been destroyed.
  void RegisterRtcpChannel(MediaChannelId channel_id);
  // Removes every registered RTCP Channel from its scheduler. Uses the
  // cached scheduler because the weak_ptr to the owning connection may no
  // longer lock during destruction.
  void RemoveRtcpChannels();
  // Event-loop callback: reads one datagram from the per-track RTCP socket
  // and forwards it to OnRtcpPacket().
  void HandleRtcpRecv(MediaChannelId channel_id);

  // Schedules a repeating timer on the owning connection's scheduler,
  // caching it in `scheduler_` for teardown/destruction. Returns 0 when the
  // connection is already closed, the weak_ptr has expired, or no scheduler
  // is available. Callbacks keep repeating while they return true.
  streamsight::net::TimerId StartRepeatingTimer(int interval_ms,
                                                std::function<bool()> cb);
  // Cancels `timer_id` through the cached scheduler (falling back to the
  // weak_ptr), then zeroes it. Safe during destruction.
  void StopTimer(streamsight::net::TimerId& timer_id);

  void StartRtcpTimer();
  void StopRtcpTimer();
  void OnRtcpTimer();

  void StartStatsTimer();
  void StopStatsTimer();
  void OnStatsTimer();

  // Prefix for the per-connection, per-channel RTCP gauges. Built from the
  // object address so concurrent connections do not share keys; the
  // destructor removes every key with this prefix.
  std::string RtcpMetricPrefix(uint8_t channel) const {
    return "conn" + std::to_string(reinterpret_cast<uintptr_t>(this)) + "_" +
           std::to_string(channel);
  }

  std::weak_ptr<streamsight::net::TcpConnection> rtsp_connection_;
  std::string rtsp_ip_;
  uint16_t rtsp_port_ = 0;

  TransportMode transport_mode_;
  bool is_multicast_ = false;

  bool is_closed_ = false;
  bool has_key_frame_ = false;
  bool drop_until_key_frame_ = false;
  uint64_t backpressure_drop_count_ = 0;
  uint64_t udp_drop_count_ = 0;

  uint8_t frame_type_ = 0;
  uint16_t local_rtp_port_[MAX_MEDIA_CHANNEL];
  uint16_t local_rtcp_port_[MAX_MEDIA_CHANNEL];
  SOCKET rtpfd_[MAX_MEDIA_CHANNEL];
  SOCKET rtcpfd_[MAX_MEDIA_CHANNEL];
  // Read Channels backing the UDP RTCP sockets; empty for TCP/multicast
  // transports where no separate fd exists.
  streamsight::net::ChannelPtr rtcp_channels_[MAX_MEDIA_CHANNEL];

  struct sockaddr_in peer_addr_;
  struct sockaddr_in peer_rtp_addr_[MAX_MEDIA_CHANNEL];
  struct sockaddr_in peer_rtcp_sddr_[MAX_MEDIA_CHANNEL];
  MediaChannelInfo media_channel_info_[MAX_MEDIA_CHANNEL];
  // Written by OnRtcpPacket() and read by GetRtcpStats() on the event-loop
  // thread; not synchronized because both run on that single thread.
  RtcpStats rtcp_stats_[MAX_MEDIA_CHANNEL];

  streamsight::net::TimerId rtcp_timer_id_ = 0;
  streamsight::net::TimerId stats_timer_id_ = 0;

  // Scheduler owning the timers, cached at timer start. During
  // ~RtspConnection the weak_ptr can no longer be locked, so timer removal
  // must not depend on rtsp_connection_.
  streamsight::net::TaskScheduler* scheduler_ = nullptr;

  // Full per-session metric prefix ("<sid>.client.<ip>_<port>.") built when
  // the stats timer starts. Cached so teardown/destruction can drop the
  // gauges even after rtsp_connection_ has expired.
  std::string stats_prefix_;

  // Rate-sampling baselines and frame counters, per media channel.
  uint64_t last_octets_[MAX_MEDIA_CHANNEL] = {0};
  uint64_t last_packets_[MAX_MEDIA_CHANNEL] = {0};
  uint64_t last_frames_[MAX_MEDIA_CHANNEL] = {0};
  uint64_t frame_count_[MAX_MEDIA_CHANNEL] = {0};
  int high_watermark_ticks_ = 0;
};

}  // namespace streamsight::rtsp

#endif
