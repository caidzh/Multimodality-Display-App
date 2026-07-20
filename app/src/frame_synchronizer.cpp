#include "mmd/frame_synchronizer.hpp"

#include <stdexcept>

namespace mmd {

FrameSynchronizer::FrameSynchronizer(std::size_t capacity) : capacity_(capacity) {
  if (capacity == 0U) throw std::invalid_argument("frame synchronizer capacity must be positive");
}

void FrameSynchronizer::Push(VideoFrame frame) {
  if ((!frames_.empty() && frame.source_pts_ns < frames_.back().source_pts_ns) ||
      (selected_ && frame.source_pts_ns < selected_->source_pts_ns)) {
    throw std::invalid_argument("decoded frames must be PTS ordered");
  }
  if (frames_.size() == capacity_) {
    frames_.pop_front();
    ++dropped_frames_;
  }
  frames_.push_back(std::move(frame));
}

std::optional<VideoFrame> FrameSynchronizer::Select(Nanoseconds master_pts_ns,
                                                     Nanoseconds future_tolerance_ns) {
  if (master_pts_ns < 0 || future_tolerance_ns < 0) throw std::invalid_argument("invalid synchronization timestamp");
  while (!frames_.empty() && frames_.front().source_pts_ns <= master_pts_ns) {
    selected_ = std::move(frames_.front());
    frames_.pop_front();
  }
  if (!selected_ && !frames_.empty() &&
      frames_.front().source_pts_ns - master_pts_ns <= future_tolerance_ns) {
    selected_ = std::move(frames_.front());
    frames_.pop_front();
  }
  return selected_;
}

void FrameSynchronizer::Reset() {
  frames_.clear();
  selected_.reset();
  dropped_frames_ = 0;
}

}  // namespace mmd
