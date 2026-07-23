#pragma once

#include "mmd/types.hpp"

#include <array>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace mmd {

enum class ReplayControlAction {
  TogglePause,
  SeekRelative,
  StepForward,
  ToggleGeometry,
  ToggleLabels,
  RequestClose,
};

struct ReplayControlEvent {
  ReplayControlAction action{};
  // Used by SeekRelative. Other actions leave this at zero.
  Nanoseconds delta_ns{};
};

// A world-track sample that has already been transformed and projected for
// the current source video frame.  This is deliberately an anchor, not a
// per-frame object extent: tracking sidecars provide a world point but do not
// establish an accurate bounding box at every frame.
struct TrackedAnchorRender {
  std::string track_id;
  std::string label;
  double video_u{};
  double video_v{};
  bool endpoint_interpolated{false};
  // Set only when an active ground-truth bbox gates this anchor. `true`
  // renders the projection in cyan; `false` renders it in red so a bad
  // projection remains visible as a diagnostic without being moved or
  // clamped. Legacy/default tracking leaves this unset.
  std::optional<bool> projection_inside_active_bbox;
};

[[nodiscard]] std::string TrackedAnchorDisplayLabel(
    const TrackedAnchorRender& anchor);

struct RenderModel {
  const VideoFrame* primary_frame{};
  std::vector<const TimelineEvent*> visual_events;
  Nanoseconds master_pts_ns{};
  bool replay_paused{false};
  bool show_annotation_geometry{true};
  bool show_annotation_labels{true};
  // Annotation labels are matched case-insensitively using exact equality.
  // An empty collection admits every annotation label.
  std::vector<std::string> annotation_label_filters;
  // Rebuilt from the exact primary-frame source_pts_ns on every presentation.
  // An empty vector therefore also represents missing/invalid pose data and
  // prevents renderers from carrying a projected anchor across frames.
  std::vector<TrackedAnchorRender> tracked_anchors;
};

struct RenderResult {
  Nanoseconds render_start_ns{};
  Nanoseconds render_done_ns{};
  std::optional<Nanoseconds> gpu_upload_start_ns;
  std::optional<Nanoseconds> gpu_ready_ns;
  std::optional<Nanoseconds> xr_submit_ns;
  std::optional<Nanoseconds> runtime_or_present_ns;
  bool presented{false};
  // Timeline event ids are reported only when the backend actually included
  // their visual representation in the submitted frame. Projected tracking
  // anchors use the synthetic id "tracking:<track_id>" because they are
  // sampled sidecar data rather than timeline events.
  std::vector<std::string> rendered_event_ids;
  // Per-presentation projection-quality counts. Only ground-truth-gated
  // anchors with an explicit inside/outside classification contribute.
  std::size_t tracked_anchors_inside_bbox{};
  std::size_t tracked_anchors_outside_bbox{};
};

struct AudioQueueResult {
  Nanoseconds audio_ingress_ns{};
  std::optional<Nanoseconds> decode_start_ns;
  std::optional<Nanoseconds> decode_done_ns;
  Nanoseconds queue_insert_ns{};
  std::optional<Nanoseconds> first_callback_ns;
  bool first_callback_simulated{false};
  std::size_t bytes_inspected{};
};

class IRendererBackend {
 public:
  virtual ~IRendererBackend() = default;
  virtual bool Initialize(const Episode& episode) = 0;
  virtual RenderResult Present(const RenderModel& model) = 0;
  // Native window/input ownership remains in the renderer. Replay and
  // scheduler state are owned by ReplayApplication, which consumes these
  // edge-triggered semantic actions.
  virtual std::vector<ReplayControlEvent> PollControls() { return {}; }
  // Interactive renderers may pump their native event queue here. Returning
  // true asks the shared replay loop to stop without recording another frame.
  virtual bool ShouldClose() { return false; }
  virtual void Shutdown() = 0;
  [[nodiscard]] virtual std::string Name() const = 0;
};

class IAudioBackend {
 public:
  virtual ~IAudioBackend() = default;
  virtual bool Initialize(const Episode& episode) = 0;
  virtual AudioQueueResult Queue(const TimelineEvent& event) = 0;
  virtual void Shutdown() = 0;
  [[nodiscard]] virtual std::string Name() const = 0;
};

struct MockPresentation {
  Nanoseconds master_pts_ns{};
  std::optional<std::uint64_t> frame_id;
  std::vector<std::string> visual_event_ids;
  std::vector<std::string> tracked_anchor_ids;
  std::vector<std::string> tracked_anchor_labels;
  std::vector<std::optional<bool>> tracked_anchor_inside_active_bbox;
};

class MockRendererBackend final : public IRendererBackend {
 public:
  bool Initialize(const Episode& episode) override;
  RenderResult Present(const RenderModel& model) override;
  void Shutdown() override { initialized_ = false; }
  [[nodiscard]] std::string Name() const override { return "mock"; }
  [[nodiscard]] const std::vector<MockPresentation>& presentations() const { return presentations_; }

 private:
  bool initialized_{false};
  std::vector<MockPresentation> presentations_;
};

class MockAudioBackend final : public IAudioBackend {
 public:
  bool Initialize(const Episode& episode) override;
  AudioQueueResult Queue(const TimelineEvent& event) override;
  void Shutdown() override;
  [[nodiscard]] std::string Name() const override { return "mock_audio"; }
  [[nodiscard]] const std::vector<std::string>& queued_event_ids() const { return queued_event_ids_; }

 private:
  std::filesystem::path episode_root_;
  std::set<std::string> queued_;
  std::vector<std::string> queued_event_ids_;
  bool initialized_{false};
};

struct AudioDispatch {
  const TimelineEvent* event{};
  AudioQueueResult result;
};

class MultimodalEventDispatcher {
 public:
  MultimodalEventDispatcher(IRendererBackend& renderer, IAudioBackend& audio)
      : renderer_(renderer), audio_(audio) {}

  std::vector<AudioDispatch> DispatchActivated(const std::vector<const TimelineEvent*>& events);
  RenderResult Present(const VideoFrame& frame, Nanoseconds master_pts_ns,
                       const std::vector<const TimelineEvent*>& active_events);
  [[nodiscard]] std::size_t dispatch_count(InputType type) const;
  static bool IsVisual(const TimelineEvent& event);
  static bool IsAudible(const TimelineEvent& event);

 private:
  static std::size_t TypeIndex(InputType type);

  IRendererBackend& renderer_;
  IAudioBackend& audio_;
  std::array<std::size_t, 6> counts_{};
};

}  // namespace mmd
