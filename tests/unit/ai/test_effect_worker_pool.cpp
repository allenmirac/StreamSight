// Tests for EffectWorkerPool and ResultStore.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "effect/dag/EffectWorkerPool.h"
#include "effect/dag/ResultStore.h"

using namespace streamsight::effect;

namespace {

template <typename F>
bool WaitUntil(F pred, int timeout_ms = 2000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}

std::shared_ptr<EffectResult> MakeResult(const std::string& json,
                                         uint64_t generation,
                                         int64_t produced_at_us,
                                         int32_t ttl_ms) {
  auto r = std::make_shared<EffectResult>();
  r->plugin_name = "test";
  r->json_data = json;
  r->generation = generation;
  r->produced_at_us = produced_at_us;
  r->ttl_ms = ttl_ms;
  r->frame_id = 42;
  r->item_count = 1;
  return r;
}

}  // namespace

TEST(EffectWorkerPool, RunsTasksOnWorkers) {
  EffectWorkerPool pool(1, 8);
  std::atomic<int> runs{0};
  std::atomic<int> worker_id{-1};
  ASSERT_TRUE(pool.Submit("n", 1, [&](WorkerContext& ctx) {
    worker_id.store(ctx.worker_id);
    runs.fetch_add(1);
  }));
  EXPECT_TRUE(WaitUntil([&] { return runs.load() == 1; }));
  EXPECT_GE(worker_id.load(), 0);
  EXPECT_TRUE(WaitUntil([&] { return pool.Inflight() == 0; }));
}

TEST(EffectWorkerPool, EachWorkerHasIndependentContext) {
  EffectWorkerPool pool(2, 16);
  std::mutex mu;
  std::condition_variable cv;
  int started = 0;
  std::set<int> ids;

  auto blocking = [&](WorkerContext& ctx) {
    std::unique_lock<std::mutex> lock(mu);
    ids.insert(ctx.worker_id);
    ++started;
    cv.notify_all();
    cv.wait_for(lock, std::chrono::milliseconds(500),
                [&] { return started >= 2; });
  };
  ASSERT_TRUE(pool.Submit("a", 1, blocking));
  ASSERT_TRUE(pool.Submit("b", 2, blocking));
  EXPECT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(mu);
    return started >= 2;
  }));
  {
    std::lock_guard<std::mutex> lock(mu);
    EXPECT_EQ(ids.size(), 2u);
  }
  EXPECT_TRUE(WaitUntil([&] { return pool.Inflight() == 0; }));
}

TEST(EffectWorkerPool, BoundedQueueDropsOldest) {
  EffectWorkerPool pool(1, 2);
  std::mutex mu;
  std::condition_variable cv;
  bool release = false;
  std::atomic<bool> first_started{false};

  ASSERT_TRUE(pool.Submit("block", 1, [&](WorkerContext&) {
    first_started.store(true);
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&] { return release; });
  }));
  EXPECT_TRUE(WaitUntil([&] { return first_started.load(); }));

  std::vector<int> executed;
  for (int i = 2; i <= 5; ++i) {
    ASSERT_TRUE(pool.Submit("q", static_cast<uint64_t>(i),
                            [&, i](WorkerContext&) {
                              std::lock_guard<std::mutex> lock(mu);
                              executed.push_back(i);
                            }));
  }
  EXPECT_GE(pool.QueueDropped(), 1);
  {
    std::lock_guard<std::mutex> lock(mu);
    release = true;
  }
  cv.notify_all();
  EXPECT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(mu);
    return executed.size() >= 2;
  }));
  std::lock_guard<std::mutex> lock(mu);
  // The two oldest queued items (2, 3) were dropped; 4 and 5 must have run.
  EXPECT_EQ(executed.front(), 4);
  EXPECT_EQ(executed.back(), 5);
}

TEST(ResultStore, PublishAndGetFresh) {
  ResultStore store;
  store.SetCurrentGeneration(3);
  auto r = MakeResult("{\"faces\":[]}", 3, 1000000, 300);
  store.Publish("faces", r);

  auto got = store.GetFresh("faces", 1100000, 3);
  ASSERT_NE(got, nullptr);
  EXPECT_EQ(got->frame_id, 42);

  // Wrong generation is rejected.
  EXPECT_EQ(store.GetFresh("faces", 1100000, 4), nullptr);
  // TTL expiry is rejected.
  EXPECT_EQ(store.GetFresh("faces", 1000000 + 400000, 3), nullptr);
}

TEST(ResultStore, RejectsOldGenerationPublish) {
  ResultStore store;
  store.SetCurrentGeneration(5);
  store.Publish("faces", MakeResult("{}", 4, 1000, 300));
  EXPECT_EQ(store.GetLatest("faces"), nullptr);
}

TEST(ResultStore, SnapshotJsonHasAgeAndGeneration) {
  ResultStore store;
  store.SetCurrentGeneration(2);
  store.Publish("faces", MakeResult("{\"faces\":[1]}", 2, 1000000, 300));

  const std::string json = store.SnapshotJson(1200000);
  EXPECT_NE(json.find("\"faces\""), std::string::npos);
  EXPECT_NE(json.find("\"age_ms\":200"), std::string::npos);
  EXPECT_NE(json.find("\"generation\":2"), std::string::npos);
  EXPECT_NE(json.find("\"stale\":false"), std::string::npos);

  const std::string stale = store.SnapshotJson(2000000);
  EXPECT_NE(stale.find("\"stale\":true"), std::string::npos);
}
