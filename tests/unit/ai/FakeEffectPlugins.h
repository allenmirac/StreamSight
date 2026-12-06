// FakeEffectPlugins.h
// Test-only in-memory plugins for the effect DAG scheduler tests.

#ifndef STREAMSIGHT_TESTS_FAKE_EFFECT_PLUGINS_H
#define STREAMSIGHT_TESTS_FAKE_EFFECT_PLUGINS_H

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "effect/IEffectPlugin.h"

namespace streamsight::effect {
namespace test {

class TestFakePlugin : public IEffectPlugin {
 public:
  struct Options {
    std::string name = "TestFake";
    EffectCategory category = EffectCategory::Analysis;
    bool modifies_frame = false;
    bool supports_apply = false;
    bool thread_safe = false;
    int read_only_us = 0;
    int process_us = 0;
    int apply_us = 0;
    bool throw_on_read = false;
    bool throw_on_process = false;
    bool throw_on_apply = false;
    bool read_only_ok = true;
    std::vector<std::string> produces;
    std::vector<std::string> consumes;
    // Optional custom behaviour. Called on the executing thread.
    std::function<bool(const FrameView&, EffectResult*)> on_read;
  };

  explicit TestFakePlugin(Options opts) : opts_(std::move(opts)) {}

  std::string Name() const override { return opts_.name; }
  EffectCategory Category() const override { return opts_.category; }

  bool Open(const std::string& config_json) override {
    open_config_ = config_json;
    opened_.store(true);
    return true;
  }
  void Close() override { opened_.store(false); }

  bool Process(uint8_t* data, int /*width*/, int height, int linesize,
               EffectResult* result) override {
    process_calls_.fetch_add(1);
    if (opts_.process_us > 0) {
      std::this_thread::sleep_for(std::chrono::microseconds(opts_.process_us));
    }
    if (opts_.throw_on_process) {
      throw std::runtime_error("fake process failure");
    }
    if (opts_.modifies_frame && data && linesize > 0 && height > 0) {
      // Deterministic write marker so tests can observe frame mutation.
      data[(height / 2) * linesize] = static_cast<uint8_t>(
          (data[(height / 2) * linesize] + 1) & 0xFF);
    }
    if (result) FillResult(result, "process");
    return true;
  }

  bool ModifiesFrame() const override { return opts_.modifies_frame; }

  PluginDescriptor Descriptor() const override {
    PluginDescriptor d;
    d.id = opts_.name;
    d.category_mask = CategoryBit(opts_.category);
    d.modifies_frame = opts_.modifies_frame;
    d.sampleable = !opts_.modifies_frame;
    d.thread_safe_instance = opts_.thread_safe;
    d.supports_apply_result = opts_.supports_apply;
    d.produces = opts_.produces;
    d.consumes = opts_.consumes;
    return d;
  }

  bool ProcessReadOnly(const FrameView& frame, EffectResult* result) override {
    read_calls_.fetch_add(1);
    last_read_frame_id_.store(frame.frame_id);
    last_read_thread_ = std::this_thread::get_id();
    if (opts_.read_only_us > 0) {
      std::this_thread::sleep_for(
          std::chrono::microseconds(opts_.read_only_us));
    }
    if (opts_.throw_on_read) {
      throw std::runtime_error("fake read-only failure");
    }
    if (opts_.on_read) return opts_.on_read(frame, result);
    if (!opts_.read_only_ok) return false;
    if (result) FillResult(result, "readonly");
    return true;
  }

  bool SupportsApplyResult() const override { return opts_.supports_apply; }

  bool ApplyResult(const FrameView& frame, const EffectResult& cached,
                   EffectResult* result) override {
    apply_calls_.fetch_add(1);
    last_apply_frame_id_.store(frame.frame_id);
    last_apply_generation_.store(static_cast<long long>(cached.generation));
    if (opts_.apply_us > 0) {
      std::this_thread::sleep_for(std::chrono::microseconds(opts_.apply_us));
    }
    if (opts_.throw_on_apply) {
      throw std::runtime_error("fake apply failure");
    }
    if (frame.writable && frame.data && frame.linesize > 0 &&
        frame.height > 0) {
      frame.data[0] = static_cast<uint8_t>((frame.data[0] + 2) & 0xFF);
    }
    if (result) {
      *result = cached;
      result->stale = false;
    }
    return true;
  }

  int ReadCalls() const { return read_calls_.load(); }
  int ApplyCalls() const { return apply_calls_.load(); }
  int ProcessCalls() const { return process_calls_.load(); }
  int64_t LastReadFrameId() const { return last_read_frame_id_.load(); }
  int64_t LastApplyFrameId() const { return last_apply_frame_id_.load(); }
  int64_t LastApplyGeneration() const {
    return last_apply_generation_.load();
  }
  std::thread::id LastReadThread() const {
    std::lock_guard<std::mutex> lock(thread_mutex_);
    return last_read_thread_;
  }
  std::string OpenConfig() const {
    std::lock_guard<std::mutex> lock(thread_mutex_);
    return open_config_;
  }

 private:
  void FillResult(EffectResult* result, const char* source) {
    result->plugin_name = opts_.name;
    result->json_data =
        std::string("{\"plugin\":\"") + opts_.name + "\",\"source\":\"" +
        source + "\"}";
    result->item_count = 1;
  }

  Options opts_;
  std::atomic<bool> opened_{false};
  std::atomic<int> read_calls_{0};
  std::atomic<int> apply_calls_{0};
  std::atomic<int> process_calls_{0};
  std::atomic<int64_t> last_read_frame_id_{-1};
  std::atomic<int64_t> last_apply_frame_id_{-1};
  std::atomic<long long> last_apply_generation_{-1};
  mutable std::mutex thread_mutex_;
  std::thread::id last_read_thread_;
  std::string open_config_;
};

// A plugin that writes pixels in Process() and cannot apply async results.
inline std::shared_ptr<TestFakePlugin> MakeInlineWriter(
    const std::string& name = "writer") {
  TestFakePlugin::Options opts;
  opts.name = name;
  opts.category = EffectCategory::Overlay;
  opts.modifies_frame = true;
  opts.supports_apply = false;
  return std::make_shared<TestFakePlugin>(opts);
}

// A cheap inline analysis plugin that can feed a strict consumer.
inline std::shared_ptr<TestFakePlugin> MakeInlineAnalysis(
    const std::string& name = "analysis") {
  TestFakePlugin::Options opts;
  opts.name = name;
  opts.category = EffectCategory::Analysis;
  opts.modifies_frame = false;
  return std::make_shared<TestFakePlugin>(opts);
}

// An async analysis plugin that never writes pixels.
inline std::shared_ptr<TestFakePlugin> MakeAsyncAnalysis(
    const std::string& name = "async", int read_us = 0) {
  TestFakePlugin::Options opts;
  opts.name = name;
  opts.category = EffectCategory::Analysis;
  opts.modifies_frame = false;
  opts.read_only_us = read_us;
  return std::make_shared<TestFakePlugin>(opts);
}

}  // namespace test
}  // namespace streamsight::effect

#endif  // STREAMSIGHT_TESTS_FAKE_EFFECT_PLUGINS_H
