// Tests for EffectConfig v1/v2 parsing and PluginRegistry.

#include <gtest/gtest.h>

#include <memory>
#include <string>

#include "FakeEffectPlugins.h"
#include "effect/EffectConfig.h"
#include "effect/PluginRegistry.h"

using streamsight::effect::EffectConfig;

TEST(EffectConfig, ParsesV2PluginsAndBudget) {
  const std::string json = R"({
    "version": 2,
    "budget": {"ai_frame_ms": 4, "inline_ms": 3,
               "result_ttl_ms": 250},
    "plugins": [
      {"id": "face", "type": "FaceRecognition", "execution": "async",
       "sample_fps": 5, "priority": 200, "timeout_ms": 50,
       "budget_ms": 15,
       "config": {"detect_model": "d.onnx", "analyze_fps": 7}},
      {"id": "wm", "type": "Watermark", "execution": "inline",
       "priority": 10}
    ],
    "edges": [
      {"from": "face", "to": "wm", "kind": "latest", "result_key": "faces"}
    ]
  })";

  EffectConfig cfg;
  std::string err;
  ASSERT_TRUE(EffectConfig::Parse(json, &cfg, &err)) << err;
  EXPECT_EQ(cfg.version, 2);
  EXPECT_FALSE(cfg.from_legacy_v1);
  EXPECT_EQ(cfg.budget.ai_frame_ms, 4);
  EXPECT_EQ(cfg.budget.inline_ms, 3);
  EXPECT_EQ(cfg.budget.result_ttl_ms, 250);
  ASSERT_EQ(cfg.plugins.size(), 2u);
  EXPECT_EQ(cfg.plugins[0].id, "face");
  EXPECT_EQ(cfg.plugins[0].type, "FaceRecognition");
  EXPECT_EQ(cfg.plugins[0].execution, "async");
  EXPECT_EQ(cfg.plugins[0].sample_fps, 5);
  EXPECT_EQ(cfg.plugins[0].priority, 200);
  EXPECT_NE(cfg.plugins[0].config_json.find("d.onnx"), std::string::npos);
  EXPECT_EQ(cfg.plugins[1].id, "wm");
  EXPECT_EQ(cfg.plugins[1].execution, "inline");
  EXPECT_EQ(cfg.plugins[1].priority, 10);
  ASSERT_EQ(cfg.edges.size(), 1u);
  EXPECT_EQ(cfg.edges[0].from, "face");
  EXPECT_EQ(cfg.edges[0].to, "wm");
  EXPECT_EQ(cfg.edges[0].kind, "latest");
  EXPECT_EQ(cfg.edges[0].result_key, "faces");
}

TEST(EffectConfig, WrapsLegacyV1Object) {
  const std::string json = R"({
    "detect_model": "models/face_detection.onnx",
    "recog_model": "models/face_recognition.onnx",
    "face_db_path": "faces.json",
    "analyze_fps": 8
  })";

  EffectConfig cfg;
  std::string err;
  ASSERT_TRUE(EffectConfig::Parse(json, &cfg, &err)) << err;
  EXPECT_TRUE(cfg.from_legacy_v1);
  EXPECT_EQ(cfg.version, 1);
  ASSERT_EQ(cfg.plugins.size(), 1u);
  EXPECT_EQ(cfg.plugins[0].type, "FaceRecognition");
  EXPECT_EQ(cfg.plugins[0].id, "face");
  EXPECT_EQ(cfg.plugins[0].sample_fps, 8);
  EXPECT_NE(cfg.plugins[0].config_json.find("face_detection.onnx"),
            std::string::npos);
}

TEST(EffectConfig, EmptyBodyUsesDefaultFaceRecognition) {
  EffectConfig cfg;
  std::string err;
  ASSERT_TRUE(EffectConfig::Parse("", &cfg, &err)) << err;
  EXPECT_TRUE(cfg.from_legacy_v1);
  ASSERT_EQ(cfg.plugins.size(), 1u);
  EXPECT_EQ(cfg.plugins[0].type, "FaceRecognition");
  EXPECT_EQ(cfg.plugins[0].id, "face");
}

TEST(EffectConfig, RejectsInvalidJson) {
  EffectConfig cfg;
  std::string err;
  EXPECT_FALSE(EffectConfig::Parse("{not json", &cfg, &err));
  EXPECT_FALSE(err.empty());
}

TEST(EffectConfig, RejectsPluginMissingType) {
  EffectConfig cfg;
  std::string err;
  EXPECT_FALSE(EffectConfig::Parse(R"({"plugins":[{"id":"x"}]})", &cfg, &err));
  EXPECT_NE(err.find("missing type"), std::string::npos);
}

TEST(EffectConfig, BuildDagFromV2ConfigWithTestPlugins) {
  auto& registry = streamsight::effect::PluginRegistry::Instance();
  streamsight::effect::PluginDescriptor writer_desc;
  writer_desc.id = "FakeWriter";
  writer_desc.modifies_frame = true;
  writer_desc.category_mask =
      streamsight::effect::CategoryBit(streamsight::effect::EffectCategory::Overlay);
  writer_desc.default_priority = 10;
  registry.Register(
      "FakeWriter", writer_desc,
      [](const std::string&) -> std::shared_ptr<streamsight::effect::IEffectPlugin> {
        return streamsight::effect::test::MakeInlineWriter("wm");
      });
  streamsight::effect::PluginDescriptor analysis_desc;
  analysis_desc.id = "FakeAnalysis";
  analysis_desc.sampleable = true;
  analysis_desc.default_sample_fps = 5;
  analysis_desc.produces = {"faces"};
  analysis_desc.default_priority = 200;
  registry.Register(
      "FakeAnalysis", analysis_desc,
      [](const std::string&) -> std::shared_ptr<streamsight::effect::IEffectPlugin> {
        streamsight::effect::test::TestFakePlugin::Options opts;
        opts.name = "face";
        opts.category = streamsight::effect::EffectCategory::Analysis;
        opts.produces = {"faces"};
        return std::make_shared<streamsight::effect::test::TestFakePlugin>(
            opts);
      });

  const std::string json = R"json({
    "version": 2,
    "budget": {"inline_ms": 4, "max_pts_skew_ms": 30},
    "plugins": [
      {"id": "face", "type": "FakeAnalysis", "execution": "async",
       "sample_fps": 5},
      {"id": "wm", "type": "FakeWriter", "execution": "inline",
       "enable": "after(t,1)"}
    ],
    "edges": [
      {"from": "face", "to": "wm", "kind": "latest", "result_key": "faces"}
    ]
  })json";

  streamsight::effect::EffectConfig cfg;
  std::string err;
  ASSERT_TRUE(streamsight::effect::EffectConfig::Parse(json, &cfg, &err)) << err;
  std::shared_ptr<streamsight::effect::EffectDag> dag;
  streamsight::effect::BuildError build_err;
  ASSERT_TRUE(streamsight::effect::BuildDagFromConfig(cfg, 5, &dag, &build_err))
      << build_err.message;
  ASSERT_NE(dag, nullptr);
  EXPECT_EQ(dag->generation, 5u);
  EXPECT_EQ(dag->budget.max_pts_skew_ms, 30);
  ASSERT_EQ(dag->nodes.size(), 2u);
  ASSERT_EQ(dag->source_nodes.size(), 2u);
  // Both nodes are terminals: wm writes the frame, face only produces a
  // result (analysis terminals still need a pull request to run).
  ASSERT_EQ(dag->sink_nodes.size(), 2u);
  // The analysis producer must be inline? No: it is async, so a Strict edge
  // would be rejected; the implicit Latest edge is correct here.
  bool found = false;
  for (const auto& link : dag->links) {
    if (link.kind == streamsight::effect::EdgeKind::LatestResult &&
        link.result_key == "faces") {
      found = true;
    }
  }
  EXPECT_TRUE(found);
}

TEST(EffectConfig, RejectsRemovedOrUnknownEnums) {
  streamsight::effect::EffectConfig cfg;
  std::string err;

  // fail_graph was removed because the runtime never implemented it.
  EXPECT_FALSE(streamsight::effect::EffectConfig::Parse(
      R"({"plugins":[{"id":"x","type":"FaceRecognition","on_error":"fail_graph"}]})",
      &cfg, &err));
  EXPECT_NE(err.find("invalid on_error"), std::string::npos);

  // "latest" is not a frame alignment policy; it was removed.
  EXPECT_FALSE(streamsight::effect::EffectConfig::Parse(
      R"({"plugins":[{"id":"x","type":"FaceRecognition"}],"edges":[{"from":"x","to":"x","policy":"latest"}]})",
      &cfg, &err));
  EXPECT_NE(err.find("invalid edge policy"), std::string::npos);

  // Dedicated was never distinct from Async.
  auto& registry = streamsight::effect::PluginRegistry::Instance();
  streamsight::effect::PluginDescriptor desc;
  desc.id = "EnumTestPlugin";
  registry.Register(
      "EnumTestPlugin", desc,
      [](const std::string&) -> std::shared_ptr<streamsight::effect::IEffectPlugin> {
        return streamsight::effect::test::MakeInlineWriter("enum");
      });
  ASSERT_TRUE(streamsight::effect::EffectConfig::Parse(
      R"({"plugins":[{"id":"x","type":"EnumTestPlugin","execution":"dedicated"}]})",
      &cfg, &err)) << err;
  std::shared_ptr<streamsight::effect::EffectDag> dag;
  streamsight::effect::BuildError build_err;
  EXPECT_FALSE(
      streamsight::effect::BuildDagFromConfig(cfg, 1, &dag, &build_err));
  EXPECT_NE(build_err.message.find("invalid execution"), std::string::npos);
}

TEST(PluginRegistry, HasBuiltInFaceRecognitionDescriptor) {
  auto& registry = streamsight::effect::PluginRegistry::Instance();
  EXPECT_TRUE(registry.Has("FaceRecognition"));

  streamsight::effect::PluginDescriptor desc;
  ASSERT_TRUE(registry.GetDescriptor("FaceRecognition", &desc));
  EXPECT_TRUE(desc.HasCategory(streamsight::effect::EffectCategory::Analysis));
  EXPECT_TRUE(desc.HasCategory(streamsight::effect::EffectCategory::Overlay));
  EXPECT_TRUE(desc.modifies_frame);
  EXPECT_TRUE(desc.sampleable);
  EXPECT_TRUE(desc.supports_apply_result);
  EXPECT_FALSE(desc.thread_safe_instance);
  ASSERT_EQ(desc.produces.size(), 1u);
  EXPECT_EQ(desc.produces[0], "faces");
}
