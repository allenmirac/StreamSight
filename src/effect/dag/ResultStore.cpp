// ResultStore.cpp

#include "ResultStore.h"

#include <sstream>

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

void ResultStore::SetCurrentGeneration(uint64_t generation) {
  std::lock_guard<std::mutex> lock(mutex_);
  generation_ = generation;
}

uint64_t ResultStore::CurrentGeneration() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return generation_;
}

void ResultStore::Publish(const std::string& key,
                          std::shared_ptr<const EffectResult> result) {
  if (!result) return;
  std::lock_guard<std::mutex> lock(mutex_);
  // Drop results from a superseded plan.
  if (result->generation != generation_) return;
  ResultSlot slot;
  slot.value = std::move(result);
  slot.generation = generation_;
  slots_[key] = std::move(slot);
}

bool ResultStore::IsFresh(const EffectResult& r, int64_t now_us,
                          uint64_t generation) {
  if (r.generation != generation || r.stale) return false;
  if (r.ttl_ms > 0 && now_us > 0 && r.produced_at_us > 0 &&
      now_us - r.produced_at_us > static_cast<int64_t>(r.ttl_ms) * 1000) {
    return false;
  }
  return true;
}

std::shared_ptr<const EffectResult> ResultStore::GetFresh(
    const std::string& key, int64_t now_us, uint64_t generation) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = slots_.find(key);
  if (it == slots_.end() || !it->second.value) return nullptr;
  if (it->second.generation != generation) return nullptr;
  if (!IsFresh(*it->second.value, now_us, generation)) return nullptr;
  return it->second.value;
}

std::shared_ptr<const EffectResult> ResultStore::GetLatest(
    const std::string& key) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = slots_.find(key);
  return it == slots_.end() ? nullptr : it->second.value;
}

void ResultStore::Clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  slots_.clear();
}

std::vector<ResultStore::Entry> ResultStore::Snapshot(int64_t now_us) const {
  std::vector<Entry> out;
  std::lock_guard<std::mutex> lock(mutex_);
  out.reserve(slots_.size());
  for (const auto& kv : slots_) {
    Entry e;
    e.key = kv.first;
    e.result = kv.second.value;
    e.generation = kv.second.generation;
    if (e.result) {
      if (now_us > 0 && e.result->produced_at_us > 0) {
        e.age_ms = (now_us - e.result->produced_at_us) / 1000;
      }
      e.stale = e.generation != generation_ || e.result->stale ||
                !IsFresh(*e.result, now_us, generation_);
    }
    out.push_back(std::move(e));
  }
  return out;
}

std::string ResultStore::SnapshotJson(int64_t now_us) const {
  const auto entries = Snapshot(now_us);
  std::ostringstream ss;
  ss << "{";
  bool first = true;
  for (const auto& e : entries) {
    if (!first) ss << ',';
    first = false;
    ss << "\"" << EscapeJson(e.key) << "\":{";
    if (e.result) {
      // json_data is already a JSON fragment; emit it verbatim.
      ss << "\"data\":"
         << (e.result->json_data.empty() ? "null" : e.result->json_data)
         << ",\"frame_id\":" << e.result->frame_id
         << ",\"age_ms\":" << e.age_ms
         << ",\"stale\":" << (e.stale ? "true" : "false")
         << ",\"generation\":" << e.generation
         << ",\"item_count\":" << e.result->item_count;
    } else {
      ss << "\"data\":null,\"age_ms\":-1,\"stale\":true";
    }
    ss << "}";
  }
  ss << "}";
  return ss.str();
}

}  // namespace streamsight::effect
