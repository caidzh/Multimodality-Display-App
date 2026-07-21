#pragma once

#include "mmd/types.hpp"

#include <array>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace mmd {

struct RenderModel {
  const VideoFrame* primary_frame{};
  std::vector<const TimelineEvent*> visual_events;
  Nanoseconds master_pts_ns{};
};

struct RenderResult {
  Nanoseconds render_start_ns{};
  Nanoseconds render_done_ns{};
  std::optional<Nanoseconds> gpu_upload_start_ns;
  std::optional<Nanoseconds> gpu_ready_ns;
  std::optional<Nanoseconds> xr_submit_ns;
  std::optional<Nanoseconds> runtime_or_present_ns;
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
