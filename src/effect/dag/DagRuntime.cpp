// DagRuntime.cpp
// Pull/activate event-driven effect graph runtime.

#include "DagRuntime.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <exception>
#include <utility>

namespace streamsight::effect {

namespace {

// Releases a node's inflight slot if a queued task is discarded by the
// bounded worker pool (latest-wins). Once the task body starts it disarms
// itself and OnAsyncDone owns the decrement.
struct InflightRelease {
  std::atomic<int>* inflight = nullptr;
  bool armed = true;
  ~InflightRelease() {
    if (armed && inflight) {
      inflight->fetch_sub(1, std::memory_order_relaxed);
    }
  }
};

FrameView MakeView(const FrameBuffer& buffer, bool writable) {
  FrameView view;
  view.data = buffer.data;
  view.width = buffer.width;
  view.height = buffer.height;
  view.linesize = buffer.linesize;
  view.frame_id = buffer.frame_id;
  view.capture_time_us = buffer.capture_time_us;
  view.writable = writable;
  return view;
}

}  // namespace

int64_t DagRuntime::NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

DagRuntime::DagRuntime(std::shared_ptr<const EffectDag> dag,
                       std::string stream_id, EffectWorkerPool* pool,
                       std::shared_ptr<ResultStore> store, int stream_fps)
    : dag_(std::move(dag)),
      stream_id_(std::move(stream_id)),
      pool_(pool),
      store_(std::move(store)),
      stream_fps_(stream_fps > 0 ? stream_fps : 25) {
  const size_t n = dag_->nodes.size();
  nodes_.resize(n);
  frame_in_.resize(n);
  frame_out_.resize(n);
  result_in_.resize(n);
  result_out_.resize(n);
  is_sink_.assign(n, false);
  has_frame_in_.assign(n, false);
  sink_wanted_.assign(n, false);
  sink_done_.assign(n, false);
  sink_frames_.resize(n);
  time_expr_.resize(n);
  source_link_for_node_.assign(n, kExternalNode);

  for (size_t i = 0; i < n; ++i) {
    nodes_[i] = std::make_unique<NodeRuntime>();
    nodes_[i]->priority = dag_->nodes[i].priority;
    // Invalid expressions are rejected by Build(); default to always here.
    TimeExpr tmp;
    if (!TimeExpr::Parse(dag_->nodes[i].enable_expr, &time_expr_[i])) {
      time_expr_[i] = tmp;
    }
  }

  links_.resize(dag_->links.size());
  for (size_t li = 0; li < dag_->links.size(); ++li) {
    const DagLink& l = dag_->links[li];
    if (l.kind == EdgeKind::Frame) {
      frame_in_[l.to_node].push_back(li);
      if (l.from_node == kExternalNode) {
        source_link_for_node_[l.to_node] = li;
      } else {
        frame_out_[l.from_node].push_back(li);
        has_frame_in_[l.to_node] = true;
      }
    } else {
      result_in_[l.to_node].push_back(li);
      result_out_[l.from_node].push_back(li);
    }
  }
  for (size_t i = 0; i < n; ++i) is_sink_[i] = frame_out_[i].empty();

  active_source_nodes_ = dag_->active_source_nodes;
  active_sink_nodes_ = dag_->active_sink_nodes;
  if (active_source_nodes_.empty()) active_source_nodes_ = dag_->source_nodes;
  if (active_sink_nodes_.empty()) active_sink_nodes_ = dag_->sink_nodes;
}

DagRuntime::~DagRuntime() = default;

bool DagRuntime::PushSource(std::shared_ptr<FrameBuffer> frame,
                            int64_t pts_us) {
  if (!frame) return false;
  bool pushed = false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!first_pts_set_) {
    first_pts_us_ = pts_us;
    first_pts_set_ = true;
  }
  for (size_t node : active_source_nodes_) {
    const size_t li = source_link_for_node_[node];
    if (li == kExternalNode) continue;
    FrameEnvelope env;
    env.buffer = frame;
    env.pts_us = pts_us;
    if (PushFrameLocked(li, env)) pushed = true;
  }
  return pushed;
}

bool DagRuntime::PushSourceTo(size_t source_node,
                              std::shared_ptr<FrameBuffer> frame,
                              int64_t pts_us) {
  if (!frame || source_node >= dag_->nodes.size()) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!first_pts_set_) {
    first_pts_us_ = pts_us;
    first_pts_set_ = true;
  }
  const size_t li = source_link_for_node_[source_node];
  if (li == kExternalNode) return false;
  FrameEnvelope env;
  env.buffer = frame;
  env.pts_us = pts_us;
  return PushFrameLocked(li, env);
}

bool DagRuntime::PushFrameLocked(size_t link_index,
                                 const FrameEnvelope& frame) {
  LinkState& l = links_[link_index];
  const DagLink& cfg = dag_->links[link_index];
  const size_t bound = cfg.max_queue > 0 ? cfg.max_queue : 2;
  if (l.frames.size() >= bound) {
    l.frames.pop_front();
    l.dropped++;
  }
  l.frames.push_back(frame);
  UpdateChokeLocked(link_index);
  MarkReadyLocked(cfg.to_node);
  return true;
}

void DagRuntime::UpdateChokeLocked(size_t link_index) {
  LinkState& l = links_[link_index];
  const DagLink& cfg = dag_->links[link_index];
  const size_t high = cfg.high_watermark > 0 ? cfg.high_watermark : 1;
  const size_t low = cfg.low_watermark;
  if (!l.blocked && l.frames.size() >= high) {
    l.blocked = true;
    l.choke_events++;
  }
  if (l.blocked && l.frames.size() <= low) {
    l.blocked = false;
    if (cfg.from_node != kExternalNode) MarkReadyLocked(cfg.from_node);
  }
}

void DagRuntime::MarkReadyLocked(size_t node) {
  if (node >= nodes_.size()) return;
  NodeRuntime& nr = *nodes_[node];
  if (nr.ready) return;
  nr.ready = true;
  ready_.push(ReadyItem{nr.priority, node});
}

void DagRuntime::RequestFrameLocked(size_t link_index) {
  LinkState& l = links_[link_index];
  const DagLink& cfg = dag_->links[link_index];
  if (l.frame_wanted_out) return;
  l.frame_wanted_out = true;
  if (!l.frames.empty()) {
    MarkReadyLocked(cfg.to_node);
    return;
  }
  if (cfg.from_node == kExternalNode) return;  // no upstream to wake
  MarkReadyLocked(cfg.from_node);
  for (size_t upstream : frame_in_[cfg.from_node]) {
    RequestFrameLocked(upstream);
  }
}

void DagRuntime::RequestSinkLocked(size_t node) {
  sink_wanted_[node] = true;
  MarkReadyLocked(node);
  for (size_t li : frame_in_[node]) RequestFrameLocked(li);
}

void DagRuntime::ResetDemandLocked() {
  for (auto& l : links_) {
    l.frame_wanted_out = false;
    l.result_wanted_out = false;
  }
  for (size_t i = 0; i < sink_wanted_.size(); ++i) sink_wanted_[i] = false;
  for (size_t i = 0; i < sink_done_.size(); ++i) sink_done_[i] = false;
}

bool DagRuntime::PullSink(int64_t deadline_us, FrameEnvelope* out) {
  pull_requests_.fetch_add(1, std::memory_order_relaxed);
  inline_used_us_ = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ResetDemandLocked();
    for (size_t node : active_source_nodes_) {
      const size_t li = source_link_for_node_[node];
      if (li != kExternalNode) RequestFrameLocked(li);
    }
    for (size_t node : active_sink_nodes_) RequestSinkLocked(node);
  }

  const int64_t start = NowUs();
  const int64_t deadline = deadline_us > 0 ? deadline_us : start;
  expired_ = false;

  while (true) {
    size_t node = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);

      // A frame is only returned once every sink requested for this pull has
      // been serviced (analysis sinks produce no pixels but still count).
      bool all_done = true;
      for (size_t sink : active_sink_nodes_) {
        if (!sink_done_[sink]) {
          all_done = false;
          break;
        }
      }
      if (all_done || ready_.empty()) {
        for (size_t sink : active_sink_nodes_) {
          auto& q = sink_frames_[sink];
          if (!q.empty()) {
            if (out) *out = q.front();
            q.pop_front();
            last_inline_us_.store(NowUs() - start,
                                  std::memory_order_relaxed);
            return true;
          }
        }
        last_inline_us_.store(NowUs() - start, std::memory_order_relaxed);
        return false;
      }

      if (NowUs() >= deadline) {
        // Media priority: stop starting new plugin work. Remaining
        // non-critical inline analysis nodes are accounted as budget skips
        // by Activate() without running the plugin.
        expired_ = true;
        deadline_misses_.fetch_add(1, std::memory_order_relaxed);
      }

      ReadyItem item = ready_.top();
      ready_.pop();
      nodes_[item.node]->ready = false;
      node = item.node;
    }

    const bool activated =
        Activate(node, now_us_.load(std::memory_order_relaxed));
    if (activated) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (is_sink_[node]) sink_done_[node] = true;
    }
  }
}

bool DagRuntime::TryConsumeAlignedLocked(size_t node, int64_t /*now_us*/,
                                         std::vector<FrameEnvelope>* inputs) {
  const auto& in_links = frame_in_[node];
  if (in_links.empty()) return false;

  struct Selection {
    FrameEnvelope env;
    bool use_last = false;
    bool valid = false;
  };
  std::vector<Selection> sel(in_links.size());
  int64_t target = LLONG_MIN;
  int64_t min_pts = LLONG_MAX;
  const int64_t max_skew_us =
      static_cast<int64_t>(std::max(0, dag_->budget.max_pts_skew_ms)) * 1000;

  // ── Gather heads / frozen frames. ────────────────────────────────────
  for (size_t k = 0; k < in_links.size(); ++k) {
    const size_t li = in_links[k];
    LinkState& l = links_[li];
    const InputPolicy policy = dag_->links[li].policy;
    if (!l.frames.empty()) {
      sel[k].env = l.frames.front();
      sel[k].valid = true;
      target = std::max(target, sel[k].env.pts_us);
      min_pts = std::min(min_pts, sel[k].env.pts_us);
      continue;
    }
    if (policy == InputPolicy::FreezeLast || policy == InputPolicy::BestEffort) {
      if (!l.has_last_frame) return false;
      sel[k].env = l.last_frame;
      sel[k].use_last = true;
      sel[k].valid = true;
      target = std::max(target, sel[k].env.pts_us);
      min_pts = std::min(min_pts, sel[k].env.pts_us);
      continue;
    }
    return false;  // Wait / DropLate: wait for the missing input
  }
  if (!std::all_of(sel.begin(), sel.end(),
                   [](const Selection& s) { return s.valid; })) {
    return false;
  }

  // ── Skew handling (only heads, not frozen frames, can be dropped). ───
  if (target - min_pts > max_skew_us) {
    for (size_t k = 0; k < in_links.size(); ++k) {
      const size_t li = in_links[k];
      LinkState& l = links_[li];
      const InputPolicy policy = dag_->links[li].policy;
      if (sel[k].use_last || l.frames.empty()) continue;
      if (l.frames.front().pts_us >= target - max_skew_us) continue;
      l.pts_skew_ms = (target - min_pts) / 1000;
      switch (policy) {
        case InputPolicy::Wait:
        case InputPolicy::Latest:
          return false;
        case InputPolicy::DropLate:
          while (!l.frames.empty() && l.frames.front().pts_us < target) {
            l.frames.pop_front();
            l.dropped++;
          }
          if (l.frames.empty()) return false;
          sel[k].env = l.frames.front();
          break;
        case InputPolicy::FreezeLast:
          if (!l.has_last_frame) return false;
          sel[k].env = l.last_frame;
          sel[k].use_last = true;
          break;
        case InputPolicy::BestEffort:
          break;
      }
    }
  }

  // ── Exact PTS match / policy. ────────────────────────────────────────
  for (size_t k = 0; k < in_links.size(); ++k) {
    const size_t li = in_links[k];
    LinkState& l = links_[li];
    const InputPolicy policy = dag_->links[li].policy;
    if (sel[k].use_last) continue;
    const int64_t p = sel[k].env.pts_us;
    if (p == target) continue;
    if (p < target) {
      l.pts_skew_ms = (target - p) / 1000;
      switch (policy) {
        case InputPolicy::Wait:
        case InputPolicy::Latest:
          return false;
        case InputPolicy::DropLate:
          while (!l.frames.empty() && l.frames.front().pts_us < target) {
            l.frames.pop_front();
            l.dropped++;
          }
          if (l.frames.empty() || l.frames.front().pts_us != target) {
            return false;
          }
          sel[k].env = l.frames.front();
          break;
        case InputPolicy::FreezeLast:
          if (!l.has_last_frame) return false;
          sel[k].env = l.last_frame;
          sel[k].use_last = true;
          break;
        case InputPolicy::BestEffort:
          break;
      }
    } else {
      // This input is ahead of the chosen target: wait for the others.
      return false;
    }
  }

  // ── Consume and record last_frame. ───────────────────────────────────
  inputs->clear();
  inputs->reserve(sel.size());
  for (size_t k = 0; k < in_links.size(); ++k) {
    const size_t li = in_links[k];
    LinkState& l = links_[li];
    if (!sel[k].use_last && !l.frames.empty() &&
        l.frames.front().pts_us == sel[k].env.pts_us) {
      l.frames.pop_front();
    }
    l.last_frame = sel[k].env;
    l.has_last_frame = true;
    l.last_pts_us = sel[k].env.pts_us;
    UpdateChokeLocked(li);
    inputs->push_back(sel[k].env);
  }
  return true;
}

void DagRuntime::RequeueInputsLocked(size_t node,
                                     const std::vector<FrameEnvelope>& inputs) {
  const auto& in_links = frame_in_[node];
  // Push back in reverse so the original order is preserved at the front.
  for (size_t k = in_links.size(); k > 0; --k) {
    const size_t li = in_links[k - 1];
    if (k - 1 < inputs.size()) links_[li].frames.push_front(inputs[k - 1]);
  }
}

bool DagRuntime::StrictResultsReadyLocked(size_t node, int64_t pts_us) {
  for (size_t li : result_in_[node]) {
    if (dag_->links[li].kind != EdgeKind::StrictResult) continue;
    LinkState& l = links_[li];
    while (!l.results.empty() && l.results.front().pts_us < pts_us) {
      l.results.pop_front();
    }
    bool found = !l.results.empty() && l.results.front().pts_us == pts_us;
    if (!found && l.has_last_result && l.last_result.pts_us == pts_us) {
      found = true;
    }
    if (!found) return false;
  }
  return true;
}

bool DagRuntime::BreakerOpenLocked(const NodeRuntime& nr,
                                   int64_t now_us) const {
  if (!nr.breaker_open.load(std::memory_order_relaxed)) return false;
  return now_us < nr.breaker_open_until_us.load(std::memory_order_relaxed);
}

void DagRuntime::RecordOutcomeLocked(NodeRuntime* nr, bool ok,
                                     int64_t elapsed_us, bool timed_out,
                                     int64_t now_us,
                                     const std::string& node_id) {
  nr->calls.fetch_add(1, std::memory_order_relaxed);
  if (timed_out) nr->timeouts.fetch_add(1, std::memory_order_relaxed);

  const int64_t prev = nr->ewma_us.load(std::memory_order_relaxed);
  const int64_t next = prev == 0 ? elapsed_us : (prev * 7 + elapsed_us) / 8;
  nr->ewma_us.store(next, std::memory_order_relaxed);

  if (!ok) {
    nr->errors.fetch_add(1, std::memory_order_relaxed);
    nr->fail_streak.fetch_add(1, std::memory_order_relaxed);
    nr->window_fail.fetch_add(1, std::memory_order_relaxed);
  } else {
    nr->fail_streak.store(0, std::memory_order_relaxed);
  }
  nr->window_total.fetch_add(1, std::memory_order_relaxed);

  const int total = nr->window_total.load(std::memory_order_relaxed);
  const int fail = nr->window_fail.load(std::memory_order_relaxed);
  const bool rate_trip = total >= 20 && fail * 2 > total;
  const bool streak_trip = nr->fail_streak.load(std::memory_order_relaxed) > 2;

  if (rate_trip || streak_trip) {
    const bool already_open =
        nr->breaker_open.load(std::memory_order_relaxed) &&
        now_us < nr->breaker_open_until_us.load(std::memory_order_relaxed);
    if (!already_open) {
      nr->breaker_open.store(true, std::memory_order_relaxed);
      nr->breaker_open_until_us.store(now_us + 5 * 1000 * 1000,
                                      std::memory_order_relaxed);
    }
  } else if (ok) {
    nr->breaker_open.store(false, std::memory_order_relaxed);
    nr->fail_streak.store(0, std::memory_order_relaxed);
    nr->window_fail.store(0, std::memory_order_relaxed);
    nr->window_total.store(0, std::memory_order_relaxed);
  }
  if (nr->window_total.load(std::memory_order_relaxed) >= 100) {
    nr->window_total.store(0, std::memory_order_relaxed);
    nr->window_fail.store(0, std::memory_order_relaxed);
  }
  (void)node_id;
}

void DagRuntime::FillResultMetadata(EffectResult* result, int64_t pts_us,
                                    int64_t frame_id, bool stale) {
  result->frame_id = frame_id;
  result->capture_time_us = pts_us;
  result->produced_at_us = NowUs();
  result->ttl_ms = dag_->budget.result_ttl_ms;
  result->generation = dag_->generation;
  result->stale = stale;
}

void DagRuntime::PublishInlineResultLocked(size_t node, EffectResult result,
                                           int64_t pts_us, int64_t frame_id) {
  const DagNode& cfg = dag_->nodes[node];
  if (cfg.produces.empty()) return;
  if (result.plugin_name.empty()) result.plugin_name = cfg.type;
  FillResultMetadata(&result, pts_us, frame_id, false);
  auto shared = std::make_shared<const EffectResult>(result);
  for (const auto& key : cfg.produces) {
    if (store_) store_->Publish(key, shared);
  }
  for (size_t li : result_out_[node]) {
    const std::string& key = dag_->links[li].result_key;
    if (key.empty() ||
        std::find(cfg.produces.begin(), cfg.produces.end(), key) !=
            cfg.produces.end()) {
      ResultEnvelope env;
      env.result = result;
      env.pts_us = pts_us;
      PushResultLocked(li, env);
    }
  }
  nodes_[node]->last_result_us.store(result.produced_at_us,
                                     std::memory_order_relaxed);
}

void DagRuntime::PushResultLocked(size_t link_index,
                                  const ResultEnvelope& result) {
  LinkState& l = links_[link_index];
  const DagLink& cfg = dag_->links[link_index];
  l.last_result = result;
  l.has_last_result = true;
  if (cfg.kind == EdgeKind::StrictResult) {
    l.results.push_back(result);
    const size_t bound = cfg.max_queue > 0 ? cfg.max_queue : 2;
    while (l.results.size() > bound) l.results.pop_front();
  }
  MarkReadyLocked(cfg.to_node);
}

void DagRuntime::ForwardFrameLocked(size_t node, const FrameEnvelope& frame) {
  for (size_t li : frame_out_[node]) {
    if (links_[li].blocked) continue;  // choked: upstream must stop
    PushFrameLocked(li, frame);
  }
  if (is_sink_[node]) {
    auto& q = sink_frames_[node];
    if (q.size() >= 2) {
      q.pop_front();
      nodes_[node]->queue_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    q.push_back(frame);
  }
}

bool DagRuntime::ApplyLatestInline(size_t node, const FrameEnvelope& frame,
                                   NodeRuntime* nr) {
  const DagNode& cfg = dag_->nodes[node];
  if (!cfg.desc.supports_apply_result || !frame.buffer) return false;
  std::string key;
  if (!cfg.consumes.empty()) {
    key = cfg.consumes.front();
  } else if (!cfg.produces.empty()) {
    key = cfg.produces.front();
  }
  if (key.empty()) return false;

  const int64_t now_us = now_us_.load(std::memory_order_relaxed);
  auto cached = store_ ? store_->GetFresh(key, now_us, dag_->generation)
                       : nullptr;
  if (!cached) {
    nr->stale_results.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  FrameView view = MakeView(*frame.buffer, true);
  EffectResult applied;
  bool ok = false;
  const int64_t t0 = NowUs();
  try {
    ok = cfg.plugin->ApplyResult(view, *cached, &applied);
  } catch (const std::exception&) {
    ok = false;
  } catch (...) {
    ok = false;
  }
  const int64_t elapsed = NowUs() - t0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    RecordOutcomeLocked(nr, ok, elapsed,
                        elapsed > static_cast<int64_t>(cfg.timeout_ms) * 1000,
                        now_us, cfg.id);
    if (ok) {
      nr->cache_hits.fetch_add(1, std::memory_order_relaxed);
      nr->last_result_us.store(cached->produced_at_us,
                               std::memory_order_relaxed);
    }
  }
  return ok;
}

bool DagRuntime::SubmitAnalysis(size_t node, const FrameEnvelope& frame,
                                int64_t now_us, NodeRuntime* nr) {
  const DagNode& cfg = dag_->nodes[node];
  if (!pool_ || !frame.buffer) return false;

  const int max_inflight = cfg.desc.thread_safe_instance ? 4 : 1;
  if (nr->inflight.load(std::memory_order_relaxed) >= max_inflight) {
    nr->skipped_sample.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  const float fill = pressure_fill_.load(std::memory_order_relaxed);
  if (fill >= 0.9f) {
    nr->skipped_pressure.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  const int stream_fps =
      std::max(1, pressure_fps_.load(std::memory_order_relaxed));
  const int64_t ewma = nr->ewma_us.load(std::memory_order_relaxed);
  const int configured_fps = cfg.sample_fps > 0 ? cfg.sample_fps : stream_fps;

  // Amortized AI budget: max_sample_fps = ai_frame_ms * stream_fps / ewma.
  // Slow tasks lower the effective rate instead of disabling the node.
  double effective_fps = configured_fps;
  if (ewma > 0) {
    const double max_fps =
        dag_->budget.ai_frame_ms <= 0
            ? 0.0
            : static_cast<double>(dag_->budget.ai_frame_ms) * 1000.0 *
                  stream_fps / static_cast<double>(ewma);
    effective_fps = std::min<double>(effective_fps, max_fps);
  }
  const float start_drop =
      pressure_start_drop_.load(std::memory_order_relaxed);
  if (fill >= start_drop) effective_fps *= 0.5;  // high pressure: halve

  if (effective_fps < 1.0) {
    nr->skipped_budget.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  // Gate only when sampling/downsampling is active. sample_fps == 0 with a
  // healthy budget keeps the historical "every frame" behaviour.
  int64_t interval_us = 0;
  if (cfg.sample_fps > 0 || effective_fps + 1e-6 < stream_fps) {
    interval_us = static_cast<int64_t>(1000000.0 / effective_fps);
  }
  if (interval_us > 0 &&
      now_us - nr->last_submit_us.load(std::memory_order_relaxed) <
          interval_us) {
    nr->skipped_sample.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  auto copy = FrameBuffer::CopyOf(*frame.buffer);
  const uint64_t seq =
      nr->latest_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  nr->last_submit_us.store(now_us, std::memory_order_relaxed);
  nr->inflight.fetch_add(1, std::memory_order_relaxed);

  const size_t index = node;
  const int64_t pts = frame.pts_us;
  const int64_t frame_id = frame.buffer->frame_id;
  const int timeout_ms = cfg.timeout_ms;
  const std::string node_id = cfg.id;
  auto plugin = cfg.plugin;
  // Keep the runtime (and therefore the plan's plugins) alive until the task
  // completes; retirement only closes a plan when the last task releases it.
  std::shared_ptr<DagRuntime> self_keep = shared_from_this();
  auto release = std::make_shared<InflightRelease>();
  release->inflight = &nr->inflight;

  auto task = [self_keep, index, seq, plugin, copy, pts, frame_id, timeout_ms,
               release](WorkerContext&) {
    if (release->armed) release->armed = false;  // OnAsyncDone decrements
    DagRuntime* self = self_keep.get();
    NodeRuntime& n = *self->nodes_[index];
    // latest-wins: a newer submission superseded this frame.
    if (n.latest_seq.load(std::memory_order_relaxed) != seq) {
      n.stale_results.fetch_add(1, std::memory_order_relaxed);
      n.inflight.fetch_sub(1, std::memory_order_relaxed);
      return;
    }
    FrameView view;
    view.data = copy->data;
    view.width = copy->width;
    view.height = copy->height;
    view.linesize = copy->linesize;
    view.frame_id = copy->frame_id;
    view.capture_time_us = copy->capture_time_us;
    view.writable = false;

    EffectResult result;
    bool ok = false;
    const int64_t t0 = DagRuntime::NowUs();
    try {
      ok = plugin->ProcessReadOnly(view, &result);
    } catch (const std::exception&) {
      ok = false;
    } catch (...) {
      ok = false;
    }
    const int64_t elapsed = DagRuntime::NowUs() - t0;
    self->OnAsyncDone(index, seq, std::move(result), ok, elapsed,
                      elapsed > static_cast<int64_t>(timeout_ms) * 1000, pts,
                      frame_id);
  };

  if (!pool_->Submit(node_id, seq, std::move(task))) {
    // Submit() destroys the task, whose InflightRelease disarms the slot.
    nr->queue_dropped.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  return true;
}

void DagRuntime::OnAsyncDone(size_t node_index, uint64_t seq,
                             EffectResult result, bool ok, int64_t elapsed_us,
                             bool timed_out, int64_t pts_us,
                             int64_t frame_id) {
  if (node_index >= nodes_.size()) return;
  NodeRuntime& nr = *nodes_[node_index];
  const int64_t now_us = NowUs();
  std::lock_guard<std::mutex> lock(mutex_);
  RecordOutcomeLocked(&nr, ok, elapsed_us, timed_out, now_us,
                      dag_->nodes[node_index].id);

  if (!ok) {
    // Analysis failures never propagate to the media thread.
    nr.inflight.fetch_sub(1, std::memory_order_relaxed);
    return;
  }
  if (nr.latest_seq.load(std::memory_order_relaxed) != seq) {
    nr.stale_results.fetch_add(1, std::memory_order_relaxed);
    nr.inflight.fetch_sub(1, std::memory_order_relaxed);
    return;
  }

  const DagNode& cfg = dag_->nodes[node_index];
  if (result.plugin_name.empty()) result.plugin_name = cfg.type;
  FillResultMetadata(&result, pts_us, frame_id, false);
  auto shared = std::make_shared<const EffectResult>(result);
  for (const auto& key : cfg.produces) {
    if (store_) store_->Publish(key, shared);
  }
  for (size_t li : result_out_[node_index]) {
    const std::string& key = dag_->links[li].result_key;
    if (!key.empty() &&
        std::find(cfg.produces.begin(), cfg.produces.end(), key) ==
            cfg.produces.end()) {
      continue;
    }
    ResultEnvelope env;
    env.result = result;
    env.pts_us = pts_us;
    PushResultLocked(li, env);
  }
  nr.last_result_us.store(result.produced_at_us, std::memory_order_relaxed);
  nr.inflight.fetch_sub(1, std::memory_order_relaxed);
}

bool DagRuntime::Activate(size_t node, int64_t now_us) {
  const DagNode& cfg = dag_->nodes[node];
  NodeRuntime& nr = *nodes_[node];
  const bool forwards = cfg.desc.modifies_frame;

  // The inline deadline has passed. Account pending non-critical analysis as
  // a budget skip; never start new pixel work on the media thread.
  if (expired_) {
    if (!forwards && cfg.execution == NodeExecution::Inline &&
        !cfg.critical) {
      nr.skipped_budget.fetch_add(1, std::memory_order_relaxed);
      activated_total_.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    activate_not_ready_total_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  // ── Demand check: only work when a downstream consumer wants output. ──
  {
    std::lock_guard<std::mutex> lock(mutex_);
    bool sink = is_sink_[node] && sink_wanted_[node];
    bool input_wanted = false;
    for (size_t li : frame_in_[node]) {
      if (links_[li].frame_wanted_out) {
        input_wanted = true;
        break;
      }
    }
    if (!sink && !input_wanted) {
      activate_not_ready_total_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    if (forwards) {
      bool output_wanted = sink;
      for (size_t li : frame_out_[node]) {
        if (links_[li].frame_wanted_out && !links_[li].blocked) {
          output_wanted = true;
          break;
        }
      }
      if (!output_wanted) {
        activate_not_ready_total_.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
    }
  }

  // ── Consume aligned inputs. ───────────────────────────────────────────
  std::vector<FrameEnvelope> inputs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!TryConsumeAlignedLocked(node, now_us, &inputs)) {
      activate_not_ready_total_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    if (!StrictResultsReadyLocked(node, inputs[0].pts_us)) {
      RequeueInputsLocked(node, inputs);
      activate_not_ready_total_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
  }
  if (inputs.empty() || !inputs[0].buffer) {
    return false;
  }
  const FrameEnvelope primary = inputs[0];

  // ── Time expression: write nodes pass through, analysis skips. ───────
  const int64_t rel_us = primary.pts_us - first_pts_us_;
  const bool active = time_expr_[node].Evaluate(rel_us);
  bool breaker = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    breaker = BreakerOpenLocked(nr, now_us);
  }
  if (!active) {
    nr.skipped_disabled.fetch_add(1, std::memory_order_relaxed);
    if (forwards) {
      std::lock_guard<std::mutex> lock(mutex_);
      ForwardFrameLocked(node, primary);
    }
    activated_total_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  if (!breaker) {
    if (cfg.execution != NodeExecution::Inline) {
      // ── Async analysis / overlay node. ──────────────────────────────
      SubmitAnalysis(node, primary, now_us, &nr);
      if (forwards) {
        ApplyLatestInline(node, primary, &nr);
        std::lock_guard<std::mutex> lock(mutex_);
        ForwardFrameLocked(node, primary);
      }
      activated_total_.fetch_add(1, std::memory_order_relaxed);
      return true;
    }

    if (forwards) {
      // ── Inline write node: serialized pixel mutation. ───────────────
      EffectResult result;
      bool ok = false;
      const int64_t t0 = NowUs();
      if (primary.buffer->data) {
        try {
          ok = cfg.plugin->Process(primary.buffer->data, primary.buffer->width,
                                   primary.buffer->height,
                                   primary.buffer->linesize, &result);
        } catch (const std::exception&) {
          ok = false;
        } catch (...) {
          ok = false;
        }
      }
      const int64_t elapsed = NowUs() - t0;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        RecordOutcomeLocked(&nr, ok, elapsed,
                            elapsed >
                                static_cast<int64_t>(cfg.timeout_ms) * 1000,
                            now_us, cfg.id);
        if (ok) {
          PublishInlineResultLocked(node, result, primary.pts_us,
                                    primary.buffer->frame_id);
        }
      }
      inline_used_us_ += elapsed;

      bool forward = ok;
      if (!ok) {
        forward = cfg.on_error == OnError::Passthrough ||
                  cfg.on_error == OnError::FailGraph;
      }
      if (forward) {
        std::lock_guard<std::mutex> lock(mutex_);
        ForwardFrameLocked(node, primary);
      }
      activated_total_.fetch_add(1, std::memory_order_relaxed);
      return true;
    }

    // ── Inline analysis node. ──────────────────────────────────────────
    const int64_t cap_us =
        static_cast<int64_t>(dag_->budget.inline_ms) * 1000;
    const int64_t ewma = nr.ewma_us.load(std::memory_order_relaxed);
    bool skip = false;
    if (!cfg.critical && cap_us > 0 && inline_used_us_ + ewma > cap_us) {
      nr.skipped_budget.fetch_add(1, std::memory_order_relaxed);
      skip = true;
    } else if (cfg.sample_fps > 0) {
      const int64_t interval = 1000000 / std::max(1, cfg.sample_fps);
      if (now_us - nr.last_submit_us.load(std::memory_order_relaxed) <
          interval) {
        nr.skipped_sample.fetch_add(1, std::memory_order_relaxed);
        skip = true;
      } else {
        nr.last_submit_us.store(now_us, std::memory_order_relaxed);
      }
    }
    if (!skip) {
      FrameView view = MakeView(*primary.buffer, false);
      EffectResult result;
      bool ok = false;
      const int64_t t0 = NowUs();
      try {
        ok = cfg.plugin->ProcessReadOnly(view, &result);
      } catch (const std::exception&) {
        ok = false;
      } catch (...) {
        ok = false;
      }
      const int64_t elapsed = NowUs() - t0;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        RecordOutcomeLocked(&nr, ok, elapsed,
                            elapsed >
                                static_cast<int64_t>(cfg.timeout_ms) * 1000,
                            now_us, cfg.id);
        if (ok) {
          PublishInlineResultLocked(node, result, primary.pts_us,
                                    primary.buffer->frame_id);
        }
      }
      inline_used_us_ += elapsed;
    }
    activated_total_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  // Breaker open: forward the frame untouched so media keeps flowing.
  if (forwards) {
    std::lock_guard<std::mutex> lock(mutex_);
    ForwardFrameLocked(node, primary);
  }
  activated_total_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void DagRuntime::EndFrame() {
  std::lock_guard<std::mutex> lock(mutex_);
  for (size_t li = 0; li < links_.size(); ++li) {
    LinkState& l = links_[li];
    // Preserve frozen frames; borrowed buffers die with this media call.
    if (dag_->links[li].policy == InputPolicy::FreezeLast &&
        l.has_last_frame && l.last_frame.buffer &&
        !l.last_frame.buffer->OwnsData()) {
      l.last_frame.buffer = FrameBuffer::CopyOf(*l.last_frame.buffer);
    }
    l.dropped += l.frames.size();
    l.frames.clear();
    l.results.clear();
    if (l.blocked) {
      l.blocked = false;
    }
  }
  for (size_t i = 0; i < sink_frames_.size(); ++i) {
    nodes_[i]->queue_dropped.fetch_add(sink_frames_[i].size(),
                                       std::memory_order_relaxed);
    sink_frames_[i].clear();
  }
}

void DagRuntime::SetPressure(const PressureSnapshot& pressure,
                             int64_t now_us) {
  now_us_.store(now_us > 0 ? now_us : NowUs(), std::memory_order_relaxed);
  pressure_fill_.store(std::max(pressure.decode_fill, pressure.process_fill),
                       std::memory_order_relaxed);
  pressure_start_drop_.store(pressure.start_drop_ratio,
                             std::memory_order_relaxed);
  pressure_fps_.store(pressure.stream_fps > 0 ? pressure.stream_fps : 25,
                      std::memory_order_relaxed);
}

bool DagRuntime::GetNodeStats(const std::string& node_id,
                              NodeRuntimeStats* out) const {
  size_t index = dag_->nodes.size();
  for (size_t i = 0; i < dag_->nodes.size(); ++i) {
    if (dag_->nodes[i].id == node_id) {
      index = i;
      break;
    }
  }
  if (index == dag_->nodes.size()) return false;
  const NodeRuntime& nr = *nodes_[index];
  out->calls = nr.calls.load();
  out->errors = nr.errors.load();
  out->timeouts = nr.timeouts.load();
  out->skipped_sample = nr.skipped_sample.load();
  out->skipped_budget = nr.skipped_budget.load();
  out->skipped_pressure = nr.skipped_pressure.load();
  out->skipped_disabled = nr.skipped_disabled.load();
  out->stale_results = nr.stale_results.load();
  out->cache_hits = nr.cache_hits.load();
  out->queue_dropped = nr.queue_dropped.load();
  out->ewma_us = nr.ewma_us.load();
  out->inflight = nr.inflight.load();
  out->breaker_open = nr.breaker_open.load();
  const int64_t last = nr.last_result_us.load();
  out->last_result_age_ms = last > 0 ? (NowUs() - last) / 1000 : -1;
  return true;
}

LinkRuntimeStats DagRuntime::GetLinkStats(size_t link_index) const {
  LinkRuntimeStats out;
  std::lock_guard<std::mutex> lock(mutex_);
  if (link_index >= links_.size()) return out;
  const LinkState& l = links_[link_index];
  out.frame_queue = l.frames.size();
  out.result_queue = l.results.size();
  out.blocked = l.blocked;
  out.choke_events = l.choke_events;
  out.dropped = l.dropped;
  out.pts_skew_ms = l.pts_skew_ms;
  return out;
}

}  // namespace streamsight::effect
