#include "mmd/backends.hpp"

#include "mmd/episode.hpp"

#include <algorithm>
#include <fstream>
#include <stdexcept>

namespace mmd {
namespace {

bool AnchorLabelMatches(std::string_view label,
                        const std::vector<std::string>& filters) {
  if (filters.empty()) return true;
  const auto equals = [](std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
      const auto fold = [](unsigned char character) {
        return character >= 'A' && character <= 'Z'
                   ? static_cast<unsigned char>(character + ('a' - 'A'))
                   : character;
      };
      if (fold(static_cast<unsigned char>(left[index])) !=
          fold(static_cast<unsigned char>(right[index]))) {
        return false;
      }
    }
    return true;
  };
  return std::any_of(filters.begin(), filters.end(),
                     [&](const std::string& filter) { return equals(label, filter); });
}

}  // namespace

std::string TrackedAnchorDisplayLabel(const TrackedAnchorRender& anchor) {
  return anchor.endpoint_interpolated ? anchor.label + " (approx.)" : anchor.label;
}

bool MockRendererBackend::Initialize(const Episode&) {
  presentations_.clear();
  initialized_ = true;
  return true;
}

RenderResult MockRendererBackend::Present(const RenderModel& model) {
  if (!initialized_) throw std::logic_error("mock renderer is not initialized");
  RenderResult result;
  result.render_start_ns = MonotonicNowNs();
  MockPresentation presentation;
  presentation.master_pts_ns = model.master_pts_ns;
  if (model.primary_frame) presentation.frame_id = model.primary_frame->frame_id;
  for (const auto* event : model.visual_events) presentation.visual_event_ids.push_back(event->event_id);
  for (const auto& anchor : model.tracked_anchors) {
    if ((!model.show_annotation_geometry && !model.show_annotation_labels) ||
        !AnchorLabelMatches(anchor.label, model.annotation_label_filters)) {
      continue;
    }
    presentation.tracked_anchor_ids.push_back(anchor.track_id);
    presentation.tracked_anchor_labels.push_back(TrackedAnchorDisplayLabel(anchor));
    presentation.tracked_anchor_inside_active_bbox.push_back(
        anchor.projection_inside_active_bbox);
    result.rendered_event_ids.push_back("tracking:" + anchor.track_id);
    if (anchor.projection_inside_active_bbox == true) {
      ++result.tracked_anchors_inside_bbox;
    } else if (anchor.projection_inside_active_bbox == false) {
      ++result.tracked_anchors_outside_bbox;
    }
  }
  result.rendered_event_ids.insert(result.rendered_event_ids.begin(),
                                   presentation.visual_event_ids.begin(),
                                   presentation.visual_event_ids.end());
  presentations_.push_back(std::move(presentation));
  result.presented = true;
  result.render_done_ns = MonotonicNowNs();
  return result;
}

bool MockAudioBackend::Initialize(const Episode& episode) {
  episode_root_ = episode.root;
  queued_.clear();
  queued_event_ids_.clear();
  initialized_ = true;
  return true;
}

AudioQueueResult MockAudioBackend::Queue(const TimelineEvent& event) {
  if (!initialized_) throw std::logic_error("mock audio backend is not initialized");
  AudioQueueResult result;
  result.audio_ingress_ns = MonotonicNowNs();
  if (!queued_.insert(event.event_id).second) {
    result.queue_insert_ns = MonotonicNowNs();
    return result;
  }
  queued_event_ids_.push_back(event.event_id);
  if (event.type == InputType::Audio) {
    const auto& payload = std::get<AudioPayload>(event.payload);
    const auto path = EpisodeLoader::ResolveAsset(episode_root_, payload.path);
    std::ifstream input(path, std::ios::binary);
    std::array<char, 8192> buffer{};
    while (input) {
      input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
      result.bytes_inspected += static_cast<std::size_t>(input.gcount());
    }
    if (!input.eof()) throw std::runtime_error("mock audio backend could not inspect " + path.string());
  }
  // This is a software-only simulated queue/callback, not a physical audio-output measurement.
  result.queue_insert_ns = MonotonicNowNs();
  result.first_callback_ns = MonotonicNowNs();
  result.first_callback_simulated = true;
  return result;
}

void MockAudioBackend::Shutdown() {
  initialized_ = false;
  queued_.clear();
}

std::size_t MultimodalEventDispatcher::TypeIndex(InputType type) {
  switch (type) {
    case InputType::PrimaryVideo: return 0;
    case InputType::Annotation: return 1;
    case InputType::Text: return 2;
    case InputType::Image: return 3;
    case InputType::PromptVideo: return 4;
    case InputType::Audio: return 5;
  }
  throw std::logic_error("unknown input type");
}

bool MultimodalEventDispatcher::IsVisual(const TimelineEvent& event) {
  if (event.type == InputType::PrimaryVideo || event.type == InputType::Audio) return false;
  if (event.type == InputType::Text) {
    return std::get<TextPayload>(event.payload).presentation != TextPresentation::Speech;
  }
  return true;
}

bool MultimodalEventDispatcher::IsAudible(const TimelineEvent& event) {
  if (event.type == InputType::Audio) return true;
  if (event.type == InputType::Text) {
    return std::get<TextPayload>(event.payload).presentation != TextPresentation::Visual;
  }
  return false;
}

std::vector<AudioDispatch> MultimodalEventDispatcher::DispatchActivated(
    const std::vector<const TimelineEvent*>& events) {
  std::vector<AudioDispatch> audio_dispatches;
  for (const auto* event : events) {
    ++counts_[TypeIndex(event->type)];
    if (IsAudible(*event)) audio_dispatches.push_back(AudioDispatch{event, audio_.Queue(*event)});
  }
  return audio_dispatches;
}

RenderResult MultimodalEventDispatcher::Present(
    const VideoFrame& frame, Nanoseconds master_pts_ns,
    const std::vector<const TimelineEvent*>& active_events) {
  RenderModel model;
  model.primary_frame = &frame;
  model.master_pts_ns = master_pts_ns;
  for (const auto* event : active_events) if (IsVisual(*event)) model.visual_events.push_back(event);
  return renderer_.Present(model);
}

std::size_t MultimodalEventDispatcher::dispatch_count(InputType type) const {
  return counts_[TypeIndex(type)];
}

}  // namespace mmd
