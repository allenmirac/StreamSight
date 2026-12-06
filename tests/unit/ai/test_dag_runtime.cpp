// Tests for the pull/activate DagRuntime: pull semantics, PTS alignment,
// choke, time expressions and local graph patches.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "FakeEffectPlugins.h"
#include "effect/dag/DagRuntime.h"
#include "effect/dag/EffectDag.h"
#include "effect/dag/TimeExpr.h"

using namespace streamsight::effect;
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
  n.desc.produces = n.produces;
  n.desc.consumes = n.consumes;
  return n;
}

std::shared_ptr<FrameBuffer> Frame(int64_t frame_id, uint8_t fill = 0) {
  auto b = std::make_shared<FrameBuffer>();
  b->owned = std::make_shared<std::vector<uint8_t>>(4 * 4 * 3, fill);
  b->data = b->owned->data();
  b->width = 4;
  b->height = 4;
  b->linesize = 12;
  b->frame_id = frame_id;
  b->capture_time_us = 0;
  b->writable = true;
  return b;
}

struct RuntimeFixture {
  std::shared_ptr<EffectDag> dag;
  std::shared_ptr<ResultStore> store = std::make_shared<ResultStore>();
  std::shared_ptr<DagRuntime> runtime;
};

bool BuildDag(const EffectDagBuilder& builder, uint64_t generation,
              std::shared_ptr<EffectDag>* out) {
  BuildError err;
  if (!builder.Build(generation, out, &err)) {
    ADD_FAILURE() << "build failed: " << BuildErrorCodeName(err.code) << " "
                  << err.message;
    return false;
  }
  return true;
}

std::shared_ptr<DagRuntime> MakeRuntime(const std::shared_ptr<EffectDag>& dag,
                                        const std::shared_ptr<ResultStore>& s) {
  auto runtime =
      std::make_shared<DagRuntime>(dag, "test", nullptr, s);
  s->SetCurrentGeneration(dag->generation);
  return runtime;
}

int64_t FutureMs(int ms) { return DagRuntime::NowUs() + ms * 1000; }

size_t FindFrameLink(const EffectDag& dag, const std::string& from,
                     const std::string& to) {
  for (size_t i = 0; i < dag.links.size(); ++i) {
    const DagLink& l = dag.links[i];
    if (l.kind != EdgeKind::Frame || l.from_node == kExternalNode) continue;
    if (dag.nodes[l.from_node].id == from && dag.nodes[l.to_node].id == to) {
      return i;
    }
  }
  return static_cast<size_t>(-1);
}

}  // namespace

TEST(DagRuntime, SourceOnlyProducesWhenSinkPulls) {
  auto writer = MakeInlineWriter("writer");
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("writer", writer, NodeExecution::Inline, 10));
  std::shared_ptr<EffectDag> dag;
  ASSERT_TRUE(BuildDag(builder, 1, &dag));
  auto runtime = MakeRuntime(dag, std::make_shared<ResultStore>());

  // Injection alone must not run the node: no downstream request yet.
  runtime->PushSource(Frame(1), 0);
  EXPECT_EQ(writer->ProcessCalls(), 0);

  FrameEnvelope out;
  EXPECT_TRUE(runtime->PullSink(FutureMs(100), &out));
  EXPECT_EQ(writer->ProcessCalls(), 1);

  // Empty source: pull returns "not ready" without running anything.
  FrameEnvelope empty;
  EXPECT_FALSE(runtime->PullSink(FutureMs(10), &empty));
  EXPECT_EQ(writer->ProcessCalls(), 1);
}

TEST(DagRuntime, ActivatesReadyNodesInPriorityOrderOneStepAtATime) {
  std::mutex mu;
  std::vector<std::string> order;
  TestFakePlugin::Options a_opts;
  a_opts.name = "a";
  a_opts.category = EffectCategory::Analysis;
  a_opts.on_read = [&](const FrameView&, EffectResult*) {
    std::lock_guard<std::mutex> lock(mu);
    order.push_back("a");
    return true;
  };
  TestFakePlugin::Options b_opts = a_opts;
  b_opts.name = "b";
  b_opts.on_read = [&](const FrameView&, EffectResult*) {
    std::lock_guard<std::mutex> lock(mu);
    order.push_back("b");
    return true;
  };

  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("b", std::make_shared<TestFakePlugin>(b_opts),
                           NodeExecution::Inline, 20));
  builder.AddNode(NodeFrom("a", std::make_shared<TestFakePlugin>(a_opts),
                           NodeExecution::Inline, 10));
  std::shared_ptr<EffectDag> dag;
  ASSERT_TRUE(BuildDag(builder, 1, &dag));
  auto runtime = MakeRuntime(dag, std::make_shared<ResultStore>());

  runtime->PushSource(Frame(1), 0);
  FrameEnvelope out;
  runtime->PullSink(FutureMs(200), &out);

  ASSERT_EQ(order.size(), 2u);
  EXPECT_EQ(order[0], "a");
  EXPECT_EQ(order[1], "b");
}

TEST(DagRuntime, MultiInputWaitRunsOnlyWhenPtsMatches) {
  auto a = MakeInlineWriter("a");
  auto b = MakeInlineWriter("b");
  auto blend = MakeInlineWriter("blend");

  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("a", a, NodeExecution::Inline, 10));
  builder.AddNode(NodeFrom("b", b, NodeExecution::Inline, 20));
  builder.AddNode(NodeFrom("blend", blend, NodeExecution::Inline, 30));
  DagEdge ea;
  ea.from = "a";
  ea.to = "blend";
  ea.kind = EdgeKind::Frame;
  ea.policy = FrameAlignmentPolicy::Exact;
  DagEdge eb = ea;
  eb.from = "b";
  builder.AddEdge(ea);
  builder.AddEdge(eb);
  EffectBudget budget;
  budget.max_pts_skew_ms = 40;
  builder.SetBudget(budget);

  std::shared_ptr<EffectDag> dag;
  ASSERT_TRUE(BuildDag(builder, 1, &dag));
  auto runtime = MakeRuntime(dag, std::make_shared<ResultStore>());
  ASSERT_EQ(dag->source_nodes.size(), 2u);

  // Aligned PTS: the blend node runs once.
  runtime->PushSourceTo(dag->source_nodes[0], Frame(1), 100000);
  runtime->PushSourceTo(dag->source_nodes[1], Frame(2), 100000);
  FrameEnvelope out;
  EXPECT_TRUE(runtime->PullSink(FutureMs(200), &out));
  EXPECT_EQ(blend->ProcessCalls(), 1);
  runtime->EndFrame();

  // 80ms skew exceeds max_pts_skew_ms=40: Wait must not run.
  runtime->PushSourceTo(dag->source_nodes[0], Frame(3), 100000);
  runtime->PushSourceTo(dag->source_nodes[1], Frame(4), 180000);
  EXPECT_FALSE(runtime->PullSink(FutureMs(100), &out));
  EXPECT_EQ(blend->ProcessCalls(), 1);
  runtime->EndFrame();
}

TEST(DagRuntime, MultiInputFreezeLastUsesPreviousFrame) {
  auto a = MakeInlineWriter("a");
  auto b = MakeInlineWriter("b");
  auto blend = MakeInlineWriter("blend");

  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("a", a, NodeExecution::Inline, 10));
  builder.AddNode(NodeFrom("b", b, NodeExecution::Inline, 20));
  builder.AddNode(NodeFrom("blend", blend, NodeExecution::Inline, 30));
  DagEdge ea;
  ea.from = "a";
  ea.to = "blend";
  ea.kind = EdgeKind::Frame;
  ea.policy = FrameAlignmentPolicy::FreezeLast;
  DagEdge eb = ea;
  eb.from = "b";
  builder.AddEdge(ea);
  builder.AddEdge(eb);
  EffectBudget budget;
  budget.max_pts_skew_ms = 20;
  builder.SetBudget(budget);

  std::shared_ptr<EffectDag> dag;
  ASSERT_TRUE(BuildDag(builder, 1, &dag));
  auto runtime = MakeRuntime(dag, std::make_shared<ResultStore>());

  runtime->PushSourceTo(dag->source_nodes[0], Frame(1), 100000);
  runtime->PushSourceTo(dag->source_nodes[1], Frame(2), 100000);
  FrameEnvelope out;
  ASSERT_TRUE(runtime->PullSink(FutureMs(200), &out));
  ASSERT_EQ(blend->ProcessCalls(), 1);
  runtime->EndFrame();

  // Only B gets a new frame. A freezes its previous one.
  runtime->PushSourceTo(dag->source_nodes[1], Frame(3), 200000);
  EXPECT_TRUE(runtime->PullSink(FutureMs(200), &out));
  EXPECT_EQ(blend->ProcessCalls(), 2);
  runtime->EndFrame();
}

TEST(DagRuntime, MultiInputDropLateDropsLaggingFrames) {
  auto a = MakeInlineWriter("a");
  auto b = MakeInlineWriter("b");
  auto blend = MakeInlineWriter("blend");

  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("a", a, NodeExecution::Inline, 10));
  builder.AddNode(NodeFrom("b", b, NodeExecution::Inline, 20));
  builder.AddNode(NodeFrom("blend", blend, NodeExecution::Inline, 30));
  DagEdge ea;
  ea.from = "a";
  ea.to = "blend";
  ea.kind = EdgeKind::Frame;
  ea.policy = FrameAlignmentPolicy::DropLate;
  DagEdge eb = ea;
  eb.from = "b";
  builder.AddEdge(ea);
  builder.AddEdge(eb);
  EffectBudget budget;
  budget.max_pts_skew_ms = 20;
  builder.SetBudget(budget);

  std::shared_ptr<EffectDag> dag;
  ASSERT_TRUE(BuildDag(builder, 1, &dag));
  auto runtime = MakeRuntime(dag, std::make_shared<ResultStore>());

  runtime->PushSourceTo(dag->source_nodes[0], Frame(1), 100000);
  runtime->PushSourceTo(dag->source_nodes[1], Frame(2), 180000);
  FrameEnvelope out;
  EXPECT_FALSE(runtime->PullSink(FutureMs(100), &out));
  EXPECT_EQ(blend->ProcessCalls(), 0);

  const size_t link = FindFrameLink(*dag, "a", "blend");
  ASSERT_NE(link, static_cast<size_t>(-1));
  EXPECT_GE(runtime->GetLinkStats(link).dropped, 1u);
  runtime->EndFrame();
}

TEST(DagRuntime, LinkChokeIsPerLinkAndUnchokesOnConsume) {
  auto a = MakeInlineWriter("a");
  auto b = MakeInlineWriter("b");
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("a", a, NodeExecution::Inline, 10));
  builder.AddNode(NodeFrom("b", b, NodeExecution::Inline, 20));
  DagEdge e;
  e.from = "a";
  e.to = "b";
  e.kind = EdgeKind::Frame;
  e.high_watermark = 1;
  e.low_watermark = 0;
  builder.AddEdge(e);
  std::shared_ptr<EffectDag> dag;
  ASSERT_TRUE(BuildDag(builder, 1, &dag));

  auto store = std::make_shared<ResultStore>();
  store->SetCurrentGeneration(dag->generation);
  auto runtime = std::make_shared<DagRuntime>(dag, "test", nullptr, store);
  const size_t link = FindFrameLink(*dag, "a", "b");
  ASSERT_NE(link, static_cast<size_t>(-1));

  runtime->PushSource(Frame(1), 0);
  FrameEnvelope out;
  EXPECT_TRUE(runtime->PullSink(FutureMs(200), &out));
  EXPECT_EQ(b->ProcessCalls(), 1);
  const LinkRuntimeStats stats = runtime->GetLinkStats(link);
  EXPECT_GE(stats.choke_events, 1u);
  EXPECT_FALSE(stats.blocked);  // consumed -> unchoked
  EXPECT_LE(stats.frame_queue, 1u);
}

TEST(DagRuntime, UnusedAnalysisBranchIsNotPulled) {
  auto writer = MakeInlineWriter("writer");
  auto unused = MakeInlineAnalysis("unused");

  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("writer", writer, NodeExecution::Inline, 10));
  builder.AddNode(NodeFrom("unused", unused, NodeExecution::Inline, 20,
                           {"unused_key"}));
  std::shared_ptr<EffectDag> dag;
  ASSERT_TRUE(BuildDag(builder, 1, &dag));

  // Only the frame writer is reachable from a media sink.
  ASSERT_EQ(dag->active_source_nodes.size(), 1u);
  EXPECT_EQ(dag->nodes[dag->active_source_nodes[0]].id, "writer");
  ASSERT_EQ(dag->active_sink_nodes.size(), 1u);
  EXPECT_EQ(dag->nodes[dag->active_sink_nodes[0]].id, "writer");

  auto runtime = MakeRuntime(dag, std::make_shared<ResultStore>());
  runtime->PushSource(Frame(1), 0);
  // Even an explicit injection into the unused source must not run it.
  for (size_t i = 0; i < dag->nodes.size(); ++i) {
    if (dag->nodes[i].id == "unused") {
      runtime->PushSourceTo(i, Frame(2), 0);
    }
  }
  FrameEnvelope out;
  EXPECT_TRUE(runtime->PullSink(FutureMs(200), &out));
  EXPECT_EQ(writer->ProcessCalls(), 1);
  EXPECT_EQ(unused->ReadCalls(), 0);
  runtime->EndFrame();
}

TEST(DagRuntime, TimeExprPassesThroughOutsideWindow) {
  auto writer = MakeInlineWriter("writer");
  EffectDagBuilder builder;
  DagNode node = NodeFrom("writer", writer, NodeExecution::Inline, 10);
  node.enable_expr = "between(t,1,3)";
  builder.AddNode(node);
  std::shared_ptr<EffectDag> dag;
  ASSERT_TRUE(BuildDag(builder, 1, &dag));
  auto runtime = MakeRuntime(dag, std::make_shared<ResultStore>());

  FrameEnvelope out;
  runtime->PushSource(Frame(1), 500000);  // t=0.0 (first frame baseline)
  EXPECT_TRUE(runtime->PullSink(FutureMs(100), &out));
  EXPECT_EQ(writer->ProcessCalls(), 0);  // before window: pass-through
  runtime->EndFrame();

  runtime->PushSource(Frame(2), 2000000);  // t=1.5s
  EXPECT_TRUE(runtime->PullSink(FutureMs(100), &out));
  EXPECT_EQ(writer->ProcessCalls(), 1);
  runtime->EndFrame();

  runtime->PushSource(Frame(3), 4000000);  // t=3.5s
  EXPECT_TRUE(runtime->PullSink(FutureMs(100), &out));
  EXPECT_EQ(writer->ProcessCalls(), 1);  // after window: pass-through
}

TEST(TimeExprTest, ParsesAndEvaluates) {
  TimeExpr expr;
  std::string err;
  ASSERT_TRUE(TimeExpr::Parse("between(t,1,3)", &expr, &err)) << err;
  EXPECT_FALSE(expr.Evaluate(500000));
  EXPECT_TRUE(expr.Evaluate(1000000));
  EXPECT_TRUE(expr.Evaluate(2500000));
  EXPECT_FALSE(expr.Evaluate(4000000));

  ASSERT_TRUE(TimeExpr::Parse("after(t,2)", &expr, &err)) << err;
  EXPECT_FALSE(expr.Evaluate(1000000));
  EXPECT_TRUE(expr.Evaluate(2000000));

  ASSERT_TRUE(TimeExpr::Parse("before(t,2)", &expr, &err)) << err;
  EXPECT_TRUE(expr.Evaluate(1000000));
  EXPECT_FALSE(expr.Evaluate(2000000));

  ASSERT_TRUE(TimeExpr::Parse("always", &expr, &err)) << err;
  EXPECT_TRUE(expr.Evaluate(0));
  ASSERT_TRUE(TimeExpr::Parse("none", &expr, &err)) << err;
  EXPECT_FALSE(expr.Evaluate(0));

  EXPECT_FALSE(TimeExpr::Parse("between(t,1)", &expr, &err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(TimeExpr::Parse("bogus(t,1)", &expr, &err));
}

TEST(EffectDagBuild, RejectsInvalidTimeExpr) {
  EffectDagBuilder builder;
  DagNode node = NodeFrom("writer", MakeInlineWriter("writer"),
                          NodeExecution::Inline, 10);
  node.enable_expr = "between(t,1)";
  builder.AddNode(node);
  std::shared_ptr<EffectDag> dag;
  BuildError err;
  EXPECT_FALSE(builder.Build(1, &dag, &err));
  EXPECT_EQ(err.code, BuildError::Code::InvalidTimeExpr);
}

TEST(DagPatchTest, ReplacesLeafNodeByRebuildingGraph) {
  auto a = MakeInlineWriter("a");
  auto b = MakeInlineWriter("b");
  auto c = MakeInlineWriter("c");

  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("a", a, NodeExecution::Inline, 10));
  builder.AddNode(NodeFrom("b", b, NodeExecution::Inline, 20));
  DagEdge e;
  e.from = "a";
  e.to = "b";
  e.kind = EdgeKind::Frame;
  builder.AddEdge(e);
  std::shared_ptr<EffectDag> base;
  ASSERT_TRUE(BuildDag(builder, 1, &base));

  DagPatch patch;
  patch.remove_nodes = {"b"};
  patch.add_nodes.push_back(NodeFrom("c", c, NodeExecution::Inline, 20));

  std::shared_ptr<EffectDag> patched;
  BuildError err;
  ASSERT_TRUE(ApplyPatch(*base, patch, 2, &patched, &err)) << err.message;
  ASSERT_NE(patched, nullptr);
  EXPECT_EQ(patched->generation, 2u);
  ASSERT_EQ(patched->nodes.size(), 2u);
  EXPECT_EQ(patched->nodes[0].id, "a");
  EXPECT_EQ(patched->nodes[1].id, "c");
  // The edge to the removed node is gone.
  for (const auto& link : patched->links) {
    if (link.from_node == kExternalNode) continue;  // synthetic source link
    EXPECT_NE(patched->nodes[link.to_node].id, "b");
  }
}

TEST(DagPatchTest, RebuildsDeclaredEdgesFromRuntimeLinks) {
  // Base has both an implicit LatestResult edge (from consumes) and an
  // explicit Frame edge whose policy is normalized to Wait. A patch that
  // leaves them untouched must preserve both, including the normalized
  // policy, even though the published graph no longer stores DagEdge.
  EffectDagBuilder builder;
  builder.AddNode(NodeFrom("face", MakeInlineAnalysis("face"),
                           NodeExecution::Inline, 30, {"faces"}));
  builder.AddNode(NodeFrom("src", MakeInlineWriter("src"),
                           NodeExecution::Inline, 10));
  builder.AddNode(NodeFrom("sink", MakeInlineWriter("sink"),
                           NodeExecution::Inline, 20, {}, {"faces"}));
  DagEdge frame_edge;
  frame_edge.from = "src";
  frame_edge.to = "sink";
  frame_edge.kind = EdgeKind::Frame;
  builder.AddEdge(frame_edge);

  std::shared_ptr<EffectDag> base;
  ASSERT_TRUE(BuildDag(builder, 1, &base));

  DagPatch patch;
  patch.add_nodes.push_back(NodeFrom("extra", MakeInlineWriter("extra"),
                                     NodeExecution::Inline, 40));
  std::shared_ptr<EffectDag> patched;
  BuildError err;
  ASSERT_TRUE(ApplyPatch(*base, patch, 2, &patched, &err)) << err.message;

  int latest_edges = 0;
  int frame_edges = 0;
  for (const auto& link : patched->links) {
    if (link.from_node == kExternalNode) continue;
    const std::string& from = patched->nodes[link.from_node].id;
    const std::string& to = patched->nodes[link.to_node].id;
    if (link.kind == EdgeKind::LatestResult) {
      ++latest_edges;
      EXPECT_EQ(from, "face");
      EXPECT_EQ(to, "sink");
      EXPECT_EQ(link.result_key, "faces");
    } else if (link.kind == EdgeKind::Frame) {
      ++frame_edges;
      EXPECT_EQ(from, "src");
      EXPECT_EQ(to, "sink");
      EXPECT_EQ(link.policy, FrameAlignmentPolicy::Exact);
    }
  }
  EXPECT_EQ(latest_edges, 1);
  EXPECT_EQ(frame_edges, 1);
}
