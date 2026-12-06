// DagScheduler.cpp

#include "DagScheduler.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sstream>
#include <unordered_set>
#include <utility>

#include "observe/MetricsRegistry.h"

namespace streamsight::effect {

namespace {

std::string EscapeJson(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out += c;
        break;
    }
  }
  return out;
}

}  // namespace

int64_t DagScheduler::NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

DagScheduler::DagScheduler(std::string stream_id, EffectWorkerPool* pool,
                           int stream_fps)
    : stream_id_(std::move(stream_id)),
      stream_fps_(stream_fps > 0 ? stream_fps : 25),
      pool_(pool),
      metrics_(std::make_shared<EffectMetrics>(stream_id_)),
      results_(std::make_shared<ResultStore>()) {
  retire_thread_ = std::thread(&DagScheduler::RetirementLoop, this);
}

DagScheduler::~DagScheduler() {
  retire_stop_.store(true);
  retire_cv_.notify_all();
  if (retire_thread_.joinable()) retire_thread_.join();
  // Do not force-close plans that may still be referenced by in-flight
  // tasks. Releasing the shared_ptr lets the plugin destructor Close() once
  // the last task lets go.
  retire_queue_.clear();
  std::shared_ptr<const PlanRuntime> rt = std::atomic_load(&plan_);
  plan_.reset();
  (void)rt;
}

uint64_t DagScheduler::ApplyDag(std::shared_ptr<const EffectDag> dag) {
  if (!dag) return CurrentGeneration();

  uint64_t generation = dag->generation;
  if (generation == 0) {
    generation = next_generation_.fetch_add(1) + 1;
  } else if (generation > next_generation_.load()) {
    next_generation_.store(generation);
  } else {
    generation = next_generation_.fetch_add(1) + 1;
  }

  // Rebuild the graph with the resolved generation so every result carries
  // the exact plan generation used by the ResultStore.
  std::shared_ptr<const EffectDag> plan_dag = dag;
  if (dag->generation != generation) {
    auto copy = std::make_shared<EffectDag>(*dag);
    copy->generation = generation;
    plan_dag = copy;
  }

  auto runtime =
      std::make_shared<DagRuntime>(plan_dag, stream_id_, pool_, results_,
                                   stream_fps_);
  auto rt = std::make_shared<PlanRuntime>();
  rt->dag = plan_dag;
  rt->runtime = runtime;

  // Publish the generation before the plan so late results from the old plan
  // can never be accepted by frames running the new one.
  results_->SetCurrentGeneration(generation);

  std::shared_ptr<const PlanRuntime> published = rt;
  std::shared_ptr<const PlanRuntime> old =
      std::atomic_exchange(&plan_, published);
  if (old) QueueRetirement(std::move(old));

  metrics_->RecordPlanSwap(generation);
  return generation;
}

std::shared_ptr<const EffectDag> DagScheduler::CurrentDag() const {
  auto rt = std::atomic_load(&plan_);
  return rt ? rt->dag : nullptr;
}

uint64_t DagScheduler::CurrentGeneration() const {
  auto rt = std::atomic_load(&plan_);
  return rt ? rt->dag->generation : 0;
}

void DagScheduler::OnFrame(FrameView frame,
                           const PressureSnapshot& pressure) {
  std::shared_ptr<const PlanRuntime> rt = std::atomic_load(&plan_);
  if (!rt || !rt->dag || !frame.data) return;

  const int64_t now_us = pressure.now_us > 0 ? pressure.now_us : NowUs();
  rt->runtime->SetPressure(pressure, now_us);

  auto buffer = FrameBuffer::Borrow(frame.data, frame.width, frame.height,
                                    frame.linesize, frame.frame_id,
                                    frame.capture_time_us);
  rt->runtime->PushSource(buffer, frame.capture_time_us);

  const int64_t inline_budget_us =
      static_cast<int64_t>(std::max(0, rt->dag->budget.inline_ms)) * 1000;
  const int64_t deadline = NowUs() + inline_budget_us;
  FrameEnvelope out;
  const bool ok = rt->runtime->PullSink(deadline, &out);
  if (!ok) {
    deadline_misses_.fetch_add(1, std::memory_order_relaxed);
  } else if (out.buffer && out.buffer->data && out.buffer->data != frame.data &&
             out.buffer->width == frame.width &&
             out.buffer->height == frame.height &&
             out.buffer->linesize == frame.linesize) {
    // A future async transform may hand back a different pixel buffer.
    // The caller owns the input view for this frame, so copy the sink
    // output back into it (row-wise to respect linesize).
    const size_t bytes = static_cast<size_t>(frame.linesize) *
                         static_cast<size_t>(frame.height);
    std::memcpy(frame.data, out.buffer->data, bytes);
  }
  rt->runtime->EndFrame();

  const uint64_t frame_no = frame_counter_.fetch_add(1) + 1;
  if (frame_no % 30 == 1) SyncMetrics(*rt);
}

void DagScheduler::SyncMetrics(const PlanRuntime& rt) {
  auto& registry = streamsight::observe::MetricsRegistry::Instance();
  for (const auto& node : rt.dag->nodes) {
    NodeRuntimeStats stats;
    if (!rt.runtime->GetNodeStats(node.id, &stats)) continue;
    const std::string prefix = stream_id_ + "." + node.id + ".";
    registry.SetGauge("effect", prefix + "calls_total",
                      static_cast<double>(stats.calls));
    registry.SetGauge("effect", prefix + "errors_total",
                      static_cast<double>(stats.errors));
    registry.SetGauge("effect", prefix + "timeouts_total",
                      static_cast<double>(stats.timeouts));
    registry.SetGauge("effect", prefix + "skipped_sample_total",
                      static_cast<double>(stats.skipped_sample));
    registry.SetGauge("effect", prefix + "skipped_budget_total",
                      static_cast<double>(stats.skipped_budget));
    registry.SetGauge("effect", prefix + "skipped_pressure_total",
                      static_cast<double>(stats.skipped_pressure));
    registry.SetGauge("effect", prefix + "skipped_disabled_total",
                      static_cast<double>(stats.skipped_disabled));
    registry.SetGauge("effect", prefix + "stale_results_total",
                      static_cast<double>(stats.stale_results));
    registry.SetGauge("effect", prefix + "queue_dropped_total",
                      static_cast<double>(stats.queue_dropped));
    registry.SetGauge("effect", prefix + "inflight", stats.inflight);
    registry.SetGauge("effect", prefix + "ewma_us",
                      static_cast<double>(stats.ewma_us));
    registry.SetGauge("effect", prefix + "breaker_open",
                      stats.breaker_open ? 1.0 : 0.0);
    registry.SetGauge("effect", prefix + "result_age_ms",
                      static_cast<double>(stats.last_result_age_ms));
  }
  for (size_t li = 0; li < rt.runtime->LinkCount(); ++li) {
    const LinkRuntimeStats link = rt.runtime->GetLinkStats(li);
    const std::string prefix =
        stream_id_ + ".dag.link." + rt.runtime->Link(li).id + ".";
    registry.SetGauge("effect", prefix + "queue_depth",
                      static_cast<double>(link.frame_queue));
    registry.SetGauge("effect", prefix + "choke_total",
                      static_cast<double>(link.choke_events));
    registry.SetGauge("effect", prefix + "dropped_total",
                      static_cast<double>(link.dropped));
    registry.SetGauge("effect", prefix + "pts_skew_ms",
                      static_cast<double>(link.pts_skew_ms));
  }
  registry.SetGauge("effect", stream_id_ + ".dag.activated_total",
                    static_cast<double>(rt.runtime->ActivatedTotal()));
  registry.SetGauge("effect", stream_id_ + ".dag.activate_not_ready_total",
                    static_cast<double>(rt.runtime->ActivateNotReadyTotal()));
  registry.SetGauge("effect", stream_id_ + ".dag.pull_requests_total",
                    static_cast<double>(rt.runtime->PullRequests()));
  registry.SetGauge("effect", stream_id_ + ".dag.pull_deadline_miss_total",
                    static_cast<double>(rt.runtime->DeadlineMisses()));
  registry.SetGauge("effect", stream_id_ + ".dag.frame_inline_us",
                    static_cast<double>(rt.runtime->LastInlineUs()));
  registry.SetGauge("effect", stream_id_ + ".dag.estimated_critical_path_ms",
                    static_cast<double>(rt.dag->estimated_critical_path_ms));
  registry.SetGauge("effect", stream_id_ + ".dag.plan_generation",
                    static_cast<double>(rt.dag->generation));
}

void DagScheduler::QueueRetirement(
    std::shared_ptr<const PlanRuntime> rt) {
  {
    std::lock_guard<std::mutex> lock(retire_mutex_);
    retire_queue_.push_back(std::move(rt));
  }
  retire_cv_.notify_one();
}

void DagScheduler::RetirementLoop() {
  std::vector<std::shared_ptr<const PlanRuntime>> pending;
  while (!retire_stop_.load()) {
    {
      std::unique_lock<std::mutex> lock(retire_mutex_);
      retire_cv_.wait_for(lock, std::chrono::milliseconds(100), [this] {
        return retire_stop_.load() || !retire_queue_.empty();
      });
      pending.insert(pending.end(),
                     std::make_move_iterator(retire_queue_.begin()),
                     std::make_move_iterator(retire_queue_.end()));
      retire_queue_.clear();
    }
    if (pending.empty()) continue;

    std::vector<std::shared_ptr<const PlanRuntime>> still_alive;
    for (auto& rt : pending) {
      // If only this loop holds the plan, no media/worker task references it.
      if (rt.use_count() == 1) {
        std::unordered_set<IEffectPlugin*> closed;
        for (const auto& node : rt->dag->nodes) {
          if (!node.plugin) continue;
          if (!closed.insert(node.plugin.get()).second) continue;
          try {
            node.plugin->Close();
          } catch (...) {
          }
        }
      } else {
        still_alive.push_back(std::move(rt));
      }
    }
    pending = std::move(still_alive);
    if (!pending.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
}

NodeStats DagScheduler::GetNodeStats(const std::string& node_id) const {
  NodeStats out;
  auto rt = std::atomic_load(&plan_);
  if (!rt) return out;
  rt->runtime->GetNodeStats(node_id, &out);
  return out;
}

std::string DagScheduler::SnapshotJson() const {
  auto rt = std::atomic_load(&plan_);
  std::ostringstream ss;
  ss << "{\"stream\":\"" << EscapeJson(stream_id_) << "\"";
  if (!rt || !rt->dag) {
    ss << ",\"generation\":0,\"dag\":null,\"nodes\":[]}";
    return ss.str();
  }
  const EffectDag& dag = *rt->dag;
  size_t declared_edges = 0;
  for (const auto& link : dag.links) {
    if (link.from_node != kExternalNode) ++declared_edges;
  }
  ss << ",\"generation\":" << dag.generation << ",\"dag\":{"
     << "\"nodes\":" << dag.nodes.size()
     << ",\"edges\":" << declared_edges
     << ",\"links\":" << dag.links.size()
     << ",\"inline_nodes\":" << dag.inline_order.size()
     << ",\"async_nodes\":" << dag.async_order.size()
     << ",\"estimated_critical_path_ms\":" << dag.estimated_critical_path_ms
     << ",\"budget\":{\"ai_frame_ms\":" << dag.budget.ai_frame_ms
     << ",\"inline_ms\":" << dag.budget.inline_ms
     << ",\"task_ms\":" << dag.budget.task_ms
     << ",\"result_ttl_ms\":" << dag.budget.result_ttl_ms
     << ",\"max_pts_skew_ms\":" << dag.budget.max_pts_skew_ms << "}}"
     << ",\"nodes\":[";
  for (size_t i = 0; i < dag.nodes.size(); ++i) {
    if (i) ss << ',';
    const DagNode& node = dag.nodes[i];
    NodeRuntimeStats stats;
    rt->runtime->GetNodeStats(node.id, &stats);
    ss << "{\"id\":\"" << EscapeJson(node.id) << "\",\"type\":\""
       << EscapeJson(node.type) << "\",\"execution\":\""
       << NodeExecutionName(node.execution) << "\",\"enabled\":"
       << (node.enabled ? "true" : "false")
       << ",\"inflight\":" << stats.inflight
       << ",\"calls\":" << stats.calls
       << ",\"errors\":" << stats.errors
       << ",\"timeouts\":" << stats.timeouts
       << ",\"skipped_sample\":" << stats.skipped_sample
       << ",\"skipped_budget\":" << stats.skipped_budget
       << ",\"skipped_pressure\":" << stats.skipped_pressure
       << ",\"stale_results\":" << stats.stale_results
       << ",\"queue_dropped\":" << stats.queue_dropped
       << ",\"ewma_us\":" << stats.ewma_us
       << ",\"breaker_open\":"
       << (stats.breaker_open ? "true" : "false")
       << ",\"result_age_ms\":" << stats.last_result_age_ms << "}";
  }
  ss << "]}";
  return ss.str();
}

std::string DagScheduler::ResultsJson(int64_t now_us) const {
  if (now_us <= 0) now_us = NowUs();
  return results_->SnapshotJson(now_us);
}

FrameEffectSummary DagScheduler::FrameSummary(int64_t now_us) const {
  if (now_us <= 0) now_us = NowUs();
  FrameEffectSummary out;
  out.results_json = results_->SnapshotJson(now_us);
  const auto entries = results_->Snapshot(now_us);
  const ResultStore::Entry* best = nullptr;
  for (const auto& e : entries) {
    if (!e.result) continue;
    if (!best || e.result->produced_at_us > best->result->produced_at_us) {
      best = &e;
    }
  }
  if (best) {
    out.analysis_frame_id = best->result->frame_id;
    out.analysis_age_ms = best->age_ms;
    out.stale = best->stale;
    out.item_count = best->result->item_count;
  }
  return out;
}

}  // namespace streamsight::effect
