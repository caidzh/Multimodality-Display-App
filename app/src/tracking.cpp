#include "mmd/tracking.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <stdexcept>

namespace mmd {
namespace {

using Vec3 = std::array<double, 3>;
using Quat = std::array<double, 4>;
using KeyframeIterator = std::vector<ObjectTrackKeyframe>::const_iterator;

bool Finite(const Vec3& value) {
  return std::all_of(value.begin(), value.end(),
                     [](double item) { return std::isfinite(item); });
}

Quat NormalizeQuaternion(const Quat& quaternion) {
  double squared_norm = 0.0;
  for (const double component : quaternion) {
    if (!std::isfinite(component)) {
      throw std::invalid_argument("rigid transform quaternion is not finite");
    }
    squared_norm += component * component;
  }
  if (!(squared_norm > std::numeric_limits<double>::epsilon())) {
    throw std::invalid_argument("rigid transform quaternion has zero norm");
  }
  const double inverse_norm = 1.0 / std::sqrt(squared_norm);
  return {quaternion[0] * inverse_norm, quaternion[1] * inverse_norm,
          quaternion[2] * inverse_norm, quaternion[3] * inverse_norm};
}

Quat MultiplyQuaternion(const Quat& lhs, const Quat& rhs) {
  const auto [ax, ay, az, aw] = lhs;
  const auto [bx, by, bz, bw] = rhs;
  return NormalizeQuaternion({
      aw * bx + ax * bw + ay * bz - az * by,
      aw * by - ax * bz + ay * bw + az * bx,
      aw * bz + ax * by - ay * bx + az * bw,
      aw * bw - ax * bx - ay * by - az * bz,
  });
}

Vec3 Rotate(const Quat& quaternion_value, const Vec3& vector) {
  const Quat quaternion = NormalizeQuaternion(quaternion_value);
  const double x = quaternion[0];
  const double y = quaternion[1];
  const double z = quaternion[2];
  const double w = quaternion[3];
  const Vec3 twice_cross{
      2.0 * (y * vector[2] - z * vector[1]),
      2.0 * (z * vector[0] - x * vector[2]),
      2.0 * (x * vector[1] - y * vector[0]),
  };
  return {
      vector[0] + w * twice_cross[0] + y * twice_cross[2] - z * twice_cross[1],
      vector[1] + w * twice_cross[1] + z * twice_cross[0] - x * twice_cross[2],
      vector[2] + w * twice_cross[2] + x * twice_cross[1] - y * twice_cross[0],
  };
}

std::optional<Vec3> UnambiguousGroupPosition(KeyframeIterator begin,
                                             KeyframeIterator end) {
  if (begin == end || !begin->world_position_m ||
      !Finite(*begin->world_position_m)) {
    return std::nullopt;
  }
  const Vec3 position = *begin->world_position_m;
  for (auto keyframe = std::next(begin); keyframe != end; ++keyframe) {
    if (!keyframe->world_position_m || !Finite(*keyframe->world_position_m) ||
        *keyframe->world_position_m != position) {
      return std::nullopt;
    }
  }
  return position;
}

}  // namespace

RigidTransform ComposeRigidTransforms(const RigidTransform& T_a_b,
                                      const RigidTransform& T_b_c) {
  const Vec3 rotated_translation =
      Rotate(T_a_b.quaternion_xyzw, T_b_c.translation_m);
  return RigidTransform{
      .translation_m = {
          T_a_b.translation_m[0] + rotated_translation[0],
          T_a_b.translation_m[1] + rotated_translation[1],
          T_a_b.translation_m[2] + rotated_translation[2],
      },
      .quaternion_xyzw =
          MultiplyQuaternion(T_a_b.quaternion_xyzw, T_b_c.quaternion_xyzw),
  };
}

RigidTransform InverseRigidTransform(const RigidTransform& T_a_b) {
  const Quat normalized = NormalizeQuaternion(T_a_b.quaternion_xyzw);
  const Quat inverse_quaternion{-normalized[0], -normalized[1],
                                -normalized[2], normalized[3]};
  const Vec3 negated_translation{-T_a_b.translation_m[0],
                                 -T_a_b.translation_m[1],
                                 -T_a_b.translation_m[2]};
  return RigidTransform{
      .translation_m = Rotate(inverse_quaternion, negated_translation),
      .quaternion_xyzw = inverse_quaternion,
  };
}

std::array<double, 3> TransformPoint(
    const RigidTransform& T_a_b, const std::array<double, 3>& point_b) {
  if (!Finite(point_b) || !Finite(T_a_b.translation_m)) {
    throw std::invalid_argument("rigid transform point or translation is not finite");
  }
  const Vec3 rotated = Rotate(T_a_b.quaternion_xyzw, point_b);
  return {rotated[0] + T_a_b.translation_m[0],
          rotated[1] + T_a_b.translation_m[1],
          rotated[2] + T_a_b.translation_m[2]};
}

std::optional<ProjectedAnchor> ProjectFisheyeRadTanThinPrism(
    const CameraCalibration& calibration,
    const std::array<double, 3>& point_camera) {
  if (calibration.projection_model != "FisheyeRadTanThinPrism" ||
      calibration.target_image_size[0] <= 0 ||
      calibration.target_image_size[1] <= 0 || !Finite(point_camera) ||
      !(point_camera[2] > 0.0)) {
    return std::nullopt;
  }
  const int rotation = calibration.image_rotation_degrees_cw;
  if ((rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270) ||
      ((rotation == 90 || rotation == 270) &&
       calibration.target_image_size[0] != calibration.target_image_size[1])) {
    return std::nullopt;
  }

  const auto& parameters = calibration.projection_parameters;
  if (!std::all_of(parameters.begin(), parameters.end(),
                   [](double item) { return std::isfinite(item); }) ||
      !(parameters[0] > 0.0)) {
    return std::nullopt;
  }

  const double x = point_camera[0];
  const double y = point_camera[1];
  const double z = point_camera[2];
  const double xy_norm = std::hypot(x, y);
  const double theta = std::atan2(xy_norm, z);
  const double direction_x = xy_norm > 0.0 ? x / xy_norm : 0.0;
  const double direction_y = xy_norm > 0.0 ? y / xy_norm : 0.0;

  const double theta2 = theta * theta;
  double theta_power = theta * theta2;
  double radius = theta;
  for (std::size_t index = 0; index < 6; ++index) {
    radius += parameters[3 + index] * theta_power;
    theta_power *= theta2;
  }
  const double radial_x = radius * direction_x;
  const double radial_y = radius * direction_y;
  const double radius2 = radius * radius;
  const double radius4 = radius2 * radius2;

  const double p0 = parameters[9];
  const double p1 = parameters[10];
  const double tangential_x =
      p0 * (2.0 * radial_x * radial_x + radius2) +
      2.0 * p1 * radial_x * radial_y;
  const double tangential_y =
      p1 * (2.0 * radial_y * radial_y + radius2) +
      2.0 * p0 * radial_x * radial_y;
  const double prism_x = parameters[11] * radius2 + parameters[12] * radius4;
  const double prism_y = parameters[13] * radius2 + parameters[14] * radius4;

  const double focal = parameters[0];
  const double raw_pixel_x =
      focal * (radial_x + tangential_x + prism_x) + parameters[1];
  const double raw_pixel_y =
      focal * (radial_y + tangential_y + prism_y) + parameters[2];
  const double width = static_cast<double>(calibration.target_image_size[0]);
  const double height = static_cast<double>(calibration.target_image_size[1]);
  double pixel_x = raw_pixel_x;
  double pixel_y = raw_pixel_y;
  switch (rotation) {
    case 0:
      break;
    case 90:
      pixel_x = width - 1.0 - raw_pixel_y;
      pixel_y = raw_pixel_x;
      break;
    case 180:
      pixel_x = width - 1.0 - raw_pixel_x;
      pixel_y = height - 1.0 - raw_pixel_y;
      break;
    case 270:
      pixel_x = raw_pixel_y;
      pixel_y = height - 1.0 - raw_pixel_x;
      break;
    default:
      return std::nullopt;
  }
  if (!std::isfinite(pixel_x) || !std::isfinite(pixel_y) || pixel_x < 0.0 ||
      pixel_y < 0.0 || pixel_x >= width || pixel_y >= height) {
    return std::nullopt;
  }
  return ProjectedAnchor{
      .pixel_xy = {pixel_x, pixel_y},
      .video_uv = {pixel_x / width, pixel_y / height},
  };
}

const CameraPose* FindCameraPoseAtSourcePts(
    const std::vector<CameraPose>& poses, Nanoseconds source_pts_ns) {
  const auto found = std::lower_bound(
      poses.begin(), poses.end(), source_pts_ns,
      [](const CameraPose& pose, Nanoseconds timestamp) {
        return pose.source_pts_ns < timestamp;
      });
  if (found == poses.end() || found->source_pts_ns != source_pts_ns ||
      !found->valid || !found->T_world_camera.has_value()) {
    return nullptr;
  }
  return &*found;
}

std::optional<std::array<double, 3>> SampleObjectTrackWorldPosition(
    const ObjectTrack& track, Nanoseconds source_pts_ns) {
  if (track.keyframes.empty() || track.duration_ns <= 0 ||
      source_pts_ns < track.source_pts_ns ||
      source_pts_ns > track.end_pts_ns()) {
    return std::nullopt;
  }
  const auto upper = std::lower_bound(
      track.keyframes.begin(), track.keyframes.end(), source_pts_ns,
      [](const ObjectTrackKeyframe& keyframe, Nanoseconds timestamp) {
        return keyframe.source_pts_ns < timestamp;
      });
  if (upper != track.keyframes.end() && upper->source_pts_ns == source_pts_ns) {
    const auto equal_end = std::upper_bound(
        upper, track.keyframes.end(), source_pts_ns,
        [](Nanoseconds timestamp, const ObjectTrackKeyframe& keyframe) {
          return timestamp < keyframe.source_pts_ns;
        });
    return UnambiguousGroupPosition(upper, equal_end);
  }
  if (upper == track.keyframes.begin() || upper == track.keyframes.end() ||
      track.interpolation_is_ground_truth ||
      track.world_position_interpolation !=
          "linear_between_endpoint_annotations") {
    return std::nullopt;
  }
  const Nanoseconds before_timestamp = std::prev(upper)->source_pts_ns;
  const auto before_begin = std::lower_bound(
      track.keyframes.begin(), upper, before_timestamp,
      [](const ObjectTrackKeyframe& keyframe, Nanoseconds timestamp) {
        return keyframe.source_pts_ns < timestamp;
      });
  const Nanoseconds after_timestamp = upper->source_pts_ns;
  const auto after_end = std::upper_bound(
      upper, track.keyframes.end(), after_timestamp,
      [](Nanoseconds timestamp, const ObjectTrackKeyframe& keyframe) {
        return timestamp < keyframe.source_pts_ns;
      });
  const auto before_position = UnambiguousGroupPosition(before_begin, upper);
  const auto after_position = UnambiguousGroupPosition(upper, after_end);
  if (!before_position || !after_position ||
      after_timestamp <= before_timestamp) {
    return std::nullopt;
  }
  const double fraction =
      static_cast<double>(source_pts_ns - before_timestamp) /
      static_cast<double>(after_timestamp - before_timestamp);
  std::array<double, 3> result{};
  for (std::size_t axis = 0; axis < result.size(); ++axis) {
    result[axis] = (*before_position)[axis] +
                   fraction * ((*after_position)[axis] -
                               (*before_position)[axis]);
  }
  return Finite(result) ? std::optional(result) : std::nullopt;
}

std::optional<std::array<double, 3>> SampleObjectTrackWorldPositionExact(
    const ObjectTrack& track, Nanoseconds source_pts_ns) {
  const auto begin = std::lower_bound(
      track.keyframes.begin(), track.keyframes.end(), source_pts_ns,
      [](const ObjectTrackKeyframe& keyframe, Nanoseconds timestamp) {
        return keyframe.source_pts_ns < timestamp;
      });
  if (begin == track.keyframes.end() ||
      begin->source_pts_ns != source_pts_ns) {
    return std::nullopt;
  }
  const auto end = std::upper_bound(
      begin, track.keyframes.end(), source_pts_ns,
      [](Nanoseconds timestamp, const ObjectTrackKeyframe& keyframe) {
        return timestamp < keyframe.source_pts_ns;
      });
  return UnambiguousGroupPosition(begin, end);
}

std::optional<GroundTruthBboxSample>
FindActiveGroundTruthBboxSampleForTrack(
    const std::vector<TimelineEvent>& events, const ObjectTrack& track,
    Nanoseconds frame_source_pts_ns) {
  const TimelineEvent* active_bbox = nullptr;
  for (const TimelineEvent& event : events) {
    if (event.type != InputType::Annotation || event.duration_ns <= 0 ||
        frame_source_pts_ns < event.source_pts_ns ||
        frame_source_pts_ns >= event.end_pts_ns()) {
      continue;
    }
    const auto& annotation = std::get<AnnotationPayload>(event.payload);
    if (annotation.primitive != AnnotationPrimitive::Bbox ||
        !annotation.track_id || *annotation.track_id != track.track_id) {
      continue;
    }
    if (active_bbox != nullptr) {
      return std::nullopt;
    }
    active_bbox = &event;
  }
  if (active_bbox == nullptr) return std::nullopt;

  const auto& annotation =
      std::get<AnnotationPayload>(active_bbox->payload);
  const ObjectTrackKeyframe* keyframe = nullptr;
  if (annotation.source_mask_id) {
    for (const ObjectTrackKeyframe& candidate : track.keyframes) {
      if (candidate.source_mask_id != *annotation.source_mask_id) continue;
      if (keyframe != nullptr) return std::nullopt;
      keyframe = &candidate;
    }
    if (keyframe == nullptr) return std::nullopt;
  }

  if (annotation.track_sample_index) {
    const auto index =
        static_cast<std::size_t>(*annotation.track_sample_index);
    if (index >= track.keyframes.size()) return std::nullopt;
    const ObjectTrackKeyframe* indexed = &track.keyframes[index];
    if (keyframe != nullptr && keyframe != indexed) return std::nullopt;
    keyframe = indexed;
  }

  if (keyframe == nullptr) {
    const auto begin = std::lower_bound(
        track.keyframes.begin(), track.keyframes.end(),
        active_bbox->source_pts_ns,
        [](const ObjectTrackKeyframe& candidate, Nanoseconds timestamp) {
          return candidate.source_pts_ns < timestamp;
        });
    if (begin == track.keyframes.end() ||
        begin->source_pts_ns != active_bbox->source_pts_ns) {
      return std::nullopt;
    }
    const auto end = std::upper_bound(
        begin, track.keyframes.end(), active_bbox->source_pts_ns,
        [](Nanoseconds timestamp, const ObjectTrackKeyframe& candidate) {
          return timestamp < candidate.source_pts_ns;
        });
    if (std::next(begin) != end) return std::nullopt;
    keyframe = &*begin;
  }

  if (keyframe->source_pts_ns != active_bbox->source_pts_ns ||
      !keyframe->world_position_m ||
      !Finite(*keyframe->world_position_m)) {
    return std::nullopt;
  }
  return GroundTruthBboxSample{
      .bbox_event = active_bbox,
      .keyframe = keyframe,
  };
}

std::optional<ProjectedAnchor> ProjectTrackedAnchorAtExactKeyframe(
    const TrackingData& tracking, const ObjectTrack& track,
    const ObjectTrackKeyframe& keyframe,
    Nanoseconds camera_pose_source_pts_ns) {
  if (tracking.coordinate_system != "hd_epic_multi_slam_world" ||
      track.coordinate_system != tracking.coordinate_system ||
      tracking.pose_reference != "camera-rgb" ||
      tracking.camera_calibration.camera_label != tracking.pose_reference ||
      !keyframe.world_position_m || !Finite(*keyframe.world_position_m)) {
    return std::nullopt;
  }
  const CameraPose* pose = FindCameraPoseAtSourcePts(
      tracking.camera_poses, camera_pose_source_pts_ns);
  if (pose == nullptr) return std::nullopt;
  try {
    const Vec3 point_camera = TransformPoint(
        InverseRigidTransform(*pose->T_world_camera),
        *keyframe.world_position_m);
    return ProjectFisheyeRadTanThinPrism(tracking.camera_calibration,
                                        point_camera);
  } catch (const std::invalid_argument&) {
    return std::nullopt;
  }
}

std::optional<bool> ProjectedAnchorInsideBbox(
    const ProjectedAnchor& anchor, const AnnotationPayload& bbox,
    int video_width, int video_height) {
  if (bbox.primitive != AnnotationPrimitive::Bbox ||
      bbox.geometry.size() != 4U) {
    return std::nullopt;
  }
  double x = 0.0;
  double y = 0.0;
  if (bbox.coordinate_space == CoordinateSpace::VideoUv) {
    x = anchor.video_uv[0];
    y = anchor.video_uv[1];
  } else if (bbox.coordinate_space == CoordinateSpace::VideoPixel &&
             video_width > 0 && video_height > 0) {
    x = anchor.pixel_xy[0];
    y = anchor.pixel_xy[1];
  } else {
    return std::nullopt;
  }
  if (!std::isfinite(x) || !std::isfinite(y) ||
      !std::all_of(bbox.geometry.begin(), bbox.geometry.end(),
                   [](double value) { return std::isfinite(value); })) {
    return std::nullopt;
  }
  return x >= bbox.geometry[0] && x <= bbox.geometry[2] &&
         y >= bbox.geometry[1] && y <= bbox.geometry[3];
}

std::optional<ProjectedAnchor> ProjectTrackedAnchor(
    const TrackingData& tracking, const ObjectTrack& track,
    Nanoseconds source_pts_ns) {
  if (tracking.coordinate_system != "hd_epic_multi_slam_world" ||
      track.coordinate_system != tracking.coordinate_system ||
      tracking.pose_reference != "camera-rgb" ||
      tracking.camera_calibration.camera_label != tracking.pose_reference) {
    return std::nullopt;
  }
  const CameraPose* pose =
      FindCameraPoseAtSourcePts(tracking.camera_poses, source_pts_ns);
  const auto point_world =
      SampleObjectTrackWorldPosition(track, source_pts_ns);
  if (pose == nullptr || !point_world) return std::nullopt;
  try {
    const Vec3 point_camera = TransformPoint(
        InverseRigidTransform(*pose->T_world_camera), *point_world);
    return ProjectFisheyeRadTanThinPrism(tracking.camera_calibration,
                                        point_camera);
  } catch (const std::invalid_argument&) {
    return std::nullopt;
  }
}

}  // namespace mmd
