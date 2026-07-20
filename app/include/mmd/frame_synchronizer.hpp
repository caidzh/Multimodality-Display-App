#pragma once

#include "mmd/types.hpp"

#include <cstddef>
#include <deque>
#include <optional>

namespace mmd {

class FrameSynchronizer {
 public:
  explicit FrameSynchronizer(std::size_t capacity = 8U);

  void Push(VideoFrame frame);
  std::optional<VideoFrame> Select(Nanoseconds master_pts_ns,
                                   Nanoseconds future_tolerance_ns = 0);
  void Reset();
  [[nodiscard]] std::size_t size() const { return frames_.size(); }
  [[nodiscard]] std::size_t dropped_frames() const { return dropped_frames_; }

 private:
  std::size_t capacity_;
  std::deque<VideoFrame> frames_;
  std::optional<VideoFrame> selected_;
  std::size_t dropped_frames_{};
};

}  // namespace mmd
