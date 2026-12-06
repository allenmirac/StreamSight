// Tests for the FaceRecognition DAG adapter (ProcessReadOnly/ApplyResult)
// and FrameAnalyzer::AnalyzeNow.

#include <gtest/gtest.h>

#include <opencv2/opencv.hpp>
#include <vector>

#include "ai/FrameAnalyzer.h"
#include "effect/FaceRecognitionPlugin.h"

using streamsight::effect::EffectResult;
using streamsight::effect::FaceRecognitionPlugin;
using streamsight::effect::FrameView;

TEST(FaceRecognitionDag, DescriptorDeclaresAnalysisAndApply) {
  FaceRecognitionPlugin::Config cfg;
  cfg.detect_model = "/nonexistent/det.onnx";
  cfg.recog_model = "/nonexistent/rec.onnx";
  cfg.face_db_path = "/tmp/streamsight_face_dag_test.json";
  FaceRecognitionPlugin plugin(cfg);

  auto desc = plugin.Descriptor();
  EXPECT_EQ(desc.id, "FaceRecognition");
  EXPECT_TRUE(desc.HasCategory(streamsight::effect::EffectCategory::Analysis));
  EXPECT_TRUE(desc.HasCategory(streamsight::effect::EffectCategory::Overlay));
  EXPECT_TRUE(desc.modifies_frame);
  EXPECT_TRUE(desc.sampleable);
  EXPECT_FALSE(desc.thread_safe_instance);
  EXPECT_TRUE(desc.supports_apply_result);
  ASSERT_EQ(desc.produces.size(), 1u);
  EXPECT_EQ(desc.produces[0], "faces");
  EXPECT_TRUE(plugin.SupportsApplyResult());
}

TEST(FaceRecognitionDag, ReadOnlyAndApplyFailSafelyWhenClosed) {
  FaceRecognitionPlugin::Config cfg;
  cfg.detect_model = "/nonexistent/det.onnx";
  cfg.recog_model = "/nonexistent/rec.onnx";
  cfg.face_db_path = "/tmp/streamsight_face_dag_test.json";
  FaceRecognitionPlugin plugin(cfg);

  std::vector<uint8_t> pixels(4 * 4 * 3, 0);
  FrameView frame;
  frame.data = pixels.data();
  frame.width = 4;
  frame.height = 4;
  frame.linesize = 12;
  frame.frame_id = 1;

  EffectResult result;
  EXPECT_FALSE(plugin.ProcessReadOnly(frame, &result));
  EXPECT_FALSE(plugin.ApplyResult(frame, result, nullptr));
}

TEST(FrameAnalyzerDag, AnalyzeNowBypassesRateLimit) {
  streamsight::ai::FrameAnalyzer analyzer(nullptr, nullptr, nullptr);
  analyzer.SetAnalyzeRate(1);  // 1 fps would reject the second call

  cv::Mat frame(4, 4, CV_8UC3, cv::Scalar(0, 0, 0));
  auto first = analyzer.AnalyzeNow(frame);
  auto second = analyzer.AnalyzeNow(frame);

  EXPECT_EQ(first.frame_id, 1);
  EXPECT_EQ(second.frame_id, 2);
  EXPECT_EQ(analyzer.GetLastResult().frame_id, 2);
}
