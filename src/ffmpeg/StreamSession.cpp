// StreamSession.cpp
// Unified session abstraction implementation.

#include "StreamSession.h"

#include <chrono>
#include <iostream>
#include <sstream>

#include "../effect/EffectConfig.h"
#include "../effect/IEffectPlugin.h"
#include "../effect/dag/DagScheduler.h"
#include "../effect/dag/EffectWorkerPool.h"
#include "../net/EventLoop.h"
#include "../rtsp/AACSource.h"
#include "../rtsp/H264Source.h"
#include "../rtsp/MediaSession.h"
#include "../rtsp/RtspServer.h"
#include "FFmpegStreamer.h"
#include "FFmpegUtils.h"
#include "RtmpOutputAdapter.h"
#include "RtspOutputAdapter.h"
#include "StreamServer.h"

namespace streamsight::ffmpeg {

StreamSession::StreamSession(const StreamSessionConfig& cfg) : cfg_(cfg) {}

StreamSession::~StreamSession() {
  Stop();
}

bool StreamSession::Start(StreamServer* server) {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (running_) return true;
  if (stopped_) return false;  // single-use, no restart

  if (!server || !server->GetRtspServer()) {
    std::cerr << "[StreamSession] no shared StreamServer available"
              << std::endl;
    return false;
  }

  rtsp_server_ = server->GetRtspServer();
  event_loop_ = server->GetEventLoop();

  streamsight::rtsp::MediaSession* session =
      streamsight::rtsp::MediaSession::CreateNew(cfg_.rtsp_suffix);
  session->AddSource(streamsight::rtsp::channel_0,
                     streamsight::rtsp::H264Source::CreateNew(cfg_.fps));
  if (cfg_.enable_audio) {
    session->AddSource(streamsight::rtsp::channel_1,
                       streamsight::rtsp::AACSource::CreateNew(44100, 2, true));
  }
  session_id_ = rtsp_server_->AddSession(session);
  if (session_id_ == 0) {
    std::cerr << "[StreamSession] duplicate RTSP suffix: /" << cfg_.rtsp_suffix
              << std::endl;
    delete session;  // AddSession did not take ownership on duplicate
    rtsp_server_ = nullptr;
    event_loop_ = nullptr;
    return false;
  }

  // ── Client-aware pipeline gating: register lifecycle callbacks ─────
  session->AddNotifyConnectedCallback(
      [this](streamsight::rtsp::MediaSessionId, std::string, uint16_t) {
        OnClientConnected();
      });
  session->AddNotifyDisconnectedCallback(
      [this](streamsight::rtsp::MediaSessionId, std::string, uint16_t) {
        OnClientDisconnected();
      });

  std::cout << "[StreamSession] RTSP: rtsp://localhost:"
            << rtsp_server_->GetPort() << "/" << cfg_.rtsp_suffix << std::endl;

  // ── Effects: DAG is the only execution path. ─────────────────────────
  // A build/parse failure disables AI for this session; there is no v1
  // fallback chain anymore.
  if (cfg_.enable_ai) {
    const std::string json =
        cfg_.effects_json.empty() ? DefaultEffectsJson() : cfg_.effects_json;
    streamsight::effect::EffectConfig effect_cfg;
    std::string parse_error;
    if (!streamsight::effect::EffectConfig::Parse(json, &effect_cfg,
                                                 &parse_error)) {
      std::cerr << "[StreamSession] effects config parse failed: " << parse_error
                << "; AI disabled" << std::endl;
    } else {
      std::shared_ptr<streamsight::effect::EffectDag> dag;
      streamsight::effect::BuildError build_error;
      if (!streamsight::effect::BuildDagFromConfig(effect_cfg, 1, &dag,
                                                   &build_error)) {
        std::cerr << "[StreamSession] DAG build failed: "
                  << streamsight::effect::BuildErrorCodeName(build_error.code)
                  << " " << build_error.message << "; AI disabled" << std::endl;
      } else {
        auto scheduler = std::make_shared<streamsight::effect::DagScheduler>(
            cfg_.rtsp_suffix, &streamsight::effect::SharedEffectWorkerPool(),
            cfg_.fps);
        scheduler->ApplyDag(dag);
        std::atomic_store(&dag_scheduler_, scheduler);
        std::cout << "[StreamSession] DAG generation="
                  << scheduler->CurrentGeneration() << std::endl;
      }
    }
  }

  // ── Output adapters ─────────────────────────────────────────────────
  rtsp_out_ = std::make_shared<RtspOutputAdapter>(
      rtsp_server_, session_id_, (int)streamsight::rtsp::channel_0);

  if (!cfg_.rtmp_url.empty()) {
    rtmp_out_ = std::make_shared<RtmpOutputAdapter>(cfg_.rtmp_url);
  }

  // ── Run ─────────────────────────────────────────────────────────────
  start_time_.store(std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());

  running_ = true;
  stop_ = false;

  if (cfg_.pipeline_mode == "parallel") {
    run_thread_ = std::thread(&StreamSession::RunParallel, this);
  } else {
    run_thread_ = std::thread(&StreamSession::RunSerial, this);
  }

  return true;
}

void StreamSession::Stop() {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (running_) {
    stop_ = true;
    running_ = false;
    // Wake pipeline thread from WaitForClients() so it can check stop_ and exit
    client_cv_.notify_all();
  }

  // Join the run thread whether it is still running or finished naturally.
  if (run_thread_.joinable()) {
    run_thread_.join();
  }

  {
    std::shared_ptr<StreamPipeline> p;
    {
      std::lock_guard<std::mutex> lk(pipeline_mutex_);
      p = std::move(pipeline_);
    }
    if (p) p->Stop();
  }
  if (rtsp_server_ && session_id_ != 0) {
    rtsp_server_->RemoveSession(session_id_);
  }
  session_id_ = 0;
  rtsp_server_ = nullptr;
  event_loop_ = nullptr;
  // The run thread is joined, so no media thread can still be using the DAG
  // scheduler. Releasing the last reference retires its plans.
  std::shared_ptr<streamsight::effect::DagScheduler> scheduler;
  {
    std::lock_guard<std::mutex> lk(dag_update_mutex_);
    scheduler = std::atomic_exchange(&dag_scheduler_, scheduler);
  }
  scheduler.reset();
  stopped_ = true;
}

SessionStatus StreamSession::GetStatus() const {
  SessionStatus s;
  s.running = running_;
  s.frames_processed = frame_count_;
  if (cfg_.pipeline_mode == "parallel") {
    std::shared_ptr<StreamPipeline> p;
    {
      std::lock_guard<std::mutex> lk(pipeline_mutex_);
      p = pipeline_;
    }
    if (p) s.frames_processed = p->FramesDecoded();
  }
  int64_t st = start_time_.load();
  if (st > 0) {
    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
    s.uptime_seconds = now - st;
  }
  s.rtsp_port = rtsp_server_ ? rtsp_server_->GetPort() : 0;
  s.http_port = cfg_.http_port;
  s.stream_id = cfg_.rtsp_suffix;

  // Stress testing metrics (parallel mode only)
  if (cfg_.pipeline_mode == "parallel") {
    std::shared_ptr<StreamPipeline> p;
    {
      std::lock_guard<std::mutex> lk(pipeline_mutex_);
      p = pipeline_;
    }
    if (p) {
      s.frames_dropped = p->FramesDroppedDemux() + p->FramesDroppedAI();
      s.frames_pruned = p->FramesPrunedDemux() + p->FramesPrunedAI();
      s.decode_ring_fill = p->DecodeRingFill();
      s.process_ring_fill = p->ProcessRingFill();
      s.max_decode_ring_fill = p->MaxDecodeRingFill();
      s.max_process_ring_fill = p->MaxProcessRingFill();
      s.backpressure_events = p->BackpressureEvents();
    }
  }

  // Event loop performance
  if (event_loop_) {
    s.avg_eventloop_latency_us = event_loop_->GetAvgLoopUs();
    s.eventloop_active_fds = event_loop_->GetActiveFdCount();
  }

  return s;
}

bool StreamSession::UpdateEffects(const std::string& effects_json) {
  // v1 single-object bodies are still accepted: EffectConfig::Parse wraps
  // them into a one-node DAG. The runtime is always the DAG scheduler.
  streamsight::effect::EffectConfig parsed;
  std::string parse_error;
  if (!streamsight::effect::EffectConfig::Parse(effects_json, &parsed,
                                                &parse_error)) {
    std::cerr << "[StreamSession] effects config parse failed: " << parse_error
              << std::endl;
    return false;
  }

  std::shared_ptr<streamsight::effect::EffectDag> dag;
  streamsight::effect::BuildError build_error;
  if (!streamsight::effect::BuildDagFromConfig(parsed, 0, &dag,
                                               &build_error)) {
    std::cerr << "[StreamSession] DAG update rejected: "
              << streamsight::effect::BuildErrorCodeName(build_error.code)
              << " " << build_error.message << std::endl;
    return false;  // keep the previous plan
  }

  std::lock_guard<std::mutex> lk(dag_update_mutex_);
  auto scheduler = std::atomic_load(&dag_scheduler_);
  if (!scheduler) {
    scheduler = std::make_shared<streamsight::effect::DagScheduler>(
        cfg_.rtsp_suffix, &streamsight::effect::SharedEffectWorkerPool(),
        cfg_.fps);
    std::atomic_store(&dag_scheduler_, scheduler);
  }
  scheduler->ApplyDag(dag);  // whole-graph atomic swap
  return true;
}

std::vector<std::string> StreamSession::GetEffectNames() const {
  std::vector<std::string> names;
  auto scheduler = std::atomic_load(&dag_scheduler_);
  if (scheduler && scheduler->CurrentDag()) {
    for (const auto& node : scheduler->CurrentDag()->nodes) {
      names.push_back(node.id);
    }
  }
  return names;
}

std::shared_ptr<streamsight::effect::IEffectPlugin>
StreamSession::GetFacePlugin() const {
  auto scheduler = std::atomic_load(&dag_scheduler_);
  if (!scheduler) return nullptr;
  auto dag = scheduler->CurrentDag();
  if (!dag) return nullptr;
  for (const auto& node : dag->nodes) {
    if (node.type == "FaceRecognition") return node.plugin;
  }
  return nullptr;
}

std::string StreamSession::GetResultsJson() const {
  auto scheduler = std::atomic_load(&dag_scheduler_);
  return scheduler ? scheduler->ResultsJson() : std::string("{}");
}

std::string StreamSession::GetEffectsSnapshotJson() const {
  auto scheduler = std::atomic_load(&dag_scheduler_);
  return scheduler ? scheduler->SnapshotJson() : std::string("{}");
}

std::string StreamSession::DefaultEffectsJson() const {
  std::ostringstream json;
  json << "{"
       << "\"detect_model\":\"models/face_detection.onnx\","
       << "\"recog_model\":\"models/face_recognition.onnx\","
       << "\"face_db_path\":\"faces.json\","
       << "\"event_log_path\":\"events.jsonl\","
       << "\"analyze_fps\":" << cfg_.analyze_fps << "}";
  return json.str();
}

bool StreamSession::ProcessFrameEffects(FFmpegFrame& f) {
  auto scheduler = std::atomic_load(&dag_scheduler_);
  if (!scheduler) return true;  // AI disabled or plan build failed

  cv::Mat mat = FrameToMat(f);
  streamsight::effect::FrameView view;
  view.data = mat.data;
  view.width = mat.cols;
  view.height = mat.rows;
  view.linesize = static_cast<int>(mat.step);
  view.frame_id = f.frame_index;
  view.capture_time_us = f.capture_time_us;
  view.writable = true;

  streamsight::effect::PressureSnapshot pressure;
  pressure.stream_fps = cfg_.fps > 0 ? cfg_.fps : 25;
  // Serial fills stay 0; parallel supplies real ring occupancy.
  pressure.decode_fill = f.decode_fill;
  pressure.process_fill = f.process_fill;
  scheduler->OnFrame(view, pressure);

  auto summary = scheduler->FrameSummary();
  event_bus_.Publish(FrameProcessedEvent{
      cfg_.rtsp_suffix, f.frame_index,
      static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count()),
      summary.item_count, summary.results_json, summary.analysis_frame_id,
      summary.analysis_age_ms, summary.stale});
  return true;
}

void* StreamSession::GetRtspServer() const {
  return rtsp_server_;
}

uint32_t StreamSession::GetSessionId() const {
  return session_id_;
}

// ── Client-aware pipeline gating ─────────────────────────────────────────────

void StreamSession::OnClientConnected() {
  int prev = client_count_.fetch_add(1);
  if (prev == 0) {
    client_cv_.notify_all();  // wake pipeline from WaitForClients
  }
}

void StreamSession::OnClientDisconnected() {
  int prev = client_count_.fetch_sub(1);
  if (prev == 1) {
    // Last client left — pipeline will pause on next WaitForClients() call.
    // No notify needed; the predicate (client_count > 0) is now false.
  }
}

void StreamSession::WaitForClients() {
  std::unique_lock<std::mutex> lock(client_mutex_);
  client_cv_.wait(lock,
                  [this] { return client_count_.load() > 0 || stop_.load(); });
}

// ── Pipeline runners ────────────────────────────────────────────────────────

void StreamSession::RunSerial() {
  StreamerConfig scfg;
  scfg.input_url = cfg_.input_url;
  scfg.fps = cfg_.fps;
  scfg.bitrate = cfg_.bitrate;
  scfg.threads = cfg_.enc_threads;
  scfg.output_width = cfg_.width;
  scfg.output_height = cfg_.height;
  scfg.pace_fps = cfg_.pace_fps;

  if (cfg_.enable_ai) {
    scfg.frame_cb = [this](FFmpegFrame& f) -> bool {
      return ProcessFrameEffects(f);
    };
  }

  scfg.outputs.push_back(rtsp_out_);
  if (rtmp_out_) scfg.outputs.push_back(rtmp_out_);

  FFmpegStreamer streamer(scfg);
  if (!streamer.Open()) {
    std::cerr << "[StreamSession] FFmpegStreamer open failed" << std::endl;
    running_ = false;
    return;
  }

  while (!stop_) {
    if (cfg_.enable_client_gating) {
      WaitForClients();  // blocks until RTSP client connects
    }
    if (stop_) break;

    if (!streamer.IsOpened()) break;

    if (!streamer.ProcessNextFrame()) {
      // EOF or transient error — attempt reconnect if configured.
      // RTSP sources may drop connections due to network jitter;
      // a single av_read_frame() failure should not kill the session.
      if (!cfg_.reconnect_on_eof) break;

      std::cerr << "[StreamSession] stream error, attempting reconnect..."
                << std::endl;
      streamer.Close();

      bool reconnected = false;
      for (int i = 0; i < cfg_.max_reconnect && !stop_; ++i) {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(cfg_.reconnect_delay_ms));
        if (cfg_.enable_client_gating) {
          WaitForClients();  // check stop_ flag
        }
        if (stop_) break;
        if (streamer.Open()) {
          reconnected = true;
          std::cout << "[StreamSession] reconnected after " << (i + 1)
                    << " attempt(s)" << std::endl;
          break;
        }
        std::cerr << "[StreamSession] reconnect attempt " << (i + 1)
                  << " failed" << std::endl;
      }

      if (!reconnected) {
        std::cerr << "[StreamSession] reconnect failed after "
                  << cfg_.max_reconnect << " attempts" << std::endl;
        break;
      }
      continue;
    }

    ++frame_count_;
  }

  streamer.Close();
  running_ = false;
}

void StreamSession::RunParallel() {
  PipelineConfig pcfg;
  pcfg.input_url = cfg_.input_url;
  pcfg.fps = cfg_.fps;
  pcfg.bitrate = cfg_.bitrate;
  pcfg.threads = cfg_.enc_threads;
  pcfg.output_width = cfg_.width;
  pcfg.output_height = cfg_.height;
  pcfg.pace_fps = cfg_.pace_fps;
  pcfg.decode_ring_size = cfg_.ringbuf_size;
  pcfg.process_ring_size = cfg_.ringbuf_size;
  pcfg.audio_ring_size = cfg_.ringbuf_size * 2;
  pcfg.drop_policy.max_frame_age_us =
      static_cast<int64_t>(cfg_.max_frame_age_ms) * 1000LL;
  pcfg.drop_policy.time_window_us =
      static_cast<int64_t>(cfg_.time_window_ms) * 1000LL;
  pcfg.enable_backpressure = true;
  pcfg.enable_client_gating = cfg_.enable_client_gating;
  pcfg.enable_audio = cfg_.enable_audio;

  // Client-aware gating: share pointers so DemuxDecodeLoop can wait for clients
  if (pcfg.enable_client_gating) {
    pcfg.has_clients = &client_count_;
    pcfg.client_cv = &client_cv_;
    pcfg.client_mutex = &client_mutex_;
  }
  pcfg.audio_rtsp_server = rtsp_server_;
  pcfg.audio_session_id = session_id_;
  pcfg.audio_channel = (int)streamsight::rtsp::channel_1;

  if (cfg_.enable_ai) {
    pcfg.frame_cb = [this](FFmpegFrame& f) -> bool {
      return ProcessFrameEffects(f);
    };
  }

  pcfg.outputs.push_back(rtsp_out_);
  if (rtmp_out_) pcfg.outputs.push_back(rtmp_out_);

  auto pipeline = std::make_shared<StreamPipeline>(cfg_.rtsp_suffix, pcfg);
  if (!pipeline->Start()) {
    std::cerr << "[StreamSession] pipeline start failed" << std::endl;
    running_ = false;
    return;
  }
  {
    std::lock_guard<std::mutex> lk(pipeline_mutex_);
    pipeline_ = std::move(pipeline);
  }

  while (!stop_) {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }

  {
    std::shared_ptr<StreamPipeline> p;
    {
      std::lock_guard<std::mutex> lk(pipeline_mutex_);
      p = std::move(pipeline_);
    }
    if (p) p->Stop();
  }
  running_ = false;
}

}  // namespace streamsight::ffmpeg