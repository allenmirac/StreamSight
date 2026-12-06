// Tests for EffectDagBuilder validation, topology and critical path.

#include <gtest/gtest.h>

#include <memory>
#include <string>

#include "FakeEffectPlugins.h"
#include "effect/dag/EffectDag.h"

using namespace streamsight::effect;
using streamsight::effect::test::MakeAsyncAnalysis;
using streamsight::effect::test::MakeInlineAnalysis;
using streamsight::effect::test::MakeInlineWriter;
using streamsight::effect::test::TestFakePlugin;

namespace {

DagNode NodeFrom(const std::string& id, std::shared_ptr<IEffectPlugin> plugin,
                 NodeExecution exec, int priority,
                 std::vector<std::string> produces = {},
                 std::vector<std::string> consumes = {}) {
  DagNode n;
  n.id = id;
  n.type = plugin->Name();
  n.plugin = std::move(plugin);
  n.desc = n.plugin->Descriptor();
  n.execution = exec;
  n.priority = priority;
  n.produces = std::move(produces);
  n.consumes = std::move(consumes);
  // Keep descriptor in sync with the per-node declarations.
  n.desc.produces = n.produces;
  n.desc.consumes = n.consumes;
  return n;
}

bool BuildFails(const EffectDagBuilder& builder, BuildError::Code expected) {
  std::shared_ptr<EffectDag> dag;
  BuildError err;
  if (builder.Build(1, &dag, &err)) return false;
  if (err.code != expected) {
    ADD_FAILURE() << "expected " << BuildErrorCodeName(expected) << ", got "
                  << BuildErrorCodeName(err.code) << ": " << err.message;
  }
  return true;
}

// Published plans store runtime links only; synthetic source-injection links
// are not user-declared edges.
std::vector<DagLink> DeclaredLinks(const EffectDag& dag) {
  std::vector<DagLink> out;
  for (const auto& link : dag.links) {
    if (link.from_node != kExternalNode) out.push_back(link);
  }
  return out;
}

}  // namespace

TEST(EffectDag, BuildsTopologicalPlanWithImplicitLatestEdge) {
  auto analysis = MakeAsyncAnalysis("analysis");
  auto writer = MakeInlineWriter("writer");

  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("analysis", analysis, NodeExecution::Async, 200,
                           {"faces"}, {}));
  builder.AddNode(NodeFrom("writer", writer, NodeExecution::Inline, 10, {},
                           {"faces"}));

  std::shared_ptr<EffectDag> dag;
  BuildError err;
  ASSERT_TRUE(builder.Build(7, &dag, &err)) << err.message;
  ASSERT_NE(dag, nullptr);
  EXPECT_EQ(dag->generation, 7u);
  ASSERT_EQ(dag->nodes.size(), 2u);

  // Writer has priority 10 but depends on analysis, so it must come later.
  EXPECT_EQ(dag->nodes[0].id, "analysis");
  EXPECT_EQ(dag->nodes[1].id, "writer");
  const std::vector<DagLink> links = DeclaredLinks(*dag);
  ASSERT_EQ(links.size(), 1u);
  EXPECT_EQ(dag->nodes[links[0].from_node].id, "analysis");
  EXPECT_EQ(dag->nodes[links[0].to_node].id, "writer");
  EXPECT_EQ(links[0].kind, EdgeKind::LatestResult);
  EXPECT_EQ(links[0].result_key, "faces");
  ASSERT_EQ(dag->inline_order.size(), 1u);
  ASSERT_EQ(dag->async_order.size(), 1u);
  EXPECT_EQ(dag->estimated_critical_path_ms, 30);
}

TEST(EffectDag, OrdersIndependentNodesByPriority) {
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("late", MakeInlineWriter("late"),
                           NodeExecution::Inline, 100));
  builder.AddNode(NodeFrom("early", MakeInlineWriter("early"),
                           NodeExecution::Inline, 1));

  std::shared_ptr<EffectDag> dag;
  BuildError err;
  ASSERT_TRUE(builder.Build(1, &dag, &err)) << err.message;
  ASSERT_EQ(dag->nodes.size(), 2u);
  EXPECT_EQ(dag->nodes[0].id, "early");
  EXPECT_EQ(dag->nodes[1].id, "late");
}

TEST(EffectDag, RejectsDuplicateNodeId) {
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("x", MakeInlineWriter("a"), NodeExecution::Inline,
                           100));
  builder.AddNode(NodeFrom("x", MakeInlineWriter("b"), NodeExecution::Inline,
                           100));
  EXPECT_TRUE(BuildFails(builder, BuildError::Code::DuplicateNodeId));
}

TEST(EffectDag, RejectsDuplicateProducer) {
  EffectDagBuilder builder;
  builder.AddNode(
      NodeFrom("a", MakeAsyncAnalysis("a"), NodeExecution::Async, 100, {"k"}));
  builder.AddNode(
      NodeFrom("b", MakeAsyncAnalysis("b"), NodeExecution::Async, 100, {"k"}));
  EXPECT_TRUE(BuildFails(builder, BuildError::Code::DuplicateProducer));
}

TEST(EffectDag, RejectsMissingProducer) {
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("a", MakeInlineWriter("a"), NodeExecution::Inline,
                           100, {}, {"missing"}));
  EXPECT_TRUE(BuildFails(builder, BuildError::Code::MissingProducer));
}

TEST(EffectDag, ExternalInputIsAccepted) {
  EffectDagBuilder builder;
  builder.AddExternalInput("external");
  builder.AddNode(NodeFrom("a", MakeInlineWriter("a"), NodeExecution::Inline,
                           100, {}, {"external"}));
  std::shared_ptr<EffectDag> dag;
  BuildError err;
  EXPECT_TRUE(builder.Build(1, &dag, &err)) << err.message;
  EXPECT_TRUE(DeclaredLinks(*dag).empty());
}

TEST(EffectDag, RejectsCycle) {
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("a", MakeInlineAnalysis("a"), NodeExecution::Inline,
                           100, {"x"}, {"y"}));
  builder.AddNode(NodeFrom("b", MakeInlineAnalysis("b"), NodeExecution::Inline,
                           100, {"y"}, {"x"}));
  EXPECT_TRUE(BuildFails(builder, BuildError::Code::Cycle));
}

TEST(EffectDag, RejectsStrictEdgeConnectedToAsync) {
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("a", MakeAsyncAnalysis("a"), NodeExecution::Async,
                           100, {"x"}));
  builder.AddNode(NodeFrom("b", MakeInlineWriter("b"), NodeExecution::Inline,
                           100, {}, {"x"}));
  DagEdge e;
  e.from = "a";
  e.to = "b";
  e.kind = EdgeKind::StrictResult;
  e.result_key = "x";
  builder.AddEdge(e);
  EXPECT_TRUE(BuildFails(builder, BuildError::Code::StrictEdgeNotInline));
}

TEST(EffectDag, RejectsStrictEdgeToAsync) {
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("a", MakeInlineAnalysis("a"), NodeExecution::Inline,
                           100, {"x"}));
  builder.AddNode(NodeFrom("b", MakeAsyncAnalysis("b"), NodeExecution::Async,
                           100, {}, {"x"}));
  DagEdge e;
  e.from = "a";
  e.to = "b";
  e.kind = EdgeKind::StrictResult;
  e.result_key = "x";
  builder.AddEdge(e);
  EXPECT_TRUE(BuildFails(builder, BuildError::Code::StrictEdgeNotInline));
}

TEST(EffectDag, RejectsFrameEdgeFromAsyncWriter) {
  // An async writer without ApplyResult is already rejected at node level.
  EffectDagBuilder builder;
  auto writer = MakeInlineWriter("w");
  auto async_writer = std::make_shared<TestFakePlugin>(TestFakePlugin::Options{
      "aw", EffectCategory::Transform, true, true /*supports_apply*/});
  builder.AddNode(NodeFrom("aw", async_writer, NodeExecution::Async, 100));
  builder.AddNode(NodeFrom("w", writer, NodeExecution::Inline, 100));
  DagEdge e;
  e.from = "aw";
  e.to = "w";
  e.kind = EdgeKind::Frame;
  builder.AddEdge(e);
  EXPECT_TRUE(BuildFails(builder, BuildError::Code::FrameEdgeNotInline));
}

TEST(EffectDag, RejectsFrameEdgeToAsyncWriter) {
  EffectDagBuilder builder;
  auto async_writer = std::make_shared<TestFakePlugin>(TestFakePlugin::Options{
      "aw", EffectCategory::Transform, true, true /*supports_apply*/});
  builder.AddNode(NodeFrom("w", MakeInlineWriter("w"), NodeExecution::Inline,
                           100));
  builder.AddNode(NodeFrom("aw", async_writer, NodeExecution::Async, 100));
  DagEdge e;
  e.from = "w";
  e.to = "aw";
  e.kind = EdgeKind::Frame;
  builder.AddEdge(e);
  EXPECT_TRUE(BuildFails(builder, BuildError::Code::FrameEdgeNotInline));
}

TEST(EffectDag, RejectsAsyncWriteNodeWithoutApply) {
  EffectDagBuilder builder;
  auto writer = std::make_shared<TestFakePlugin>(TestFakePlugin::Options{
      "w", EffectCategory::Overlay, true, false});
  builder.AddNode(NodeFrom("w", writer, NodeExecution::Async, 100));
  EXPECT_TRUE(BuildFails(builder, BuildError::Code::AsyncWriteNode));
}

TEST(EffectDag, AllowsAsyncAnalysisWithApplyResult) {
  auto plugin = std::make_shared<TestFakePlugin>(TestFakePlugin::Options{
      "face", EffectCategory::Analysis, true, true /*supports_apply*/});
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("face", plugin, NodeExecution::Async, 100, {"faces"}));

  std::shared_ptr<EffectDag> dag;
  BuildError err;
  ASSERT_TRUE(builder.Build(1, &dag, &err)) << err.message;
  ASSERT_EQ(dag->async_order.size(), 1u);
}

TEST(EffectDag, DisabledNodesAreDropped) {
  EffectDagBuilder builder;
  DagNode disabled = NodeFrom("off", MakeInlineWriter("off"),
                              NodeExecution::Inline, 1);
  disabled.enabled = false;
  builder.AddNode(std::move(disabled));
  builder.AddNode(NodeFrom("on", MakeInlineWriter("on"), NodeExecution::Inline,
                           2));
  std::shared_ptr<EffectDag> dag;
  BuildError err;
  ASSERT_TRUE(builder.Build(1, &dag, &err)) << err.message;
  ASSERT_EQ(dag->nodes.size(), 1u);
  EXPECT_EQ(dag->nodes[0].id, "on");
}

TEST(EffectDag, EmptyGraphIsRejected) {
  EffectDagBuilder builder;
  EXPECT_TRUE(BuildFails(builder, BuildError::Code::EmptyGraph));
}

TEST(EffectDag, FrameEdgeOrderingIsRespected) {
  // transform (frame writer) -> overlay (frame writer).
  auto transform = std::make_shared<TestFakePlugin>(TestFakePlugin::Options{
      "transform", EffectCategory::Transform, true, false});
  auto overlay = MakeInlineWriter("overlay");
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("overlay", overlay, NodeExecution::Inline, 1));
  builder.AddNode(NodeFrom("transform", transform, NodeExecution::Inline, 100));
  DagEdge e;
  e.from = "transform";
  e.to = "overlay";
  e.kind = EdgeKind::Frame;
  builder.AddEdge(e);

  std::shared_ptr<EffectDag> dag;
  BuildError err;
  ASSERT_TRUE(builder.Build(1, &dag, &err)) << err.message;
  ASSERT_EQ(dag->nodes.size(), 2u);
  EXPECT_EQ(dag->nodes[0].id, "transform");
  EXPECT_EQ(dag->nodes[1].id, "overlay");
  ASSERT_EQ(dag->inline_order.size(), 2u);
}
