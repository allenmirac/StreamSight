// DagRuntime.h
// Pull/activate event-driven runtime for an EffectDag.
//
// Design follows the FFmpeg filtergraph model: a sink requests a frame, the
// request propagates upstream, and `Activate()` performs a single processing
// step for one node. The ready queue (priority ordered) decides which node to
// activate next; the topological order is only used when building the graph.
//
// Every link has a bounded frame queue, a PTS, `frame_wanted_out`, `blocked`
// (choke) and `last_frame`/`last_result`. Analysis nodes produce results;
// render nodes consume the latest cached result and never wait for async work.

#ifndef STREAMSIGHT_EFFECT_DAG_DAG_RUNTIME_H
#define STREAMSIGHT_EFFECT_DAG_DAG_RUNTIME_H

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <unordered_map>
#include <vector>

#include "EffectDag.h"
#include "EffectWorkerPool.h"
#include "ResultStore.h"
#include "TimeExpr.h"

namespace streamsight::effect {

// 媒体管线每帧喂给运行时背压的外部信号
struct PressureSnapshot {
  float decode_fill = 0.0f;
  float process_fill = 0.0f;
  float start_drop_ratio = 0.75f;
  int64_t now_us = 0;
  int stream_fps = 25;
};

// 帧负载
struct FrameEnvelope {
  std::shared_ptr<FrameBuffer> buffer;
  int64_t pts_us = 0;
};

// 结果负载
struct ResultEnvelope {
  EffectResult result;
  int64_t pts_us = 0;
};

// 
struct LinkRuntimeStats {
  size_t frame_queue = 0;
  size_t result_queue = 0;
  bool blocked = false;
  uint64_t choke_events = 0;
  uint64_t dropped = 0;
  int64_t pts_skew_ms = 0;
};

// NodeRuntime的只读区域
struct NodeRuntimeStats {
  uint64_t calls = 0, errors = 0, timeouts = 0;
  uint64_t skipped_sample = 0, skipped_budget = 0, skipped_pressure = 0;
  uint64_t skipped_disabled = 0;
  uint64_t stale_results = 0, cache_hits = 0, queue_dropped = 0;
  int64_t ewma_us = 0;
  int inflight = 0;
  bool breaker_open = false;
  int64_t last_result_age_ms = -1;
};

class DagRuntime : public std::enable_shared_from_this<DagRuntime> {
 public:
  DagRuntime(std::shared_ptr<const EffectDag> dag, std::string stream_id,
             EffectWorkerPool* pool, std::shared_ptr<ResultStore> store);
  ~DagRuntime();

  DagRuntime(const DagRuntime&) = delete;
  DagRuntime& operator=(const DagRuntime&) = delete;

  // ── Source injection ───────────────────────────────────────────────────
  // Injects one external frame into every source node.
  bool PushSource(std::shared_ptr<FrameBuffer> frame, int64_t pts_us);

  // Injects one external frame into a single source node (multi-source test
  // and multi-input alignment support).
  bool PushSourceTo(size_t source_node, std::shared_ptr<FrameBuffer> frame,
                    int64_t pts_us);

  // ── Sink pull ──────────────────────────────────────────────────────────
  // Requests one output frame. Returns false when no frame could be produced
  // before |deadline_us| (steady-clock microseconds).
  bool PullSink(int64_t deadline_us, FrameEnvelope* out);

  // Drops leftover borrowed frames at the end of a media call. Owned copies
  // used by FreezeLast links are preserved.
  void EndFrame();

  // ── Async completion (worker thread) ───────────────────────────────────
  void OnAsyncDone(size_t node_index, uint64_t seq, EffectResult result,
                   bool ok, int64_t elapsed_us, bool timed_out, int64_t pts_us,
                   int64_t frame_id);

  void SetPressure(const PressureSnapshot& pressure, int64_t now_us);

  // ── Introspection ──────────────────────────────────────────────────────
  const EffectDag& Dag() const { return *dag_; }
  bool GetNodeStats(const std::string& node_id, NodeRuntimeStats* out) const;
  LinkRuntimeStats GetLinkStats(size_t link_index) const;
  size_t LinkCount() const { return links_.size(); }
  const DagLink& Link(size_t index) const { return dag_->links[index]; }
  uint64_t DeadlineMisses() const {
    return deadline_misses_.load(std::memory_order_relaxed);
  }
  uint64_t ActivatedTotal() const {
    return activated_total_.load(std::memory_order_relaxed);
  }
  uint64_t ActivateNotReadyTotal() const {
    return activate_not_ready_total_.load(std::memory_order_relaxed);
  }
  uint64_t PullRequests() const {
    return pull_requests_.load(std::memory_order_relaxed);
  }
  int64_t LastInlineUs() const {
    return last_inline_us_.load(std::memory_order_relaxed);
  }

  static int64_t NowUs();

 private:
  // DagLink的运行时状态
  struct LinkState {
    // 有界队列
    std::deque<FrameEnvelope> frames;
    std::deque<ResultEnvelope> results;
    // 存储最新的结果
    FrameEnvelope last_frame;
    ResultEnvelope last_result;
    bool has_last_frame = false;
    bool has_last_result = false;
    // 上游 demand 标记
    bool frame_wanted_out = false;
    // 高低水位背压，ForwardFrame 遇到Block直接不推
    bool blocked = false;
    uint64_t choke_events = 0;
    // 诊断计数
    uint64_t dropped = 0;

    int64_t last_pts_us = -1;
    int64_t pts_skew_ms = 0;
  };

  // 节点的运行状态
  struct NodeState {
    // 调度
    bool ready = false;
    int priority = 100;
    // 异步生命周期
    std::atomic<int> inflight{0};
    std::atomic<uint64_t> latest_seq{0};
    std::atomic<int64_t> last_submit_us{0};
    std::atomic<int64_t> last_result_us{0};
    // 健康度
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> timeouts{0};
    std::atomic<uint64_t> skipped_sample{0};
    std::atomic<uint64_t> skipped_budget{0};
    std::atomic<uint64_t> skipped_pressure{0};
    std::atomic<uint64_t> skipped_disabled{0};
    std::atomic<uint64_t> stale_results{0};
    std::atomic<uint64_t> cache_hits{0};
    std::atomic<uint64_t> queue_dropped{0};
    std::atomic<int64_t> ewma_us{0};
    std::atomic<bool> breaker_open{false};
    std::atomic<int64_t> breaker_open_until_us{0};
    std::atomic<int> fail_streak{0};
    std::atomic<int> window_fail{0};
    std::atomic<int> window_total{0};
  };

  struct ReadyItem {
    int priority = 100;
    size_t node = 0;
  };
  struct ReadyGreater {
    bool operator()(const ReadyItem& a, const ReadyItem& b) const {
      if (a.priority != b.priority) return a.priority > b.priority;
      return a.node > b.node;
    }
  };

  void MarkReadyLocked(size_t node);
  bool Activate(size_t node, int64_t now_us);
  bool TryConsumeAlignedLocked(size_t node, int64_t now_us,
                               std::vector<FrameEnvelope>* inputs);
  void RequeueInputsLocked(size_t node,
                           const std::vector<FrameEnvelope>& inputs);
  bool StrictResultsReadyLocked(size_t node, int64_t pts_us);
  void RequestFrameLocked(size_t link_index);
  void RequestSinkLocked(size_t node);
  bool PushFrameLocked(size_t link_index, const FrameEnvelope& frame);
  void PushResultLocked(size_t link_index, const ResultEnvelope& result);
  void ForwardFrameLocked(size_t node, const FrameEnvelope& frame);
  void UpdateChokeLocked(size_t link_index);
  void PublishInlineResultLocked(size_t node, EffectResult result,
                                 int64_t pts_us, int64_t frame_id);
  bool ApplyLatestInline(size_t node, const FrameEnvelope& frame,
                         NodeState* nr);
  bool SubmitAnalysis(size_t node, const FrameEnvelope& frame, int64_t now_us,
                      NodeState* nr);
  void RecordOutcomeLocked(NodeState* nr, bool ok, int64_t elapsed_us,
                           bool timed_out, int64_t now_us,
                           const std::string& node_id);
  bool BreakerOpenLocked(const NodeState& nr, int64_t now_us) const;
  void ResetDemandLocked();
  void FillResultMetadata(EffectResult* result, int64_t pts_us,
                          int64_t frame_id, bool stale);
  size_t PrimaryFrameInput(size_t node) const;

  std::shared_ptr<const EffectDag> dag_;
  std::string stream_id_;
  EffectWorkerPool* pool_ = nullptr;
  std::shared_ptr<ResultStore> store_;

  mutable std::mutex mutex_;
  std::vector<LinkState> links_;
  std::vector<std::unique_ptr<NodeState>> nodes_;
  std::vector<std::vector<size_t>> frame_in_;
  std::vector<std::vector<size_t>> frame_out_;
  std::vector<std::vector<size_t>> result_in_;
  std::vector<std::vector<size_t>> result_out_;
  std::vector<size_t> source_link_for_node_;  // node -> link, kExternalNode
  std::vector<size_t> active_source_nodes_;
  std::vector<size_t> active_sink_nodes_;
  std::vector<bool> is_sink_;
  std::vector<bool> has_frame_in_;
  std::vector<bool> sink_wanted_;
  std::vector<bool> sink_done_;
  bool expired_ = false;
  std::vector<std::deque<FrameEnvelope>> sink_frames_;
  std::vector<TimeExpr> time_expr_;
  std::priority_queue<ReadyItem, std::vector<ReadyItem>, ReadyGreater> ready_;

  std::atomic<int64_t> now_us_{0};
  std::atomic<float> pressure_fill_{0.0f};
  std::atomic<float> pressure_start_drop_{0.75f};
  std::atomic<int> pressure_fps_{25};

  bool first_pts_set_ = false;
  int64_t first_pts_us_ = 0;
  int64_t inline_used_us_ = 0;

  std::atomic<uint64_t> deadline_misses_{0};
  std::atomic<uint64_t> activated_total_{0};
  std::atomic<uint64_t> activate_not_ready_total_{0};
  std::atomic<uint64_t> pull_requests_{0};
  std::atomic<int64_t> last_inline_us_{0};
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_DAG_DAG_RUNTIME_H
