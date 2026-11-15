#ifndef STREAMSIGHT_RTSP_RTSP_SERVER_H
#define STREAMSIGHT_RTSP_RTSP_SERVER_H

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "net/TcpServer.h"
#include "net/Timer.h"
#include "rtsp.h"

namespace streamsight::rtsp {

class RtspConnection;

class RtspServer : public Rtsp, public streamsight::net::TcpServer {
 public:
  static std::shared_ptr<RtspServer> Create(streamsight::net::EventLoop* loop);
  ~RtspServer();

  MediaSessionId AddSession(MediaSession* session);
  void RemoveSession(MediaSessionId sessionId);

  bool PushFrame(MediaSessionId sessionId, MediaChannelId channelId,
                 AVFrame frame);

  // Enable the idle-connection reaper. 0 disables it. Call before Start().
  void SetSessionTimeoutSec(uint32_t sec) { session_timeout_sec_ = sec; }

  // Admission-control limits. Call before serving clients.
  void SetMaxClientsPerSession(uint32_t n) { max_clients_per_session_ = n; }
  void SetMaxTotalKbps(uint32_t kbps) { max_total_kbps_ = kbps; }
  uint32_t max_clients_per_session() const { return max_clients_per_session_; }
  uint32_t max_total_kbps() const { return max_total_kbps_; }

  // Pure admission decision: reject when the per-session client cap is
  // reached or total output bandwidth is at/over the cap (0 = unlimited).
  static bool AdmitClient(uint32_t current_clients, uint32_t max_clients,
                          uint32_t total_kbps, uint32_t max_total_kbps);

  // Sum of every live client's output_kbps gauge. Each client's sending
  // cost approximates its stream's output bitrate, so the total is the sum
  // over per-client gauges.
  uint32_t GetTotalOutputKbps();

  // Pure decision helper for the alive-reaper two-phase protocol. Kept free
  // of socket side effects so it is unit-testable.
  struct ReaperDecision {
    bool arm;   // true: reset the alive counter and mark armed
    bool kick;  // true: tear the connection down
  };
  static ReaperDecision EvaluateReap(bool armed, bool alive, bool in_session);

  bool Start(std::string ip, uint16_t port) override;
  void Stop() override;

 private:
  friend class RtspConnection;

  RtspServer(streamsight::net::EventLoop* loop);
  MediaSession::Ptr LookMediaSession(const std::string& suffix);
  MediaSession::Ptr LookMediaSession(MediaSessionId session_id);
  virtual streamsight::net::TcpConnection::Ptr OnConnect(SOCKET sockfd);
  bool OnReapTick();

  std::mutex mutex_;
  std::unordered_map<MediaSessionId, std::shared_ptr<MediaSession>>
      media_sessions_;
  std::unordered_map<std::string, MediaSessionId> rtsp_suffix_map_;

  // Reaper state, only touched from the scheduler-0 timer thread.
  uint32_t session_timeout_sec_ = 60;
  uint32_t max_clients_per_session_ = 4;
  uint32_t max_total_kbps_ = 0;  // 0 = unlimited
  streamsight::net::TimerId reaper_timer_id_ = 0;
  std::unordered_set<SOCKET> armed_;
};

}  // namespace streamsight::rtsp

#endif
