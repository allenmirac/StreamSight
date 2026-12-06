// EffectWorkerPool.cpp

#include "EffectWorkerPool.h"

#include <algorithm>
#include <exception>
#include <iostream>

#if defined(__has_include)
#if __has_include(<opencv2/core.hpp>)
#include <opencv2/core.hpp>
#define STREAMSIGHT_WORKER_HAS_OPENCV 1
#endif
#endif

namespace streamsight::effect {

EffectWorkerPool::EffectWorkerPool(int workers, int queue_capacity)
    : capacity_(queue_capacity > 0 ? queue_capacity : 1) {
  if (workers < 1) workers = 1;
  contexts_.reserve(static_cast<size_t>(workers));
  threads_.reserve(static_cast<size_t>(workers));
  for (int i = 0; i < workers; ++i) {
    StartWorker(next_worker_id_++);
  }
}

EffectWorkerPool::~EffectWorkerPool() { Stop(); }

void EffectWorkerPool::StartWorker(int worker_id) {
  auto ctx = std::make_unique<WorkerContext>();
  ctx->worker_id = worker_id;
  WorkerContext* raw = ctx.get();
  contexts_.push_back(std::move(ctx));
  threads_.emplace_back([this, raw] { WorkerLoop(raw); });
}

bool EffectWorkerPool::Submit(std::string node_id, uint64_t seq, Task task) {
  if (!task) return false;
  if (stop_.load()) return false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_.load()) return false;
    if (static_cast<int>(queue_.size()) >= capacity_) {
      queue_.pop_front();
      queue_dropped_.fetch_add(1);
      queue_depth_.fetch_sub(1);
    }
    WorkItem item;
    item.node_id = std::move(node_id);
    item.seq = seq;
    item.task = std::move(task);
    queue_.push_back(std::move(item));
    queue_depth_.fetch_add(1);
  }
  cv_.notify_one();
  return true;
}

void EffectWorkerPool::WorkerLoop(WorkerContext* ctx) {
#ifdef STREAMSIGHT_WORKER_HAS_OPENCV
  // Keep one worker <=> one CPU core for DNN work. Parallelism lives in the
  // worker count, not in OpenCV-internal thread pools.
  cv::setNumThreads(1);
#endif
  while (true) {
    WorkItem item;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] { return stop_.load() || !queue_.empty(); });
      if (queue_.empty()) {
        if (stop_.load()) return;
        continue;
      }
      item = std::move(queue_.front());
      queue_.pop_front();
      queue_depth_.fetch_sub(1);
    }
    inflight_.fetch_add(1);
    try {
      item.task(*ctx);
    } catch (const std::exception& e) {
      std::cerr << "[EffectWorkerPool] task exception for " << item.node_id
                << ": " << e.what() << std::endl;
    } catch (...) {
      std::cerr << "[EffectWorkerPool] unknown task exception for "
                << item.node_id << std::endl;
    }
    inflight_.fetch_sub(1);
  }
}

void EffectWorkerPool::Stop() {
  if (stop_.exchange(true)) return;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
    queue_depth_.store(0);
  }
  cv_.notify_all();
  for (auto& t : threads_) {
    if (t.joinable()) t.join();
  }
  threads_.clear();
}

EffectWorkerPool& SharedEffectWorkerPool() {
  // Scale with the machine but keep the pool bounded: one task in flight per
  // worker, and no OpenCV-internal oversubscription (see WorkerLoop).
  unsigned cores = std::thread::hardware_concurrency();
  if (cores == 0) cores = 4;
  int workers = static_cast<int>(std::min<unsigned>(8, std::max<unsigned>(2, cores / 2)));
  static EffectWorkerPool pool(workers, 64);
  return pool;
}

}  // namespace streamsight::effect
