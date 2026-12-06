// DagScheduler.h
// Per-stream effect DAG scheduler facade.
//
// OnFrame() runs on the media/AI thread. It injects the frame into the
// pull/activate DagRuntime and asks a sink for one output frame within the
// inline deadline. Async analysis is submitted but never awaited.

#ifndef STREAMSIGHT_EFFECT_DAG_DAG_SCHEDULER_H
#define STREAMSIGHT_EFFECT_DAG_DAG_SCHEDULER_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "DagRuntime.h"
#include "EffectDag.h"
#include "EffectMetrics.h"
#include "EffectWorkerPool.h"
#include "ResultStore.h"

namespace streamsight::effect {

// NodeStats is the same projection DagRuntime exposes; keep one definition so
// new counters cannot drift between the runtime and the public snapshot.
using NodeStats = NodeRuntimeStats;

struct FrameEffectSummary {
  std::string results_json = "{}";
  int64_t analysis_frame_id = -1;
  int64_t analysis_age_ms = -1;
  bool stale = false;
  int item_count = 0;
};

class DagScheduler {
 public:
  // |pool| must outlive the scheduler. Pass nullptr for a scheduler that only
  // runs inline nodes (useful in tests).
  DagScheduler(std::string stream_id, EffectWorkerPool* pool,
               int stream_fps = 25);
  ~DagScheduler();

  DagScheduler(const DagScheduler&) = delete;
  DagScheduler& operator=(const DagScheduler&) = delete;

  // Media/AI thread. Pulls one graph output within the inline deadline.
  // Never waits for async work.
  void OnFrame(FrameView frame, const PressureSnapshot& pressure);

  // Builder thread. Publishes the already-built + opened graph atomically.
  // Returns the generation in effect for the new plan.
  uint64_t ApplyDag(std::shared_ptr<const EffectDag> dag);

  std::shared_ptr<const EffectDag> CurrentDag() const;
  uint64_t CurrentGeneration() const;

  NodeStats GetNodeStats(const std::string& node_id) const;
  std::string SnapshotJson() const;

  std::string ResultsJson(int64_t now_us = 0) const;
  FrameEffectSummary FrameSummary(int64_t now_us = 0) const;

  ResultStore& Results() { return *results_; }
  const ResultStore& Results() const { return *results_; }

  uint64_t DeadlineMisses() const { return deadline_misses_.load(); }
  uint64_t FrameCount() const { return frame_counter_.load(); }

  static int64_t NowUs();

 private:
  struct PlanRuntime {
    std::shared_ptr<const EffectDag> dag; // 不可变的图定义（做什么）
    std::shared_ptr<DagRuntime> runtime;  // 有状态执行器（怎么做/正在做）
  };

  void SyncMetrics(const PlanRuntime& rt);
  void QueueRetirement(std::shared_ptr<const PlanRuntime> rt);
  void RetirementLoop();

  std::string stream_id_;
  int stream_fps_ = 25;
  EffectWorkerPool* pool_ = nullptr;
  std::shared_ptr<EffectMetrics> metrics_;
  std::shared_ptr<ResultStore> results_;

  std::shared_ptr<const PlanRuntime> plan_;

  std::atomic<uint64_t> next_generation_{0};
  std::atomic<uint64_t> frame_counter_{0};
  std::atomic<uint64_t> deadline_misses_{0};

  std::mutex retire_mutex_;
  std::condition_variable retire_cv_;
  std::vector<std::shared_ptr<const PlanRuntime>> retire_queue_;
  std::atomic<bool> retire_stop_{false};
  std::thread retire_thread_;
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_DAG_DAG_SCHEDULER_H
