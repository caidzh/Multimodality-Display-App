#include "mmd/tracking.hpp"

#include <array>
#include <cmath>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace mmd;

class AssertionError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

#define CHECK(condition)                                                        \
  do {                                                                          \
    if (!(condition)) {                                                         \
      throw AssertionError(std::string("CHECK failed: ") + #condition +        \
                           " at line " + std::to_string(__LINE__));             \
    }                                                                           \
  } while (false)

void CheckNear(double actual, double expected, double tolerance = 1.0e-9) {
  if (!std::isfinite(actual) || std::abs(actual - expected) > tolerance) {
    throw AssertionError("expected " + std::to_string(expected) + ", got " +
                         std::to_string(actual));
  }
}

CameraCalibration Calibration() {
  CameraCalibration calibration;
  calibration.projection_model = "FisheyeRadTanThinPrism";
  calibration.target_image_size = {640, 480};
  calibration.projection_parameters[0] = 100.0;
  calibration.projection_parameters[1] = 320.0;
  calibration.projection_parameters[2] = 240.0;
  calibration.T_device_camera.quaternion_xyzw = {0.0, 0.0, 0.0, 1.0};
  return calibration;
}

CameraPose Pose(Nanoseconds timestamp, bool valid,
                std::array<double, 3> translation = {0.0, 0.0, 0.0}) {
  CameraPose pose;
  pose.source_pts_ns = timestamp;
  pose.valid = valid;
  if (valid) {
    pose.T_world_camera = RigidTransform{
        .translation_m = translation,
        .quaternion_xyzw = {0.0, 0.0, 0.0, 1.0},
    };
  } else {
    pose.invalid_reason = "test_invalid_pose";
  }
  return pose;
}

ObjectTrack Track(bool ground_truth = false) {
  ObjectTrack track;
  track.track_id = "tracked-anchor";
  track.label = "cup";
  track.coordinate_system = "hd_epic_multi_slam_world";
  track.source_pts_ns = 100;
  track.duration_ns = 100;
  track.world_position_interpolation = "linear_between_endpoint_annotations";
  track.interpolation_is_ground_truth = ground_truth;
  track.keyframes = {
      ObjectTrackKeyframe{.source_pts_ns = 100,
                          .world_position_m = std::array<double, 3>{0.0, 0.0, 1.0},
                          .source_mask_id = "mask-start"},
      ObjectTrackKeyframe{.source_pts_ns = 200,
                          .world_position_m = std::array<double, 3>{2.0, 4.0, 3.0},
                          .source_mask_id = "mask-end"},
  };
  return track;
}

TimelineEvent BboxEvent(std::string track_id, Nanoseconds source_pts_ns,
                        Nanoseconds duration_ns, std::string label = "cup",
                        std::optional<std::string> source_mask_id = std::nullopt,
                        std::optional<int> track_sample_index = std::nullopt) {
  TimelineEvent event;
  event.type = InputType::Annotation;
  event.source_pts_ns = source_pts_ns;
  event.duration_ns = duration_ns;
  AnnotationPayload annotation;
  annotation.primitive = AnnotationPrimitive::Bbox;
  annotation.coordinate_space = CoordinateSpace::VideoUv;
  annotation.geometry = {0.25, 0.25, 0.75, 0.75};
  annotation.label = std::move(label);
  annotation.track_id = std::move(track_id);
  annotation.source_mask_id = std::move(source_mask_id);
  annotation.track_sample_index = track_sample_index;
  event.payload = std::move(annotation);
  return event;
}

void TestTransformCompositionAndInverse() {
  const double half_sqrt_two = std::sqrt(0.5);
  const RigidTransform T_a_b{
      .translation_m = {1.0, 0.0, 0.0},
      .quaternion_xyzw = {0.0, 0.0, half_sqrt_two, half_sqrt_two},
  };
  const RigidTransform T_b_c{
      .translation_m = {1.0, 0.0, 0.0},
      .quaternion_xyzw = {0.0, 0.0, 0.0, 1.0},
  };
  const RigidTransform T_a_c = ComposeRigidTransforms(T_a_b, T_b_c);
  CheckNear(T_a_c.translation_m[0], 1.0);
  CheckNear(T_a_c.translation_m[1], 1.0);
  CheckNear(T_a_c.translation_m[2], 0.0);

  const std::array<double, 3> point_c{2.0, 0.0, 0.0};
  const auto point_a = TransformPoint(T_a_c, point_c);
  CheckNear(point_a[0], 1.0);
  CheckNear(point_a[1], 3.0);
  CheckNear(point_a[2], 0.0);
  const auto round_trip = TransformPoint(InverseRigidTransform(T_a_c), point_a);
  for (std::size_t axis = 0; axis < point_c.size(); ++axis) {
    CheckNear(round_trip[axis], point_c[axis]);
  }
}

void TestFisheyeRadTanThinPrismProjection() {
  CameraCalibration calibration = Calibration();
  auto projected = ProjectFisheyeRadTanThinPrism(calibration, {0.0, 0.0, 1.0});
  CHECK(projected.has_value());
  CheckNear(projected->pixel_xy[0], 320.0);
  CheckNear(projected->pixel_xy[1], 240.0);
  CheckNear(projected->video_uv[0], 0.5);
  CheckNear(projected->video_uv[1], 0.5);

  // theta=0.5, direction=(0.6,0.8). Exercise radial, tangential and both
  // thin-prism axes using an independently calculated Fisheye624 result.
  calibration.projection_parameters[3] = 0.1;
  calibration.projection_parameters[9] = 0.01;
  calibration.projection_parameters[10] = -0.02;
  calibration.projection_parameters[11] = 0.03;
  calibration.projection_parameters[13] = -0.04;
  const double tangent = std::tan(0.5);
  projected = ProjectFisheyeRadTanThinPrism(
      calibration, {0.6 * tangent, 0.8 * tangent, 1.0});
  CHECK(projected.has_value());
  CheckNear(projected->pixel_xy[0], 351.4854375, 1.0e-7);
  CheckNear(projected->pixel_xy[1], 279.0038125, 1.0e-7);

  CameraCalibration rotated = Calibration();
  rotated.target_image_size = {640, 640};
  rotated.projection_parameters[2] = 320.0;
  rotated.image_rotation_degrees_cw = 90;
  projected = ProjectFisheyeRadTanThinPrism(
      rotated, {std::tan(0.5), 0.0, 1.0});
  CHECK(projected.has_value());
  CheckNear(projected->pixel_xy[0], 319.0);
  CheckNear(projected->pixel_xy[1], 370.0);
  CheckNear(projected->video_uv[0], 319.0 / 640.0);
  CheckNear(projected->video_uv[1], 370.0 / 640.0);

  rotated.image_rotation_degrees_cw = 180;
  projected = ProjectFisheyeRadTanThinPrism(
      rotated, {std::tan(0.5), 0.0, 1.0});
  CHECK(projected.has_value());
  CheckNear(projected->pixel_xy[0], 269.0);
  CheckNear(projected->pixel_xy[1], 319.0);

  rotated.image_rotation_degrees_cw = 270;
  projected = ProjectFisheyeRadTanThinPrism(
      rotated, {std::tan(0.5), 0.0, 1.0});
  CHECK(projected.has_value());
  CheckNear(projected->pixel_xy[0], 320.0);
  CheckNear(projected->pixel_xy[1], 269.0);

  CHECK(!ProjectFisheyeRadTanThinPrism(calibration, {0.0, 0.0, 0.0}));
  CHECK(!ProjectFisheyeRadTanThinPrism(calibration, {0.0, 0.0, -1.0}));
  CameraCalibration outside_calibration = Calibration();
  outside_calibration.projection_parameters[1] = 1000.0;
  CHECK(!ProjectFisheyeRadTanThinPrism(outside_calibration, {0.0, 0.0, 1.0}));
  rotated.image_rotation_degrees_cw = 90;
  rotated.projection_parameters[1] = 1000.0;
  CHECK(!ProjectFisheyeRadTanThinPrism(rotated, {0.0, 0.0, 1.0}));
  CameraCalibration non_square_rotation = Calibration();
  non_square_rotation.image_rotation_degrees_cw = 90;
  CHECK(!ProjectFisheyeRadTanThinPrism(non_square_rotation, {0.0, 0.0, 1.0}));
  rotated.image_rotation_degrees_cw = 45;
  CHECK(!ProjectFisheyeRadTanThinPrism(rotated, {0.0, 0.0, 1.0}));
}

void TestExactPoseTimestampAndInvalidHandling() {
  const std::vector<CameraPose> poses{
      Pose(100, true), Pose(200, false), Pose(300, true)};
  CHECK(FindCameraPoseAtSourcePts(poses, 100) == &poses[0]);
  CHECK(FindCameraPoseAtSourcePts(poses, 200) == nullptr);
  CHECK(FindCameraPoseAtSourcePts(poses, 201) == nullptr);
  CHECK(FindCameraPoseAtSourcePts(poses, 299) == nullptr);
  CHECK(FindCameraPoseAtSourcePts(poses, 300) == &poses[2]);

  TrackingData tracking;
  tracking.coordinate_system = "hd_epic_multi_slam_world";
  tracking.pose_reference = "camera-rgb";
  tracking.camera_calibration = Calibration();
  tracking.camera_calibration.camera_label = "camera-rgb";
  tracking.camera_poses = poses;
  ObjectTrack track = Track();
  CHECK(ProjectTrackedAnchor(tracking, track, 100));
  CHECK(!ProjectTrackedAnchor(tracking, track, 150));
  CHECK(!ProjectTrackedAnchor(tracking, track, 200));
  CHECK(ProjectTrackedAnchorAtExactKeyframe(
      tracking, track, track.keyframes[0], 100));
  CHECK(!ProjectTrackedAnchorAtExactKeyframe(
      tracking, track, track.keyframes[0], 150));
  CHECK(!ProjectTrackedAnchorAtExactKeyframe(
      tracking, track, track.keyframes[1], 200));

  tracking.camera_poses = {Pose(100, true, {0.0, 0.0, 2.0})};
  CHECK(!ProjectTrackedAnchor(tracking, track, 100));
  CHECK(!ProjectTrackedAnchorAtExactKeyframe(
      tracking, track, track.keyframes[0], 100));
}

void TestEndpointInterpolationPolicy() {
  ObjectTrack track = Track(false);
  auto point = SampleObjectTrackWorldPosition(track, 150);
  CHECK(point.has_value());
  CheckNear((*point)[0], 1.0);
  CheckNear((*point)[1], 2.0);
  CheckNear((*point)[2], 2.0);
  CHECK(SampleObjectTrackWorldPosition(track, 100));
  CHECK(SampleObjectTrackWorldPosition(track, 200));
  CHECK(!SampleObjectTrackWorldPosition(track, 99));
  CHECK(!SampleObjectTrackWorldPosition(track, 201));

  track.interpolation_is_ground_truth = true;
  CHECK(!SampleObjectTrackWorldPosition(track, 150));
  CHECK(SampleObjectTrackWorldPosition(track, 100));
  track.interpolation_is_ground_truth = false;
  track.world_position_interpolation.clear();
  CHECK(!SampleObjectTrackWorldPosition(track, 150));

  track.world_position_interpolation = "linear_between_endpoint_annotations";
  track.keyframes[1].world_position_m.reset();
  CHECK(!SampleObjectTrackWorldPosition(track, 150));

  track = Track(false);
  track.keyframes.insert(
      track.keyframes.begin() + 1,
      ObjectTrackKeyframe{.source_pts_ns = 100,
                          .world_position_m =
                              std::array<double, 3>{0.0, 0.0, 1.0}});
  CHECK(SampleObjectTrackWorldPosition(track, 100));
  CHECK(SampleObjectTrackWorldPosition(track, 150));
  track.keyframes[1].world_position_m = std::array<double, 3>{9.0, 9.0, 9.0};
  CHECK(!SampleObjectTrackWorldPosition(track, 100));
  CHECK(!SampleObjectTrackWorldPosition(track, 150));
}

void TestGroundTruthBboxTrackIdentityAndLifetime() {
  const ObjectTrack track = Track(false);
  std::vector<TimelineEvent> events{
      BboxEvent("another-track", 100, 10, "cup", "other-mask", 0),
      BboxEvent(track.track_id, 100, 10, "different label", "mask-start", 0),
  };

  // The same-label event belongs to another track. Matching is by track_id,
  // while a label mismatch is irrelevant when the identity is exact.
  auto match =
      FindActiveGroundTruthBboxSampleForTrack(events, track, 100);
  CHECK(match.has_value());
  CHECK(match->bbox_event == &events[1]);
  CHECK(match->keyframe == &track.keyframes[0]);
  CHECK(FindActiveGroundTruthBboxSampleForTrack(events, track, 109));
  CHECK(!FindActiveGroundTruthBboxSampleForTrack(events, track, 99));
  CHECK(!FindActiveGroundTruthBboxSampleForTrack(events, track, 110));

  // No prior gate is carried into the unsupported interval.
  CHECK(!FindActiveGroundTruthBboxSampleForTrack(events, track, 150));
  CHECK(!FindActiveGroundTruthBboxSampleForTrack(events, track, 199));

  // A legacy annotation with no tracking metadata remains valid as an
  // annotation but cannot accidentally gate a tracked object by label.
  TimelineEvent legacy = BboxEvent("", 100, 10);
  std::get<AnnotationPayload>(legacy.payload).track_id.reset();
  CHECK(!FindActiveGroundTruthBboxSampleForTrack({legacy}, track, 100));
}

void TestGroundTruthBboxSampleAssociationFailsClosed() {
  const ObjectTrack track = Track(false);
  auto match = FindActiveGroundTruthBboxSampleForTrack(
      {BboxEvent(track.track_id, 100, 10, "cup", "mask-start", 0)},
      track, 105);
  CHECK(match && match->keyframe == &track.keyframes[0]);

  // Either metadata field can associate the bbox to an exact endpoint.
  match = FindActiveGroundTruthBboxSampleForTrack(
      {BboxEvent(track.track_id, 200, 10, "cup", "mask-end")},
      track, 205);
  CHECK(match && match->keyframe == &track.keyframes[1]);
  match = FindActiveGroundTruthBboxSampleForTrack(
      {BboxEvent(track.track_id, 200, 10, "cup", std::nullopt, 1)},
      track, 205);
  CHECK(match && match->keyframe == &track.keyframes[1]);

  // With no identifiers, exact bbox/keyframe time is the only fallback.
  match = FindActiveGroundTruthBboxSampleForTrack(
      {BboxEvent(track.track_id, 200, 10)}, track, 205);
  CHECK(match && match->keyframe == &track.keyframes[1]);

  CHECK(!FindActiveGroundTruthBboxSampleForTrack(
      {BboxEvent(track.track_id, 100, 10, "cup", "missing-mask")},
      track, 105));
  CHECK(!FindActiveGroundTruthBboxSampleForTrack(
      {BboxEvent(track.track_id, 100, 10, "cup", "mask-start", 1)},
      track, 105));
  CHECK(!FindActiveGroundTruthBboxSampleForTrack(
      {BboxEvent(track.track_id, 150, 10)}, track, 155));

  // Overlapping gates for one track are ambiguous and therefore suppressed.
  CHECK(!FindActiveGroundTruthBboxSampleForTrack(
      {BboxEvent(track.track_id, 100, 10, "cup", "mask-start"),
       BboxEvent(track.track_id, 100, 10, "cup", std::nullopt, 0)},
      track, 105));
}

void TestMultipleSameLabelTracksRemainIndependent() {
  ObjectTrack first = Track(false);
  ObjectTrack second = Track(false);
  second.track_id = "second-track";
  second.keyframes[0].source_mask_id = "second-mask";
  second.keyframes[0].world_position_m =
      std::array<double, 3>{5.0, 6.0, 7.0};
  const std::vector<TimelineEvent> events{
      BboxEvent(first.track_id, 100, 10, "cup", "mask-start", 0),
      BboxEvent(second.track_id, 100, 10, "cup", "second-mask", 0),
  };
  const auto first_match =
      FindActiveGroundTruthBboxSampleForTrack(events, first, 100);
  const auto second_match =
      FindActiveGroundTruthBboxSampleForTrack(events, second, 100);
  CHECK(first_match && first_match->bbox_event == &events[0]);
  CHECK(second_match && second_match->bbox_event == &events[1]);
  CHECK(first_match->keyframe->world_position_m !=
        second_match->keyframe->world_position_m);
}

void TestExactSamplingAndInsideBboxDiagnostic() {
  const ObjectTrack track = Track(false);
  CHECK(SampleObjectTrackWorldPositionExact(track, 100));
  CHECK(SampleObjectTrackWorldPositionExact(track, 200));
  CHECK(!SampleObjectTrackWorldPositionExact(track, 150));

  const TimelineEvent bbox_event = BboxEvent(track.track_id, 100, 10);
  const auto& bbox = std::get<AnnotationPayload>(bbox_event.payload);
  const ProjectedAnchor inside{
      .pixel_xy = {320.0, 240.0}, .video_uv = {0.5, 0.5}};
  const ProjectedAnchor outside{
      .pixel_xy = {600.0, 240.0}, .video_uv = {0.9375, 0.5}};
  CHECK(ProjectedAnchorInsideBbox(inside, bbox, 640, 480) ==
        std::optional<bool>(true));
  CHECK(ProjectedAnchorInsideBbox(outside, bbox, 640, 480) ==
        std::optional<bool>(false));

  AnnotationPayload pixels = bbox;
  pixels.coordinate_space = CoordinateSpace::VideoPixel;
  pixels.geometry = {160.0, 120.0, 480.0, 360.0};
  CHECK(ProjectedAnchorInsideBbox(inside, pixels, 640, 480) ==
        std::optional<bool>(true));
}

}  // namespace

int main() {
  const std::vector<std::pair<std::string, std::function<void()>>> tests = {
      {"transform composition and inverse", TestTransformCompositionAndInverse},
      {"FisheyeRadTanThinPrism projection", TestFisheyeRadTanThinPrismProjection},
      {"exact pose timestamp and invalid handling",
       TestExactPoseTimestampAndInvalidHandling},
      {"endpoint interpolation policy", TestEndpointInterpolationPolicy},
      {"ground-truth bbox track identity and half-open lifetime",
       TestGroundTruthBboxTrackIdentityAndLifetime},
      {"ground-truth bbox sample association fails closed",
       TestGroundTruthBboxSampleAssociationFailsClosed},
      {"multiple same-label tracks remain independent",
       TestMultipleSameLabelTracksRemainIndependent},
      {"exact sampling and inside-bbox diagnostic",
       TestExactSamplingAndInsideBboxDiagnostic},
  };
  std::size_t passed = 0;
  for (const auto& [name, test] : tests) {
    try {
      test();
      ++passed;
      std::cout << "[PASS] " << name << '\n';
    } catch (const std::exception& error) {
      std::cerr << "[FAIL] " << name << ": " << error.what() << '\n';
    }
  }
  std::cout << passed << '/' << tests.size() << " tests passed\n";
  return passed == tests.size() ? 0 : 1;
}
