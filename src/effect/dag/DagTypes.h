// DagTypes.h
// Shared value types for the effect DAG scheduler.

#ifndef STREAMSIGHT_EFFECT_DAG_DAG_TYPES_H
#define STREAMSIGHT_EFFECT_DAG_DAG_TYPES_H

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace streamsight::effect {

struct EffectBudget {
  int ai_frame_ms = 3;      // per-frame amortized async budget
  int inline_ms = 2;        // media/AI thread inline hard cap
  int task_ms = 15;         // per async task budget
  int result_ttl_ms = 300;  // latest-result freshness
  // Multi-input PTS alignment tolerance.
  int max_pts_skew_ms = 80;
};

// One BGR24 frame travelling through the DAG.
//
// A FrameBuffer either owns its pixels (|owned| set, used for async copies)
// or borrows a caller buffer for the duration of one OnFrame() call
// (|owned| null). Borrowed buffers must never outlive the frame: the runtime
// drops queued frames in EndFrame().
struct FrameBuffer {
  std::shared_ptr<std::vector<uint8_t>> owned;
  uint8_t* data = nullptr;
  int width = 0;
  int height = 0;
  int linesize = 0;
  int64_t frame_id = -1;
  int64_t capture_time_us = 0;
  bool writable = false;

  bool OwnsData() const { return owned && data == owned->data(); }
  size_t Size() const {
    return linesize > 0 && height > 0
               ? static_cast<size_t>(linesize) * static_cast<size_t>(height)
               : 0;
  }

  // Borrows external pixels (zero-copy) for one synchronous frame.
  static std::shared_ptr<FrameBuffer> Borrow(uint8_t* pixels, int width,
                                             int height, int linesize,
                                             int64_t frame_id,
                                             int64_t capture_time_us) {
    auto b = std::make_shared<FrameBuffer>();
    b->data = pixels;
    b->width = width;
    b->height = height;
    b->linesize = linesize;
    b->frame_id = frame_id;
    b->capture_time_us = capture_time_us;
    b->writable = true;
    return b;
  }

  // Allocates an owned copy of |src|.
  static std::shared_ptr<FrameBuffer> CopyOf(const FrameBuffer& src) {
    auto b = std::make_shared<FrameBuffer>();
    b->owned = std::make_shared<std::vector<uint8_t>>(src.Size());
    if (src.data && src.Size() > 0) {
      // Copy row by row so a borrowed buffer with padding is handled.
      for (int y = 0; y < src.height; ++y) {
        const size_t row = static_cast<size_t>(y) * src.linesize;
        std::memcpy(b->owned->data() + row, src.data + row,
                    static_cast<size_t>(src.linesize));
      }
    }
    b->data = b->owned->data();
    b->width = src.width;
    b->height = src.height;
    b->linesize = src.linesize;
    b->frame_id = src.frame_id;
    b->capture_time_us = src.capture_time_us;
    b->writable = true;
    return b;
  }
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_DAG_DAG_TYPES_H
