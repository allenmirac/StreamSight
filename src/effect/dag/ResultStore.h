// ResultStore.h
// Per-node atomic result slots with TTL and plan generation checks.
//
// Results produced by an old plan generation are rejected, so a hot update
// can never make stale pixels appear on a new plan.

#ifndef STREAMSIGHT_EFFECT_DAG_RESULT_STORE_H
#define STREAMSIGHT_EFFECT_DAG_RESULT_STORE_H

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../IEffectPlugin.h"

namespace streamsight::effect {

struct ResultSlot {
  std::shared_ptr<const EffectResult> value;
  uint64_t generation = 0;
};

class ResultStore {
 public:
  // Set when a new plan is published. Old-generation publishes are dropped.
  void SetCurrentGeneration(uint64_t generation);
  uint64_t CurrentGeneration() const;
  // 跨线程发布结果
  void Publish(const std::string& key,
               std::shared_ptr<const EffectResult> result);

  // Returns the latest result only if it belongs to |generation|, is not
  // marked stale, and is within its TTL. Returns nullptr otherwise.
  std::shared_ptr<const EffectResult> GetFresh(const std::string& key,
                                               int64_t now_us,
                                               uint64_t generation) const;

  // Latest value regardless of generation/TTL (used by API snapshots).
  std::shared_ptr<const EffectResult> GetLatest(const std::string& key) const;

  void Clear();

  struct Entry {
    std::string key;
    std::shared_ptr<const EffectResult> result;
    int64_t age_ms = -1;
    bool stale = true;
    uint64_t generation = 0;
  };

  std::vector<Entry> Snapshot(int64_t now_us) const;

  // JSON: per key -> {data, frame_id, age_ms, stale, generation}.
  std::string SnapshotJson(int64_t now_us) const;

 private:
  static bool IsFresh(const EffectResult& r, int64_t now_us,
                      uint64_t generation);

  mutable std::mutex mutex_;
  std::unordered_map<std::string, ResultSlot> slots_;
  uint64_t generation_ = 0;
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_DAG_RESULT_STORE_H
