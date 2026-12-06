// EffectMetrics.cpp

#include "EffectMetrics.h"

#include <utility>

#include "observe/MetricsRegistry.h"

namespace streamsight::effect {

EffectMetrics::EffectMetrics(std::string stream_id)
    : stream_id_(std::move(stream_id)) {}

void EffectMetrics::Inc(const std::string& node, const std::string& metric,
                        double delta) {
  streamsight::observe::MetricsRegistry::Instance().IncCounter(
      "effect", stream_id_ + "." + node + "." + metric, delta);
}

void EffectMetrics::Gauge(const std::string& node, const std::string& metric,
                          double value) {
  streamsight::observe::MetricsRegistry::Instance().SetGauge(
      "effect", stream_id_ + "." + node + "." + metric, value);
}

void EffectMetrics::DagGauge(const std::string& metric, double value) {
  streamsight::observe::MetricsRegistry::Instance().SetGauge(
      "effect", stream_id_ + ".dag." + metric, value);
}

void EffectMetrics::DagInc(const std::string& metric, double delta) {
  streamsight::observe::MetricsRegistry::Instance().IncCounter(
      "effect", stream_id_ + ".dag." + metric, delta);
}

void EffectMetrics::RecordNodeCall(const std::string& node,
                                   int64_t duration_us) {
  Inc(node, "calls_total");
  Gauge(node, "ewma_us", static_cast<double>(duration_us));
}

void EffectMetrics::RecordNodeError(const std::string& node) {
  Inc(node, "errors_total");
}

void EffectMetrics::RecordNodeTimeout(const std::string& node) {
  Inc(node, "timeouts_total");
}

void EffectMetrics::RecordNodeStale(const std::string& node) {
  Inc(node, "stale_results_total");
}

void EffectMetrics::RecordNodeQueueDrop(const std::string& node) {
  Inc(node, "queue_dropped_total");
}

void EffectMetrics::RecordNodeCacheHit(const std::string& node) {
  Inc(node, "cache_hits_total");
}

void EffectMetrics::RecordNodeSkip(const std::string& node,
                                   const std::string& reason) {
  Inc(node, "skipped_" + reason + "_total");
}

void EffectMetrics::SetNodeGauges(const std::string& node, int inflight,
                                  int queue_depth, int64_t ewma_us,
                                  bool breaker_open, int64_t age_ms) {
  Gauge(node, "inflight", inflight);
  Gauge(node, "queue_depth", queue_depth);
  Gauge(node, "ewma_us", static_cast<double>(ewma_us));
  Gauge(node, "breaker_open", breaker_open ? 1.0 : 0.0);
  Gauge(node, "result_age_ms", static_cast<double>(age_ms));
}

void EffectMetrics::RecordBreakerTrip(const std::string& node) {
  Inc(node, "breaker_trips_total");
}

void EffectMetrics::RecordDagFrame(int64_t inline_us, int run, int skipped,
                                   int async_submitted, int async_dropped,
                                   int64_t critical_path_ms,
                                   uint64_t generation) {
  DagGauge("inline_us", static_cast<double>(inline_us));
  DagGauge("frame_nodes_run", run);
  DagGauge("frame_nodes_skipped", skipped);
  DagGauge("estimated_critical_path_ms",
           static_cast<double>(critical_path_ms));
  DagGauge("plan_generation", static_cast<double>(generation));
  if (async_submitted > 0) DagInc("async_submitted_total", async_submitted);
  if (async_dropped > 0) DagInc("async_dropped_total", async_dropped);
}

void EffectMetrics::RecordPlanSwap(uint64_t generation) {
  DagInc("plan_swaps_total");
  DagGauge("plan_generation", static_cast<double>(generation));
}

}  // namespace streamsight::effect
