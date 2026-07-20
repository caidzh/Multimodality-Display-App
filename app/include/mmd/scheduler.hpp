#pragma once

#include "mmd/types.hpp"

#include <cstddef>
#include <functional>
#include <vector>

namespace mmd {

enum class ReplayMode { Deterministic, Realtime };

struct SchedulerUpdate {
  Nanoseconds master_pts_ns{};
  std::vector<const TimelineEvent*> activated;
  std::vector<const TimelineEvent*> expired;
  std::vector<const TimelineEvent*> active;
};

class TimelineScheduler {
 public:
  explicit TimelineScheduler(const std::vector<TimelineEvent>& events);

  SchedulerUpdate Update(Nanoseconds master_pts_ns);
  SchedulerUpdate Seek(Nanoseconds master_pts_ns);
  void Reset();
  void Pause() { paused_ = true; }
  void Resume() { paused_ = false; }
  [[nodiscard]] bool paused() const { return paused_; }
  [[nodiscard]] Nanoseconds current_pts_ns() const { return current_pts_ns_; }

 private:
  SchedulerUpdate RebuildAt(Nanoseconds master_pts_ns, bool mark_active_as_activated);
  void SortByPriority(std::vector<const TimelineEvent*>& events) const;

  const std::vector<TimelineEvent>& events_;
  std::size_t next_event_{};
  Nanoseconds current_pts_ns_{};
  bool has_current_{false};
  bool paused_{false};
  std::vector<const TimelineEvent*> active_;
};

class ReplayClock {
 public:
  ReplayClock(ReplayMode mode, Nanoseconds duration_ns);

  void Start(Nanoseconds monotonic_now_ns = MonotonicNowNs());
  [[nodiscard]] Nanoseconds CurrentPts(Nanoseconds monotonic_now_ns = MonotonicNowNs()) const;
  void Pause(Nanoseconds monotonic_now_ns = MonotonicNowNs());
  void Resume(Nanoseconds monotonic_now_ns = MonotonicNowNs());
  void Seek(Nanoseconds pts_ns, Nanoseconds monotonic_now_ns = MonotonicNowNs());
  Nanoseconds Step(Nanoseconds delta_ns);
  void AdvanceDeterministic(Nanoseconds pts_ns);
  [[nodiscard]] bool paused() const { return paused_; }

 private:
  Nanoseconds Clamp(Nanoseconds pts_ns) const;

  ReplayMode mode_;
  Nanoseconds duration_ns_;
  Nanoseconds anchor_pts_ns_{};
  Nanoseconds anchor_monotonic_ns_{};
  bool started_{false};
  bool paused_{false};
};

}  // namespace mmd
