#include "RtspServer.h"

#include <algorithm>

#include "MediaSession.h"
#include "RtspConnection.h"
#include "net/Logger.h"
#include "net/SocketUtil.h"
#include "observe/MetricsRegistry.h"

using namespace streamsight::rtsp;
using namespace streamsight::net;
using namespace std;

namespace {

constexpr char kOutputKbpsSuffix[] = ".output_kbps";
constexpr size_t kOutputKbpsSuffixLen = sizeof(kOutputKbpsSuffix) - 1;

}  // namespace

RtspServer::RtspServer(EventLoop* loop) : TcpServer(loop) {}

RtspServer::~RtspServer() {
  // TcpServer's destructor calls the non-virtual Stop(), so the reaper must
  // be removed here explicitly as well.
  if (reaper_timer_id_ != 0 && event_loop_ != nullptr) {
    event_loop_->RemoveTimer(reaper_timer_id_);
    reaper_timer_id_ = 0;
  }
}

bool RtspServer::AdmitClient(uint32_t current_clients, uint32_t max_clients,
                             uint32_t total_kbps, uint32_t max_total_kbps) {
  if (max_clients > 0 && current_clients >= max_clients) {
    return false;
  }
  if (max_total_kbps > 0 && total_kbps >= max_total_kbps) {
    return false;
  }
  return true;
}

uint32_t RtspServer::GetTotalOutputKbps() {
  const auto snap =
      streamsight::observe::MetricsRegistry::Instance().Snapshot("session.");
  uint64_t total = 0;
  for (const auto& kv : snap) {
    if (kv.first.size() > kOutputKbpsSuffixLen &&
        kv.first.compare(kv.first.size() - kOutputKbpsSuffixLen,
                         kOutputKbpsSuffixLen, kOutputKbpsSuffix) == 0) {
      total += static_cast<uint64_t>(kv.second);
    }
  }
  const uint64_t kMax = static_cast<uint64_t>(UINT32_MAX);
  return static_cast<uint32_t>(total > kMax ? kMax : total);
}

void RtspServer::RecordAdmissionRejection(const AdmissionRejectedEvent& event) {
  streamsight::observe::MetricsRegistry::Instance().IncCounter("admission",
                                                               "rejections");
  admission_event_bus_.Publish(event);
}

bool RtspServer::Start(std::string ip, uint16_t port) {
  if (!TcpServer::Start(ip, port)) {
    return false;
  }

  if (session_timeout_sec_ > 0) {
    const uint32_t interval_ms = min(session_timeout_sec_ * 1000 / 2, 10000u);
    reaper_timer_id_ = event_loop_->AddTimer(
        [this]() -> bool { return this->OnReapTick(); }, interval_ms);
  }

  return true;
}

void RtspServer::Stop() {
  if (reaper_timer_id_ != 0) {
    event_loop_->RemoveTimer(reaper_timer_id_);
    reaper_timer_id_ = 0;
  }
  TcpServer::Stop();
}

bool RtspServer::OnReapTick() {
  const uint32_t timeout_ms = session_timeout_sec_ * 1000u;
  for (auto& tcp_conn : SnapshotConnections()) {
    if (dynamic_cast<RtspConnection*>(tcp_conn.get()) == nullptr) {
      continue;
    }

    // Connection state must only be touched on its own scheduler, so post
    // the idle check there. Capturing the shared_ptr also keeps the
    // connection alive until the check runs.
    auto* sched = tcp_conn->GetTaskScheduler();
    if (sched == nullptr) {
      continue;
    }
    sched->AddTriggerEvent([tcp_conn, timeout_ms]() {
      auto* conn = static_cast<RtspConnection*>(tcp_conn.get());
      if (conn->ShouldReap(RtspConnection::NowMs(), timeout_ms)) {
        // OnClose() removes the client from MediaSession.
        conn->Disconnect();
      }
    });
  }
  return true;  // keep repeating
}

std::shared_ptr<RtspServer> RtspServer::Create(
    streamsight::net::EventLoop* loop) {
  std::shared_ptr<RtspServer> server(new RtspServer(loop));
  return server;
}

MediaSessionId RtspServer::AddSession(MediaSession* session) {
  std::lock_guard<std::mutex> locker(mutex_);

  if (rtsp_suffix_map_.find(session->GetRtspUrlSuffix()) !=
      rtsp_suffix_map_.end()) {
    return 0;
  }

  std::shared_ptr<MediaSession> media_session(session);
  MediaSessionId sessionId = media_session->GetMediaSessionId();
  rtsp_suffix_map_.emplace(std::move(media_session->GetRtspUrlSuffix()),
                           sessionId);
  media_sessions_.emplace(sessionId, std::move(media_session));

  return sessionId;
}

void RtspServer::RemoveSession(MediaSessionId sessionId) {
  std::lock_guard<std::mutex> locker(mutex_);

  auto iter = media_sessions_.find(sessionId);
  if (iter != media_sessions_.end()) {
    rtsp_suffix_map_.erase(iter->second->GetRtspUrlSuffix());
    media_sessions_.erase(sessionId);
  }
}

MediaSession::Ptr RtspServer::LookMediaSession(const std::string& suffix) {
  std::lock_guard<std::mutex> locker(mutex_);

  auto iter = rtsp_suffix_map_.find(suffix);
  if (iter != rtsp_suffix_map_.end()) {
    MediaSessionId id = iter->second;
    return media_sessions_[id];
  }

  return nullptr;
}

MediaSession::Ptr RtspServer::LookMediaSession(MediaSessionId session_Id) {
  std::lock_guard<std::mutex> locker(mutex_);

  auto iter = media_sessions_.find(session_Id);
  if (iter != media_sessions_.end()) {
    return iter->second;
  }

  return nullptr;
}

bool RtspServer::PushFrame(MediaSessionId session_id, MediaChannelId channel_id,
                           AVFrame frame) {
  std::shared_ptr<MediaSession> sessionPtr = nullptr;

  {
    std::lock_guard<std::mutex> locker(mutex_);
    auto iter = media_sessions_.find(session_id);
    if (iter != media_sessions_.end()) {
      sessionPtr = iter->second;
    } else {
      return false;
    }
  }

  if (sessionPtr != nullptr && sessionPtr->GetNumClient() != 0) {
    return sessionPtr->HandleFrame(channel_id, frame);
  }

  return false;
}

TcpConnection::Ptr RtspServer::OnConnect(SOCKET sockfd) {
  return std::make_shared<RtspConnection>(
      shared_from_this(), event_loop_->GetTaskScheduler().get(), sockfd);
}
