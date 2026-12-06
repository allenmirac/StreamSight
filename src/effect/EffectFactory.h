// src/effect/EffectFactory.h
// Compatibility facade over PluginRegistry. Existing call sites keep using
// EffectFactory::Create / Register.

#ifndef STREAMSIGHT_EFFECT_EFFECT_FACTORY_H
#define STREAMSIGHT_EFFECT_EFFECT_FACTORY_H

#include <iostream>
#include <memory>
#include <string>

#include "IEffectPlugin.h"
#include "PluginRegistry.h"

namespace streamsight::effect {

class EffectFactory {
 public:
  using Creator = PluginRegistry::Creator;

  static std::shared_ptr<IEffectPlugin> Create(const std::string& name,
                                               const std::string& config_json) {
    auto plugin = PluginRegistry::Instance().Create(name, config_json);
    if (!plugin) {
      std::cerr << "[EffectFactory] unknown plugin: " << name << std::endl;
    }
    return plugin;
  }

  // Registers a creator with a descriptor derived from the plugin type name.
  static void Register(const std::string& name, Creator creator) {
    PluginDescriptor desc;
    desc.id = name;
    PluginRegistry::Instance().Register(name, std::move(desc),
                                        std::move(creator));
  }
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_EFFECT_FACTORY_H
