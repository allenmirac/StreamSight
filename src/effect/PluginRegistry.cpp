// PluginRegistry.cpp

#include "PluginRegistry.h"

#include <algorithm>
#include <iostream>
#include <mutex>

#include "FaceRecognitionPlugin.h"

namespace streamsight::effect {

namespace {

std::string JsonGetString(const std::string& json, const std::string& key,
                          const std::string& default_val) {
  const std::string search = "\"" + key + "\":";
  size_t pos = json.find(search);
  if (pos == std::string::npos) return default_val;
  pos += search.size();
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
  if (pos < json.size() && json[pos] == '"') {
    pos++;
    size_t end = pos;
    while (end < json.size() && json[end] != '"') end++;
    return json.substr(pos, end - pos);
  }
  return default_val;
}

int JsonGetInt(const std::string& json, const std::string& key,
               int default_val) {
  const std::string search = "\"" + key + "\":";
  size_t pos = json.find(search);
  if (pos == std::string::npos) return default_val;
  pos += search.size();
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
  if (pos < json.size() &&
      (json[pos] == '-' || (json[pos] >= '0' && json[pos] <= '9'))) {
    try {
      return std::stoi(json.substr(pos));
    } catch (...) {
      return default_val;
    }
  }
  return default_val;
}

std::shared_ptr<IEffectPlugin> CreateFaceRecognition(
    const std::string& config_json) {
  FaceRecognitionPlugin::Config cfg;
  cfg.detect_model = JsonGetString(config_json, "detect_model", "");
  cfg.recog_model = JsonGetString(config_json, "recog_model", "");
  cfg.face_db_path = JsonGetString(config_json, "face_db_path", "faces.json");
  cfg.event_log_path = JsonGetString(config_json, "event_log_path", "");
  cfg.analyze_fps = JsonGetInt(config_json, "analyze_fps", 5);
  return std::make_shared<FaceRecognitionPlugin>(cfg);
}

}  // namespace

PluginRegistry& PluginRegistry::Instance() {
  static PluginRegistry instance;
  return instance;
}

PluginRegistry::PluginRegistry() {
  PluginDescriptor face = FaceRecognitionPluginDescriptor();
  Register(face.id, face, &CreateFaceRecognition);
}

bool PluginRegistry::Register(const std::string& type, PluginDescriptor desc,
                              Creator creator) {
  if (type.empty() || !creator) return false;
  if (desc.id.empty()) desc.id = type;
  std::lock_guard<std::mutex> lock(mutex_);
  entries_[type] = Entry{std::move(desc), std::move(creator)};
  return true;
}

std::shared_ptr<IEffectPlugin> PluginRegistry::Create(
    const std::string& type, const std::string& config_json) const {
  Creator creator;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(type);
    if (it == entries_.end()) return nullptr;
    creator = it->second.creator;
  }
  return creator(config_json);
}

bool PluginRegistry::Has(const std::string& type) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.find(type) != entries_.end();
}

bool PluginRegistry::GetDescriptor(const std::string& type,
                                   PluginDescriptor* out) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = entries_.find(type);
  if (it == entries_.end()) return false;
  if (out) *out = it->second.desc;
  return true;
}

std::vector<PluginDescriptor> PluginRegistry::List() const {
  std::vector<PluginDescriptor> out;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    out.reserve(entries_.size());
    for (const auto& kv : entries_) out.push_back(kv.second.desc);
  }
  std::sort(out.begin(), out.end(),
            [](const PluginDescriptor& a, const PluginDescriptor& b) {
              return a.id < b.id;
            });
  return out;
}

}  // namespace streamsight::effect
