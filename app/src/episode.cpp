#include "mmd/episode.hpp"

#include "mmd/json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>

namespace mmd {
namespace {

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw EpisodeError("cannot open " + path.string());
  std::ostringstream contents;
  contents << input.rdbuf();
  if (!input.good() && !input.eof()) throw EpisodeError("cannot read " + path.string());
  return contents.str();
}

int CheckedInt(const json::Value& value, std::string_view name) {
  const auto number = value.AsInt();
  if (number < std::numeric_limits<int>::min() || number > std::numeric_limits<int>::max()) {
    throw EpisodeError(std::string(name) + " is outside the supported integer range");
  }
  return static_cast<int>(number);
}

bool IsBlank(std::string_view value) {
  return value.empty() || std::all_of(value.begin(), value.end(), [](char character) {
    return std::isspace(static_cast<unsigned char>(character)) != 0;
  });
}

const std::string& RequiredString(const json::Value& object, std::string_view key,
                                  std::string_view name) {
  const std::string& result = object.At(key).AsString();
  if (IsBlank(result)) throw EpisodeError(std::string(name) + " must be a non-empty string");
  return result;
}

bool IsAsciiAlphanumeric(char character) {
  const auto value = static_cast<unsigned char>(character);
  return (value >= static_cast<unsigned char>('A') && value <= static_cast<unsigned char>('Z')) ||
         (value >= static_cast<unsigned char>('a') && value <= static_cast<unsigned char>('z')) ||
         (value >= static_cast<unsigned char>('0') && value <= static_cast<unsigned char>('9'));
}

void ValidateEpisodeId(std::string_view episode_id) {
  if (episode_id.empty() || episode_id.size() > 128U || !IsAsciiAlphanumeric(episode_id.front())) {
    throw EpisodeError("episode_id must match [A-Za-z0-9][A-Za-z0-9._-]{0,127}");
  }
  for (char character : episode_id.substr(1U)) {
    if (!IsAsciiAlphanumeric(character) && character != '.' && character != '_' && character != '-') {
      throw EpisodeError("episode_id must match [A-Za-z0-9][A-Za-z0-9._-]{0,127}");
    }
  }
}

void ValidateTimelinePath(const std::filesystem::path& path) {
  const std::string portable_path = path.generic_string();
  if (portable_path.empty() || portable_path.front() == '/' ||
      portable_path.find("//") != std::string::npos) {
    throw EpisodeError("timeline_path must be a portable relative path");
  }
  if (path.extension() != ".jsonl") throw EpisodeError("timeline_path must name a .jsonl file");
  for (const auto& component : path) {
    const std::string text = component.string();
    if (text.empty() || text == "." || text == "..") {
      throw EpisodeError("timeline_path contains an unsafe path component");
    }
    if (!std::all_of(text.begin(), text.end(), [](char character) {
          return IsAsciiAlphanumeric(character) || character == '.' || character == '_' || character == '-';
        })) {
      throw EpisodeError("timeline_path contains characters outside [A-Za-z0-9._-/]");
    }
  }
}

std::string LowerAscii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](char character) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
  });
  return value;
}

void ValidateVideoEncoding(const std::filesystem::path& path, std::string_view container,
                           std::string_view codec, std::string_view field_prefix) {
  if (container != "mp4" && container != "y4m") {
    throw EpisodeError(std::string(field_prefix) + " container must be mp4 or y4m");
  }
  if (container == "mp4" && codec != "h264" && codec != "avc1") {
    throw EpisodeError(std::string(field_prefix) + " MP4 must use H.264 (h264 or avc1)");
  }
  if (container == "y4m" && codec != "rawvideo") {
    throw EpisodeError(std::string(field_prefix) + " Y4M must use rawvideo");
  }
  if (LowerAscii(path.extension().string()) != "." + std::string(container)) {
    throw EpisodeError(std::string(field_prefix) + " path extension must match its container");
  }
}

bool IsWithin(const std::filesystem::path& root, const std::filesystem::path& candidate) {
  auto root_it = root.begin();
  auto candidate_it = candidate.begin();
  while (root_it != root.end() && candidate_it != candidate.end()) {
    if (*root_it != *candidate_it) return false;
    ++root_it;
    ++candidate_it;
  }
  return root_it == root.end();
}

AnnotationPrimitive ParsePrimitive(std::string_view value) {
  if (value == "bbox") return AnnotationPrimitive::Bbox;
  if (value == "mask") return AnnotationPrimitive::Mask;
  if (value == "point") return AnnotationPrimitive::Point;
  if (value == "arrow") return AnnotationPrimitive::Arrow;
  if (value == "polyline") return AnnotationPrimitive::Polyline;
  if (value == "region") return AnnotationPrimitive::Region;
  if (value == "anchor") return AnnotationPrimitive::Anchor;
  throw EpisodeError("unsupported annotation primitive: " + std::string(value));
}

CoordinateSpace ParseCoordinateSpace(std::string_view value) {
  if (value == "video_uv") return CoordinateSpace::VideoUv;
  if (value == "video_pixel") return CoordinateSpace::VideoPixel;
  if (value == "view_space") return CoordinateSpace::ViewSpace;
  if (value == "world") return CoordinateSpace::World;
  throw EpisodeError("unsupported coordinate_space: " + std::string(value));
}

TextPresentation ParsePresentation(std::string_view value) {
  if (value == "visual") return TextPresentation::Visual;
  if (value == "speech") return TextPresentation::Speech;
  if (value == "both") return TextPresentation::Both;
  throw EpisodeError("unsupported text presentation: " + std::string(value));
}

void ValidateGeometry(const AnnotationPayload& annotation, int video_width, int video_height) {
  const auto& geometry = annotation.geometry;
  for (double coordinate : geometry) {
    if (!std::isfinite(coordinate)) throw EpisodeError("annotation geometry must be finite");
    if (annotation.coordinate_space == CoordinateSpace::VideoUv &&
        (coordinate < 0.0 || coordinate > 1.0)) {
      throw EpisodeError("video_uv coordinates must be normalized to [0, 1]");
    }
    if (annotation.coordinate_space == CoordinateSpace::VideoPixel && coordinate < 0.0) {
      throw EpisodeError("video_pixel coordinates cannot be negative");
    }
  }
  switch (annotation.primitive) {
    case AnnotationPrimitive::Bbox:
      if (geometry.size() != 4U || geometry[0] >= geometry[2] || geometry[1] >= geometry[3]) {
        throw EpisodeError("bbox geometry must be [x0,y0,x1,y1] with positive area");
      }
      break;
    case AnnotationPrimitive::Point:
    case AnnotationPrimitive::Anchor:
      if (geometry.size() != 2U && geometry.size() != 3U) {
        throw EpisodeError("point/anchor geometry must contain two or three coordinates");
      }
      break;
    case AnnotationPrimitive::Arrow:
      if (geometry.size() != 4U && geometry.size() != 6U) {
        throw EpisodeError("arrow geometry must contain two 2D or two 3D points");
      }
      break;
    case AnnotationPrimitive::Polyline:
      if (geometry.size() < 4U || geometry.size() % 2U != 0U) {
        throw EpisodeError("polyline geometry must contain at least two 2D point pairs");
      }
      break;
    case AnnotationPrimitive::Region:
      if (geometry.size() < 6U || geometry.size() % 2U != 0U) {
        throw EpisodeError("region geometry must contain at least three 2D point pairs");
      }
      break;
    case AnnotationPrimitive::Mask:
      if (!geometry.empty() && geometry.size() != 4U) {
        throw EpisodeError("mask geometry, when supplied, must be a four-coordinate extent");
      }
      break;
  }

  if (annotation.coordinate_space == CoordinateSpace::VideoPixel) {
    const auto validate_pair = [&](std::size_t offset) {
      if (geometry[offset] > static_cast<double>(video_width) ||
          geometry[offset + 1U] > static_cast<double>(video_height)) {
        throw EpisodeError("video_pixel x/y coordinates must be within the primary video dimensions");
      }
    };
    switch (annotation.primitive) {
      case AnnotationPrimitive::Point:
      case AnnotationPrimitive::Anchor:
        validate_pair(0U);
        break;
      case AnnotationPrimitive::Arrow:
        validate_pair(0U);
        validate_pair(geometry.size() == 4U ? 2U : 3U);
        break;
      case AnnotationPrimitive::Bbox:
      case AnnotationPrimitive::Polyline:
      case AnnotationPrimitive::Region:
      case AnnotationPrimitive::Mask:
        for (std::size_t offset = 0; offset + 1U < geometry.size(); offset += 2U) {
          validate_pair(offset);
        }
        break;
    }
  }
}

std::vector<double> ParseGeometry(const json::Value& value) {
  std::vector<double> result;
  result.reserve(value.AsArray().size());
  for (const auto& item : value.AsArray()) result.push_back(item.AsDouble());
  return result;
}

std::string OptionalString(const json::Value& object, std::string_view key) {
  if (const auto* value = object.Find(key)) return value->AsString();
  return {};
}

std::optional<std::string> OptionalAnnotationString(
    const json::Value& object, std::string_view key) {
  if (const auto* value = object.Find(key)) return value->AsString();
  return std::nullopt;
}

template <std::size_t Size>
std::array<double, Size> ParseFiniteArray(const json::Value& value, std::string_view name) {
  const auto& input = value.AsArray();
  if (input.size() != Size) {
    throw EpisodeError(std::string(name) + " must contain exactly " +
                       std::to_string(Size) + " numbers");
  }
  std::array<double, Size> result{};
  for (std::size_t index = 0; index < Size; ++index) {
    result[index] = input[index].AsDouble();
    if (!std::isfinite(result[index])) {
      throw EpisodeError(std::string(name) + " must contain only finite numbers");
    }
  }
  return result;
}

std::array<int, 2> ParseImageSize(const json::Value& value, std::string_view name) {
  const auto& input = value.AsArray();
  if (input.size() != 2U) {
    throw EpisodeError(std::string(name) + " must contain width and height");
  }
  const int width = CheckedInt(input[0], name);
  const int height = CheckedInt(input[1], name);
  if (width <= 0 || height <= 0) {
    throw EpisodeError(std::string(name) + " must contain positive dimensions");
  }
  return {width, height};
}

RigidTransform ParseTrackingTransform(const json::Value& value, std::string_view name) {
  RigidTransform result;
  result.translation_m = ParseFiniteArray<3>(value.At("translation_m"),
                                              std::string(name) + ".translation_m");
  result.quaternion_xyzw = ParseFiniteArray<4>(value.At("quaternion_xyzw"),
                                                std::string(name) + ".quaternion_xyzw");
  double norm_squared = 0.0;
  for (double component : result.quaternion_xyzw) norm_squared += component * component;
  if (!std::isfinite(norm_squared) || norm_squared < 1.0e-12) {
    throw EpisodeError(std::string(name) + ".quaternion_xyzw cannot have zero norm");
  }
  return result;
}

CameraCalibration ParseCameraCalibration(const std::filesystem::path& path,
                                         int video_width, int video_height) {
  const auto value = json::Parse(ReadTextFile(path));
  if (CheckedInt(value.At("schema_version"), "tracking camera calibration schema_version") != 1) {
    throw EpisodeError("tracking camera calibration schema_version must be 1");
  }
  CameraCalibration result;
  result.camera_label = RequiredString(value, "camera_label", "tracking camera label");
  result.projection_model =
      RequiredString(value, "projection_model", "tracking camera projection_model");
  if (result.camera_label != "camera-rgb") {
    throw EpisodeError("tracking camera calibration camera_label must be camera-rgb");
  }
  if (result.projection_model != "FisheyeRadTanThinPrism") {
    throw EpisodeError("tracking camera calibration projection_model is unsupported");
  }
  result.target_image_size =
      ParseImageSize(value.At("target_image_size"), "tracking camera target_image_size");
  if (result.target_image_size[0] != video_width ||
      result.target_image_size[1] != video_height) {
    throw EpisodeError("tracking camera target_image_size must match the primary video");
  }
  // Schema-v1 sidecars initially omitted this field even though HD-EPIC MP4s
  // are displayed 90 degrees clockwise from the raw camera-rgb sensor image.
  // Keep those already-produced episodes usable while allowing future
  // sidecars to state the orientation explicitly.
  result.image_rotation_degrees_cw = 90;
  if (const auto* rotation = value.Find("image_rotation_degrees_cw")) {
    result.image_rotation_degrees_cw =
        CheckedInt(*rotation, "tracking camera image_rotation_degrees_cw");
  }
  if (result.image_rotation_degrees_cw != 0 &&
      result.image_rotation_degrees_cw != 90 &&
      result.image_rotation_degrees_cw != 180 &&
      result.image_rotation_degrees_cw != 270) {
    throw EpisodeError("tracking camera image_rotation_degrees_cw must be 0, 90, 180, or 270");
  }
  if ((result.image_rotation_degrees_cw == 90 ||
       result.image_rotation_degrees_cw == 270) &&
      result.target_image_size[0] != result.target_image_size[1]) {
    throw EpisodeError("tracking camera 90/270 degree image rotation currently requires square target dimensions");
  }
  result.projection_parameters = ParseFiniteArray<15>(
      value.At("target_projection_parameters"), "tracking camera target_projection_parameters");
  if (result.projection_parameters[0] <= 0.0) {
    throw EpisodeError("tracking camera focal length must be positive");
  }
  result.T_device_camera =
      ParseTrackingTransform(value.At("T_device_camera"), "tracking camera T_device_camera");
  return result;
}

void ValidateTrackingTimestamp(Nanoseconds source_pts_ns, Nanoseconds duration_ns,
                               std::string_view name) {
  if (source_pts_ns < 0 || source_pts_ns >= duration_ns) {
    throw EpisodeError(std::string(name) + " must lie within the primary video duration");
  }
}

std::vector<CameraPose> ParseCameraPoses(const std::filesystem::path& path,
                                         int expected_frames, int expected_valid,
                                         int expected_invalid, Nanoseconds duration_ns) {
  std::ifstream input(path);
  if (!input) throw EpisodeError("cannot open tracking camera poses: " + path.string());
  std::vector<CameraPose> result;
  result.reserve(static_cast<std::size_t>(expected_frames));
  std::string line;
  std::size_t line_number = 0U;
  Nanoseconds previous_pts = -1;
  int valid_count = 0;
  int invalid_count = 0;
  while (std::getline(input, line)) {
    ++line_number;
    if (line.find_first_not_of(" \t\r") == std::string::npos) {
      throw EpisodeError("tracking camera poses line " + std::to_string(line_number) +
                         ": blank lines are not permitted");
    }
    try {
      const auto value = json::Parse(line);
      if (CheckedInt(value.At("schema_version"), "camera pose schema_version") != 1) {
        throw EpisodeError("camera pose schema_version must be 1");
      }
      CameraPose pose;
      pose.frame_index = CheckedInt(value.At("frame_index"), "camera pose frame_index");
      if (pose.frame_index != static_cast<int>(result.size())) {
        throw EpisodeError("camera pose frame_index must be sequential from zero");
      }
      pose.source_pts_ns = value.At("source_pts_ns").AsInt();
      ValidateTrackingTimestamp(pose.source_pts_ns, duration_ns, "camera pose source_pts_ns");
      if (!result.empty() && pose.source_pts_ns <= previous_pts) {
        throw EpisodeError("camera pose source_pts_ns values must be strictly increasing");
      }
      previous_pts = pose.source_pts_ns;
      pose.vrs_device_time_ns = value.At("vrs_device_time_ns").AsInt();
      if (pose.vrs_device_time_ns < 0) {
        throw EpisodeError("camera pose vrs_device_time_ns must be non-negative");
      }
      pose.valid = value.At("valid").AsBool();
      if (pose.valid) {
        pose.T_world_device = ParseTrackingTransform(value.At("T_world_device"),
                                                      "camera pose T_world_device");
        pose.T_world_camera = ParseTrackingTransform(value.At("T_world_camera"),
                                                      "camera pose T_world_camera");
        ++valid_count;
      } else {
        pose.invalid_reason =
            RequiredString(value, "invalid_reason", "camera pose invalid_reason");
        ++invalid_count;
      }
      result.push_back(std::move(pose));
    } catch (const std::exception& error) {
      throw EpisodeError("tracking camera poses line " + std::to_string(line_number) +
                         ": " + error.what());
    }
  }
  if (!input.eof()) throw EpisodeError("error while reading tracking camera poses");
  if (result.size() != static_cast<std::size_t>(expected_frames)) {
    throw EpisodeError("tracking camera pose row count does not match manifest frame_count");
  }
  if (valid_count != expected_valid || invalid_count != expected_invalid) {
    throw EpisodeError("tracking camera pose valid/invalid counts do not match the manifest");
  }
  return result;
}

std::vector<ObjectTrack> ParseObjectTracks(const std::filesystem::path& path,
                                           Nanoseconds duration_ns) {
  std::ifstream input(path);
  if (!input) throw EpisodeError("cannot open tracking object tracks: " + path.string());
  std::vector<ObjectTrack> result;
  std::set<std::string> track_ids;
  std::string line;
  std::size_t line_number = 0U;
  Nanoseconds previous_track_pts = -1;
  while (std::getline(input, line)) {
    ++line_number;
    if (line.find_first_not_of(" \t\r") == std::string::npos) {
      throw EpisodeError("tracking object tracks line " + std::to_string(line_number) +
                         ": blank lines are not permitted");
    }
    try {
      const auto value = json::Parse(line);
      if (CheckedInt(value.At("schema_version"), "object track schema_version") != 1) {
        throw EpisodeError("object track schema_version must be 1");
      }
      ObjectTrack track;
      track.track_id = RequiredString(value, "track_id", "object track track_id");
      if (!track_ids.insert(track.track_id).second) {
        throw EpisodeError("duplicate object track_id: " + track.track_id);
      }
      track.association_id =
          RequiredString(value, "association_id", "object track association_id");
      track.label = RequiredString(value, "label", "object track label");
      track.coordinate_system =
          RequiredString(value, "coordinate_system", "object track coordinate_system");
      if (track.coordinate_system != "hd_epic_multi_slam_world") {
        throw EpisodeError("object track coordinate_system is unsupported");
      }
      track.source_pts_ns = value.At("source_pts_ns").AsInt();
      track.duration_ns = value.At("duration_ns").AsInt();
      if (track.source_pts_ns < 0 || track.duration_ns <= 0 ||
          track.source_pts_ns > duration_ns - track.duration_ns) {
        throw EpisodeError("object track timing must lie within the primary video duration");
      }
      if (track.source_pts_ns < previous_track_pts) {
        throw EpisodeError("object tracks are not sorted by source_pts_ns");
      }
      previous_track_pts = track.source_pts_ns;
      const auto& interpolation = value.At("interpolation");
      track.bbox_interpolation =
          RequiredString(interpolation, "bbox", "object track bbox interpolation");
      track.world_position_interpolation = RequiredString(
          interpolation, "world_position", "object track world_position interpolation");
      track.interpolation_is_ground_truth =
          interpolation.At("is_ground_truth_between_keyframes").AsBool();

      Nanoseconds previous_keyframe_pts = -1;
      for (const auto& keyframe_value : value.At("keyframes").AsArray()) {
        ObjectTrackKeyframe keyframe;
        keyframe.frame_index =
            CheckedInt(keyframe_value.At("frame_index"), "object track keyframe frame_index");
        if (keyframe.frame_index < 0) {
          throw EpisodeError("object track keyframe frame_index must be non-negative");
        }
        keyframe.source_pts_ns = keyframe_value.At("source_pts_ns").AsInt();
        ValidateTrackingTimestamp(keyframe.source_pts_ns, duration_ns,
                                  "object track keyframe source_pts_ns");
        if (!track.keyframes.empty() && keyframe.source_pts_ns < previous_keyframe_pts) {
          throw EpisodeError("object track keyframes are not sorted by source_pts_ns");
        }
        previous_keyframe_pts = keyframe.source_pts_ns;
        if (const auto* bbox = keyframe_value.Find("bbox_video_uv")) {
          auto parsed_bbox = ParseFiniteArray<4>(*bbox, "object track keyframe bbox_video_uv");
          if (std::any_of(parsed_bbox.begin(), parsed_bbox.end(),
                          [](double coordinate) { return coordinate < 0.0 || coordinate > 1.0; }) ||
              parsed_bbox[0] >= parsed_bbox[2] || parsed_bbox[1] >= parsed_bbox[3]) {
            throw EpisodeError("object track keyframe bbox_video_uv is invalid");
          }
          keyframe.bbox_video_uv = parsed_bbox;
        }
        if (const auto* world_position = keyframe_value.Find("world_position_m")) {
          keyframe.world_position_m =
              ParseFiniteArray<3>(*world_position, "object track keyframe world_position_m");
        }
        keyframe.fixture = OptionalString(keyframe_value, "fixture");
        keyframe.source_mask_id = OptionalString(keyframe_value, "source_mask_id");
        track.keyframes.push_back(std::move(keyframe));
      }
      if (track.keyframes.empty()) throw EpisodeError("object track requires at least one keyframe");
      result.push_back(std::move(track));
    } catch (const std::exception& error) {
      throw EpisodeError("tracking object tracks line " + std::to_string(line_number) +
                         ": " + error.what());
    }
  }
  if (!input.eof()) throw EpisodeError("error while reading tracking object tracks");
  return result;
}

TrackingData ParseTrackingData(const json::Value& value, const std::filesystem::path& root,
                               const PrimaryVideoMetadata& video,
                               const json::Value& camera_manifest) {
  TrackingData result;
  result.coordinate_system =
      RequiredString(value, "coordinate_system", "tracking_data.coordinate_system");
  result.pose_reference = RequiredString(value, "pose_reference", "tracking_data.pose_reference");
  if (result.coordinate_system != "hd_epic_multi_slam_world") {
    throw EpisodeError("tracking_data.coordinate_system must be hd_epic_multi_slam_world");
  }
  if (result.pose_reference != "camera-rgb") {
    throw EpisodeError("tracking_data.pose_reference must be camera-rgb");
  }
  result.time_alignment_path =
      RequiredString(value, "time_alignment_path", "tracking_data.time_alignment_path");
  result.camera_calibration_path = RequiredString(
      value, "camera_calibration_path", "tracking_data.camera_calibration_path");
  result.camera_poses_path =
      RequiredString(value, "camera_poses_path", "tracking_data.camera_poses_path");
  result.object_tracks_path =
      RequiredString(value, "object_tracks_path", "tracking_data.object_tracks_path");
  result.frame_count = CheckedInt(value.At("frame_count"), "tracking_data.frame_count");
  result.valid_pose_count =
      CheckedInt(value.At("valid_pose_count"), "tracking_data.valid_pose_count");
  result.invalid_pose_count =
      CheckedInt(value.At("invalid_pose_count"), "tracking_data.invalid_pose_count");
  if (result.frame_count <= 0 || result.valid_pose_count < 0 || result.invalid_pose_count < 0 ||
      result.valid_pose_count > result.frame_count ||
      result.invalid_pose_count != result.frame_count - result.valid_pose_count) {
    throw EpisodeError("tracking_data pose counts are inconsistent");
  }
  if (!video.camera_model.intrinsics_available) {
    throw EpisodeError("tracking_data requires primary video camera intrinsics");
  }
  const std::filesystem::path camera_manifest_path =
      RequiredString(camera_manifest, "calibration_path", "camera_model.calibration_path");
  if (camera_manifest_path != result.camera_calibration_path) {
    throw EpisodeError("camera_model.calibration_path must match tracking_data.camera_calibration_path");
  }

  (void)EpisodeLoader::ResolveAsset(root, result.time_alignment_path);
  const auto calibration_path = EpisodeLoader::ResolveAsset(root, result.camera_calibration_path);
  const auto poses_path = EpisodeLoader::ResolveAsset(root, result.camera_poses_path);
  const auto tracks_path = EpisodeLoader::ResolveAsset(root, result.object_tracks_path);
  result.camera_calibration = ParseCameraCalibration(calibration_path, video.width, video.height);
  result.camera_poses = ParseCameraPoses(poses_path, result.frame_count, result.valid_pose_count,
                                         result.invalid_pose_count, video.duration_ns);
  result.object_tracks = ParseObjectTracks(tracks_path, video.duration_ns);
  return result;
}

TimelineEvent ParseEvent(const json::Value& value, const std::filesystem::path& root,
                         Nanoseconds event_ingress_ns, int video_width, int video_height) {
  TimelineEvent event;
  event.event_ingress_ns = event_ingress_ns;
  event.schema_version = CheckedInt(value.At("schema_version"), "event schema_version");
  if (event.schema_version != 1) throw EpisodeError("event schema_version must be 1");
  event.event_id = RequiredString(value, "event_id", "event_id");
  event.trace_id = RequiredString(value, "trace_id", "trace_id");
  const std::string& type_string = value.At("type").AsString();
  const auto input_type = InputTypeFromString(type_string);
  if (!input_type) throw EpisodeError("unsupported input type: " + type_string);
  event.type = *input_type;
  event.role = RequiredString(value, "role", "event role");
  event.source_pts_ns = value.At("source_pts_ns").AsInt();
  event.duration_ns = value.At("duration_ns").AsInt();
  event.priority = CheckedInt(value.At("priority"), "event priority");
  if (event.source_pts_ns < 0 || event.duration_ns <= 0) {
    throw EpisodeError("event timestamps cannot be negative and durations must be positive");
  }
  if (event.source_pts_ns > std::numeric_limits<Nanoseconds>::max() - event.duration_ns) {
    throw EpisodeError("event time range overflows nanoseconds");
  }
  if (event.priority < 0) throw EpisodeError("event priority must be non-negative");

  const auto& payload = value.At("payload");
  switch (event.type) {
    case InputType::PrimaryVideo: {
      PrimaryVideoPayload result;
      result.asset_path = RequiredString(payload, "asset_path", "PRIMARY_VIDEO asset_path");
      result.media_role = RequiredString(payload, "media_role", "PRIMARY_VIDEO media_role");
      EpisodeLoader::ResolveAsset(root, result.asset_path);
      if (result.media_role != "egocentric_camera_input") {
        throw EpisodeError("PRIMARY_VIDEO media_role must be egocentric_camera_input");
      }
      event.payload = std::move(result);
      break;
    }
    case InputType::Annotation: {
      AnnotationPayload result;
      result.primitive = ParsePrimitive(payload.At("primitive").AsString());
      result.coordinate_space = ParseCoordinateSpace(payload.At("coordinate_space").AsString());
      result.geometry = ParseGeometry(payload.At("geometry"));
      result.label = RequiredString(payload, "label", "annotation label");
      result.track_id = OptionalAnnotationString(payload, "track_id");
      result.association_id = OptionalAnnotationString(payload, "association_id");
      result.source_mask_id = OptionalAnnotationString(payload, "source_mask_id");
      result.track_sample_role =
          OptionalAnnotationString(payload, "track_sample_role");
      if (const json::Value* sample_index = payload.Find("track_sample_index")) {
        result.track_sample_index =
            CheckedInt(*sample_index, "annotation track_sample_index");
        if (*result.track_sample_index < 0) {
          throw EpisodeError(
              "annotation track_sample_index must be non-negative");
        }
      }
      const json::Value* mask = payload.Find("mask_path");
      if (!mask) mask = payload.Find("path");
      if (!mask) mask = payload.Find("asset_path");
      if (mask) {
        result.mask_path = std::filesystem::path(mask->AsString());
        EpisodeLoader::ResolveAsset(root, *result.mask_path);
      }
      ValidateGeometry(result, video_width, video_height);
      if (result.primitive == AnnotationPrimitive::Mask && !result.mask_path) {
        throw EpisodeError("mask annotation requires mask_path/path");
      }
      event.payload = std::move(result);
      break;
    }
    case InputType::Text: {
      TextPayload result;
      result.text = RequiredString(payload, "text", "text payload");
      result.presentation = ParsePresentation(payload.At("presentation").AsString());
      event.payload = std::move(result);
      break;
    }
    case InputType::Image: {
      ImagePayload result;
      result.path = RequiredString(payload, "path", "image path");
      result.format = RequiredString(payload, "format", "image format");
      result.placement = OptionalString(payload, "placement");
      if (result.format != "png" && result.format != "jpeg" && result.format != "webp") {
        throw EpisodeError("image format must be png, jpeg, or webp");
      }
      std::string extension = LowerAscii(result.path.extension().string());
      if (extension == ".jpg") extension = ".jpeg";
      if (extension != "." + result.format) {
        throw EpisodeError("image path extension must match image format");
      }
      EpisodeLoader::ResolveAsset(root, result.path);
      event.payload = std::move(result);
      break;
    }
    case InputType::PromptVideo: {
      PromptVideoPayload result;
      result.path = RequiredString(payload, "path", "prompt video path");
      result.codec = RequiredString(payload, "codec", "prompt video codec");
      result.container = RequiredString(payload, "container", "prompt video container");
      result.placement = RequiredString(payload, "placement", "prompt video placement");
      result.audio_enabled = payload.At("audio_enabled").AsBool();
      ValidateVideoEncoding(result.path, result.container, result.codec, "prompt video");
      if (result.placement != "picture_in_picture") {
        throw EpisodeError("prompt video placement must be picture_in_picture");
      }
      EpisodeLoader::ResolveAsset(root, result.path);
      event.payload = std::move(result);
      break;
    }
    case InputType::Audio: {
      AudioPayload result;
      result.path = RequiredString(payload, "path", "audio path");
      result.codec = RequiredString(payload, "codec", "audio codec");
      result.sample_rate_hz = CheckedInt(payload.At("sample_rate_hz"), "audio sample_rate_hz");
      result.channels = CheckedInt(payload.At("channels"), "audio channels");
      if (result.sample_rate_hz <= 0 || result.channels <= 0) throw EpisodeError("invalid audio sample rate or channel count");
      EpisodeLoader::ResolveAsset(root, result.path);
      event.payload = std::move(result);
      break;
    }
  }
  event.parse_done_ns = MonotonicNowNs();
  return event;
}

}  // namespace

std::filesystem::path EpisodeLoader::ResolveAsset(const std::filesystem::path& episode_root,
                                                  const std::filesystem::path& relative_path,
                                                  bool require_exists) {
  if (relative_path.empty() || relative_path.is_absolute() || relative_path.has_root_name()) {
    throw EpisodeError("asset path must be a non-empty relative path: " + relative_path.string());
  }
  if (relative_path.string().find('\\') != std::string::npos) {
    throw EpisodeError("asset path must use portable forward slashes: " + relative_path.string());
  }
  const std::string portable_path = relative_path.string();
  if (portable_path.find("//") != std::string::npos || portable_path.ends_with('/')) {
    throw EpisodeError("asset path contains an empty component: " + relative_path.string());
  }
  for (const auto& component : relative_path) {
    if (component == "." || component == "..") {
      throw EpisodeError("asset path contains an unsafe component: " + relative_path.string());
    }
  }
  std::error_code ec;
  const auto canonical_root = std::filesystem::weakly_canonical(episode_root, ec);
  if (ec) throw EpisodeError("cannot resolve episode root: " + episode_root.string());
  auto candidate = (canonical_root / relative_path).lexically_normal();
  if (!IsWithin(canonical_root, candidate)) throw EpisodeError("asset path escapes episode root: " + relative_path.string());
  if (require_exists && !std::filesystem::is_regular_file(candidate, ec)) {
    throw EpisodeError("missing episode asset: " + relative_path.string());
  }
  if (require_exists) {
    const auto canonical_candidate = std::filesystem::canonical(candidate, ec);
    if (ec || !IsWithin(canonical_root, canonical_candidate)) {
      throw EpisodeError("asset symlink escapes episode root: " + relative_path.string());
    }
    candidate = canonical_candidate;
  }
  return candidate;
}

Episode EpisodeLoader::Load(const std::filesystem::path& episode_root) const {
  try {
    std::error_code ec;
    if (!std::filesystem::is_directory(episode_root, ec)) {
      throw EpisodeError("episode root is not a directory: " + episode_root.string());
    }
    Episode episode;
    episode.root = std::filesystem::weakly_canonical(episode_root);
    const auto manifest_path = episode.root / "manifest.json";
    const auto document = json::Parse(ReadTextFile(manifest_path));

    EpisodeManifest& manifest = episode.manifest;
    manifest.schema_version = CheckedInt(document.At("schema_version"), "manifest schema_version");
    if (manifest.schema_version != 1) throw EpisodeError("manifest schema_version must be 1");
    manifest.episode_id = RequiredString(document, "episode_id", "episode_id");
    ValidateEpisodeId(manifest.episode_id);
    manifest.timeline_path = RequiredString(document, "timeline_path", "timeline_path");
    ValidateTimelinePath(manifest.timeline_path);

    const auto& provenance = document.At("provenance");
    const std::string& source_type = RequiredString(provenance, "source_type", "provenance.source_type");
    if (source_type != "synthetic" && source_type != "hd_epic_subset") {
      throw EpisodeError("provenance.source_type must be synthetic or hd_epic_subset");
    }
    const bool authentic = provenance.At("authentic_hd_epic_ground_truth").AsBool();
    (void)RequiredString(provenance, "description", "provenance.description");
    if (source_type == "synthetic" && authentic) {
      throw EpisodeError("synthetic provenance cannot claim authentic HD-EPIC ground truth");
    }

    constexpr std::array<InputType, 6> kProtocolTypes = {
        InputType::PrimaryVideo, InputType::Annotation, InputType::Text,
        InputType::Image, InputType::PromptVideo, InputType::Audio};
    const auto& declared_types = document.At("input_types").AsArray();
    if (declared_types.size() != kProtocolTypes.size()) {
      throw EpisodeError("manifest input_types must contain exactly the six protocol types in canonical order");
    }
    for (std::size_t index = 0; index < declared_types.size(); ++index) {
      const auto& item = declared_types[index];
      const auto type = InputTypeFromString(item.AsString());
      if (!type) throw EpisodeError("manifest contains an unsupported input type: " + item.AsString());
      if (*type != kProtocolTypes[index]) {
        throw EpisodeError("manifest input_types must contain exactly the six protocol types in canonical order");
      }
      manifest.input_types.push_back(*type);
    }

    const auto& video = document.At("primary_video");
    if (video.At("type").AsString() != "PRIMARY_VIDEO") throw EpisodeError("primary_video.type must be PRIMARY_VIDEO");
    auto& metadata = manifest.primary_video;
    metadata.role = RequiredString(video, "role", "primary video role");
    metadata.path = RequiredString(video, "path", "primary video path");
    metadata.container = RequiredString(video, "container", "primary video container");
    metadata.codec = RequiredString(video, "codec", "primary video codec");
    metadata.width = CheckedInt(video.At("width"), "primary video width");
    metadata.height = CheckedInt(video.At("height"), "primary video height");
    metadata.frame_rate = video.At("frame_rate").AsDouble();
    metadata.time_base = video.At("time_base").AsString();
    metadata.start_pts_ns = video.At("start_pts_ns").AsInt();
    metadata.duration_ns = video.At("duration_ns").AsInt();
    const auto& camera = video.At("camera_model");
    metadata.camera_model.projection = RequiredString(camera, "projection", "camera projection");
    metadata.camera_model.intrinsics_available = camera.At("intrinsics_available").AsBool();
    if (metadata.role != "egocentric_camera_input") throw EpisodeError("primary video role must be egocentric_camera_input");
    if (metadata.width <= 0 || metadata.height <= 0 || !std::isfinite(metadata.frame_rate) ||
        metadata.frame_rate <= 0.0 || metadata.frame_rate > 1'000'000'000.0) {
      throw EpisodeError("primary video dimensions must be positive and frame rate must be in (0, 1000000000]");
    }
    if (metadata.time_base != "1/1000000000") throw EpisodeError("primary video time_base must be 1/1000000000");
    if (metadata.start_pts_ns != 0 || metadata.duration_ns <= 0) {
      throw EpisodeError("primary video must start at episode PTS zero and have positive duration");
    }
    ValidateVideoEncoding(metadata.path, metadata.container, metadata.codec, "primary video");
    if (metadata.container == "y4m") {
      const auto width = static_cast<std::size_t>(metadata.width);
      const auto height = static_cast<std::size_t>(metadata.height);
      if (width > std::numeric_limits<std::size_t>::max() / height ||
          width * height > kMaxCpuFramePixels) {
        throw EpisodeError("primary Y4M dimensions exceed the CPU frame-pixel limit");
      }
    }
    if (metadata.camera_model.projection != "unknown" &&
        metadata.camera_model.projection != "pinhole" &&
        metadata.camera_model.projection != "unknown_or_pinhole") {
      throw EpisodeError("primary video camera projection is unsupported");
    }
    ResolveAsset(episode.root, metadata.path);

    if (const auto* tracking = document.Find("tracking_data")) {
      episode.tracking_data = ParseTrackingData(*tracking, episode.root, metadata, camera);
    }

    const auto timeline_path = ResolveAsset(episode.root, manifest.timeline_path);
    std::ifstream timeline(timeline_path);
    if (!timeline) throw EpisodeError("cannot open timeline: " + timeline_path.string());
    std::string line;
    std::size_t line_number = 0;
    Nanoseconds last_pts = -1;
    std::set<std::string> event_ids;
    while (std::getline(timeline, line)) {
      ++line_number;
      if (line.find_first_not_of(" \t\r") == std::string::npos) {
        throw EpisodeError("timeline line " + std::to_string(line_number) + ": blank lines are not permitted");
      }
      try {
        const Nanoseconds event_ingress_ns = MonotonicNowNs();
        TimelineEvent event = ParseEvent(json::Parse(line), episode.root, event_ingress_ns,
                                         metadata.width, metadata.height);
        if (event.source_pts_ns < last_pts) throw EpisodeError("timeline events are not sorted by source_pts_ns");
        last_pts = event.source_pts_ns;
        if (!event_ids.insert(event.event_id).second) throw EpisodeError("duplicate event_id: " + event.event_id);
        if (event.end_pts_ns() > metadata.duration_ns) {
          throw EpisodeError("event extends beyond primary video duration: " + event.event_id);
        }
        episode.events.push_back(std::move(event));
      } catch (const std::exception& error) {
        throw EpisodeError("timeline line " + std::to_string(line_number) + ": " + error.what());
      }
    }
    if (!timeline.eof()) throw EpisodeError("error while reading timeline");
    if (episode.events.empty()) throw EpisodeError("timeline cannot be empty");

    std::vector<const TimelineEvent*> prompts;
    std::size_t primary_count = 0U;
    for (const auto& event : episode.events) {
      if (event.type == InputType::PromptVideo) prompts.push_back(&event);
      if (event.type != InputType::PrimaryVideo) continue;
      ++primary_count;
      const auto& primary = std::get<PrimaryVideoPayload>(event.payload);
      if (event.role != "egocentric_camera_input") {
        throw EpisodeError("PRIMARY_VIDEO event role must be egocentric_camera_input");
      }
      if (primary.asset_path != metadata.path) {
        throw EpisodeError("PRIMARY_VIDEO event asset_path must match primary_video.path");
      }
      if (event.source_pts_ns != metadata.start_pts_ns || event.duration_ns != metadata.duration_ns) {
        throw EpisodeError("PRIMARY_VIDEO event timing must match the manifest master timeline");
      }
    }
    if (primary_count != 1U) throw EpisodeError("timeline must contain exactly one PRIMARY_VIDEO event");
    for (std::size_t i = 0; i < prompts.size(); ++i) {
      for (std::size_t j = i + 1U; j < prompts.size(); ++j) {
        if (prompts[j]->source_pts_ns < prompts[i]->end_pts_ns() &&
            prompts[i]->source_pts_ns < prompts[j]->end_pts_ns()) {
          throw EpisodeError("at most one PromptVideo may be active at a time");
        }
      }
    }
    return episode;
  } catch (const EpisodeError&) {
    throw;
  } catch (const std::exception& error) {
    throw EpisodeError("invalid processed episode: " + std::string(error.what()));
  }
}

Nanoseconds SecondsToNanoseconds(double seconds) {
  constexpr double kMaxNanosecondsExclusive = 9'223'372'036'854'775'808.0;
  if (!std::isfinite(seconds) || seconds < 0.0 ||
      seconds * 1'000'000'000.0 >= kMaxNanosecondsExclusive) {
    throw std::invalid_argument("seconds cannot be represented as non-negative nanoseconds");
  }
  return static_cast<Nanoseconds>(std::llround(seconds * 1'000'000'000.0));
}

}  // namespace mmd
