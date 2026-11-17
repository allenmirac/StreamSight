#ifndef STREAMSIGHT_RTSP_RTSP_EVENTS_H
#define STREAMSIGHT_RTSP_RTSP_EVENTS_H

#include <cstdint>
#include <string>

#include "rtsp.h"

namespace streamsight::rtsp {

// Emitted when admission control rejects an RTSP DESCRIBE request.
// `reason` is one of "client_limit", "bandwidth" or "server_type".
struct AdmissionRejectedEvent {
  MediaSessionId session_id = 0;
  std::string client;
  std::string reason;
  uint32_t current_clients = 0;
  uint32_t max_clients = 0;
  uint32_t total_kbps = 0;
  uint32_t max_total_kbps = 0;
};

}  // namespace streamsight::rtsp

#endif  // STREAMSIGHT_RTSP_RTSP_EVENTS_H
