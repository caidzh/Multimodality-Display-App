#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mmd {

using Nanoseconds = std::int64_t;
inline constexpr std::size_t kMaxCpuFramePixels = 32U * 1024U * 1024U;

enum class InputType { PrimaryVideo, Annotation, Text, Image, PromptVideo, Audio };

inline std::string_view ToString(InputType type) {
  switch (type) {
    case InputType::PrimaryVideo: return "PRIMARY_VIDEO";
    case InputType::Annotation: return "ANNOTATION";
    case InputType::Text: return "TEXT";
    case InputType::Image: return "IMAGE";
    case InputType::PromptVideo: return "PROMPT_VIDEO";
    case InputType::Audio: return "AUDIO";
  }
  throw std::logic_error("unknown InputType");
}

inline std::optional<InputType> InputTypeFromString(std::string_view value) {
  if (value == "PRIMARY_VIDEO") return InputType::PrimaryVideo;
  if (value == "ANNOTATION") return InputType::Annotation;
  if (value == "TEXT") return InputType::Text;
  if (value == "IMAGE") return InputType::Image;
  if (value == "PROMPT_VIDEO") return InputType::PromptVideo;
  if (value == "AUDIO") return InputType::Audio;
  return std::nullopt;
}

struct CameraModel {
  std::string projection;
  bool intrinsics_available{false};
};

struct PrimaryVideoMetadata {
  std::filesystem::path path;
  std::string role;
  std::string container;
  std::string codec;
  int width{};
  int height{};
  double frame_rate{};
  std::string time_base;
  Nanoseconds start_pts_ns{};
  Nanoseconds duration_ns{};
  CameraModel camera_model;
};

enum class AnnotationPrimitive { Bbox, Mask, Point, Arrow, Polyline, Region, Anchor };
enum class CoordinateSpace { VideoUv, VideoPixel, ViewSpace, World };
enum class TextPresentation { Visual, Speech, Both };

struct PrimaryVideoPayload { std::filesystem::path asset_path; std::string media_role; };
struct AnnotationPayload {
  AnnotationPrimitive primitive{AnnotationPrimitive::Point};
  CoordinateSpace coordinate_space{CoordinateSpace::VideoUv};
  std::vector<double> geometry;
  std::string label;
  std::optional<std::filesystem::path> mask_path;
};
struct TextPayload { std::string text; TextPresentation presentation{TextPresentation::Visual}; };
struct RgbaImageBuffer { int width{}; int height{}; std::vector<std::uint8_t> bytes; };
struct ImagePayload {
  std::filesystem::path path;
  std::string format;
  std::string placement;
  std::optional<RgbaImageBuffer> predecoded_rgba;
};
struct PromptVideoPayload {
  std::filesystem::path path;
  std::string codec;
  std::string container;
  std::string placement;
  bool audio_enabled{false};
};
struct AudioPayload {
  std::filesystem::path path;
  std::string codec;
  int sample_rate_hz{};
  int channels{};
};

using EventPayload = std::variant<PrimaryVideoPayload, AnnotationPayload, TextPayload,
                                  ImagePayload, PromptVideoPayload, AudioPayload>;

struct TimelineEvent {
  int schema_version{};
  std::string event_id;
  std::string trace_id;
  InputType type{InputType::Text};
  std::string role;
  Nanoseconds source_pts_ns{};
  Nanoseconds duration_ns{};
  int priority{};
  EventPayload payload{TextPayload{}};
  Nanoseconds event_ingress_ns{};
  Nanoseconds parse_done_ns{};

  [[nodiscard]] Nanoseconds end_pts_ns() const {
    if (duration_ns > 0 && source_pts_ns > INT64_MAX - duration_ns) return INT64_MAX;
    return source_pts_ns + duration_ns;
  }
};

struct EpisodeManifest {
  int schema_version{};
  std::string episode_id;
  std::filesystem::path timeline_path;
  std::vector<InputType> input_types;
  PrimaryVideoMetadata primary_video;
};

struct Episode {
  std::filesystem::path root;
  EpisodeManifest manifest;
  std::vector<TimelineEvent> events;
};

enum class PixelFormat { Rgba8, Yuv420p, EncodedBytes, Unknown };

struct FrameBuffer { std::vector<std::uint8_t> bytes; };

struct EncodedVideoPacket {
  std::uint64_t packet_id{};
  Nanoseconds source_pts_ns{};
  Nanoseconds duration_ns{};
  Nanoseconds packet_ingress_ns{};
  std::vector<std::uint8_t> bytes;
  bool keyframe{true};
};

struct VideoFrame {
  std::uint64_t frame_id{};
  Nanoseconds source_pts_ns{};
  Nanoseconds packet_ingress_ns{};
  Nanoseconds decode_start_ns{};
  Nanoseconds decode_done_ns{};
  Nanoseconds frame_queue_enter_ns{};
  int width{};
  int height{};
  PixelFormat pixel_format{PixelFormat::Unknown};
  FrameBuffer frame_buffer;
};

Nanoseconds MonotonicNowNs();

}  // namespace mmd
