// FaceRecognitionPlugin.h
// IEffectPlugin that wraps streamsight::ai::FaceDetector +
// streamsight::ai::FaceRecognizer + streamsight::ai::FaceDatabase +
// streamsight::ai::FrameAnalyzer + streamsight::ai::FrameOverlay.
//
// Category: Analysis + Overlay (both detects faces and draws bounding boxes).

#ifndef STREAMSIGHT_EFFECT_FACE_RECOGNITION_PLUGIN_H
#define STREAMSIGHT_EFFECT_FACE_RECOGNITION_PLUGIN_H

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include "IEffectPlugin.h"

namespace cv {
class Mat;
}

namespace streamsight::ai {
class FaceDetector;
class FaceRecognizer;
class FaceDatabase;
class FrameAnalyzer;
class FrameOverlay;
class EventLogger;
struct AnalysisResult;
}  // namespace streamsight::ai

namespace streamsight::effect {

// Static descriptor shared with PluginRegistry.
PluginDescriptor FaceRecognitionPluginDescriptor();

class FaceRecognitionPlugin : public IEffectPlugin {
 public:
  struct Config {
    std::string detect_model;
    std::string recog_model;
    std::string face_db_path;
    std::string event_log_path;
    int analyze_fps = 5;
  };

  explicit FaceRecognitionPlugin(const Config& cfg);
  ~FaceRecognitionPlugin() override;

  std::string Name() const override { return "FaceRecognition"; }
  EffectCategory Category() const override { return EffectCategory::Analysis; }

  bool Open(const std::string& config_json) override;
  void Close() override;

  bool Process(uint8_t* bgr_data, int width, int height, int linesize,
               EffectResult* result) override;

  bool ModifiesFrame() const override { return true; }

  PluginDescriptor Descriptor() const override {
    return FaceRecognitionPluginDescriptor();
  }

  // Analysis without touching the frame. Runs on a DAG worker thread; the
  // plugin's internal mutex keeps it from racing Process()/ApplyResult().
  bool ProcessReadOnly(const FrameView& frame, EffectResult* result) override;

  bool SupportsApplyResult() const override { return true; }

  // Draw a cached analysis result inline on the media thread.
  bool ApplyResult(const FrameView& frame, const EffectResult& cached,
                   EffectResult* result) override;

  // Access underlying results (for API serving)
  streamsight::ai::AnalysisResult GetLastResult() const;

  // Expose internal components as raw pointers for StreamApiServer.
  // StreamApiServer does not own these — FaceRecognitionPlugin keeps them
  // alive.
  streamsight::ai::FaceDatabase* GetDatabase() const;
  streamsight::ai::FaceRecognizer* GetRecognizer() const;

 private:
  Config cfg_;
  std::atomic<bool> opened_{false};
  // Analysis (detector/recognizer/analyzer) and overlay (drawing) are guarded
  // separately so the media thread's ApplyResult() can never block behind a
  // long async ProcessReadOnly() task.
  mutable std::mutex analysis_mutex_;
  mutable std::mutex overlay_mutex_;

  std::unique_ptr<streamsight::ai::FaceDetector> detector_;
  std::unique_ptr<streamsight::ai::FaceRecognizer> recognizer_;
  std::unique_ptr<streamsight::ai::FaceDatabase> database_;
  std::unique_ptr<streamsight::ai::FrameAnalyzer> analyzer_;
  std::unique_ptr<streamsight::ai::FrameOverlay> overlay_;
  std::unique_ptr<streamsight::ai::EventLogger> logger_;
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_FACE_RECOGNITION_PLUGIN_H