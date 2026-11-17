

#ifndef STREAMSIGHT_RTSP_CONNECTION_H
#define STREAMSIGHT_RTSP_CONNECTION_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <vector>

#include "DigestAuthentication.h"
#include "RtpConnection.h"
#include "RtspEvents.h"
#include "RtspMessage.h"
#include "net/EventLoop.h"
#include "net/TcpConnection.h"
#include "rtsp.h"

namespace streamsight::rtsp {

class RtspServer;
class MediaSession;

class RtspConnection : public streamsight::net::TcpConnection {
 public:
  using CloseCallback = std::function<void(SOCKET sockfd)>;

  enum ConnectionMode {
    RTSP_SERVER,
    RTSP_PUSHER,
    // RTSP_CLIENT,
  };

  enum ConnectionState { START_CONNECT, START_PLAY, START_PUSH };

  RtspConnection() = delete;
  RtspConnection(std::shared_ptr<Rtsp> rtsp_server,
                 streamsight::net::TaskScheduler* task_scheduler,
                 SOCKET sockfd);
  virtual ~RtspConnection();

  MediaSessionId GetMediaSessionId() { return session_id_; }

  streamsight::net::TaskScheduler* GetTaskScheduler() const {
    return task_scheduler_;
  }

  // Record activity (any RTSP request or RTCP packet) for the idle reaper.
  void KeepAlive();

  // Millisecond clock used by the idle reaper. Public so the reaper can
  // sample the same clock without duplicating time logic.
  static int64_t NowMs();

  // True when this connection has been silent for at least |timeout_ms|.
  // Applies to handshake (non-PLAY) connections too; multicast connections
  // and already-closed connections are never reaped. |timeout_ms| == 0
  // disables reaping.
  bool ShouldReap(int64_t now_ms, uint32_t timeout_ms) const;

  // Pure timeout arithmetic, shared by ShouldReap() and unit tests.
  static bool ShouldReapAt(int64_t now_ms, int64_t last_ms, uint32_t timeout_ms,
                           bool is_multicast, bool is_closed);

  int GetId() const { return task_scheduler_->GetId(); }

  bool IsPlay() const { return conn_state_ == START_PLAY; }

  bool IsRecord() const { return conn_state_ == START_PUSH; }

 private:
  friend class RtpConnection;
  friend class MediaSession;
  friend class RtspServer;
  friend class RtspPusher;

  bool OnRead(streamsight::net::BufferReader& buffer);
  void OnClose();
  void HandleRtcp(SOCKET sockfd, MediaChannelId channel_id);
  void HandleRtcp(streamsight::net::BufferReader& buffer);
  bool HandleRtspRequest(streamsight::net::BufferReader& buffer);
  bool HandleRtspResponse(streamsight::net::BufferReader& buffer);

  void SendRtspMessage(std::shared_ptr<char> buf, uint32_t size);

  void HandleCmdOption();
  void HandleCmdDescribe();
  void HandleCmdSetup();
  void HandleCmdPlay();
  void HandleCmdTeardown();
  void HandleCmdGetParamter();
  bool HandleAuthentication();

  // Publish an admission-rejection event (when a concrete RtspServer is
  // available), count it, and answer the DESCRIBE with 503 Service
  // Unavailable. Shared by both rejection paths.
  void RejectDescribe(const AdmissionRejectedEvent& event);

  void SendOptions(ConnectionMode mode = RTSP_SERVER);
  void SendDescribe();
  void SendAnnounce();
  void SendSetup();
  void HandleRecord();

  // Last activity timestamp (steady_clock milliseconds), read by the reaper
  // from another scheduler.
  std::atomic<int64_t> last_keepalive_ms_{0};
  std::weak_ptr<Rtsp> rtsp_;
  streamsight::net::TaskScheduler* task_scheduler_ = nullptr;

  ConnectionMode conn_mode_ = RTSP_SERVER;
  ConnectionState conn_state_ = START_CONNECT;
  MediaSessionId session_id_ = 0;

  bool has_auth_ = true;
  std::string _nonce;
  std::unique_ptr<DigestAuthentication> auth_info_;

  std::shared_ptr<streamsight::net::Channel> rtp_channel_;
  std::shared_ptr<streamsight::net::Channel> rtcp_channels_[MAX_MEDIA_CHANNEL];
  std::unique_ptr<RtspRequest> rtsp_request_;
  std::unique_ptr<RtspResponse> rtsp_response_;
  std::shared_ptr<RtpConnection> rtp_conn_;
};

}  // namespace streamsight::rtsp

#endif
