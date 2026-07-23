#include "mmd/application.hpp"
#include "mmd/episode.hpp"
#include "mmd/json.hpp"
#include "mmd/openxr_backend.hpp"

#include <charconv>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

void PrintUsage(std::ostream& output) {
  output << "Usage: multimodality_display_app --episode PATH [options]\n"
            "  --backend mock|vulkan|openxr       Backend (default: mock)\n"
            "  --replay deterministic|realtime    Replay pacing (default: deterministic)\n"
            "  --trace PATH                        JSONL trace (default: mmd_trace.jsonl)\n"
            "  --packet-queue N                    Packet queue capacity (default: 4)\n"
            "  --frame-queue N                     Frame queue capacity (default: 4)\n"
            "  --start-seconds S                   Start replay at S seconds (default: 0)\n"
            "  --duration-seconds S                Replay at most S seconds\n"
            "  --label LABEL                       Show matching annotation label (repeatable)\n"
            "  --hide-labels                       Initially hide annotation labels\n"
            "  --ground-truth-gated-tracking       Project anchors only during matching GT bboxes\n"
            "  --max-frames N                      Present at most N frames (smoke tests)\n"
            "  --require-decoded-pixels            Reject compressed stage-model replay\n"
            "\nInteractive Vulkan controls:\n"
            "  Space pause/resume, Left/Right seek 5s, N/. step while paused\n"
            "  B toggle geometry, L toggle labels, Esc/Q close\n"
            "  --help                              Show this help\n";
}

std::size_t ParseSize(std::string_view value, std::string_view option) {
  std::size_t result = 0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
  if (error != std::errc{} || end != value.data() + value.size() || result == 0U) {
    throw std::invalid_argument(std::string(option) + " requires a positive integer");
  }
  return result;
}

mmd::Nanoseconds ParseSeconds(std::string_view value, std::string_view option,
                              bool allow_zero) {
  double seconds = 0.0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), seconds,
                                             std::chars_format::general);
  if (error != std::errc{} || end != value.data() + value.size()) {
    throw std::invalid_argument(std::string(option) + " requires a finite number of seconds");
  }
  mmd::Nanoseconds result{};
  try {
    result = mmd::SecondsToNanoseconds(seconds);
  } catch (const std::invalid_argument&) {
    throw std::invalid_argument(std::string(option) +
                                " requires representable non-negative seconds");
  }
  if (!allow_zero && result == 0) {
    throw std::invalid_argument(std::string(option) + " requires positive seconds");
  }
  return result;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    mmd::ApplicationConfig config;
    std::string backend = "mock";
    for (int i = 1; i < argc; ++i) {
      const std::string_view argument(argv[i]);
      auto next = [&]() -> std::string_view {
        if (++i >= argc) throw std::invalid_argument(std::string(argument) + " requires a value");
        return argv[i];
      };
      if (argument == "--help" || argument == "-h") {
        PrintUsage(std::cout);
        return 0;
      } else if (argument == "--episode") {
        config.episode_path = next();
      } else if (argument == "--backend") {
        backend = next();
      } else if (argument == "--trace") {
        config.trace_path = next();
      } else if (argument == "--replay") {
        const auto value = next();
        if (value == "deterministic") config.replay_mode = mmd::ReplayMode::Deterministic;
        else if (value == "realtime") config.replay_mode = mmd::ReplayMode::Realtime;
        else throw std::invalid_argument("--replay must be deterministic or realtime");
      } else if (argument == "--packet-queue") {
        config.packet_queue_capacity = ParseSize(next(), argument);
      } else if (argument == "--frame-queue") {
        config.frame_queue_capacity = ParseSize(next(), argument);
      } else if (argument == "--start-seconds") {
        config.start_pts_ns = ParseSeconds(next(), argument, true);
      } else if (argument == "--duration-seconds") {
        config.duration_ns = ParseSeconds(next(), argument, false);
      } else if (argument == "--label") {
        const auto value = next();
        if (value.empty()) throw std::invalid_argument("--label requires a non-empty value");
        config.annotation_label_filters.emplace_back(value);
      } else if (argument == "--hide-labels") {
        config.show_annotation_labels = false;
      } else if (argument == "--ground-truth-gated-tracking") {
        config.ground_truth_gated_tracking = true;
      } else if (argument == "--max-frames") {
        config.max_presented_frames = ParseSize(next(), argument);
      } else if (argument == "--require-decoded-pixels") {
        config.allow_model_decoder = false;
      } else {
        throw std::invalid_argument("unknown argument: " + std::string(argument));
      }
    }
    if (config.episode_path.empty()) throw std::invalid_argument("--episode is required");
    if (backend != "mock" && backend != "vulkan" && backend != "openxr") {
      throw std::invalid_argument("--backend must be mock, vulkan, or openxr");
    }

    if (backend == "openxr") {
      (void)mmd::EpisodeLoader().Load(config.episode_path);
      const auto result = mmd::OpenXrBackend().RunLifecycleProbe();
      std::cout << "{\"backend\":\"openxr\",\"success\":" << (result.success ? "true" : "false")
                << ",\"frames_submitted\":" << result.frames_submitted << ",\"message\":\""
                << mmd::json::Escape(result.message) << "\"}\n";
      return result.success ? 0 : 2;
    }

    const auto replay_backend = mmd::RendererBackendFromString(backend);
    if (!replay_backend) throw std::logic_error("unhandled replay backend");
    config.renderer_backend = *replay_backend;
    if (config.renderer_backend == mmd::RendererBackendKind::Vulkan) {
      // Vulkan is a visual backend and cannot consume modeled compressed bytes.
      config.allow_model_decoder = false;
    }
    mmd::RequireRendererBackend(config.renderer_backend);

    const auto summary = mmd::ReplayApplication().Run(config);
    std::cout << "{\"backend\":\"" << mmd::json::Escape(summary.backend)
              << "\",\"episode_id\":\"" << mmd::json::Escape(summary.episode_id)
              << "\",\"decoder\":\"" << mmd::json::Escape(summary.decoder)
              << "\",\"decoded_pixels\":" << (summary.decoded_pixels ? "true" : "false")
              << ",\"completed\":" << (summary.completed ? "true" : "false")
              << ",\"packets_read\":" << summary.packets_read
              << ",\"frames_decoded\":" << summary.frames_decoded
              << ",\"frames_presented\":" << summary.frames_presented
              << ",\"tracking_anchors_rendered\":"
              << summary.tracking_anchors_rendered
              << ",\"tracking_anchors_inside_bbox\":"
              << summary.tracking_anchors_inside_bbox
              << ",\"tracking_anchors_outside_bbox\":"
              << summary.tracking_anchors_outside_bbox
              << ",\"active_events_at_end\":" << summary.active_events_at_end
              << ",\"trace_records\":" << summary.trace_records << ",\"dispatch_counts\":{";
    constexpr std::array<std::string_view, 6> names = {
        "PRIMARY_VIDEO", "ANNOTATION", "TEXT", "IMAGE", "PROMPT_VIDEO", "AUDIO"};
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (i != 0U) std::cout << ',';
      std::cout << '\"' << names[i] << "\":" << summary.dispatched_by_type[i];
    }
    std::cout << "}}\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "multimodality_display_app: " << error.what() << '\n';
    return 1;
  }
}
