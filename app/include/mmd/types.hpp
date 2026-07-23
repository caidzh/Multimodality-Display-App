#pragma once

#include <array>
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
  // Optional HD-EPIC provenance. Legacy annotations legitimately omit these
  // fields; a missing track_id must never match a tracked object implicitly.
  std::optional<std::string> track_id;
  std::optional<std::string> association_id;
  std::optional<std::string> source_mask_id;
  std::optional<int> track_sample_index;
  std::optional<std::string> track_sample_role;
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

// HD-EPIC tracking sidecars express rigid transforms as T_parent_child: a
// point in the child frame is rotated and translated into the parent frame.
struct RigidTransform {
  std::array<double, 3> translation_m{};
  std::array<double, 4> quaternion_xyzw{};
};

struct CameraCalibration {
  std::string camera_label;
  std::string projection_model;
  std::array<int, 2> target_image_size{};
  // Clockwise rotation from the raw calibrated sensor image into the decoded
  // video orientation. Programmatic calibration fixtures default to no turn.
  int image_rotation_degrees_cw{0};
  // The values originate from the sidecar's target_projection_parameters.
  std::array<double, 15> projection_parameters{};
  RigidTransform T_device_camera;
};

struct CameraPose {
  int frame_index{};
  Nanoseconds source_pts_ns{};
  Nanoseconds vrs_device_time_ns{};
  bool valid{false};
  std::string invalid_reason;
  std::optional<RigidTransform> T_world_device;
  std::optional<RigidTransform> T_world_camera;
};

struct ObjectTrackKeyframe {
  int frame_index{};
  Nanoseconds source_pts_ns{};
  std::optional<std::array<double, 4>> bbox_video_uv;
  std::optional<std::array<double, 3>> world_position_m;
  std::string fixture;
  std::string source_mask_id;
};

struct ObjectTrack {
  std::string track_id;
  std::string association_id;
  std::string label;
  std::string coordinate_system;
  Nanoseconds source_pts_ns{};
  Nanoseconds duration_ns{};
  std::string bbox_interpolation;
  std::string world_position_interpolation;
  bool interpolation_is_ground_truth{true};
  std::vector<ObjectTrackKeyframe> keyframes;

  [[nodiscard]] Nanoseconds end_pts_ns() const {
    if (duration_ns > 0 && source_pts_ns > INT64_MAX - duration_ns) return INT64_MAX;
    return source_pts_ns + duration_ns;
  }
};

struct TrackingData {
  std::filesystem::path time_alignment_path;
  std::filesystem::path camera_calibration_path;
  std::filesystem::path camera_poses_path;
  std::filesystem::path object_tracks_path;
  std::string coordinate_system;
  std::string pose_reference;
  int frame_count{};
  int valid_pose_count{};
  int invalid_pose_count{};
  CameraCalibration camera_calibration;
  std::vector<CameraPose> camera_poses;
  std::vector<ObjectTrack> object_tracks;
};

struct Episode {
  std::filesystem::path root;
  EpisodeManifest manifest;
  std::vector<TimelineEvent> events;
  std::optional<TrackingData> tracking_data;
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
