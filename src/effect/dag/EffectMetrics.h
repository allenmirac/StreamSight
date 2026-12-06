// EffectMetrics.h
// Thin wrapper over MetricsRegistry for the effect DAG scheduler.
// Metric names use scope="effect" and name="<stream>.<node>.<metric>".

#ifndef STREAMSIGHT_EFFECT_DAG_EFFECT_METRICS_H
#define STREAMSIGHT_EFFECT_DAG_EFFECT_METRICS_H

#include <cstdint>
#include <string>

#include "../dag/EffectDag.h"

namespace streamsight::effect {

class EffectMetrics {
 public:
  explicit EffectMetrics(std::string stream_id);

  void RecordNodeCall(const std::string& node, int64_t duration_us);
  void RecordNodeError(const std::string& node);
  void RecordNodeTimeout(const std::string& node);
  void RecordNodeStale(const std::string& node);
  void RecordNodeQueueDrop(const std::string& node);
  void RecordNodeCacheHit(const std::string& node);
  void RecordNodeSkip(const std::string& node, const std::string& reason);
  void SetNodeGauges(const std::string& node, int inflight, int queue_depth,
                     int64_t ewma_us, bool breaker_open, int64_t age_ms);
  void RecordBreakerTrip(const std::string& node);

  void RecordDagFrame(int64_t inline_us, int run, int skipped,
                      int async_submitted, int async_dropped,
                      int64_t critical_path_ms, uint64_t generation);
  void RecordPlanSwap(uint64_t generation);

 private:
  void Inc(const std::string& node, const std::string& metric,
           double delta = 1.0);
  void Gauge(const std::string& node, const std::string& metric, double value);
  void DagGauge(const std::string& metric, double value);
  void DagInc(const std::string& metric, double delta = 1.0);

  std::string stream_id_;
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_DAG_EFFECT_METRICS_H
