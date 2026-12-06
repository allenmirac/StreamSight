// EffectWorkerPool.h
// Process-level bounded worker pool for asynchronous effect analysis.
//
// Each worker has its own WorkerContext. Future model pools plug in there;
// cv::dnn::Net objects must never be shared across workers.

#ifndef STREAMSIGHT_EFFECT_DAG_EFFECT_WORKER_POOL_H
#define STREAMSIGHT_EFFECT_DAG_EFFECT_WORKER_POOL_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace streamsight::effect {

struct WorkerContext {
  int worker_id = 0;
  // Per-worker resources. Do NOT share cv::dnn::Net across workers.
  // This map is the only place future model pools plug in.
  std::unordered_map<std::string, std::shared_ptr<void>> resources;
};

// 进程级有界执行器，根据((node_id, seq, task))来调度
class EffectWorkerPool {
 public:
  using Task = std::function<void(WorkerContext&)>;

  explicit EffectWorkerPool(int workers, int queue_capacity = 64);
  ~EffectWorkerPool();

  EffectWorkerPool(const EffectWorkerPool&) = delete;
  EffectWorkerPool& operator=(const EffectWorkerPool&) = delete;

  // Enqueues a task. When the bounded queue is full the oldest queued task
  // is discarded (latest-wins for analysis work). Returns false only when
  // the pool is stopped.
  bool Submit(std::string node_id, uint64_t seq, Task task);

  int QueueDepth() const { return queue_depth_.load(); }
  int Inflight() const { return inflight_.load(); }
  int WorkerCount() const { return static_cast<int>(threads_.size()); }
  int QueueDropped() const { return queue_dropped_.load(); }

  void Stop();

 private:
  struct WorkItem {
    std::string node_id;
    uint64_t seq = 0;
    Task task;
  };

  void WorkerLoop(WorkerContext* ctx);
  void StartWorker(int worker_id);

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<WorkItem> queue_;
  int capacity_ = 64;
  std::atomic<bool> stop_{false};
  std::atomic<int> queue_depth_{0};
  std::atomic<int> inflight_{0};
  std::atomic<int> queue_dropped_{0};
  std::vector<std::thread> threads_;
  std::vector<std::unique_ptr<WorkerContext>> contexts_;
  int next_worker_id_ = 0;
};

// Lazily-created process-wide pool (default: 2 workers).
EffectWorkerPool& SharedEffectWorkerPool();

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_DAG_EFFECT_WORKER_POOL_H
