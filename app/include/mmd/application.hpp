#pragma once

#include "mmd/backends.hpp"
#include "mmd/scheduler.hpp"
#include "mmd/types.hpp"

#include <array>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mmd {

enum class RendererBackendKind { Mock, Vulkan };

[[nodiscard]] std::optional<RendererBackendKind> RendererBackendFromString(
    std::string_view value);
[[nodiscard]] bool VulkanRendererCompiled() noexcept;
void RequireRendererBackend(RendererBackendKind backend);

struct ReplayWindow {
  Nanoseconds begin_ns{};
  // Exclusive, matching event and primary-video duration semantics.
  Nanoseconds end_ns{};
};

struct ReplayControlState {
  bool paused{false};
  bool show_annotation_geometry{true};
  bool show_annotation_labels{true};
  bool close_requested{false};
};

struct ReplayControlUpdate {
  std::optional<Nanoseconds> seek_target_ns;
  bool redraw_requested{false};
  bool pause_changed{false};
};

// Queue payloads are tagged with the generation returned by BeginNext(). A
// consumer must reject payloads for which Accepts() is false; this makes the
// no-stale-frame invariant explicit and independently testable.
class ReplayGenerationGate {
 public:
  [[nodiscard]] std::uint64_t BeginNext();
  [[nodiscard]] bool Accepts(std::uint64_t generation) const noexcept {
    return current_generation_ != 0U && generation == current_generation_;
  }
  [[nodiscard]] std::uint64_t current() const noexcept { return current_generation_; }

 private:
  std::uint64_t current_generation_{};
};

// Pure helpers used by the CLI/replay loop and independently unit-testable.
[[nodiscard]] ReplayWindow ResolveReplayWindow(
    Nanoseconds episode_duration_ns, Nanoseconds start_ns,
    std::optional<Nanoseconds> duration_ns = std::nullopt);
[[nodiscard]] ReplayControlUpdate ApplyReplayControl(
    ReplayControlState& state, const ReplayControlEvent& event,
    Nanoseconds current_pts_ns, ReplayWindow window,
    Nanoseconds frame_step_ns);
[[nodiscard]] bool MatchesAnnotationLabelFilter(
    const TimelineEvent& event, const std::vector<std::string>& labels);

struct ApplicationConfig {
  std::filesystem::path episode_path;
  std::filesystem::path trace_path{"mmd_trace.jsonl"};
  ReplayMode replay_mode{ReplayMode::Deterministic};
  std::size_t packet_queue_capacity{4U};
  std::size_t frame_queue_capacity{4U};
  Nanoseconds start_pts_ns{};
  std::optional<Nanoseconds> duration_ns;
  std::vector<std::string> annotation_label_filters;
  bool show_annotation_geometry{true};
  bool show_annotation_labels{true};
  // Opt-in projection demo: a sidecar world anchor is eligible only while
  // the matching track_id has an active ground-truth bbox annotation. The
  // legacy endpoint-interpolating behavior remains the default.
  bool ground_truth_gated_tracking{false};
  // Zero runs the complete episode. A positive limit is useful for automated
  // graphics smoke tests and still records every frame actually presented.
  std::size_t max_presented_frames{};
  bool allow_model_decoder{true};
  RendererBackendKind renderer_backend{RendererBackendKind::Mock};
};

struct RunSummary {
  std::string episode_id;
  std::string backend;
  std::string decoder;
  bool decoded_pixels{};
  bool completed{};
  std::size_t packets_read{};
  std::size_t frames_decoded{};
  std::size_t frames_presented{};
  // Total projected tracking-anchor representations actually included in
  // submitted frames. The same live track may contribute on multiple frames.
  std::size_t tracking_anchors_rendered{};
  // Ground-truth-gated anchors classified against their active bbox. Legacy
  // projected anchors are intentionally absent from both counters.
  std::size_t tracking_anchors_inside_bbox{};
  std::size_t tracking_anchors_outside_bbox{};
  std::size_t active_events_at_end{};
  std::size_t trace_records{};
  std::array<std::size_t, 6> dispatched_by_type{};
};

// A complete compressed track should contain the whole frame nearest to its
// (integer-nanosecond) duration. This avoids creating a trailing packet solely
// because an exact media duration was rounded up when written to the manifest.
[[nodiscard]] std::size_t CalculateModeledPacketCount(Nanoseconds duration_ns,
                                                      double frame_rate);

class ReplayApplication {
 public:
  RunSummary Run(const ApplicationConfig& config) const;
};

// Source compatibility for callers that use the original class name. The
// default ApplicationConfig still selects the mock renderer.
using MockApplication = ReplayApplication;

}  // namespace mmd
