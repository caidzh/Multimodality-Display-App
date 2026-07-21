#include "mmd/application.hpp"

#include "mmd/backends.hpp"
#include "mmd/bounded_queue.hpp"
#include "mmd/episode.hpp"
#include "mmd/frame_synchronizer.hpp"
#include "mmd/trace.hpp"
#include "mmd/video_decoder.hpp"
#include "mmd/video_source.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace mmd {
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
    const Nanoseconds frame_duration = SecondsToNanoseconds(1.0 / video.frame_rate);
    const Nanoseconds frame_count = video.duration_ns / frame_duration +
                                    (video.duration_ns % frame_duration == 0 ? 0 : 1);
    config.modeled_packet_count = static_cast<std::size_t>(frame_count);
  }
  return config;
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
  return !annotation.mask_path &&
         (annotation.primitive == AnnotationPrimitive::Bbox ||
          annotation.primitive == AnnotationPrimitive::Point);
}

void PaceToCheckpoint(ReplayClock& replay_clock, ReplayMode mode,
                      Nanoseconds realtime_start_ns, Nanoseconds checkpoint_ns) {
  if (mode == ReplayMode::Realtime) {
    for (;;) {
      const Nanoseconds elapsed = MonotonicNowNs() - realtime_start_ns;
      if (elapsed >= checkpoint_ns) break;
      const auto remaining = std::min<Nanoseconds>(checkpoint_ns - elapsed, 5'000'000);
      std::this_thread::sleep_for(std::chrono::nanoseconds(remaining));
    }
  } else {
    replay_clock.AdvanceDeterministic(checkpoint_ns);
  }
}

}  // namespace

RunSummary MockApplication::Run(const ApplicationConfig& config) const {
  if (config.packet_queue_capacity == 0U || config.frame_queue_capacity == 0U) {
    throw std::invalid_argument("queue capacities must be positive");
  }
  const Episode episode = EpisodeLoader().Load(config.episode_path);
  FileVideoSource source;
  const VideoSourceConfig source_config = MakeSourceConfig(episode);
  if (!source.Open(source_config)) throw std::runtime_error(source.LastError());

  std::unique_ptr<IVideoDecoder> decoder;
  std::string decoder_name;
  const bool raw_y4m = source_config.container == "y4m" || source_config.codec == "rawvideo" ||
                       source_config.path.extension() == ".y4m";
  if (raw_y4m) {
    decoder = std::make_unique<Y4mCpuDecoder>();
    decoder_name = "y4m_cpu_rgba";
  } else {
    if (!config.allow_model_decoder) {
      throw std::runtime_error("compressed primary video requires a real decoder; this build only has the explicitly modeled non-pixel path");
    }
    decoder = std::make_unique<MockVideoDecoder>();
    decoder_name = "compressed_stage_model_no_pixels";
  }
  if (!decoder->Open(MakeStreamInfo(episode.manifest.primary_video))) {
    throw std::runtime_error(decoder->LastError());
  }

  BoundedQueue<EncodedVideoPacket> packet_queue(config.packet_queue_capacity);
  BoundedQueue<VideoFrame> frame_queue(config.frame_queue_capacity);
  FrameSynchronizer synchronizer(config.frame_queue_capacity);
  TimelineScheduler scheduler(episode.events);
  ReplayClock replay_clock(config.replay_mode, episode.manifest.primary_video.duration_ns);
  MockRendererBackend renderer;
  MockAudioBackend audio;
  if (!renderer.Initialize(episode) || !audio.Initialize(episode)) {
    throw std::runtime_error("failed to initialize mock backends");
  }
  MultimodalEventDispatcher dispatcher(renderer, audio);
  TraceLogger trace(config.trace_path);

  RunSummary summary;
  summary.episode_id = episode.manifest.episode_id;
  summary.backend = "mock";
  summary.decoder = decoder_name;
  summary.decoded_pixels = decoder->ProducesDecodedPixels();

  replay_clock.Start();
  const Nanoseconds realtime_start = MonotonicNowNs();

  std::vector<Nanoseconds> event_checkpoints;
  event_checkpoints.reserve(episode.events.size());
  for (const auto& event : episode.events) {
    if (event_checkpoints.empty() || event_checkpoints.back() != event.source_pts_ns) {
      event_checkpoints.push_back(event.source_pts_ns);
    }
  }

  auto process_checkpoint = [&](const VideoFrame& selected, Nanoseconds master_pts_ns) {
    PaceToCheckpoint(replay_clock, config.replay_mode, realtime_start, master_pts_ns);
    const Nanoseconds selected_ns = MonotonicNowNs();
    const auto update = scheduler.Update(master_pts_ns);
    const auto audio_dispatches = dispatcher.DispatchActivated(update.activated);
    const RenderResult render_result = dispatcher.Present(selected, master_pts_ns, update.active);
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
      if (MultimodalEventDispatcher::IsVisual(*event) && event->end_pts_ns() > master_pts_ns) {
        event_times.render_start_ns = render_result.render_start_ns;
        event_times.render_done_ns = render_result.render_done_ns;
        event_times.gpu_upload_start_ns = render_result.gpu_upload_start_ns;
        event_times.gpu_ready_ns = render_result.gpu_ready_ns;
        event_times.xr_submit_ns = render_result.xr_submit_ns;
      }
      trace.RecordEvent(*event, event_times, renderer.Name());
    }
    trace.RecordFrame(selected, master_pts_ns, selected_ns, render_result, renderer.Name());
    ++summary.frames_presented;
  };

  std::mutex worker_error_mutex;
  std::exception_ptr worker_error;
  std::atomic_size_t packets_read{};
  std::atomic_size_t frames_decoded{};
  auto capture_worker_error = [&](std::exception_ptr error) {
    {
      std::lock_guard lock(worker_error_mutex);
      if (!worker_error) worker_error = std::move(error);
    }
    packet_queue.Close();
    frame_queue.Close();
  };

  std::thread source_worker;
  std::thread decoder_worker;
  auto join_workers = [&] {
    if (source_worker.joinable()) source_worker.join();
    if (decoder_worker.joinable()) decoder_worker.join();
  };

  try {
    source_worker = std::thread([&] {
      try {
        while (auto packet = source.ReadPacket()) {
          ++packets_read;
          if (!packet_queue.Push(std::move(*packet))) return;
        }
        if (!source.LastError().empty()) throw std::runtime_error(source.LastError());
        packet_queue.Close();
      } catch (...) {
        capture_worker_error(std::current_exception());
      }
    });

    try {
      decoder_worker = std::thread([&] {
        try {
          while (auto packet = packet_queue.Pop()) {
            auto decoded = decoder->Decode(std::move(*packet));
            if (!decoded) {
              throw std::runtime_error("primary video decode failed: " + decoder->LastError());
            }
            decoded->frame_queue_enter_ns = MonotonicNowNs();
            ++frames_decoded;
            if (!frame_queue.Push(std::move(*decoded))) return;
          }
          for (;;) {
            auto flushed = decoder->Flush();
            if (!flushed) {
              if (!decoder->LastError().empty()) {
                throw std::runtime_error("primary video flush failed: " + decoder->LastError());
              }
              break;
            }
            flushed->frame_queue_enter_ns = MonotonicNowNs();
            ++frames_decoded;
            if (!frame_queue.Push(std::move(*flushed))) return;
          }
          frame_queue.Close();
        } catch (...) {
          capture_worker_error(std::current_exception());
        }
      });
    } catch (...) {
      packet_queue.Close();
      frame_queue.Close();
      join_workers();
      throw;
    }

    std::size_t next_event_checkpoint = 0;
    bool have_selected_frame = false;
    while (auto queued_frame = frame_queue.Pop()) {
      const Nanoseconds frame_pts = queued_frame->source_pts_ns;
      synchronizer.Push(std::move(*queued_frame));

      while (next_event_checkpoint < event_checkpoints.size() &&
             event_checkpoints[next_event_checkpoint] < frame_pts) {
        const Nanoseconds checkpoint = event_checkpoints[next_event_checkpoint++];
        const Nanoseconds future_tolerance = have_selected_frame ? 0 : frame_pts - checkpoint;
        auto checkpoint_frame = synchronizer.Select(checkpoint, future_tolerance);
        if (!checkpoint_frame) {
          throw std::runtime_error("no primary frame is available at an event checkpoint");
        }
        process_checkpoint(*checkpoint_frame, checkpoint);
        have_selected_frame = true;
      }
      auto selected = synchronizer.Select(frame_pts);
      if (!selected) throw std::runtime_error("frame synchronizer did not select the current primary frame");
      process_checkpoint(*selected, frame_pts);
      have_selected_frame = true;
      while (next_event_checkpoint < event_checkpoints.size() &&
             event_checkpoints[next_event_checkpoint] <= frame_pts) {
        ++next_event_checkpoint;
      }
    }

    join_workers();
    {
      std::lock_guard lock(worker_error_mutex);
      if (worker_error) std::rethrow_exception(worker_error);
    }
    summary.packets_read = packets_read.load();
    summary.frames_decoded = frames_decoded.load();
    if (!have_selected_frame) throw std::runtime_error("primary video produced no decoded frames");

    while (next_event_checkpoint < event_checkpoints.size() &&
           event_checkpoints[next_event_checkpoint] < episode.manifest.primary_video.duration_ns) {
      const Nanoseconds checkpoint = event_checkpoints[next_event_checkpoint++];
      auto selected = synchronizer.Select(checkpoint);
      if (!selected) throw std::runtime_error("no primary frame is available at a tail event checkpoint");
      process_checkpoint(*selected, checkpoint);
    }

    PaceToCheckpoint(replay_clock, config.replay_mode, realtime_start,
                     episode.manifest.primary_video.duration_ns);
    const auto terminal = scheduler.Update(episode.manifest.primary_video.duration_ns);
    if (!terminal.activated.empty()) {
      throw std::logic_error("timeline event checkpoint was skipped before replay completion");
    }
    summary.active_events_at_end = terminal.active.size();
  } catch (...) {
    packet_queue.Close();
    frame_queue.Close();
    join_workers();
    source.Close();
    decoder->Close();
    audio.Shutdown();
    renderer.Shutdown();
    throw;
  }

  packet_queue.Close();
  frame_queue.Close();
  join_workers();
  source.Close();
  decoder->Close();
  audio.Shutdown();
  renderer.Shutdown();
  trace.Flush();
  summary.trace_records = trace.records_written();
  for (InputType type : {InputType::PrimaryVideo, InputType::Annotation, InputType::Text,
                         InputType::Image, InputType::PromptVideo, InputType::Audio}) {
    summary.dispatched_by_type[TypeIndex(type)] = dispatcher.dispatch_count(type);
  }
  return summary;
}

}  // namespace mmd
