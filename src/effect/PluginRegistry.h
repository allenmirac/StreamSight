// PluginRegistry.h
// Process-wide, thread-safe registry of effect plugin factories and their
// static descriptors. EffectFactory is kept as a compatibility facade.

#ifndef STREAMSIGHT_EFFECT_PLUGIN_REGISTRY_H
#define STREAMSIGHT_EFFECT_PLUGIN_REGISTRY_H

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "IEffectPlugin.h"
#include "PluginDescriptor.h"

namespace streamsight::effect {

class PluginRegistry {
 public:
  using Creator = std::function<std::shared_ptr<IEffectPlugin>(
      const std::string& config_json)>;

  static PluginRegistry& Instance();

  // Registers or replaces a type. Safe to call from any thread.
  bool Register(const std::string& type, PluginDescriptor desc,
                Creator creator);

  // Creates a plugin instance. Returns nullptr for an unknown type or a
  // creator failure. The creator is invoked without the registry lock held.
  std::shared_ptr<IEffectPlugin> Create(const std::string& type,
                                        const std::string& config_json) const;

  bool Has(const std::string& type) const;

  // Copies the descriptor for |type|. Returns false if unknown.
  bool GetDescriptor(const std::string& type, PluginDescriptor* out) const;

  // Directory snapshot, sorted by descriptor id.
  std::vector<PluginDescriptor> List() const;

 private:
  PluginRegistry();
  PluginRegistry(const PluginRegistry&) = delete;
  PluginRegistry& operator=(const PluginRegistry&) = delete;

  struct Entry {
    PluginDescriptor desc;
    Creator creator;
  };

  mutable std::mutex mutex_;
  std::unordered_map<std::string, Entry> entries_;
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_PLUGIN_REGISTRY_H
