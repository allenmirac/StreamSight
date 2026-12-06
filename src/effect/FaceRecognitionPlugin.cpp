// FaceRecognitionPlugin.cpp
// Implementation wrapping existing ai/ classes.

#include "FaceRecognitionPlugin.h"

#include <iostream>
#include <opencv2/opencv.hpp>

#include "ai/EventLogger.h"
#include "ai/FaceDatabase.h"
#include "ai/FaceDetector.h"
#include "ai/FaceRecognizer.h"
#include "ai/FrameAnalyzer.h"
#include "ai/FrameOverlay.h"

namespace streamsight::effect {

namespace {

// Payload stored in ResultStore so ApplyResult() can draw without re-running
// detection or recognition.
class FaceAnalysisPayload : public EffectPayload {
 public:
  explicit FaceAnalysisPayload(streamsight::ai::AnalysisResult r)
      : analysis(std::move(r)) {}
  streamsight::ai::AnalysisResult analysis;
};

std::string AnalysisToJson(const streamsight::ai::AnalysisResult& analysis) {
  std::string json = "{\"faces\":[";
  for (size_t i = 0; i < analysis.faces.size(); ++i) {
    if (i > 0) json += ",";
    json += "{\"name\":\"" + analysis.faces[i].name + "\"" +
            ",\"conf\":" + std::to_string(analysis.faces[i].confidence) +
            ",\"sim\":" + std::to_string(analysis.faces[i].similarity) + "}";
  }
  json += "]}";
  return json;
}

void FillFaceResult(const streamsight::ai::AnalysisResult& analysis,
                    EffectResult* result) {
  if (!result) return;
  result->plugin_name = "FaceRecognition";
  result->json_data = AnalysisToJson(analysis);
  result->item_count = static_cast<int>(analysis.faces.size());
}

}  // namespace

PluginDescriptor FaceRecognitionPluginDescriptor() {
  PluginDescriptor d;
  d.id = "FaceRecognition";
  d.category_mask =
      CategoryMask({EffectCategory::Analysis, EffectCategory::Overlay});
  d.modifies_frame = true;         // can draw boxes via ApplyResult/Process
  d.sampleable = true;             // ProcessReadOnly can be sampled
  d.thread_safe_instance = false;  // owns non-thread-safe cv::dnn::Net
  d.default_priority = 200;
  d.default_sample_fps = 5;
  d.default_timeout_ms = 50;
  d.default_budget_ms = 15;
  d.supports_apply_result = true;
  d.produces = {"faces"};
  return d;
}

FaceRecognitionPlugin::FaceRecognitionPlugin(const Config& cfg) : cfg_(cfg) {}

FaceRecognitionPlugin::~FaceRecognitionPlugin() {
  Close();
}

bool FaceRecognitionPlugin::Open(const std::string& /*config_json*/) {
  std::scoped_lock lock(analysis_mutex_, overlay_mutex_);
  if (opened_.load()) return true;

  detector_.reset(new streamsight::ai::FaceDetector(cfg_.detect_model));
  if (!detector_->Load()) {
    std::cerr << "[FaceRecognitionPlugin] detector load failed: "
              << cfg_.detect_model << std::endl;
    detector_.reset();
  }

  recognizer_.reset(new streamsight::ai::FaceRecognizer(cfg_.recog_model));
  if (!recognizer_->Load()) {
    std::cerr << "[FaceRecognitionPlugin] recognizer load failed: "
              << cfg_.recog_model << std::endl;
    recognizer_.reset();
  }

  // Both critical models failed — plugin cannot do meaningful work
  if (!detector_ && !recognizer_) {
    std::cerr << "[FaceRecognitionPlugin] no models loaded, Open failed"
              << std::endl;
    return false;
  }

  database_.reset(new streamsight::ai::FaceDatabase(cfg_.face_db_path));
  database_->Load();

  analyzer_.reset(new streamsight::ai::FrameAnalyzer(
      detector_.get(), recognizer_.get(), database_.get()));
  analyzer_->SetAnalyzeRate(cfg_.analyze_fps);

  overlay_.reset(new streamsight::ai::FrameOverlay());

  if (!cfg_.event_log_path.empty()) {
    logger_.reset(new streamsight::ai::EventLogger(cfg_.event_log_path));
    logger_->Open();
    analyzer_->SetEventCallback(
        [this](const streamsight::ai::AnalysisResult& r) {
          if (logger_) logger_->Log(r);
        });
  }

  opened_.store(true);
  std::cout << "[FaceRecognitionPlugin] opened" << std::endl;
  return true;
}

void FaceRecognitionPlugin::Close() {
  std::scoped_lock lock(analysis_mutex_, overlay_mutex_);
  if (!opened_.load()) return;
  if (logger_) logger_->Close();
  if (database_) database_->Save();
  opened_.store(false);
}

bool FaceRecognitionPlugin::Process(uint8_t* bgr_data, int width, int height,
                                    int linesize, EffectResult* result) {
  std::scoped_lock lock(analysis_mutex_, overlay_mutex_);
  if (!opened_.load() || !analyzer_ || !overlay_) return false;

  // Wrap raw BGR data as cv::Mat (no copy — use existing buffer)
  cv::Mat mat(height, width, CV_8UC3, bgr_data, (size_t)linesize);

  streamsight::ai::AnalysisResult analysis = analyzer_->Analyze(mat);
  overlay_->Draw(mat, analysis);
  FillFaceResult(analysis, result);
  return true;
}

bool FaceRecognitionPlugin::ProcessReadOnly(const FrameView& frame,
                                            EffectResult* result) {
  std::lock_guard<std::mutex> lock(analysis_mutex_);
  if (!opened_.load() || !analyzer_ || !frame.data) return false;

  cv::Mat mat(frame.height, frame.width, CV_8UC3, frame.data,
              static_cast<size_t>(frame.linesize));
  streamsight::ai::AnalysisResult analysis = analyzer_->AnalyzeNow(mat);

  if (result) {
    FillFaceResult(analysis, result);
    result->payload = std::make_shared<const FaceAnalysisPayload>(analysis);
    result->frame_id = frame.frame_id;
    result->capture_time_us = frame.capture_time_us;
  }
  return true;
}

bool FaceRecognitionPlugin::ApplyResult(const FrameView& frame,
                                        const EffectResult& cached,
                                        EffectResult* result) {
  // Only the overlay is touched here; never wait for an analysis task.
  std::lock_guard<std::mutex> lock(overlay_mutex_);
  if (!opened_.load() || !overlay_ || !frame.data) return false;
  auto payload =
      std::dynamic_pointer_cast<const FaceAnalysisPayload>(cached.payload);
  if (!payload) return false;

  cv::Mat mat(frame.height, frame.width, CV_8UC3, frame.data,
              static_cast<size_t>(frame.linesize));
  overlay_->Draw(mat, payload->analysis);
  if (result) *result = cached;
  return true;
}

streamsight::ai::AnalysisResult FaceRecognitionPlugin::GetLastResult() const {
  std::lock_guard<std::mutex> lock(analysis_mutex_);
  static streamsight::ai::AnalysisResult empty;
  if (!analyzer_) return empty;
  return analyzer_->GetLastResult();
}

streamsight::ai::FaceDatabase* FaceRecognitionPlugin::GetDatabase() const {
  return database_.get();
}

streamsight::ai::FaceRecognizer* FaceRecognitionPlugin::GetRecognizer() const {
  return recognizer_.get();
}

}  // namespace streamsight::effect