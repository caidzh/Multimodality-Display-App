#include "mmd/application.hpp"

#include "mmd/backends.hpp"
#include "mmd/bounded_queue.hpp"
#include "mmd/episode.hpp"
#include "mmd/ffmpeg_video.hpp"
#include "mmd/frame_synchronizer.hpp"
#include "mmd/trace.hpp"
#include "mmd/tracking.hpp"
#include "mmd/video_decoder.hpp"
#include "mmd/video_source.hpp"

#if MMD_ENABLE_VULKAN
#include "mmd/vulkan_renderer.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace mmd {

std::optional<RendererBackendKind> RendererBackendFromString(std::string_view value) {
  if (value == "mock") return RendererBackendKind::Mock;
  if (value == "vulkan") return RendererBackendKind::Vulkan;
  return std::nullopt;
}

bool VulkanRendererCompiled() noexcept {
#if MMD_ENABLE_VULKAN
  return true;
#else
  return false;
#endif
}

void RequireRendererBackend(RendererBackendKind backend) {
  if (backend == RendererBackendKind::Vulkan && !VulkanRendererCompiled()) {
    throw std::runtime_error(
        "Vulkan backend requested, but this executable was built with "
        "ENABLE_VULKAN=OFF; reconfigure with -DENABLE_VULKAN=ON");
  }
}

ReplayWindow ResolveReplayWindow(Nanoseconds episode_duration_ns, Nanoseconds start_ns,
                                 std::optional<Nanoseconds> duration_ns) {
  if (episode_duration_ns <= 0) {
    throw std::invalid_argument("episode duration must be positive");
  }
  if (start_ns < 0 || start_ns >= episode_duration_ns) {
    throw std::out_of_range("replay start is outside the episode");
  }
  if (duration_ns && *duration_ns <= 0) {
    throw std::invalid_argument("replay duration must be positive");
  }

  Nanoseconds end_ns = episode_duration_ns;
  if (duration_ns && *duration_ns < episode_duration_ns - start_ns) {
    end_ns = start_ns + *duration_ns;
  }
  return ReplayWindow{start_ns, end_ns};
}

namespace {

Nanoseconds SaturatingAdd(Nanoseconds value, Nanoseconds delta) {
  if (delta > 0 && value > std::numeric_limits<Nanoseconds>::max() - delta) {
    return std::numeric_limits<Nanoseconds>::max();
  }
  if (delta < 0 && value < std::numeric_limits<Nanoseconds>::min() - delta) {
    return std::numeric_limits<Nanoseconds>::min();
  }
  return value + delta;
}

char AsciiLower(char value) {
  return value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A')) : value;
}

bool AsciiCaseInsensitiveEquals(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) return false;
  for (std::size_t i = 0; i < left.size(); ++i) {
    if (AsciiLower(left[i]) != AsciiLower(right[i])) return false;
  }
  return true;
}

}  // namespace

ReplayControlUpdate ApplyReplayControl(ReplayControlState& state,
                                       const ReplayControlEvent& event,
                                       Nanoseconds current_pts_ns,
                                       ReplayWindow window,
                                       Nanoseconds frame_step_ns) {
  if (window.begin_ns < 0 || window.end_ns <= window.begin_ns) {
    throw std::invalid_argument("replay control window is invalid");
  }
  if (frame_step_ns <= 0) {
    throw std::invalid_argument("replay frame step must be positive");
  }

  ReplayControlUpdate update;
  const Nanoseconds maximum_target = window.end_ns - 1;
  const Nanoseconds clamped_current =
      std::clamp(current_pts_ns, window.begin_ns, maximum_target);
  const auto request_seek = [&](Nanoseconds delta) {
    update.seek_target_ns = std::clamp(SaturatingAdd(clamped_current, delta),
                                       window.begin_ns, maximum_target);
  };

  switch (event.action) {
    case ReplayControlAction::TogglePause:
      state.paused = !state.paused;
      update.pause_changed = true;
      update.redraw_requested = true;
      break;
    case ReplayControlAction::SeekRelative:
      request_seek(event.delta_ns);
      break;
    case ReplayControlAction::StepForward:
      if (state.paused) request_seek(frame_step_ns);
      break;
    case ReplayControlAction::ToggleGeometry:
      state.show_annotation_geometry = !state.show_annotation_geometry;
      update.redraw_requested = true;
      break;
    case ReplayControlAction::ToggleLabels:
      state.show_annotation_labels = !state.show_annotation_labels;
      update.redraw_requested = true;
      break;
    case ReplayControlAction::RequestClose:
      state.close_requested = true;
      break;
  }
  return update;
}

bool MatchesAnnotationLabelFilter(const TimelineEvent& event,
                                  const std::vector<std::string>& labels) {
  if (event.type != InputType::Annotation || labels.empty()) return true;
  const auto& annotation = std::get<AnnotationPayload>(event.payload);
  return std::any_of(labels.begin(), labels.end(), [&](const std::string& label) {
    return AsciiCaseInsensitiveEquals(annotation.label, label);
  });
}

std::uint64_t ReplayGenerationGate::BeginNext() {
  if (current_generation_ == std::numeric_limits<std::uint64_t>::max()) {
    throw std::overflow_error("replay generation counter exhausted");
  }
  return ++current_generation_;
}

std::size_t CalculateModeledPacketCount(Nanoseconds duration_ns, double frame_rate) {
  if (duration_ns <= 0 || !std::isfinite(frame_rate) || frame_rate <= 0.0) {
    throw std::invalid_argument(
        "modeled compressed-video duration and frame rate must be positive and finite");
  }

  const long double estimated_count =
      static_cast<long double>(duration_ns) * static_cast<long double>(frame_rate) /
      1'000'000'000.0L;
  const long double rounded_count = std::round(estimated_count);
  if (!std::isfinite(rounded_count)) {
    throw std::overflow_error("modeled compressed-video packet count is not representable");
  }
  if (rounded_count < 1.0L) return 1U;

  const long double maximum_count =
      static_cast<long double>(std::numeric_limits<std::size_t>::max());
  if (rounded_count >= maximum_count) {
    if constexpr (std::numeric_limits<long double>::digits >=
                  std::numeric_limits<std::size_t>::digits) {
      if (rounded_count == maximum_count) {
        return std::numeric_limits<std::size_t>::max();
      }
    }
    throw std::overflow_error("modeled compressed-video packet count is not representable");
  }
  return static_cast<std::size_t>(rounded_count);
}

namespace {

VideoSourceConfig MakeSourceConfig(const Episode& episode) {
  const auto& video = episode.manifest.primary_video;
  VideoSourceConfig config;
  config.path = EpisodeLoader::ResolveAsset(episode.root, video.path);
  config.container = video.container;
  config.codec = video.codec;
  config.width = video.width;
  config.height = video.height;
  config.frame_rate = video.frame_rate;
  config.start_pts_ns = video.start_pts_ns;
  config.duration_ns = video.duration_ns;
  if (!(video.container == "y4m" || video.codec == "rawvideo" || video.path.extension() == ".y4m")) {
    config.modeled_packet_count =
        CalculateModeledPacketCount(video.duration_ns, video.frame_rate);
  }
  return config;
}

std::vector<std::filesystem::path> EpisodeInputPaths(const Episode& episode) {
  std::vector<std::filesystem::path> paths{
      episode.root / "manifest.json",
      EpisodeLoader::ResolveAsset(episode.root, episode.manifest.timeline_path),
      EpisodeLoader::ResolveAsset(episode.root, episode.manifest.primary_video.path)};
  paths.reserve(paths.size() + episode.events.size());

  for (const auto& event : episode.events) {
    std::optional<std::filesystem::path> relative_path;
    switch (event.type) {
      case InputType::PrimaryVideo:
        relative_path = std::get<PrimaryVideoPayload>(event.payload).asset_path;
        break;
      case InputType::Annotation:
        relative_path = std::get<AnnotationPayload>(event.payload).mask_path;
        break;
      case InputType::Image:
        relative_path = std::get<ImagePayload>(event.payload).path;
        break;
      case InputType::PromptVideo:
        relative_path = std::get<PromptVideoPayload>(event.payload).path;
        break;
      case InputType::Audio:
        relative_path = std::get<AudioPayload>(event.payload).path;
        break;
      case InputType::Text:
        break;
    }
    if (relative_path) {
      paths.push_back(EpisodeLoader::ResolveAsset(episode.root, *relative_path));
    }
  }
  return paths;
}

void RejectTracePathAliasingEpisodeInput(const std::filesystem::path& trace_path,
                                         const Episode& episode) {
  if (trace_path.empty()) return;

  std::error_code error;
  const bool trace_exists = std::filesystem::exists(trace_path, error);
  if (error) {
    throw std::runtime_error("cannot inspect trace output path: " + trace_path.string());
  }
  if (!trace_exists) return;

  for (const auto& input_path : EpisodeInputPaths(episode)) {
    error.clear();
    if (std::filesystem::equivalent(trace_path, input_path, error)) {
      throw std::invalid_argument("trace output aliases episode input file: " +
                                  input_path.string());
    }
    if (error) {
      throw std::runtime_error("cannot compare trace output with episode input file: " +
                               input_path.string());
    }
  }
}

VideoStreamInfo MakeStreamInfo(const PrimaryVideoMetadata& video) {
  return VideoStreamInfo{video.container, video.codec, video.width, video.height, video.frame_rate};
}

std::size_t TypeIndex(InputType type) {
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

bool IsCpuReadyAtParse(const TimelineEvent& event) {
  if (event.type == InputType::Text) return true;
  if (event.type != InputType::Annotation) return false;
  const auto& annotation = std::get<AnnotationPayload>(event.payload);
  // Every geometry-only annotation is fully CPU-ready once episode parsing
  // completes. Masks still require an asset decoder that this revision does
  // not provide.
  return annotation.primitive != AnnotationPrimitive::Mask && !annotation.mask_path;
}

std::unique_ptr<IRendererBackend> MakeRenderer(RendererBackendKind backend) {
  RequireRendererBackend(backend);
  switch (backend) {
    case RendererBackendKind::Mock:
      return std::make_unique<MockRendererBackend>();
    case RendererBackendKind::Vulkan:
#if MMD_ENABLE_VULKAN
      return std::make_unique<VulkanRendererBackend>();
#else
      break;
#endif
  }
  throw std::logic_error("unhandled renderer backend");
}

}  // namespace

RunSummary ReplayApplication::Run(const ApplicationConfig& config) const {
  if (config.packet_queue_capacity == 0U || config.frame_queue_capacity == 0U) {
    throw std::invalid_argument("queue capacities must be positive");
  }
  RequireRendererBackend(config.renderer_backend);
  const Episode episode = EpisodeLoader().Load(config.episode_path);
  const ReplayWindow replay_window =
      ResolveReplayWindow(episode.manifest.primary_video.duration_ns,
                          config.start_pts_ns, config.duration_ns);
  RejectTracePathAliasingEpisodeInput(config.trace_path, episode);
  const VideoSourceConfig source_config = MakeSourceConfig(episode);
  const bool raw_y4m = source_config.container == "y4m" ||
                       source_config.codec == "rawvideo" ||
                       source_config.path.extension() == ".y4m";
  const bool use_ffmpeg = !raw_y4m && FfmpegVideoSupportCompiled();
  FileVideoSource file_source;
  FfmpegPacketSource ffmpeg_source;
  std::unique_ptr<IVideoDecoder> decoder;
  FfmpegVideoDecoder ffmpeg_decoder;
  std::string decoder_name;

  if (use_ffmpeg) {
    FfmpegVideoSourceConfig ffmpeg_config;
    ffmpeg_config.path = source_config.path;
    ffmpeg_config.expected_width = source_config.width;
    ffmpeg_config.expected_height = source_config.height;
    ffmpeg_config.timeline_start_ns = source_config.start_pts_ns;
    ffmpeg_config.duration_ns = source_config.duration_ns;
    ffmpeg_config.max_frame_pixels = source_config.max_frame_pixels;
    if (!ffmpeg_source.Open(ffmpeg_config)) {
      throw std::runtime_error("failed to open primary video through FFmpeg: " +
                               ffmpeg_source.LastError());
    }
    if (!ffmpeg_decoder.Open(ffmpeg_source)) {
      throw std::runtime_error("failed to open FFmpeg primary video decoder: " +
                               ffmpeg_decoder.LastError());
    }
    decoder_name = "ffmpeg_rgba";
  } else {
    if (!raw_y4m &&
        (!config.allow_model_decoder ||
         config.renderer_backend == RendererBackendKind::Vulkan)) {
      throw std::runtime_error(
          "the selected renderer requires genuine decoded RGBA pixels, but the primary "
          "video is compressed and FFmpeg video support was not compiled; rebuild with "
          "-DENABLE_FFMPEG_DECODER=ON");
    }
    if (!file_source.Open(source_config)) {
      throw std::runtime_error(file_source.LastError());
    }
    if (raw_y4m) {
      decoder = std::make_unique<Y4mCpuDecoder>();
      decoder_name = "y4m_cpu_rgba";
    } else {
      decoder = std::make_unique<MockVideoDecoder>();
      decoder_name = "compressed_stage_model_no_pixels";
    }
    if (!decoder->Open(MakeStreamInfo(episode.manifest.primary_video))) {
      throw std::runtime_error(decoder->LastError());
    }
  }

  FrameSynchronizer synchronizer(config.frame_queue_capacity);
  TimelineScheduler scheduler(episode.events);
  ReplayClock replay_clock(config.replay_mode, episode.manifest.primary_video.duration_ns);
  auto renderer = MakeRenderer(config.renderer_backend);
  MockAudioBackend audio;
  if (!renderer->Initialize(episode)) {
    std::string detail;
#if MMD_ENABLE_VULKAN
    if (const auto* vulkan_renderer =
            dynamic_cast<const VulkanRendererBackend*>(renderer.get())) {
      detail = vulkan_renderer->LastError();
    }
#endif
    throw std::runtime_error("failed to initialize " + renderer->Name() + " renderer" +
                             (detail.empty() ? std::string{} : ": " + detail));
  }
  if (!audio.Initialize(episode)) {
    renderer->Shutdown();
    throw std::runtime_error("failed to initialize audio backend");
  }
  MultimodalEventDispatcher dispatcher(*renderer, audio);
  TraceLogger trace(config.trace_path);

  RunSummary summary;
  summary.episode_id = episode.manifest.episode_id;
  summary.backend = renderer->Name();
  summary.decoder = decoder_name;
  summary.decoded_pixels =
      use_ffmpeg ? ffmpeg_decoder.ProducesDecodedPixels() : decoder->ProducesDecodedPixels();

  const Nanoseconds frame_step_ns = std::max<Nanoseconds>(
      1, static_cast<Nanoseconds>(std::llround(
             1'000'000'000.0L /
             static_cast<long double>(episode.manifest.primary_video.frame_rate))));
  ReplayControlState control_state;
  control_state.show_annotation_geometry = config.show_annotation_geometry;
  control_state.show_annotation_labels = config.show_annotation_labels;

  replay_clock.Start();
  replay_clock.Seek(replay_window.begin_ns);

  std::vector<Nanoseconds> event_checkpoints;
  event_checkpoints.reserve(episode.events.size());
  for (const auto& event : episode.events) {
    if (event.source_pts_ns < replay_window.begin_ns ||
        event.source_pts_ns >= replay_window.end_ns) {
      continue;
    }
    if (event_checkpoints.empty() || event_checkpoints.back() != event.source_pts_ns) {
      event_checkpoints.push_back(event.source_pts_ns);
    }
  }

  std::vector<const TimelineEvent*> active_events;
  std::optional<VideoFrame> current_frame;
  Nanoseconds current_pts_ns = replay_window.begin_ns;
  std::optional<Nanoseconds> pending_seek_ns;
  bool redraw_requested = false;
  bool stop_requested = false;

  auto present_update = [&](const VideoFrame& selected, Nanoseconds master_pts_ns,
                            const SchedulerUpdate& update) {
    active_events = update.active;
    const Nanoseconds selected_ns = MonotonicNowNs();
    const auto audio_dispatches = dispatcher.DispatchActivated(update.activated);

    RenderModel model;
    model.primary_frame = &selected;
    model.master_pts_ns = master_pts_ns;
    model.replay_paused = control_state.paused;
    model.show_annotation_geometry = control_state.show_annotation_geometry;
    model.show_annotation_labels = control_state.show_annotation_labels;
    model.annotation_label_filters = config.annotation_label_filters;
    if (episode.tracking_data) {
      const TrackingData& tracking = *episode.tracking_data;
      for (const ObjectTrack& track : tracking.object_tracks) {
        if (!config.annotation_label_filters.empty() &&
            std::none_of(config.annotation_label_filters.begin(),
                         config.annotation_label_filters.end(),
                         [&](const std::string& filter) {
                           return AsciiCaseInsensitiveEquals(track.label, filter);
                         })) {
          continue;
        }
        if (config.ground_truth_gated_tracking) {
          const auto sample = FindActiveGroundTruthBboxSampleForTrack(
              episode.events, track, selected.source_pts_ns);
          if (!sample) continue;
          const auto projected = ProjectTrackedAnchorAtExactKeyframe(
              tracking, track, *sample->keyframe, selected.source_pts_ns);
          if (!projected) continue;
          const auto inside = ProjectedAnchorInsideBbox(
              *projected,
              std::get<AnnotationPayload>(sample->bbox_event->payload),
              episode.manifest.primary_video.width,
              episode.manifest.primary_video.height);
          if (!inside) continue;
          model.tracked_anchors.push_back(TrackedAnchorRender{
              track.track_id, track.label, projected->video_uv[0],
              projected->video_uv[1], false, *inside});
          continue;
        }
        const std::optional<ProjectedAnchor> projected =
            ProjectTrackedAnchor(tracking, track, selected.source_pts_ns);
        if (!projected) continue;
        const bool exact_world_keyframe = std::any_of(
            track.keyframes.begin(), track.keyframes.end(),
            [&](const ObjectTrackKeyframe& keyframe) {
              return keyframe.source_pts_ns == selected.source_pts_ns &&
                     keyframe.world_position_m.has_value();
            });
        model.tracked_anchors.push_back(TrackedAnchorRender{
            track.track_id, track.label, projected->video_uv[0], projected->video_uv[1],
            !exact_world_keyframe, std::nullopt});
      }
    }
    for (const auto* event : update.active) {
      if (!MultimodalEventDispatcher::IsVisual(*event) ||
          !MatchesAnnotationLabelFilter(*event, config.annotation_label_filters)) {
        continue;
      }
      if (event->type == InputType::Annotation &&
          !control_state.show_annotation_geometry &&
          !control_state.show_annotation_labels) {
        continue;
      }
      model.visual_events.push_back(event);
    }
    const RenderResult render_result = renderer->Present(model);
    const auto event_was_rendered = [&](std::string_view event_id) {
      return std::find(render_result.rendered_event_ids.begin(),
                       render_result.rendered_event_ids.end(), event_id) !=
             render_result.rendered_event_ids.end();
    };
    std::map<std::string, AudioQueueResult, std::less<>> audio_by_event;
    for (const auto& dispatch : audio_dispatches) {
      audio_by_event.emplace(dispatch.event->event_id, dispatch.result);
      trace.RecordAudio(*dispatch.event, dispatch.result, audio.Name());
    }
    for (const auto* event : update.activated) {
      EventTraceTimes event_times;
      if (IsCpuReadyAtParse(*event)) event_times.cpu_ready_ns = event->parse_done_ns;
      if (const auto it = audio_by_event.find(event->event_id); it != audio_by_event.end()) {
        event_times.asset_decode_start_ns = it->second.decode_start_ns;
        event_times.asset_decode_done_ns = it->second.decode_done_ns;
      }
      if (MultimodalEventDispatcher::IsVisual(*event) &&
          event->end_pts_ns() > master_pts_ns && event_was_rendered(event->event_id)) {
        event_times.render_start_ns = render_result.render_start_ns;
        event_times.render_done_ns = render_result.render_done_ns;
        event_times.gpu_upload_start_ns = render_result.gpu_upload_start_ns;
        event_times.gpu_ready_ns = render_result.gpu_ready_ns;
        event_times.xr_submit_ns = render_result.xr_submit_ns;
        event_times.runtime_or_present_ns = render_result.runtime_or_present_ns;
      }
      trace.RecordEvent(*event, event_times, renderer->Name());
    }
    trace.RecordFrame(selected, master_pts_ns, selected_ns, render_result, renderer->Name());
    if (render_result.presented) ++summary.frames_presented;
    summary.tracking_anchors_rendered += static_cast<std::size_t>(std::count_if(
        render_result.rendered_event_ids.begin(), render_result.rendered_event_ids.end(),
        [](const std::string& id) { return id.starts_with("tracking:"); }));
    summary.tracking_anchors_inside_bbox +=
        render_result.tracked_anchors_inside_bbox;
    summary.tracking_anchors_outside_bbox +=
        render_result.tracked_anchors_outside_bbox;
    summary.active_events_at_end = update.active.size();
    return (config.max_presented_frames == 0U || !render_result.presented ||
            summary.frames_presented < config.max_presented_frames) &&
           !renderer->ShouldClose();
  };

  std::mutex worker_error_mutex;
  std::exception_ptr worker_error;
  std::atomic_size_t packets_read{};
  std::atomic_size_t frames_decoded{};
  struct GenerationVideoFrame {
    std::uint64_t generation{};
    VideoFrame frame;
  };
  ReplayGenerationGate generation_gate;
  std::unique_ptr<BoundedQueue<EncodedVideoPacket>> packet_queue;
  std::unique_ptr<BoundedQueue<FfmpegPacket>> ffmpeg_packet_queue;
  std::unique_ptr<BoundedQueue<GenerationVideoFrame>> frame_queue;
  std::thread source_worker;
  std::thread decoder_worker;

  auto stop_generation = [&] {
    if (packet_queue) packet_queue->Close();
    if (ffmpeg_packet_queue) ffmpeg_packet_queue->Close();
    if (frame_queue) frame_queue->Close();
    if (source_worker.joinable()) source_worker.join();
    if (decoder_worker.joinable()) decoder_worker.join();
  };

  auto rethrow_worker_error = [&] {
    std::exception_ptr captured;
    {
      std::lock_guard lock(worker_error_mutex);
      captured = worker_error;
    }
    if (captured) std::rethrow_exception(captured);
  };

  auto start_generation = [&](Nanoseconds target_pts_ns) {
    stop_generation();
    rethrow_worker_error();
    packet_queue.reset();
    ffmpeg_packet_queue.reset();
    frame_queue.reset();

    if (use_ffmpeg) {
      if (!ffmpeg_source.Seek(target_pts_ns)) {
        throw std::runtime_error("FFmpeg primary video seek failed: " +
                                 ffmpeg_source.LastError());
      }
      if (!ffmpeg_decoder.ResetAfterSeek()) {
        throw std::runtime_error("FFmpeg decoder seek reset failed: " +
                                 ffmpeg_decoder.LastError());
      }
    } else {
      if (!file_source.Seek(target_pts_ns)) {
        throw std::runtime_error("primary video seek failed: " + file_source.LastError());
      }
      decoder->Close();
      if (!decoder->Open(MakeStreamInfo(episode.manifest.primary_video))) {
        throw std::runtime_error("primary video decoder reset failed: " +
                                 decoder->LastError());
      }
    }
    synchronizer.Reset();

    const std::uint64_t generation = generation_gate.BeginNext();
    frame_queue =
        std::make_unique<BoundedQueue<GenerationVideoFrame>>(config.frame_queue_capacity);
    auto* frames = frame_queue.get();
    {
      std::lock_guard lock(worker_error_mutex);
      worker_error = nullptr;
    }

    if (use_ffmpeg) {
      ffmpeg_packet_queue =
          std::make_unique<BoundedQueue<FfmpegPacket>>(config.packet_queue_capacity);
      auto* packets = ffmpeg_packet_queue.get();
      const auto capture_worker_error = [&, packets, frames](std::exception_ptr error) {
        {
          std::lock_guard lock(worker_error_mutex);
          if (!worker_error) worker_error = std::move(error);
        }
        packets->Close();
        frames->Close();
      };
      try {
        source_worker = std::thread([&, packets, capture_worker_error] {
          try {
            while (auto packet = ffmpeg_source.ReadPacket()) {
              ++packets_read;
              if (!packets->Push(std::move(*packet))) return;
            }
            if (!ffmpeg_source.LastError().empty()) {
              throw std::runtime_error(ffmpeg_source.LastError());
            }
            if (!ffmpeg_source.EndOfStream()) {
              throw std::runtime_error("FFmpeg packet source stopped before end of stream");
            }
            packets->Close();
          } catch (...) {
            capture_worker_error(std::current_exception());
          }
        });

        decoder_worker = std::thread(
            [&, packets, frames, generation, capture_worker_error] {
              try {
                while (auto packet = packets->Pop()) {
                  auto decoded = ffmpeg_decoder.Decode(std::move(*packet));
                  if (!decoded) {
                    throw std::runtime_error("FFmpeg primary video decode failed: " +
                                             ffmpeg_decoder.LastError());
                  }
                  for (auto& frame : *decoded) {
                    frame.frame_queue_enter_ns = MonotonicNowNs();
                    ++frames_decoded;
                    if (!frames->Push(
                            GenerationVideoFrame{generation, std::move(frame)})) {
                      return;
                    }
                  }
                }
                for (;;) {
                  auto flushed = ffmpeg_decoder.Flush();
                  if (!flushed) {
                    if (!ffmpeg_decoder.LastError().empty()) {
                      throw std::runtime_error("FFmpeg primary video flush failed: " +
                                               ffmpeg_decoder.LastError());
                    }
                    break;
                  }
                  for (auto& frame : *flushed) {
                    frame.frame_queue_enter_ns = MonotonicNowNs();
                    ++frames_decoded;
                    if (!frames->Push(
                            GenerationVideoFrame{generation, std::move(frame)})) {
                      return;
                    }
                  }
                }
                frames->Close();
              } catch (...) {
                capture_worker_error(std::current_exception());
              }
            });
      } catch (...) {
        packets->Close();
        frames->Close();
        stop_generation();
        throw;
      }
      return;
    }

    packet_queue =
        std::make_unique<BoundedQueue<EncodedVideoPacket>>(config.packet_queue_capacity);
    auto* packets = packet_queue.get();
    const auto capture_worker_error = [&, packets, frames](std::exception_ptr error) {
      {
        std::lock_guard lock(worker_error_mutex);
        if (!worker_error) worker_error = std::move(error);
      }
      packets->Close();
      frames->Close();
    };

    try {
      source_worker = std::thread([&, packets, capture_worker_error] {
        try {
          while (auto packet = file_source.ReadPacket()) {
            ++packets_read;
            if (!packets->Push(std::move(*packet))) return;
          }
          if (!file_source.LastError().empty()) {
            throw std::runtime_error(file_source.LastError());
          }
          packets->Close();
        } catch (...) {
          capture_worker_error(std::current_exception());
        }
      });

      decoder_worker = std::thread(
          [&, packets, frames, generation, capture_worker_error] {
            try {
              while (auto packet = packets->Pop()) {
                auto decoded = decoder->Decode(std::move(*packet));
                if (!decoded) {
                  throw std::runtime_error("primary video decode failed: " +
                                           decoder->LastError());
                }
                for (auto& frame : *decoded) {
                  frame.frame_queue_enter_ns = MonotonicNowNs();
                  ++frames_decoded;
                  if (!frames->Push(
                          GenerationVideoFrame{generation, std::move(frame)})) {
                    return;
                  }
                }
              }
              for (;;) {
                auto flushed = decoder->Flush();
                if (!flushed) {
                  if (!decoder->LastError().empty()) {
                    throw std::runtime_error("primary video flush failed: " +
                                             decoder->LastError());
                  }
                  break;
                }
                for (auto& frame : *flushed) {
                  frame.frame_queue_enter_ns = MonotonicNowNs();
                  ++frames_decoded;
                  if (!frames->Push(
                          GenerationVideoFrame{generation, std::move(frame)})) {
                    return;
                  }
                }
              }
              frames->Close();
            } catch (...) {
              capture_worker_error(std::current_exception());
            }
          });
    } catch (...) {
      packets->Close();
      frames->Close();
      stop_generation();
      throw;
    }
  };

  auto poll_controls = [&] {
    for (const auto& event : renderer->PollControls()) {
      const Nanoseconds base_pts = pending_seek_ns.value_or(current_pts_ns);
      const ReplayControlUpdate update =
          ApplyReplayControl(control_state, event, base_pts, replay_window, frame_step_ns);
      if (update.pause_changed) {
        const Nanoseconds now_ns = MonotonicNowNs();
        if (control_state.paused) {
          replay_clock.Pause(now_ns);
          scheduler.Pause();
        } else {
          replay_clock.Resume(now_ns);
          scheduler.Resume();
        }
      }
      if (update.seek_target_ns) pending_seek_ns = *update.seek_target_ns;
      redraw_requested = redraw_requested || update.redraw_requested;
    }
    if (pending_seek_ns && *pending_seek_ns == current_pts_ns) pending_seek_ns.reset();
    if (renderer->ShouldClose()) control_state.close_requested = true;
  };

  auto service_redraw = [&] {
    if (!redraw_requested) return true;
    redraw_requested = false;
    if (!current_frame) return true;
    SchedulerUpdate update;
    update.master_pts_ns = current_pts_ns;
    update.active = active_events;
    return present_update(*current_frame, current_pts_ns, update);
  };

  enum class LoopAction { Ready, Restart, Stop, Complete };
  auto pace_to_checkpoint = [&](Nanoseconds checkpoint_ns) {
    for (;;) {
      poll_controls();
      if (control_state.close_requested) return LoopAction::Stop;
      if (pending_seek_ns) return LoopAction::Restart;
      if (!service_redraw()) return LoopAction::Stop;
      if (control_state.paused) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }

      if (config.replay_mode == ReplayMode::Deterministic) {
        replay_clock.AdvanceDeterministic(checkpoint_ns);
        return LoopAction::Ready;
      }
      const Nanoseconds now_ns = MonotonicNowNs();
      const Nanoseconds current_clock_pts = replay_clock.CurrentPts(now_ns);
      if (current_clock_pts >= checkpoint_ns) return LoopAction::Ready;
      const Nanoseconds remaining =
          std::min<Nanoseconds>(checkpoint_ns - current_clock_pts, 5'000'000);
      std::this_thread::sleep_for(std::chrono::nanoseconds(remaining));
    }
  };

  auto process_selected = [&](VideoFrame selected, Nanoseconds master_pts_ns,
                              bool seek_update, bool pace_first) {
    if (pace_first) {
      const LoopAction action = pace_to_checkpoint(master_pts_ns);
      if (action != LoopAction::Ready) return action;
    }
    const SchedulerUpdate update =
        seek_update ? scheduler.Seek(master_pts_ns) : scheduler.Update(master_pts_ns);
    if (!present_update(selected, master_pts_ns, update)) return LoopAction::Stop;
    current_frame = std::move(selected);
    current_pts_ns = master_pts_ns;
    return LoopAction::Ready;
  };

  std::size_t next_event_checkpoint = 0;
  auto reset_event_cursor = [&](Nanoseconds target_pts_ns) {
    next_event_checkpoint = static_cast<std::size_t>(
        std::upper_bound(event_checkpoints.begin(), event_checkpoints.end(), target_pts_ns) -
        event_checkpoints.begin());
  };

  auto finish_replay = [&] {
    while (next_event_checkpoint < event_checkpoints.size()) {
      const Nanoseconds checkpoint = event_checkpoints[next_event_checkpoint++];
      auto selected = synchronizer.Select(checkpoint);
      if (!selected) {
        throw std::runtime_error("no primary frame is available at a tail event checkpoint");
      }
      const LoopAction action =
          process_selected(std::move(*selected), checkpoint, false, true);
      if (action != LoopAction::Ready) return action;
    }

    const LoopAction pace_action = pace_to_checkpoint(replay_window.end_ns);
    if (pace_action != LoopAction::Ready) return pace_action;
    const auto terminal = scheduler.Update(replay_window.end_ns);
    summary.active_events_at_end = static_cast<std::size_t>(std::count_if(
        terminal.active.begin(), terminal.active.end(), [&](const TimelineEvent* event) {
          return event->source_pts_ns < replay_window.end_ns &&
                 event->end_pts_ns() > replay_window.end_ns;
        }));
    summary.completed = true;
    return LoopAction::Complete;
  };

  Nanoseconds generation_target_ns = replay_window.begin_ns;
  bool bootstrap_pending = true;
  std::optional<VideoFrame> last_preroll_frame;

  auto restart_at = [&](Nanoseconds target_pts_ns) {
    start_generation(target_pts_ns);
    replay_clock.Seek(target_pts_ns);
    generation_target_ns = target_pts_ns;
    current_pts_ns = target_pts_ns;
    current_frame.reset();
    active_events.clear();
    bootstrap_pending = true;
    last_preroll_frame.reset();
    reset_event_cursor(target_pts_ns);
  };

  auto bootstrap_with = [&](VideoFrame frame) {
    const Nanoseconds frame_pts_ns = frame.source_pts_ns;
    synchronizer.Push(std::move(frame));
    const Nanoseconds future_tolerance =
        frame_pts_ns > generation_target_ns ? frame_pts_ns - generation_target_ns : 0;
    auto selected = synchronizer.Select(generation_target_ns, future_tolerance);
    if (!selected) {
      throw std::runtime_error("no primary frame is available at the seek target");
    }
    // Decoder warm-up must not consume replay time. Establish the realtime
    // anchor when the first generation-valid frame is actually ready.
    replay_clock.Seek(generation_target_ns);
    const LoopAction action = process_selected(std::move(*selected), generation_target_ns,
                                               true, false);
    if (action == LoopAction::Ready) {
      bootstrap_pending = false;
      last_preroll_frame.reset();
    }
    return action;
  };

  auto clean_up = [&] {
    stop_generation();
    file_source.Close();
    ffmpeg_source.Close();
    if (decoder) decoder->Close();
    ffmpeg_decoder.Close();
    audio.Shutdown();
    renderer->Shutdown();
  };

  try {
    restart_at(replay_window.begin_ns);
    while (!stop_requested) {
      poll_controls();
      if (control_state.close_requested) break;
      if (pending_seek_ns) {
        const Nanoseconds target_pts_ns = *pending_seek_ns;
        pending_seek_ns.reset();
        restart_at(target_pts_ns);
        continue;
      }
      if (!service_redraw()) break;
      // A paused seek/step still needs one decoded frame so the requested
      // playhead can be displayed. Otherwise paused replay consumes no frames.
      if (control_state.paused && !bootstrap_pending) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }

      auto queued_frame = frame_queue->TryPop();
      if (!queued_frame) {
        if (!frame_queue->closed()) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
          continue;
        }

        stop_generation();
        rethrow_worker_error();
        if (bootstrap_pending) {
          if (!last_preroll_frame) {
            throw std::runtime_error("primary video produced no decoded frame at the seek target");
          }
          const LoopAction bootstrap_action =
              bootstrap_with(std::move(*last_preroll_frame));
          if (bootstrap_action == LoopAction::Stop) break;
          if (bootstrap_action == LoopAction::Restart) continue;
        }
        const LoopAction finish_action = finish_replay();
        if (finish_action == LoopAction::Restart) continue;
        if (finish_action == LoopAction::Stop || finish_action == LoopAction::Complete) break;
        continue;
      }

      if (!generation_gate.Accepts(queued_frame->generation)) continue;
      VideoFrame generation_frame = std::move(queued_frame->frame);
      const Nanoseconds frame_pts_ns = generation_frame.source_pts_ns;
      if (bootstrap_pending) {
        // A keyframe seek can decode an arbitrary amount of pre-roll. It stays
        // generation-local and is discarded from normal presentation. Keeping
        // only the final sample permits the usual last-frame hold when a seek
        // lands after the final display PTS but before the media-duration edge.
        if (frame_pts_ns < generation_target_ns) {
          last_preroll_frame = std::move(generation_frame);
          continue;
        }
        const LoopAction bootstrap_action = bootstrap_with(std::move(generation_frame));
        if (bootstrap_action == LoopAction::Stop) break;
        if (bootstrap_action == LoopAction::Restart) continue;
        continue;
      }

      if (frame_pts_ns <= current_pts_ns) continue;
      if (frame_pts_ns >= replay_window.end_ns) {
        stop_generation();
        rethrow_worker_error();
        const LoopAction finish_action = finish_replay();
        if (finish_action == LoopAction::Restart) continue;
        if (finish_action == LoopAction::Stop || finish_action == LoopAction::Complete) break;
        continue;
      }

      synchronizer.Push(std::move(generation_frame));
      bool restart_requested = false;
      while (next_event_checkpoint < event_checkpoints.size() &&
             event_checkpoints[next_event_checkpoint] < frame_pts_ns) {
        const Nanoseconds checkpoint = event_checkpoints[next_event_checkpoint++];
        auto selected = synchronizer.Select(checkpoint);
        if (!selected) {
          throw std::runtime_error("no primary frame is available at an event checkpoint");
        }
        const LoopAction action =
            process_selected(std::move(*selected), checkpoint, false, true);
        if (action == LoopAction::Stop) {
          stop_requested = true;
          break;
        }
        if (action == LoopAction::Restart) {
          restart_requested = true;
          break;
        }
      }
      if (stop_requested) break;
      if (restart_requested) continue;

      auto selected = synchronizer.Select(frame_pts_ns);
      if (!selected) {
        throw std::runtime_error(
            "frame synchronizer did not select the current primary frame");
      }
      const LoopAction action =
          process_selected(std::move(*selected), frame_pts_ns, false, true);
      if (action == LoopAction::Stop) break;
      if (action == LoopAction::Restart) continue;
      while (next_event_checkpoint < event_checkpoints.size() &&
             event_checkpoints[next_event_checkpoint] <= frame_pts_ns) {
        ++next_event_checkpoint;
      }
    }
  } catch (...) {
    clean_up();
    throw;
  }

  stop_generation();
  {
    std::lock_guard lock(worker_error_mutex);
    if (worker_error) {
      const auto captured = worker_error;
      clean_up();
      std::rethrow_exception(captured);
    }
  }
  summary.packets_read = packets_read.load();
  summary.frames_decoded = frames_decoded.load();

  file_source.Close();
  ffmpeg_source.Close();
  if (decoder) decoder->Close();
  ffmpeg_decoder.Close();
  audio.Shutdown();
  renderer->Shutdown();
  std::string renderer_shutdown_error;
#if MMD_ENABLE_VULKAN
  if (const auto* vulkan_renderer =
          dynamic_cast<const VulkanRendererBackend*>(renderer.get());
      vulkan_renderer != nullptr && !vulkan_renderer->LastError().empty()) {
    renderer_shutdown_error =
        "Vulkan renderer shutdown failed: " + vulkan_renderer->LastError();
  }
#endif
  trace.Flush();
  summary.trace_records = trace.records_written();
  for (InputType type : {InputType::PrimaryVideo, InputType::Annotation, InputType::Text,
                         InputType::Image, InputType::PromptVideo, InputType::Audio}) {
    summary.dispatched_by_type[TypeIndex(type)] = dispatcher.dispatch_count(type);
  }
  if (!renderer_shutdown_error.empty()) {
    throw std::runtime_error(renderer_shutdown_error);
  }
  return summary;
}

}  // namespace mmd
