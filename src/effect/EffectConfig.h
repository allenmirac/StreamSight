// EffectConfig.h
// Effect configuration parsing: v2 `plugins[]` schema plus v1 single-object
// compatibility. No third-party JSON dependency.

#ifndef STREAMSIGHT_EFFECT_EFFECT_CONFIG_H
#define STREAMSIGHT_EFFECT_EFFECT_CONFIG_H

#include <memory>
#include <string>
#include <vector>

#include "dag/DagTypes.h"
#include "dag/EffectDag.h"

namespace streamsight::effect {

struct EffectPluginConfig {
  std::string id;
  std::string type;
  bool enabled = true;
  // Empty means: derive from the plugin descriptor (write nodes -> inline,
  // analysis nodes -> async).
  std::string execution;
  // -1 means: use the descriptor default.
  int sample_fps = -1;
  int priority = -1;
  int timeout_ms = -1;
  int budget_ms = -1;
  std::vector<std::string> produces;
  std::vector<std::string> consumes;
  bool has_produces = false;
  bool has_consumes = false;
  std::string enable_expr = "always";
  OnError on_error = OnError::Passthrough;
  std::string config_json = "{}";
};

struct EffectEdgeConfig {
  std::string from;
  std::string to;
  std::string kind = "latest";  // strict | latest | frame
  std::string result_key;
  FrameAlignmentPolicy policy = FrameAlignmentPolicy::Exact;
};

struct EffectConfig {
  int version = 1;
  EffectBudget budget;
  std::vector<EffectPluginConfig> plugins;
  std::vector<EffectEdgeConfig> edges;
  // True when the input was a legacy v1 single-plugin object (or empty).
  bool from_legacy_v1 = false;

  // Parses a v1 or v2 body. On success returns true and fills |out|.
  // On failure returns false and sets |error|; |out| is untouched.
  static bool Parse(const std::string& json, EffectConfig* out,
                    std::string* error);
};

// Creates plugin instances (Open()) and builds a validated EffectDag from a
// parsed config. Runs on the builder/HTTP thread, never on the media thread.
bool BuildDagFromConfig(const EffectConfig& config, uint64_t generation,
                        std::shared_ptr<EffectDag>* out, BuildError* err);

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_EFFECT_CONFIG_H
