#pragma once

#include "mmd/types.hpp"

#include <array>
#include <optional>
#include <vector>

namespace mmd {

// Image-space result for a tracked world anchor. pixel_xy uses the calibrated
// primary-video pixel coordinates; video_uv is normalized to [0, 1].
struct ProjectedAnchor {
  std::array<double, 2> pixel_xy{};
  std::array<double, 2> video_uv{};
};

// A ground-truth bbox event and the one exact object-track keyframe from which
// that event was produced. The pointers refer to the supplied vectors/track.
struct GroundTruthBboxSample {
  const TimelineEvent* bbox_event{};
  const ObjectTrackKeyframe* keyframe{};
};

// Compose T_a_b and T_b_c into T_a_c. RigidTransform quaternions use xyzw.
RigidTransform ComposeRigidTransforms(const RigidTransform& T_a_b,
                                      const RigidTransform& T_b_c);
RigidTransform InverseRigidTransform(const RigidTransform& T_a_b);
std::array<double, 3> TransformPoint(
    const RigidTransform& T_a_b,
    const std::array<double, 3>& point_b);

// Implements Project Aria's 15-parameter FisheyeRadTanThinPrism (Fisheye624)
// model, then applies image_rotation_degrees_cw to match the primary video's
// display orientation. Returns null for non-finite inputs, points on/behind
// the camera, unsupported rotation, or final pixels outside the target image.
std::optional<ProjectedAnchor> ProjectFisheyeRadTanThinPrism(
    const CameraCalibration& calibration,
    const std::array<double, 3>& point_camera);

// Camera poses are per-video-frame records. Lookup is deliberately exact so
// an absent timestamp or an invalid pose never reuses an adjacent stale pose.
const CameraPose* FindCameraPoseAtSourcePts(
    const std::vector<CameraPose>& poses, Nanoseconds source_pts_ns);

// Returns an exact keyframe world position when available. Between endpoint
// keyframes it interpolates only when the sidecar explicitly identifies linear
// endpoint interpolation and explicitly marks it as non-ground-truth.
std::optional<std::array<double, 3>> SampleObjectTrackWorldPosition(
    const ObjectTrack& track, Nanoseconds source_pts_ns);

// Exact-only variant used by the ground-truth-gated demo. It never applies the
// sidecar's interpolation policy.
std::optional<std::array<double, 3>> SampleObjectTrackWorldPositionExact(
    const ObjectTrack& track, Nanoseconds source_pts_ns);

// Finds exactly one active bbox annotation with the track's track_id using the
// half-open interval [bbox.source_pts_ns, bbox.end_pts_ns()). The bbox is
// associated with exactly one source keyframe by source_mask_id and/or
// track_sample_index, falling back to the bbox's exact source timestamp only
// when neither identifier is present. Ambiguous or inconsistent metadata and
// missing/non-finite world positions fail closed.
std::optional<GroundTruthBboxSample>
FindActiveGroundTruthBboxSampleForTrack(
    const std::vector<TimelineEvent>& events, const ObjectTrack& track,
    Nanoseconds frame_source_pts_ns);

// Uses the supplied exact keyframe world position with the camera pose at the
// presented frame timestamp. This permits holding a ground-truth endpoint only
// for its short active bbox event without interpolating to another endpoint.
std::optional<ProjectedAnchor> ProjectTrackedAnchorAtExactKeyframe(
    const TrackingData& tracking, const ObjectTrack& track,
    const ObjectTrackKeyframe& keyframe,
    Nanoseconds camera_pose_source_pts_ns);

// Reports whether a projected point lies inside a video_uv/video_pixel bbox.
// Unsupported/malformed annotation payloads return null rather than guessing.
std::optional<bool> ProjectedAnchorInsideBbox(
    const ProjectedAnchor& anchor, const AnnotationPayload& bbox,
    int video_width, int video_height);

// Samples the track, requires an exact valid camera pose, transforms world to
// camera using inverse(T_world_camera), and projects the resulting anchor.
std::optional<ProjectedAnchor> ProjectTrackedAnchor(
    const TrackingData& tracking, const ObjectTrack& track,
    Nanoseconds source_pts_ns);

}  // namespace mmd
