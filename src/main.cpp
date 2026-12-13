// main.cpp
// StreamSight entry point: single-process streaming server.
// Wires the FFmpeg C API pipeline (decode → AI/effects → encode) to the
// RTSP server and the HTTP API, then blocks until SIGINT/SIGTERM or the
// session ends.
//
// Build: make streamsight
// Run:   ./bin/streamsight --input test.h264 --port 8554
//        ./bin/streamsight --input test.h264 --rtmp rtmp://localhost/live/test
//        --port 8554
//        ./bin/streamsight --input /dev/video0 --source camera --port 8554

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#include "api/StreamApiServer.h"
#include "ffmpeg/StreamServer.h"
#include "ffmpeg/StreamSession.h"
#include "net/Logger.h"

extern "C" {
#include <libavutil/samplefmt.h>
}

static std::atomic<bool> g_stop{false};
static void OnSignal(int) {
  g_stop = true;
}

static std::map<std::string, std::string> ParseArgs(int argc, char** argv) {
  std::map<std::string, std::string> args;
  args["source"] = "file";
  args["input"] = "test.h264";
  args["width"] = "640";
  args["height"] = "480";
  args["fps"] = "25";
  args["port"] = "8554";
  args["http-port"] = "8080";
  args["bitrate"] = "2000000";
  args["suffix"] = "live";
  args["detect-model"] = "./models/face_detection.onnx";
  args["recog-model"] = "./models/face_recognition.onnx";
  args["db"] = "faces.json";
  args["log"] = "events.jsonl";
  args["analyze-fps"] = "5";
  args["no-ai"] = "0";
  args["rtmp"] = "";
  args["threads"] = "2";
  args["pipeline-mode"] = "serial";
  args["ringbuf-size"] = "4";
  args["max-frame-age-ms"] = "500";
  args["time-window-ms"] = "0";
  args["eventloop-threads"] = "2";
  args["enable-audio"] = "1";
  args["pace-fps"] = "-1";         // -1 = auto (pace file sources at --fps)
  args["session-timeout"] = "60";  // seconds; 0 disables idle-session reaping
  args["max-clients-per-session"] = "4";
  args["max-total-kbps"] = "0";  // 0 = unlimited
  args["log-file"] = "";         // empty = stderr only

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--no-ai") {
      args["no-ai"] = "1";
      continue;
    }
    if (a == "--no-audio") {
      args["enable-audio"] = "0";
      continue;
    }
    if (a.substr(0, 2) == "--" && i + 1 < argc) {
      args[a.substr(2)] = argv[++i];
    }
  }
  return args;
}

int main(int argc, char** argv) {
  signal(SIGINT, OnSignal);
  signal(SIGTERM, OnSignal);

  auto args = ParseArgs(argc, argv);

  const std::string log_file = args["log-file"];
  streamsight::net::Logger::Instance().Init(
      log_file.empty() ? nullptr : log_file.c_str());

  std::cout << "[Main] StreamSight Phase 2 — StreamSession + StreamApiServer"
            << std::endl;

  // ── Build StreamSession config from CLI args ──────────────
  streamsight::ffmpeg::StreamSessionConfig cfg;
  cfg.input_url = (args["source"] == "camera") ? ("/dev/video" + args["input"])
                                               : args["input"];
  cfg.width = std::stoi(args["width"]);
  cfg.height = std::stoi(args["height"]);
  cfg.fps = std::stoi(args["fps"]);
  int rtsp_port = std::stoi(args["port"]);
  cfg.http_port = std::stoi(args["http-port"]);
  cfg.bitrate = std::stoi(args["bitrate"]);
  cfg.enc_threads = std::stoi(args["threads"]);
  cfg.enable_ai = (args["no-ai"] != "1");
  cfg.analyze_fps = std::stoi(args["analyze-fps"]);
  cfg.rtmp_url = args["rtmp"];
  cfg.rtsp_suffix = args["suffix"];
  cfg.pipeline_mode = args["pipeline-mode"];
  cfg.ringbuf_size = std::stoi(args["ringbuf-size"]);
  cfg.max_frame_age_ms = std::stoi(args["max-frame-age-ms"]);
  cfg.time_window_ms = std::stoi(args["time-window-ms"]);
  cfg.enable_audio = (args["enable-audio"] != "0");

  // Real-time pacing for file sources. Network/camera inputs are already
  // real-time, so auto leaves them unpaced. An explicit --pace-fps >= 0 wins.
  const std::string& in_url = args["input"];
  bool network_source =
      in_url.rfind("rtsp://", 0) == 0 || in_url.rfind("rtmp://", 0) == 0 ||
      in_url.rfind("http://", 0) == 0 || in_url.rfind("https://", 0) == 0;
  int pace_fps = std::stoi(args["pace-fps"]);
  if (pace_fps < 0) {
    pace_fps = (args["source"] == "camera" || network_source) ? 0 : cfg.fps;
  }
  cfg.pace_fps = pace_fps;

  // Pass AI model paths via effects_json
  if (cfg.enable_ai) {
    std::ostringstream json;
    json << "{"
         << "\"detect_model\":\"" << args["detect-model"] << "\","
         << "\"recog_model\":\"" << args["recog-model"] << "\","
         << "\"face_db_path\":\"" << args["db"] << "\","
         << "\"event_log_path\":\"" << args["log"] << "\","
         << "\"analyze_fps\":" << cfg.analyze_fps << "}";
    cfg.effects_json = json.str();
  }

  // ── Process-level shared RTSP server (one EventLoop, streams share its
  // threads) ──
  streamsight::ffmpeg::StreamServer server;
  server.SetSessionTimeoutSec(
      static_cast<uint32_t>(std::stoul(args["session-timeout"])));
  server.SetMaxClientsPerSession(
      static_cast<uint32_t>(std::stoul(args["max-clients-per-session"])));
  server.SetMaxTotalKbps(
      static_cast<uint32_t>(std::stoul(args["max-total-kbps"])));
  if (!server.Start("0.0.0.0", rtsp_port)) {
    std::cerr << "[Main] StreamServer bind failed on port " << rtsp_port
              << std::endl;
    return 1;
  }

  // ── Create and start session ─────────────────────────────
  auto session = std::make_shared<streamsight::ffmpeg::StreamSession>(cfg);
  if (!session->Start(&server)) {
    std::cerr << "[Main] StreamSession start failed" << std::endl;
    return 1;
  }

  std::cout << "[Main] RTSP: rtsp://localhost:" << server.Port() << "/"
            << cfg.rtsp_suffix << std::endl;
  if (!cfg.rtmp_url.empty()) {
    std::cout << "[Main] RTMP: " << cfg.rtmp_url << std::endl;
  }

  // ── HTTP API server (merged — result/event routes + v1 sessions) ──
  // The legacy /api/faces routes need a stable database/recognizer instance.
  // Plugins are now owned by the retire-able DAG plan, so caching their raw
  // pointers here would dangle after a hot update. Pass nullptr: the routes
  // return 503 instead of risking use-after-free.
  streamsight::api::StreamApiServer api_server(cfg.http_port, nullptr, nullptr,
                                               1000, &server);
  std::string session_id = api_server.RegisterSession(session);
  api_server.Start();

  // Subscribe to session EventBus to feed legacy /api/current and /api/events
  auto bus_handle = session->GetEventBus().Subscribe(
      [&api_server](const streamsight::ffmpeg::FrameProcessedEvent& e) {
        streamsight::ai::AnalysisResult r;
        r.frame_id = static_cast<int>(e.frame_id);
        r.timestamp_ms = e.timestamp_ms;
        api_server.UpdateResult(r);
        api_server.AddEvent(r);
      });

  std::cout << "[Main] HTTP API: http://localhost:" << cfg.http_port
            << std::endl;
  std::cout << "[Main] Session ID: " << session_id << std::endl;
  std::cout << "[Main] Running. Ctrl+C to stop." << std::endl;

  // ── Wait for stop signal or session end ─────────────────
  while (!g_stop && session->IsRunning()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }

  // ── Cleanup ──────────────────────────────────────────────
  session->GetEventBus().Unsubscribe(bus_handle);
  api_server.Stop();
  session->Stop();
  server.Stop();

  streamsight::net::Logger::Instance().Exit();

  std::cout << "[Main] Done." << std::endl;
  return 0;
}