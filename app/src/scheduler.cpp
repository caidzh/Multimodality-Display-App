#include "mmd/scheduler.hpp"

#include <algorithm>
#include <stdexcept>

namespace mmd {

TimelineScheduler::TimelineScheduler(const std::vector<TimelineEvent>& events) : events_(events) {
  if (!std::is_sorted(events_.begin(), events_.end(), [](const auto& left, const auto& right) {
        return left.source_pts_ns < right.source_pts_ns;
      })) {
    throw std::invalid_argument("timeline scheduler requires PTS-sorted events");
  }
}

void TimelineScheduler::SortByPriority(std::vector<const TimelineEvent*>& events) const {
  std::stable_sort(events.begin(), events.end(), [](const auto* left, const auto* right) {
    if (left->priority != right->priority) return left->priority > right->priority;
    if (left->source_pts_ns != right->source_pts_ns) return left->source_pts_ns < right->source_pts_ns;
    return left->event_id < right->event_id;
  });
}

SchedulerUpdate TimelineScheduler::Update(Nanoseconds master_pts_ns) {
  if (master_pts_ns < 0) throw std::invalid_argument("master PTS cannot be negative");
  if (paused_) return SchedulerUpdate{current_pts_ns_, {}, {}, active_};
  if (has_current_ && master_pts_ns < current_pts_ns_) {
    throw std::invalid_argument("master PTS moved backward; call Seek instead");
  }
  SchedulerUpdate result;
  result.master_pts_ns = master_pts_ns;

  auto active_it = active_.begin();
  while (active_it != active_.end()) {
    if ((*active_it)->end_pts_ns() <= master_pts_ns) {
      result.expired.push_back(*active_it);
      active_it = active_.erase(active_it);
    } else {
      ++active_it;
    }
  }

  while (next_event_ < events_.size() && events_[next_event_].source_pts_ns <= master_pts_ns) {
    const auto* event = &events_[next_event_++];
    result.activated.push_back(event);
    if (event->duration_ns > 0 && event->end_pts_ns() > master_pts_ns) {
      active_.push_back(event);
    } else if (event->duration_ns > 0) {
      result.expired.push_back(event);
    }
  }
  SortByPriority(result.activated);
  SortByPriority(result.expired);
  SortByPriority(active_);
  result.active = active_;
  current_pts_ns_ = master_pts_ns;
  has_current_ = true;
  return result;
}

SchedulerUpdate TimelineScheduler::RebuildAt(Nanoseconds master_pts_ns, bool mark_active_as_activated) {
  next_event_ = 0;
  active_.clear();
  SchedulerUpdate result;
  result.master_pts_ns = master_pts_ns;
  while (next_event_ < events_.size() && events_[next_event_].source_pts_ns <= master_pts_ns) {
    const auto* event = &events_[next_event_++];
    if (event->duration_ns > 0 && event->end_pts_ns() > master_pts_ns) {
      active_.push_back(event);
      if (mark_active_as_activated) result.activated.push_back(event);
    }
  }
  SortByPriority(active_);
  SortByPriority(result.activated);
  result.active = active_;
  current_pts_ns_ = master_pts_ns;
  has_current_ = true;
  return result;
}

SchedulerUpdate TimelineScheduler::Seek(Nanoseconds master_pts_ns) {
  if (master_pts_ns < 0) throw std::invalid_argument("seek PTS cannot be negative");
  return RebuildAt(master_pts_ns, true);
}

void TimelineScheduler::Reset() {
  next_event_ = 0;
  current_pts_ns_ = 0;
  has_current_ = false;
  active_.clear();
  paused_ = false;
}

ReplayClock::ReplayClock(ReplayMode mode, Nanoseconds duration_ns)
    : mode_(mode), duration_ns_(duration_ns) {
  if (duration_ns <= 0) throw std::invalid_argument("replay duration must be positive");
}

Nanoseconds ReplayClock::Clamp(Nanoseconds pts_ns) const {
  return std::clamp<Nanoseconds>(pts_ns, 0, duration_ns_);
}

void ReplayClock::Start(Nanoseconds monotonic_now_ns) {
  anchor_pts_ns_ = 0;
  anchor_monotonic_ns_ = monotonic_now_ns;
  started_ = true;
  paused_ = false;
}

Nanoseconds ReplayClock::CurrentPts(Nanoseconds monotonic_now_ns) const {
  if (!started_) return 0;
  if (paused_ || mode_ == ReplayMode::Deterministic) return anchor_pts_ns_;
  return Clamp(anchor_pts_ns_ + std::max<Nanoseconds>(0, monotonic_now_ns - anchor_monotonic_ns_));
}

void ReplayClock::Pause(Nanoseconds monotonic_now_ns) {
  if (!started_) Start(monotonic_now_ns);
  if (paused_) return;
  anchor_pts_ns_ = CurrentPts(monotonic_now_ns);
  paused_ = true;
}

void ReplayClock::Resume(Nanoseconds monotonic_now_ns) {
  if (!started_) Start(monotonic_now_ns);
  if (!paused_) return;
  anchor_monotonic_ns_ = monotonic_now_ns;
  paused_ = false;
}

void ReplayClock::Seek(Nanoseconds pts_ns, Nanoseconds monotonic_now_ns) {
  if (pts_ns < 0 || pts_ns > duration_ns_) throw std::out_of_range("replay seek is outside the episode");
  anchor_pts_ns_ = pts_ns;
  anchor_monotonic_ns_ = monotonic_now_ns;
  started_ = true;
}

Nanoseconds ReplayClock::Step(Nanoseconds delta_ns) {
  if (!paused_) throw std::logic_error("single-frame step requires paused replay");
  if (delta_ns <= 0) throw std::invalid_argument("step duration must be positive");
  anchor_pts_ns_ = Clamp(anchor_pts_ns_ + delta_ns);
  return anchor_pts_ns_;
}

void ReplayClock::AdvanceDeterministic(Nanoseconds pts_ns) {
  if (mode_ != ReplayMode::Deterministic) throw std::logic_error("manual advance is deterministic-mode only");
  if (paused_) throw std::logic_error("cannot manually advance a paused replay");
  if (pts_ns < anchor_pts_ns_ || pts_ns > duration_ns_) throw std::out_of_range("invalid deterministic PTS");
  anchor_pts_ns_ = pts_ns;
  started_ = true;
}

}  // namespace mmd
