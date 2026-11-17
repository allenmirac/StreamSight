#include "RtspConnection.h"

#include <chrono>

#include "MediaSession.h"
#include "MediaSource.h"
#include "RtcpMessage.h"
#include "RtspServer.h"
#include "net/Logger.h"
#include "net/SocketUtil.h"
#include "observe/MetricsRegistry.h"

#define USER_AGENT "-_-"
#define RTSP_DEBUG 0
#define MAX_RTSP_MESSAGE_SIZE 2048

using namespace streamsight::rtsp;
using namespace streamsight::net;
using namespace std;

RtspConnection::RtspConnection(std::shared_ptr<Rtsp> rtsp,
                               TaskScheduler* task_scheduler, SOCKET sockfd)
    : TcpConnection(task_scheduler, sockfd),
      rtsp_(rtsp),
      task_scheduler_(task_scheduler),
      rtp_channel_(new Channel(sockfd)),
      rtsp_request_(new RtspRequest),
      rtsp_response_(new RtspResponse) {
  this->SetReadCallback([this](std::shared_ptr<TcpConnection> conn,
                               streamsight::net::BufferReader& buffer) {
    return this->OnRead(buffer);
  });

  this->SetCloseCallback(
      [this](std::shared_ptr<TcpConnection> conn) { this->OnClose(); });

  last_keepalive_ms_.store(NowMs());

  rtp_channel_->SetReadCallback([this]() { this->HandleRead(); });
  rtp_channel_->SetWriteCallback([this]() { this->HandleWrite(); });
  rtp_channel_->SetCloseCallback([this]() { this->HandleClose(); });
  rtp_channel_->SetErrorCallback([this]() { this->HandleError(); });

  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
    rtcp_channels_[chn] = nullptr;
  }

  has_auth_ = true;
  if (rtsp->has_auth_info_) {
    has_auth_ = false;
    auth_info_.reset(new DigestAuthentication(rtsp->realm_, rtsp->username_,
                                              rtsp->password_));
  }
}

RtspConnection::~RtspConnection() {}

int64_t RtspConnection::NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void RtspConnection::KeepAlive() {
  last_keepalive_ms_.store(NowMs());
}

bool RtspConnection::ShouldReapAt(int64_t now_ms, int64_t last_ms,
                                  uint32_t timeout_ms, bool is_multicast,
                                  bool is_closed) {
  if (timeout_ms == 0) {
    return false;
  }
  if (is_multicast || is_closed) {
    return false;
  }
  return now_ms - last_ms >= static_cast<int64_t>(timeout_ms);
}

bool RtspConnection::ShouldReap(int64_t now_ms, uint32_t timeout_ms) const {
  return ShouldReapAt(now_ms, last_keepalive_ms_.load(), timeout_ms,
                      rtp_conn_ != nullptr && rtp_conn_->IsMulticast(),
                      IsClosed());
}

bool RtspConnection::OnRead(BufferReader& buffer) {
  KeepAlive();

  int size = buffer.ReadableBytes();
  if (size <= 0) {
    return false;  // close
  }

  if (conn_mode_ == RTSP_SERVER) {
    if (!HandleRtspRequest(buffer)) {
      return false;
    }
  } else if (conn_mode_ == RTSP_PUSHER) {
    if (!HandleRtspResponse(buffer)) {
      return false;
    }
  }

  if (buffer.ReadableBytes() > MAX_RTSP_MESSAGE_SIZE) {
    buffer.RetrieveAll();
  }

  return true;
}

void RtspConnection::OnClose() {
  if (session_id_ != 0) {
    auto rtsp = rtsp_.lock();
    if (rtsp) {
      MediaSession::Ptr media_session = rtsp->LookMediaSession(session_id_);
      if (media_session) {
        media_session->RemoveClient(this->GetSocket());
      }
    }
  }

  for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
    if (rtcp_channels_[chn] && !rtcp_channels_[chn]->IsNoneEvent()) {
      task_scheduler_->RemoveChannel(rtcp_channels_[chn]);
    }
  }
}

bool RtspConnection::HandleRtspRequest(BufferReader& buffer) {
#if RTSP_DEBUG
  string str(buffer.Peek(), buffer.ReadableBytes());
  if (str.find("rtsp") != string::npos || str.find("RTSP") != string::npos) {
    std::cout << str << std::endl;
  }
#endif

  if (rtsp_request_->ParseRequest(&buffer)) {
    RtspRequest::Method method = rtsp_request_->GetMethod();
    if (method == RtspRequest::RTCP) {
      HandleRtcp(buffer);
      return true;
    } else if (!rtsp_request_->GotAll()) {
      return true;
    }

    switch (method) {
    case RtspRequest::OPTIONS:
      HandleCmdOption();
      break;
    case RtspRequest::DESCRIBE:
      HandleCmdDescribe();
      break;
    case RtspRequest::SETUP:
      HandleCmdSetup();
      break;
    case RtspRequest::PLAY:
      HandleCmdPlay();
      break;
    case RtspRequest::TEARDOWN:
      HandleCmdTeardown();
      break;
    case RtspRequest::GET_PARAMETER:
      HandleCmdGetParamter();
      break;
    default:
      break;
    }

    if (rtsp_request_->GotAll()) {
      rtsp_request_->Reset();
    }
  } else {
    return false;
  }

  return true;
}

bool RtspConnection::HandleRtspResponse(BufferReader& buffer) {
#if RTSP_DEBUG
  string str(buffer.Peek(), buffer.ReadableBytes());
  if (str.find("rtsp") != string::npos || str.find("RTSP") != string::npos) {
    cout << str << endl;
  }
#endif

  if (rtsp_response_->ParseResponse(&buffer)) {
    RtspResponse::Method method = rtsp_response_->GetMethod();
    switch (method) {
    case RtspResponse::OPTIONS:
      if (conn_mode_ == RTSP_PUSHER) {
        SendAnnounce();
      }
      break;
    case RtspResponse::ANNOUNCE:
    case RtspResponse::DESCRIBE:
      SendSetup();
      break;
    case RtspResponse::SETUP:
      SendSetup();
      break;
    case RtspResponse::RECORD:
      HandleRecord();
      break;
    default:
      break;
    }
  } else {
    return false;
  }

  return true;
}

void RtspConnection::SendRtspMessage(std::shared_ptr<char> buf, uint32_t size) {
#if RTSP_DEBUG
  cout << buf.get() << endl;
#endif

  this->Send(buf, size);
  return;
}

void RtspConnection::HandleRtcp(BufferReader& buffer) {
  // TCP interleaved RTCP: $ + channel + length + RTCP compound packet
  if (buffer.ReadableBytes() < 4) return;
  char* peek = buffer.Peek();
  if (peek[0] == '$') {
    const uint32_t pkt_size =
        (static_cast<uint8_t>(peek[2]) << 8) | static_cast<uint8_t>(peek[3]);
    if (pkt_size + 4 <= buffer.ReadableBytes()) {
      if (rtp_conn_ != nullptr) {
        MediaChannelId hint = channel_0;
        for (int c = 0; c < MAX_MEDIA_CHANNEL; ++c) {
          if (rtp_conn_->GetRtcpChannel(static_cast<MediaChannelId>(c)) ==
              static_cast<uint8_t>(peek[1])) {
            hint = static_cast<MediaChannelId>(c);
            break;
          }
        }
        if (IsRtcp(reinterpret_cast<const uint8_t*>(peek) + 4, pkt_size)) {
          rtp_conn_->OnRtcpPacket(
              hint, reinterpret_cast<const uint8_t*>(peek) + 4, pkt_size);
        }
      }
      buffer.Retrieve(pkt_size + 4);
      KeepAlive();
    }
  }
}

void RtspConnection::HandleRtcp(SOCKET sockfd, MediaChannelId channel_id) {
  uint8_t buf[1500];
  const ssize_t n = recv(sockfd, buf, sizeof(buf), 0);
  if (n > 0) {
    KeepAlive();
    if (rtp_conn_ != nullptr && IsRtcp(buf, static_cast<size_t>(n))) {
      rtp_conn_->OnRtcpPacket(channel_id, buf, static_cast<size_t>(n));
    }
  }
}

void RtspConnection::HandleCmdOption() {
  std::shared_ptr<char> res(new char[2048], std::default_delete<char[]>());
  int size = rtsp_request_->BuildOptionRes(res.get(), 2048);
  this->SendRtspMessage(res, size);
}

void RtspConnection::HandleCmdDescribe() {
  if (auth_info_ != nullptr && !HandleAuthentication()) {
    return;
  }

  if (rtp_conn_ == nullptr) {
    rtp_conn_.reset(new RtpConnection(shared_from_this()));
  }

  int size = 0;
  std::shared_ptr<char> res(new char[4096], std::default_delete<char[]>());
  MediaSession::Ptr media_session = nullptr;

  auto rtsp = rtsp_.lock();
  if (rtsp) {
    media_session = rtsp->LookMediaSession(rtsp_request_->GetRtspUrlSuffix());
  }

  if (!rtsp || !media_session) {
    size = rtsp_request_->BuildNotFoundRes(res.get(), 4096);
  } else {
    // Admission control: client-count and total-bandwidth gates. If the
    // server type is unexpected we cannot enforce the limits, so fail
    // closed instead of admitting an unbounded client.
    auto rtsp_server = std::dynamic_pointer_cast<RtspServer>(rtsp);
    if (!rtsp_server) {
      AdmissionRejectedEvent event;
      event.session_id = media_session->GetMediaSessionId();
      event.client = this->GetIp() + "_" + std::to_string(this->GetPort());
      event.reason = "server_type";
      event.current_clients = media_session->GetNumClient();
      RejectDescribe(event);
      return;
    }
    const uint32_t cur_clients = media_session->GetNumClient();
    // Avoid snapshotting the whole registry when bandwidth is unlimited.
    const uint32_t total_kbps = rtsp_server->max_total_kbps() > 0
                                    ? rtsp_server->GetTotalOutputKbps()
                                    : 0;
    if (!RtspServer::AdmitClient(cur_clients,
                                 rtsp_server->max_clients_per_session(),
                                 total_kbps, rtsp_server->max_total_kbps())) {
      AdmissionRejectedEvent event;
      event.session_id = media_session->GetMediaSessionId();
      event.client = this->GetIp() + "_" + std::to_string(this->GetPort());
      event.reason = (rtsp_server->max_clients_per_session() > 0 &&
                      cur_clients >= rtsp_server->max_clients_per_session())
                         ? "client_limit"
                         : "bandwidth";
      event.current_clients = cur_clients;
      event.max_clients = rtsp_server->max_clients_per_session();
      event.total_kbps = total_kbps;
      event.max_total_kbps = rtsp_server->max_total_kbps();
      LOG_INFO("rtsp describe rejected: clients=%u/%u kbps=%u/%u", cur_clients,
               rtsp_server->max_clients_per_session(), total_kbps,
               rtsp_server->max_total_kbps());
      RejectDescribe(event);
      return;
    }

    session_id_ = media_session->GetMediaSessionId();
    media_session->AddClient(this->GetSocket(), rtp_conn_);

    for (int chn = 0; chn < MAX_MEDIA_CHANNEL; chn++) {
      MediaSource* source = media_session->GetMediaSource((MediaChannelId)chn);
      if (source != nullptr) {
        rtp_conn_->SetClockRate((MediaChannelId)chn, source->GetClockRate());
        rtp_conn_->SetPayloadType((MediaChannelId)chn,
                                  source->GetPayloadType());
      }
    }

    std::string sdp = media_session->GetSdpMessage(
        SocketUtil::GetSocketIp(this->GetSocket()), rtsp->GetVersion());
    if (sdp == "") {
      size = rtsp_request_->BuildServerErrorRes(res.get(), 4096);
    } else {
      size = rtsp_request_->BuildDescribeRes(res.get(), 4096, sdp.c_str());
    }
  }

  SendRtspMessage(res, size);
  return;
}

void RtspConnection::RejectDescribe(const AdmissionRejectedEvent& event) {
  auto rtsp = rtsp_.lock();
  auto rtsp_server = std::dynamic_pointer_cast<RtspServer>(rtsp);
  if (rtsp_server) {
    rtsp_server->RecordAdmissionRejection(event);
  } else {
    // Fail-closed path: no concrete RtspServer to publish through, but the
    // rejection still has to be counted exactly once.
    streamsight::observe::MetricsRegistry::Instance().IncCounter("admission",
                                                                 "rejections");
  }

  std::shared_ptr<char> res(new char[4096], std::default_delete<char[]>());
  int size = rtsp_request_->BuildServiceUnavailableRes(res.get(), 4096);
  SendRtspMessage(res, size);
}

void RtspConnection::HandleCmdSetup() {
  if (auth_info_ != nullptr && !HandleAuthentication()) {
    return;
  }

  int size = 0;
  std::shared_ptr<char> res(new char[4096], std::default_delete<char[]>());
  MediaChannelId channel_id = rtsp_request_->GetChannelId();
  MediaSession::Ptr media_session = nullptr;

  auto rtsp = rtsp_.lock();
  if (rtsp) {
    media_session = rtsp->LookMediaSession(session_id_);
  }

  if (!rtsp || !media_session) {
    goto server_error;
  }

  if (media_session->IsMulticast()) {
    std::string multicast_ip = media_session->GetMulticastIp();
    if (rtsp_request_->GetTransportMode() == RTP_OVER_MULTICAST) {
      uint16_t port = media_session->GetMulticastPort(channel_id);
      uint16_t session_id = rtp_conn_->GetRtpSessionId();
      if (!rtp_conn_->SetupRtpOverMulticast(channel_id, multicast_ip.c_str(),
                                            port)) {
        goto server_error;
      }

      size = rtsp_request_->BuildSetupMulticastRes(
          res.get(), 4096, multicast_ip.c_str(), port, session_id);
    } else {
      goto transport_unsupport;
    }
  } else {
    if (rtsp_request_->GetTransportMode() == RTP_OVER_TCP) {
      uint16_t rtp_channel = rtsp_request_->GetRtpChannel();
      uint16_t rtcp_channel = rtsp_request_->GetRtcpChannel();
      uint16_t session_id = rtp_conn_->GetRtpSessionId();

      rtp_conn_->SetupRtpOverTcp(channel_id, rtp_channel, rtcp_channel);
      size = rtsp_request_->BuildSetupTcpRes(res.get(), 4096, rtp_channel,
                                             rtcp_channel, session_id);
    } else if (rtsp_request_->GetTransportMode() == RTP_OVER_UDP) {
      uint16_t peer_rtp_port = rtsp_request_->GetRtpPort();
      uint16_t peer_rtcp_port = rtsp_request_->GetRtcpPort();
      uint16_t session_id = rtp_conn_->GetRtpSessionId();

      if (rtp_conn_->SetupRtpOverUdp(channel_id, peer_rtp_port,
                                     peer_rtcp_port)) {
        SOCKET rtcp_fd = rtp_conn_->GetRtcpSocket(channel_id);
        rtcp_channels_[channel_id].reset(new Channel(rtcp_fd));
        rtcp_channels_[channel_id]->SetReadCallback(
            [rtcp_fd, channel_id, this]() {
              this->HandleRtcp(rtcp_fd, channel_id);
            });
        rtcp_channels_[channel_id]->EnableReading();
        task_scheduler_->UpdateChannel(rtcp_channels_[channel_id]);
      } else {
        goto server_error;
      }

      uint16_t serRtpPort = rtp_conn_->GetRtpPort(channel_id);
      uint16_t serRtcpPort = rtp_conn_->GetRtcpPort(channel_id);
      size = rtsp_request_->BuildSetupUdpRes(res.get(), 4096, serRtpPort,
                                             serRtcpPort, session_id);
    } else {
      goto transport_unsupport;
    }
  }

  SendRtspMessage(res, size);
  return;

transport_unsupport:
  size = rtsp_request_->BuildUnsupportedRes(res.get(), 4096);
  SendRtspMessage(res, size);
  return;

server_error:
  size = rtsp_request_->BuildServerErrorRes(res.get(), 4096);
  SendRtspMessage(res, size);
  return;
}

void RtspConnection::HandleCmdPlay() {
  if (auth_info_ != nullptr) {
    if (!HandleAuthentication()) {
      return;
    }
  }

  if (rtp_conn_ == nullptr) {
    return;
  }

  // Snapshot the cache once, atomically, before PLAY resumes live sending.
  // Multicast and pusher connections do not replay.
  std::vector<CachedPacket> replay;
  if (!rtp_conn_->IsMulticast()) {
    auto rtsp = rtsp_.lock();
    MediaSession::Ptr media_session =
        rtsp ? rtsp->LookMediaSession(session_id_) : nullptr;
    if (media_session) {
      for (const CachedPacket& item : media_session->SnapshotGop()) {
        if (rtp_conn_->IsSetup(item.channel)) {
          replay.push_back(item);
        }
      }
    }
  }

  conn_state_ = START_PLAY;
  rtp_conn_->PlayWithReplay(replay);

  uint16_t session_id = rtp_conn_->GetRtpSessionId();
  std::shared_ptr<char> res(new char[2048], std::default_delete<char[]>());

  int size = rtsp_request_->BuildPlayRes(res.get(), 2048, nullptr, session_id);
  SendRtspMessage(res, size);
}

void RtspConnection::HandleCmdTeardown() {
  if (rtp_conn_ == nullptr) {
    return;
  }

  rtp_conn_->Teardown();

  uint16_t session_id = rtp_conn_->GetRtpSessionId();
  std::shared_ptr<char> res(new char[2048], std::default_delete<char[]>());
  int size = rtsp_request_->BuildTeardownRes(res.get(), 2048, session_id);
  SendRtspMessage(res, size);

  // HandleClose();
}

void RtspConnection::HandleCmdGetParamter() {
  if (rtp_conn_ == nullptr) {
    return;
  }

  uint16_t session_id = rtp_conn_->GetRtpSessionId();
  std::shared_ptr<char> res(new char[2048], std::default_delete<char[]>());
  int size = rtsp_request_->BuildGetParamterRes(res.get(), 2048, session_id);
  SendRtspMessage(res, size);
}

bool RtspConnection::HandleAuthentication() {
  if (auth_info_ != nullptr && !has_auth_) {
    std::string cmd = rtsp_request_->MethodToString[rtsp_request_->GetMethod()];
    std::string url = rtsp_request_->GetRtspUrl();

    if (_nonce.size() > 0 && (auth_info_->GetResponse(_nonce, cmd, url) ==
                              rtsp_request_->GetAuthResponse())) {
      _nonce.clear();
      has_auth_ = true;
    } else {
      std::shared_ptr<char> res(new char[4096], std::default_delete<char[]>());
      _nonce = auth_info_->GetNonce();
      int size = rtsp_request_->BuildUnauthorizedRes(
          res.get(), 4096, auth_info_->GetRealm().c_str(), _nonce.c_str());
      SendRtspMessage(res, size);
      return false;
    }
  }

  return true;
}

void RtspConnection::SendOptions(ConnectionMode mode) {
  if (rtp_conn_ == nullptr) {
    rtp_conn_.reset(new RtpConnection(shared_from_this()));
  }

  auto rtsp = rtsp_.lock();
  if (!rtsp) {
    HandleClose();
    return;
  }

  conn_mode_ = mode;
  rtsp_response_->SetUserAgent(USER_AGENT);
  rtsp_response_->SetRtspUrl(rtsp->GetRtspUrl().c_str());

  std::shared_ptr<char> req(new char[2048], std::default_delete<char[]>());
  int size = rtsp_response_->BuildOptionReq(req.get(), 2048);
  SendRtspMessage(req, size);
}

void RtspConnection::SendAnnounce() {
  MediaSession::Ptr media_session = nullptr;

  auto rtsp = rtsp_.lock();
  if (rtsp) {
    media_session = rtsp->LookMediaSession(1);
  }

  if (!rtsp || !media_session) {
    HandleClose();
    return;
  } else {
    session_id_ = media_session->GetMediaSessionId();
    media_session->AddClient(this->GetSocket(), rtp_conn_);

    for (int chn = 0; chn < 2; chn++) {
      MediaSource* source = media_session->GetMediaSource((MediaChannelId)chn);
      if (source != nullptr) {
        rtp_conn_->SetClockRate((MediaChannelId)chn, source->GetClockRate());
        rtp_conn_->SetPayloadType((MediaChannelId)chn,
                                  source->GetPayloadType());
      }
    }
  }

  std::string sdp = media_session->GetSdpMessage(
      SocketUtil::GetSocketIp(this->GetSocket()), rtsp->GetVersion());
  if (sdp == "") {
    HandleClose();
    return;
  }

  std::shared_ptr<char> req(new char[4096], std::default_delete<char[]>());
  int size = rtsp_response_->BuildAnnounceReq(req.get(), 4096, sdp.c_str());
  SendRtspMessage(req, size);
}

void RtspConnection::SendDescribe() {
  std::shared_ptr<char> req(new char[2048], std::default_delete<char[]>());
  int size = rtsp_response_->BuildDescribeReq(req.get(), 2048);
  SendRtspMessage(req, size);
}

void RtspConnection::SendSetup() {
  int size = 0;
  std::shared_ptr<char> buf(new char[2048], std::default_delete<char[]>());
  MediaSession::Ptr media_session = nullptr;

  auto rtsp = rtsp_.lock();
  if (rtsp) {
    media_session = rtsp->LookMediaSession(session_id_);
  }

  if (!rtsp || !media_session) {
    HandleClose();
    return;
  }

  if (media_session->GetMediaSource(channel_0) &&
      !rtp_conn_->IsSetup(channel_0)) {
    rtp_conn_->SetupRtpOverTcp(channel_0, 0, 1);
    size = rtsp_response_->BuildSetupTcpReq(buf.get(), 2048, channel_0);
  } else if (media_session->GetMediaSource(channel_1) &&
             !rtp_conn_->IsSetup(channel_1)) {
    rtp_conn_->SetupRtpOverTcp(channel_1, 2, 3);
    size = rtsp_response_->BuildSetupTcpReq(buf.get(), 2048, channel_1);
  } else {
    size = rtsp_response_->BuildRecordReq(buf.get(), 2048);
  }

  SendRtspMessage(buf, size);
}

void RtspConnection::HandleRecord() {
  conn_state_ = START_PUSH;
  rtp_conn_->Record();
}
