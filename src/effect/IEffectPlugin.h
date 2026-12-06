// IEffectPlugin.h
// Abstract interface for video effect / analysis plugins.
// Plugins receive raw BGR24 frame data and may modify it in-place
// and/or produce structured analysis results.
//
// Part of the EffectPlugin system introduced in Phase 1.

#ifndef STREAMSIGHT_EFFECT_I_EFFECT_PLUGIN_H
#define STREAMSIGHT_EFFECT_I_EFFECT_PLUGIN_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "PluginDescriptor.h"

namespace streamsight::effect {

// Zero-copy view of one BGR24 frame handed to a plugin.
// In the DAG scheduler, async analysis tasks receive a private copy so the
// media thread may continue mutating / releasing the original buffer.
struct FrameView {
  uint8_t* data = nullptr;
  int width = 0;
  int height = 0;
  int linesize = 0;
  int64_t frame_id = -1;
  int64_t capture_time_us = 0;
  bool writable = false;
};

// Opaque, plugin-owned result payload (e.g. an AnalysisResult). Stored by
// ResultStore so ApplyResult() can render without re-running analysis.
class EffectPayload {
 public:
  virtual ~EffectPayload() = default;
};

struct EffectResult {
  std::string plugin_name;
  std::string json_data;
  std::shared_ptr<const EffectPayload> payload;
  int64_t frame_id = -1;
  int64_t capture_time_us = 0;
  int64_t produced_at_us = 0;
  int32_t ttl_ms = 0;
  uint64_t generation = 0;
  bool stale = false;
  // Number of primary items (e.g. faces) in this result; used for events.
  int item_count = 0;
};

class IEffectPlugin {
 public:
  virtual ~IEffectPlugin() = default;

  virtual std::string Name() const = 0;
  virtual EffectCategory Category() const = 0;

  // Called once before any Process() call. config_json is plugin-specific.
  virtual bool Open(const std::string& config_json) = 0;

  // Called once when the plugin is no longer needed.
  virtual void Close() = 0;

  // Process one BGR24 frame. Frame data is modified in-place for overlay
  // plugins. Structured results are appended to |result| (nullable).
  // Returns false on error (plugin will be skipped for remaining frames).
  virtual bool Process(uint8_t* bgr_data, int width, int height, int linesize,
                       EffectResult* result) = 0;

  // If true, the frame data passed to Process() will be modified.
  // If false, Process() only produces metadata (no pixel change).
  virtual bool ModifiesFrame() const = 0;

  // ── DAG scheduler extensions (default implementations keep v1 plugins
  //    working unchanged) ──────────────────────────────────────────────────

  // Static capability description. The default derives from the v1 methods.
  virtual PluginDescriptor Descriptor() const {
    PluginDescriptor d;
    d.id = Name();
    d.category_mask = CategoryBit(Category());
    d.modifies_frame = ModifiesFrame();
    d.sampleable = !ModifiesFrame();
    d.thread_safe_instance = false;
    return d;
  }

  // Analysis without touching the frame. Safe to call from a worker thread.
  // Returns false when the plugin does not support read-only processing or
  // on error.
  virtual bool ProcessReadOnly(const FrameView& /*frame*/,
                               EffectResult* /*result*/) {
    return false;
  }

  // True when ApplyResult() is implemented.
  virtual bool SupportsApplyResult() const { return false; }

  // Render a cached analysis result onto the frame (inline/media thread).
  virtual bool ApplyResult(const FrameView& /*frame*/,
                           const EffectResult& /*cached*/,
                           EffectResult* /*result*/) {
    return false;
  }
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_I_EFFECT_PLUGIN_H
