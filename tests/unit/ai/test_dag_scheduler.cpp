// Tests for DagScheduler: inline/async phases, strict/latest, sampling,
// budget, pressure, TTL and breaker isolation.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "FakeEffectPlugins.h"
#include "effect/dag/DagScheduler.h"

using namespace streamsight::effect;
using streamsight::effect::test::MakeAsyncAnalysis;
using streamsight::effect::test::MakeInlineAnalysis;
using streamsight::effect::test::MakeInlineWriter;
using streamsight::effect::test::TestFakePlugin;

namespace {

template <typename F>
bool WaitUntil(F pred, int timeout_ms = 3000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}

DagNode MakeNode(const std::string& id,
                 const std::shared_ptr<TestFakePlugin>& plugin,
                 NodeExecution exec, int priority,
                 std::vector<std::string> produces = {},
                 std::vector<std::string> consumes = {}) {
  DagNode n;
  n.id = id;
  n.type = plugin->Name();
  n.plugin = plugin;
  n.desc = plugin->Descriptor();
  n.execution = exec;
  n.priority = priority;
  n.produces = std::move(produces);
  n.consumes = std::move(consumes);
  n.desc.produces = n.produces;
  n.desc.consumes = n.consumes;
  return n;
}

std::shared_ptr<EffectDag> BuildDag(
    const EffectDagBuilder& builder, uint64_t generation = 1) {
  std::shared_ptr<EffectDag> dag;
  BuildError err;
  EXPECT_TRUE(builder.Build(generation, &dag, &err)) << err.message;
  return dag;
}

FrameView MakeFrame(std::vector<uint8_t>& buffer, int64_t frame_id) {
  FrameView f;
  f.data = buffer.data();
  f.width = 4;
  f.height = 4;
  f.linesize = 12;
  f.frame_id = frame_id;
  f.writable = true;
  return f;
}

PressureSnapshot Pressure(float decode = 0.0f, float process = 0.0f,
                          int64_t now_us = 0) {
  PressureSnapshot p;
  p.decode_fill = decode;
  p.process_fill = process;
  p.now_us = now_us;
  p.stream_fps = 25;
  return p;
}

}  // namespace

TEST(DagScheduler, InlineWriterRunsAndMutatesFrame) {
  auto writer = MakeInlineWriter("writer");
  EffectDagBuilder builder;
  builder.AddNode(MakeNode("writer", writer, NodeExecution::Inline, 10));
  auto dag = BuildDag(builder);
  ASSERT_NE(dag, nullptr);

  DagScheduler scheduler("s", nullptr, 25);
  EXPECT_EQ(scheduler.ApplyDag(dag), 1u);
  ASSERT_NE(scheduler.CurrentDag(), nullptr);

  std::vector<uint8_t> pixels(48, 0);
  auto frame = MakeFrame(pixels, 1);
  scheduler.OnFrame(frame, Pressure());

  EXPECT_EQ(writer->ProcessCalls(), 1);
  EXPECT_NE(pixels[24], 0);  // fake writes the middle row
  auto stats = scheduler.GetNodeStats("writer");
  EXPECT_EQ(stats.calls, 1u);
  EXPECT_EQ(stats.errors, 0u);
}

TEST(DagScheduler, AsyncAnalysisThenApplyLatestResult) {
  auto face = std::make_shared<TestFakePlugin>(TestFakePlugin::Options{
      "face", EffectCategory::Analysis, true /*modifies*/, true /*apply*/});
  EffectDagBuilder builder;
  builder.AddNode(
      MakeNode("face", face, NodeExecution::Async, 100, {"faces"}));
  auto dag = BuildDag(builder);

  EffectWorkerPool pool(1, 16);
  DagScheduler scheduler("s", &pool, 25);
  ASSERT_EQ(scheduler.ApplyDag(dag), 1u);

  std::vector<uint8_t> pixels(48, 0);
  scheduler.OnFrame(MakeFrame(pixels, 1), Pressure());
  ASSERT_TRUE(WaitUntil([&] {
    return scheduler.Results().GetLatest("faces") != nullptr;
  }));
  ASSERT_TRUE(WaitUntil([&] { return pool.Inflight() == 0; }));

  const uint8_t before = pixels[0];
  scheduler.OnFrame(MakeFrame(pixels, 2), Pressure());
  EXPECT_GE(face->ApplyCalls(), 1);
  EXPECT_NE(pixels[0], before);  // ApplyResult writes inline
  EXPECT_EQ(face->LastApplyGeneration(), 1);
}

TEST(DagScheduler, StrictConsumerRunsOnlyWhenProducerProduced) {
  auto producer =
      std::make_shared<TestFakePlugin>(TestFakePlugin::Options{
          "producer", EffectCategory::Analysis, false, false});
  auto consumer = MakeInlineWriter("consumer");

  EffectDagBuilder builder;
  builder.AddNode(MakeNode("producer", producer, NodeExecution::Inline, 100,
                           {"k"}));
  builder.AddNode(MakeNode("consumer", consumer, NodeExecution::Inline, 10, {},
                           {"k"}));
  DagEdge e;
  e.from = "producer";
  e.to = "consumer";
  e.kind = EdgeKind::StrictResult;
  e.result_key = "k";
  builder.AddEdge(e);
  auto dag = BuildDag(builder);

  DagScheduler scheduler("s", nullptr, 25);
  scheduler.ApplyDag(dag);
  std::vector<uint8_t> pixels(48, 0);
  scheduler.OnFrame(MakeFrame(pixels, 1), Pressure());

  EXPECT_EQ(producer->ReadCalls(), 1);
  EXPECT_EQ(consumer->ProcessCalls(), 1);
}

TEST(DagScheduler, StrictConsumerSkippedWhenProducerFails) {
  TestFakePlugin::Options popts;
  popts.name = "producer";
  popts.category = EffectCategory::Analysis;
  popts.read_only_ok = false;
  auto producer = std::make_shared<TestFakePlugin>(popts);
  auto consumer = MakeInlineWriter("consumer");

  EffectDagBuilder builder;
  builder.AddNode(MakeNode("producer", producer, NodeExecution::Inline, 100,
                           {"k"}));
  builder.AddNode(MakeNode("consumer", consumer, NodeExecution::Inline, 10, {},
                           {"k"}));
  DagEdge e;
  e.from = "producer";
  e.to = "consumer";
  e.kind = EdgeKind::StrictResult;
  e.result_key = "k";
  builder.AddEdge(e);
  auto dag = BuildDag(builder);

  DagScheduler scheduler("s", nullptr, 25);
  scheduler.ApplyDag(dag);
  std::vector<uint8_t> pixels(48, 0);
  scheduler.OnFrame(MakeFrame(pixels, 1), Pressure());
  EXPECT_EQ(producer->ReadCalls(), 1);
  EXPECT_EQ(consumer->ProcessCalls(), 0);
}

TEST(DagScheduler, SamplingLimitsAsyncSubmissions) {
  auto analysis = MakeAsyncAnalysis("analysis");
  EffectDagBuilder builder;
  builder.AddNode(MakeNode("analysis", analysis, NodeExecution::Async, 100,
                           {"k"}));
  builder.SetBudget(EffectBudget{});
  auto dag = BuildDag(builder);

  EffectWorkerPool pool(1, 64);
  DagScheduler scheduler("s", &pool, 25);
  DagNode* node = &dag->nodes[0];
  node->sample_fps = 5;  // modify before publication (plan still local)
  scheduler.ApplyDag(dag);

  std::vector<uint8_t> pixels(48, 0);
  const int64_t start = 1000000;
  for (int i = 0; i < 25; ++i) {
    auto f = MakeFrame(pixels, i + 1);
    f.capture_time_us = 0;  // disable queue-deadline check in this test
    scheduler.OnFrame(f, Pressure(0, 0, start + i * 40000));
    // Let the pool finish before advancing the synthetic clock so this test
    // measures the sampling gate, not inflight backpressure.
    WaitUntil(
        [&] { return scheduler.GetNodeStats("analysis").inflight == 0; }, 100);
  }
  ASSERT_TRUE(WaitUntil([&] {
    return pool.Inflight() == 0 &&
           scheduler.GetNodeStats("analysis").inflight == 0;
  }));
  const auto stats = scheduler.GetNodeStats("analysis");
  EXPECT_GE(stats.calls, 4u);
  EXPECT_LE(stats.calls, 6u);  // 5 fps over 1 second
}

TEST(DagScheduler, SlowAnalysisDownsamplesInsteadOfSkippingForever) {
  // 20ms task, 15ms/frame amortized budget, 25fps: max_sample_fps =
  // 15*1000*25/20000 = 18.75. Arrival is 25fps, so the node must still run
  // (not be permanently skipped) but less often than every frame.
  auto analysis = MakeAsyncAnalysis("slow", 20000);
  EffectDagBuilder builder;
  DagNode node =
      MakeNode("slow", analysis, NodeExecution::Async, 100, {"k"});
  node.sample_fps = 0;
  builder.AddNode(node);
  EffectBudget budget;
  budget.ai_frame_ms = 15;
  budget.inline_ms = 10;
  budget.task_ms = 100;
  builder.SetBudget(budget);
  std::shared_ptr<EffectDag> dag;
  BuildError err;
  ASSERT_TRUE(builder.Build(1, &dag, &err)) << err.message;

  EffectWorkerPool pool(1, 64);
  DagScheduler scheduler("s", &pool, 25);
  scheduler.ApplyDag(dag);

  std::vector<uint8_t> pixels(48, 0);
  const int64_t start = 1000000;
  const int frames = 100;  // 4 seconds at 25fps
  for (int i = 0; i < frames; ++i) {
    auto f = MakeFrame(pixels, i + 1);
    f.capture_time_us = start + i * 40000;
    scheduler.OnFrame(f, Pressure(0, 0, start + i * 40000));
    WaitUntil([&] {
      return scheduler.GetNodeStats("slow").inflight == 0;
    });
  }
  ASSERT_TRUE(WaitUntil([&] {
    return pool.Inflight() == 0 &&
           scheduler.GetNodeStats("slow").inflight == 0;
  }));
  const auto stats = scheduler.GetNodeStats("slow");
  EXPECT_GT(stats.calls, 0u);       // never permanently disabled
  EXPECT_LT(stats.calls, 100u);     // actually downsampled
  EXPECT_GE(stats.skipped_sample, 1u);
}

TEST(DagScheduler, LatestWinsDropsSupersededTasks) {
  auto analysis = std::make_shared<TestFakePlugin>(TestFakePlugin::Options{
      "analysis", EffectCategory::Analysis, false, false, true /*thread_safe*/});
  EffectDagBuilder builder;
  DagNode n = MakeNode("analysis", analysis, NodeExecution::Async, 100, {"k"});
  n.sample_fps = 0;
  builder.AddNode(n);
  auto dag = BuildDag(builder);

  EffectWorkerPool pool(1, 16);
  DagScheduler scheduler("s", &pool, 25);
  scheduler.ApplyDag(dag);

  // Block the only worker so all three submissions pile up in the queue.
  std::mutex mu;
  std::condition_variable cv;
  bool release = false;
  std::atomic<bool> blocker_started{false};
  ASSERT_TRUE(pool.Submit("blocker", 0, [&](WorkerContext&) {
    blocker_started.store(true);
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&] { return release; });
  }));
  ASSERT_TRUE(WaitUntil([&] { return blocker_started.load(); }));

  std::vector<uint8_t> pixels(48, 0);
  for (int i = 0; i < 3; ++i) {
    scheduler.OnFrame(MakeFrame(pixels, i + 1), Pressure());
  }
  {
    std::lock_guard<std::mutex> lock(mu);
    release = true;
  }
  cv.notify_all();
  ASSERT_TRUE(WaitUntil([&] {
    return pool.Inflight() == 0 &&
           scheduler.GetNodeStats("analysis").inflight == 0;
  }));

  const auto stats = scheduler.GetNodeStats("analysis");
  EXPECT_GE(stats.stale_results, 1u);
  EXPECT_LE(analysis->ReadCalls(), 1);
}

TEST(DagScheduler, ExpiredResultIsNotApplied) {
  auto face = std::make_shared<TestFakePlugin>(TestFakePlugin::Options{
      "face", EffectCategory::Analysis, true, true});
  EffectDagBuilder builder;
  builder.AddNode(MakeNode("face", face, NodeExecution::Async, 100, {"faces"}));
  auto dag = BuildDag(builder);

  DagScheduler scheduler("s", nullptr, 25);
  const uint64_t gen = scheduler.ApplyDag(dag);

  auto stale = std::make_shared<EffectResult>();
  stale->generation = gen;
  stale->produced_at_us = DagScheduler::NowUs() - 2000 * 1000;
  stale->ttl_ms = 300;
  stale->frame_id = 1;
  scheduler.Results().Publish("faces", stale);

  std::vector<uint8_t> pixels(48, 0);
  scheduler.OnFrame(MakeFrame(pixels, 2), Pressure());
  EXPECT_EQ(face->ApplyCalls(), 0);
  EXPECT_GE(scheduler.GetNodeStats("face").stale_results, 1u);
}

TEST(DagScheduler, InlineBudgetSkipsNonCriticalNode) {
  TestFakePlugin::Options slow_opts;
  slow_opts.name = "slow";
  slow_opts.category = EffectCategory::Analysis;
  slow_opts.read_only_us = 3000;  // 3 ms
  auto slow = std::make_shared<TestFakePlugin>(slow_opts);
  auto cheap = MakeInlineAnalysis("cheap");

  EffectDagBuilder builder;
  DagNode slow_node =
      MakeNode("slow", slow, NodeExecution::Inline, 1, {"a"});
  slow_node.critical = true;  // never budget-skipped
  builder.AddNode(slow_node);
  builder.AddNode(MakeNode("cheap", cheap, NodeExecution::Inline, 2, {"b"}));
  EffectBudget budget;
  budget.inline_ms = 2;
  builder.SetBudget(budget);
  auto dag = BuildDag(builder);

  DagScheduler scheduler("s", nullptr, 25);
  scheduler.ApplyDag(dag);

  std::vector<uint8_t> pixels(48, 0);
  scheduler.OnFrame(MakeFrame(pixels, 1), Pressure());
  const auto stats = scheduler.GetNodeStats("cheap");
  EXPECT_GE(stats.skipped_budget, 1u);
  EXPECT_EQ(cheap->ReadCalls(), 0);
}

TEST(DagScheduler, HighPressureSkipsAsyncButKeepsWrites) {
  auto analysis = MakeAsyncAnalysis("analysis");
  auto writer = MakeInlineWriter("writer");
  EffectDagBuilder builder;
  // The writer consumes the analysis result so the branch is reachable from
  // a media sink (unreachable analysis branches are not pulled at all).
  builder.AddNode(MakeNode("analysis", analysis, NodeExecution::Async, 100,
                           {"k"}));
  builder.AddNode(
      MakeNode("writer", writer, NodeExecution::Inline, 10, {}, {"k"}));
  auto dag = BuildDag(builder);

  EffectWorkerPool pool(1, 16);
  DagScheduler scheduler("s", &pool, 25);
  scheduler.ApplyDag(dag);

  std::vector<uint8_t> pixels(48, 0);
  scheduler.OnFrame(MakeFrame(pixels, 1), Pressure(0.0f, 0.95f));
  EXPECT_EQ(analysis->ReadCalls(), 0);
  EXPECT_GE(scheduler.GetNodeStats("analysis").skipped_pressure, 1u);
  EXPECT_EQ(writer->ProcessCalls(), 1);
}

TEST(DagScheduler, BreakerOpensAfterRepeatedFailures) {
  auto failing = std::make_shared<TestFakePlugin>(TestFakePlugin::Options{
      "failing", EffectCategory::Analysis, false, false, false, 0, 0, 0, true});
  EffectDagBuilder builder;
  builder.AddNode(
      MakeNode("failing", failing, NodeExecution::Async, 100, {"k"}));
  auto dag = BuildDag(builder);

  EffectWorkerPool pool(1, 32);
  DagScheduler scheduler("s", &pool, 25);
  scheduler.ApplyDag(dag);

  std::vector<uint8_t> pixels(48, 0);
  for (int i = 0; i < 6; ++i) {
    scheduler.OnFrame(MakeFrame(pixels, i + 1), Pressure());
    WaitUntil([&] {
      return pool.Inflight() == 0 &&
             scheduler.GetNodeStats("failing").inflight == 0;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  auto stats = scheduler.GetNodeStats("failing");
  EXPECT_GE(stats.errors, 3u);
  EXPECT_TRUE(stats.breaker_open);
}

TEST(DagScheduler, SnapshotJsonContainsDagAndNodeHealth) {
  auto writer = MakeInlineWriter("writer");
  EffectDagBuilder builder;
  builder.AddNode(MakeNode("writer", writer, NodeExecution::Inline, 10));
  auto dag = BuildDag(builder, 9);

  DagScheduler scheduler("stream-a", nullptr, 25);
  scheduler.ApplyDag(dag);
  std::vector<uint8_t> pixels(48, 0);
  scheduler.OnFrame(MakeFrame(pixels, 1), Pressure());

  const std::string json = scheduler.SnapshotJson();
  EXPECT_NE(json.find("\"generation\":9"), std::string::npos);
  EXPECT_NE(json.find("\"writer\""), std::string::npos);
  EXPECT_NE(json.find("\"calls\":1"), std::string::npos);
  EXPECT_NE(json.find("\"budget\""), std::string::npos);
}
