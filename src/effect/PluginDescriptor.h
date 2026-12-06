// PluginDescriptor.h
// Static capability description for an effect plugin.
//
// The descriptor is intentionally separate from IEffectPlugin::Category():
// a plugin such as FaceRecognition is both an Analysis producer and an
// Overlay writer, which a single Category() value cannot express.

#ifndef STREAMSIGHT_EFFECT_PLUGIN_DESCRIPTOR_H
#define STREAMSIGHT_EFFECT_PLUGIN_DESCRIPTOR_H

#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

namespace streamsight::effect {

enum class EffectCategory {
  Analysis,   // Face detection, object detection, content moderation
  Overlay,    // Watermark, sticker, bounding-box rendering
  Transform,  // Beauty filter, color correction, mosaic
  Extract,    // Keyframe extraction, summary frame capture
};

// Bit mask helpers. Category bits are stable across the public API.
inline uint32_t CategoryBit(EffectCategory c) {
  return 1u << static_cast<uint32_t>(c);
}

inline uint32_t CategoryMask(std::initializer_list<EffectCategory> cats) {
  uint32_t mask = 0;
  for (EffectCategory c : cats) mask |= CategoryBit(c);
  return mask;
}

struct PluginDescriptor {
  std::string id;
  // Bit mask of EffectCategory values (see CategoryMask()).
  uint32_t category_mask = 0;
  // True if the plugin may write pixels. In the DAG scheduler a node that
  // only writes (e.g. a watermark) must run inline. Analysis plugins that
  // also expose ApplyResult() may run their analysis asynchronously and
  // apply the cached result inline.
  bool modifies_frame = false;
  bool sampleable = false;
  bool thread_safe_instance = false;
  int default_priority = 100;
  int default_sample_fps = 0;
  int default_timeout_ms = 50;
  int default_budget_ms = 15;
  // True if ApplyResult() can render a cached result onto a frame. This is
  // what allows an analysis node to keep its full-frame work off the media
  // thread while still writing pixels inline.
  bool supports_apply_result = false;
  std::vector<std::string> produces;
  std::vector<std::string> consumes;

  bool HasCategory(EffectCategory c) const {
    return (category_mask & CategoryBit(c)) != 0;
  }
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_PLUGIN_DESCRIPTOR_H
