#include "mmd/application.hpp"
#include "mmd/backends.hpp"
#include "mmd/bounded_queue.hpp"
#include "mmd/episode.hpp"
#include "mmd/ffmpeg_video.hpp"
#include "mmd/frame_synchronizer.hpp"
#include "mmd/json.hpp"
#include "mmd/scheduler.hpp"
#include "mmd/trace.hpp"
#include "mmd/video_decoder.hpp"
#include "mmd/video_source.hpp"
#include "mmd/vulkan_helpers.hpp"
#include "mmd/vulkan_renderer.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <sstream>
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

#define CHECK(condition) do { if (!(condition)) throw AssertionError(std::string("CHECK failed: ") + #condition + " at line " + std::to_string(__LINE__)); } while (false)

template <class Exception = std::exception, class Callable>
void CheckThrows(Callable&& callable) {
  try {
    callable();
  } catch (const Exception&) {
    return;
  }
  throw AssertionError("expected exception was not thrown");
}

void CheckNear(float actual, float expected, float tolerance = 1.0e-5F) {
  if (!std::isfinite(actual) || std::abs(actual - expected) > tolerance) {
    throw AssertionError("expected " + std::to_string(expected) + ", got " +
                         std::to_string(actual));
  }
}

void CheckVec2(const vulkan::Vec2& actual, float expected_x, float expected_y,
               float tolerance = 1.0e-5F) {
  CheckNear(actual.x, expected_x, tolerance);
  CheckNear(actual.y, expected_y, tolerance);
}

void CheckColor(const vulkan::Color& actual, const vulkan::Color& expected,
                float tolerance = 1.0e-5F) {
  CheckNear(actual.red, expected.red, tolerance);
  CheckNear(actual.green, expected.green, tolerance);
  CheckNear(actual.blue, expected.blue, tolerance);
  CheckNear(actual.alpha, expected.alpha, tolerance);
}

AnnotationPayload MakeAnnotation(AnnotationPrimitive primitive, CoordinateSpace coordinate_space,
                                 std::vector<double> geometry) {
  AnnotationPayload annotation;
  annotation.primitive = primitive;
  annotation.coordinate_space = coordinate_space;
  annotation.geometry = std::move(geometry);
  return annotation;
}

void WriteFile(const std::filesystem::path& path, std::string_view contents) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  if (!output) throw std::runtime_error("test could not write " + path.string());
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  std::ostringstream output;
  output << input.rdbuf();
  return output.str();
}

class TempDir {
 public:
  TempDir() {
    static std::uint64_t sequence = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("mmd-app-test-" + std::to_string(MonotonicNowNs()) + "-" + std::to_string(sequence++));
    std::filesystem::create_directories(path_);
  }
  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }
  [[nodiscard]] const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

std::string Manifest() {
  return R"JSON({
  "schema_version": 1,
  "episode_id": "cpu_test_episode",
  "provenance": {
    "source_type":"synthetic",
    "authentic_hd_epic_ground_truth":false,
    "description":"Synthetic CPU replay fixture; not HD-EPIC ground truth."
  },
  "input_types": ["PRIMARY_VIDEO","ANNOTATION","TEXT","IMAGE","PROMPT_VIDEO","AUDIO"],
  "timeline_path": "timeline.jsonl",
  "primary_video": {
    "type":"PRIMARY_VIDEO","role":"egocentric_camera_input","path":"video/primary.y4m",
    "container":"y4m","codec":"rawvideo","width":2,"height":2,"frame_rate":10.0,
    "time_base":"1/1000000000","start_pts_ns":0,"duration_ns":300000000,
    "camera_model":{"projection":"unknown_or_pinhole","intrinsics_available":false}
  }
})JSON";
}

std::vector<std::string> TimelineLines() {
  return {
      R"JSON({"schema_version":1,"event_id":"primary","trace_id":"trace-primary","type":"PRIMARY_VIDEO","role":"egocentric_camera_input","source_pts_ns":0,"duration_ns":300000000,"priority":0,"payload":{"asset_path":"video/primary.y4m","media_role":"egocentric_camera_input"}})JSON",
      R"JSON({"schema_version":1,"event_id":"text","trace_id":"trace-text","type":"TEXT","role":"instruction","source_pts_ns":0,"duration_ns":100000000,"priority":2,"payload":{"text":"Cut the tomato","presentation":"both"}})JSON",
      R"JSON({"schema_version":1,"event_id":"image","trace_id":"trace-image","type":"IMAGE","role":"reference","source_pts_ns":0,"duration_ns":100000000,"priority":1,"payload":{"path":"images/prompt.png","format":"png","placement":"top_right"}})JSON",
      R"JSON({"schema_version":1,"event_id":"bbox","trace_id":"trace-bbox","type":"ANNOTATION","role":"target_bbox","source_pts_ns":100000000,"duration_ns":100000000,"priority":3,"payload":{"primitive":"bbox","coordinate_space":"video_uv","geometry":[0.1,0.2,0.7,0.8],"label":"tomato"}})JSON",
      R"JSON({"schema_version":1,"event_id":"prompt","trace_id":"trace-prompt","type":"PROMPT_VIDEO","role":"demonstration","source_pts_ns":100000000,"duration_ns":100000000,"priority":1,"payload":{"path":"prompt_videos/prompt.y4m","codec":"rawvideo","container":"y4m","placement":"picture_in_picture","audio_enabled":false}})JSON",
      R"JSON({"schema_version":1,"event_id":"audio","trace_id":"trace-audio","type":"AUDIO","role":"tts","source_pts_ns":250000000,"duration_ns":50000000,"priority":1,"payload":{"path":"audio/prompt.wav","codec":"pcm_s16le","sample_rate_hz":16000,"channels":1}})JSON"};
}

void CreateEpisode(const std::filesystem::path& root) {
  WriteFile(root / "manifest.json", Manifest());
  std::ostringstream timeline;
  for (const auto& line : TimelineLines()) timeline << line << '\n';
  WriteFile(root / "timeline.jsonl", timeline.str());

  std::string y4m = "YUV4MPEG2 W2 H2 F10:1 Ip A0:0 C420jpeg\n";
  for (int frame = 0; frame < 3; ++frame) {
    y4m += "FRAME\n";
    y4m.append(4, static_cast<char>(frame == 0 ? 16 : (frame == 1 ? 81 : 145)));
    y4m.push_back(static_cast<char>(128));
    y4m.push_back(static_cast<char>(128));
  }
  WriteFile(root / "video/primary.y4m", y4m);
  WriteFile(root / "images/prompt.png", "not-a-decoder-test");
  WriteFile(root / "prompt_videos/prompt.y4m", "prompt-placeholder");
  WriteFile(root / "audio/prompt.wav", "RIFFmock-wave-bytes");
}

void AddTrackingSidecars(const std::filesystem::path& root) {
  std::string manifest = ReadFile(root / "manifest.json");
  const std::string old_camera =
      R"JSON("camera_model":{"projection":"unknown_or_pinhole","intrinsics_available":false})JSON";
  const std::string new_camera =
      R"JSON("camera_model":{"projection":"unknown","intrinsics_available":true,"model_name":"FisheyeRadTanThinPrism","calibration_path":"tracking/camera_calibration.json"})JSON";
  const auto camera_position = manifest.find(old_camera);
  if (camera_position == std::string::npos) throw std::runtime_error("test camera model not found");
  manifest.replace(camera_position, old_camera.size(), new_camera);
  const auto closing_brace = manifest.rfind('\n');
  if (closing_brace == std::string::npos) throw std::runtime_error("test manifest closing brace not found");
  manifest.insert(closing_brace,
      R"JSON(,"tracking_data":{"camera_calibration_path":"tracking/camera_calibration.json","camera_poses_path":"tracking/camera_poses.jsonl","object_tracks_path":"tracking/object_tracks.jsonl","time_alignment_path":"tracking/mp4_to_vrs_time_ns.csv","coordinate_system":"hd_epic_multi_slam_world","pose_reference":"camera-rgb","frame_count":3,"valid_pose_count":2,"invalid_pose_count":1})JSON");
  WriteFile(root / "manifest.json", manifest);
  WriteFile(root / "tracking/camera_calibration.json", R"JSON({
    "schema_version":1,"camera_label":"camera-rgb",
    "projection_model":"FisheyeRadTanThinPrism","target_image_size":[2,2],"image_rotation_degrees_cw":0,
    "target_projection_parameters":[1,1,1,0,0,0,0,0,0,0,0,0,0,0,0],
    "T_device_camera":{"translation_m":[0,0,0],"quaternion_xyzw":[0,0,0,1]}
  })JSON");
  WriteFile(root / "tracking/camera_poses.jsonl",
      R"JSON({"schema_version":1,"frame_index":0,"source_pts_ns":0,"vrs_device_time_ns":1000,"valid":true,"T_world_device":{"translation_m":[0,0,0],"quaternion_xyzw":[0,0,0,1]},"T_world_camera":{"translation_m":[0,0,0],"quaternion_xyzw":[0,0,0,1]}})JSON" "\n"
      R"JSON({"schema_version":1,"frame_index":1,"source_pts_ns":100000000,"vrs_device_time_ns":100001000,"valid":false,"invalid_reason":"no_pose"})JSON" "\n"
      R"JSON({"schema_version":1,"frame_index":2,"source_pts_ns":200000000,"vrs_device_time_ns":200001000,"valid":true,"T_world_device":{"translation_m":[1,0,0],"quaternion_xyzw":[0,0,0,1]},"T_world_camera":{"translation_m":[1,0,0],"quaternion_xyzw":[0,0,0,1]}})JSON" "\n");
  WriteFile(root / "tracking/object_tracks.jsonl",
      R"JSON({"schema_version":1,"track_id":"track-1","association_id":"association-1","label":"cup","source_pts_ns":0,"duration_ns":300000000,"coordinate_system":"hd_epic_multi_slam_world","interpolation":{"bbox":"linear_between_endpoint_annotations","world_position":"linear_between_endpoint_annotations","is_ground_truth_between_keyframes":false},"keyframes":[{"frame_index":0,"source_pts_ns":0,"bbox_video_uv":[0.1,0.2,0.3,0.4],"world_position_m":[0,0,2],"fixture":"counter","source_mask_id":"mask-1"},{"frame_index":2,"source_pts_ns":200000000,"bbox_video_uv":[0.2,0.3,0.4,0.5],"world_position_m":[1,0,2]}]})JSON" "\n");
  WriteFile(root / "tracking/mp4_to_vrs_time_ns.csv", "frame_index,source_pts_ns\n0,0\n");
}

void WriteY4m(const std::filesystem::path& path, int fps_numerator,
              int fps_denominator, std::size_t frame_count) {
  std::ostringstream y4m;
  y4m << "YUV4MPEG2 W2 H2 F" << fps_numerator << ':' << fps_denominator
      << " Ip A0:0 C420jpeg\n";
  for (std::size_t frame = 0; frame < frame_count; ++frame) {
    y4m << "FRAME\n";
    y4m << std::string(4, static_cast<char>(16 + frame % 200U));
    y4m << std::string(2, static_cast<char>(128));
  }
  WriteFile(path, y4m.str());
}

void Replace(const std::filesystem::path& path, std::string_view old_value,
             std::string_view new_value) {
  std::string contents = ReadFile(path);
  const auto position = contents.find(old_value);
  if (position == std::string::npos) throw std::runtime_error("test replacement target not found");
  contents.replace(position, old_value.size(), new_value);
  WriteFile(path, contents);
}

TimelineEvent MakeEvent(std::string id, InputType type, Nanoseconds pts,
                        Nanoseconds duration, int priority = 0) {
  TimelineEvent event;
  event.schema_version = 1;
  event.event_id = std::move(id);
  event.trace_id = "trace-" + event.event_id;
  event.type = type;
  event.source_pts_ns = pts;
  event.duration_ns = duration;
  event.priority = priority;
  event.payload = type == InputType::Text
                      ? EventPayload(TextPayload{"message", TextPresentation::Visual})
                      : EventPayload(PrimaryVideoPayload{"video/primary.y4m", "egocentric_camera_input"});
  return event;
}

void TestFrozenTypesAndJson() {
  constexpr std::array<InputType, 6> types = {InputType::PrimaryVideo, InputType::Annotation,
      InputType::Text, InputType::Image, InputType::PromptVideo, InputType::Audio};
  for (const auto type : types) CHECK(InputTypeFromString(ToString(type)) == type);
  CHECK(!InputTypeFromString("GAZE"));
  const auto value = json::Parse(R"({"s":"hello \u4e16\u754c","i":9223372036854775807,"a":[true,null,1.5]})");
  CHECK(value.At("s").AsString() == "hello 世界");
  CHECK(value.At("i").AsInt() == INT64_MAX);
  CHECK(value.At("a").AsArray().size() == 3U);
  CHECK(json::Parse("-9223372036854775808").AsInt() == INT64_MIN);
  CHECK(json::Parse("9223372036854775807").AsInt() == INT64_MAX);
  CheckThrows([&] { (void)json::Parse("-9223372036854775809"); });
  CheckThrows([&] { (void)json::Parse("9223372036854775808"); });
  CheckThrows([&] { (void)json::Parse("9.223372036854776e18").AsInt(); });
  CheckThrows([&] { (void)json::Parse(R"({"duplicate":1,"duplicate":2})"); });
  CheckThrows([&] { (void)json::Parse("01"); });
}

void TestTimestampConversion() {
  CHECK(SecondsToNanoseconds(1.25) == 1'250'000'000);
  CHECK(SecondsToNanoseconds(1.0 / 10.0) == 100'000'000);
  CheckThrows<std::invalid_argument>([] { (void)SecondsToNanoseconds(-1.0); });
}

void TestRendererBackendSelection() {
  CHECK(RendererBackendFromString("mock") == RendererBackendKind::Mock);
  CHECK(RendererBackendFromString("vulkan") == RendererBackendKind::Vulkan);
  CHECK(!RendererBackendFromString("openxr"));
  CHECK(!RendererBackendFromString("unknown"));
  RequireRendererBackend(RendererBackendKind::Mock);

  if (VulkanRendererCompiled()) {
    RequireRendererBackend(RendererBackendKind::Vulkan);
  } else {
    try {
      RequireRendererBackend(RendererBackendKind::Vulkan);
      throw AssertionError("disabled Vulkan backend selection was accepted");
    } catch (const std::runtime_error& error) {
      CHECK(std::string(error.what()).find("ENABLE_VULKAN=OFF") != std::string::npos);
    }
  }
}

void TestEpisodeLoadAndPayloads() {
  TempDir temporary;
  CreateEpisode(temporary.path());
  const Episode episode = EpisodeLoader().Load(temporary.path());
  CHECK(episode.manifest.input_types.size() == 6U);
  CHECK(episode.manifest.primary_video.width == 2);
  CHECK(episode.events.size() == 6U);
  CHECK(std::get<TextPayload>(episode.events[1].payload).text == "Cut the tomato");
  const auto& bbox = std::get<AnnotationPayload>(episode.events[3].payload);
  CHECK(bbox.primitive == AnnotationPrimitive::Bbox);
  CHECK(bbox.coordinate_space == CoordinateSpace::VideoUv);
  CHECK(bbox.geometry.size() == 4U);
  CHECK(!bbox.track_id);
  CHECK(!bbox.association_id);
  CHECK(!bbox.source_mask_id);
  CHECK(!bbox.track_sample_index);
  CHECK(!bbox.track_sample_role);
  CHECK(EpisodeLoader::ResolveAsset(temporary.path(), "images/prompt.png").is_absolute());
  CheckThrows<EpisodeError>([&] { (void)EpisodeLoader::ResolveAsset(temporary.path(), "../escape.png", false); });
  CheckThrows<EpisodeError>([&] { (void)EpisodeLoader::ResolveAsset(temporary.path(), "/absolute.png", false); });
  CheckThrows<EpisodeError>([&] { (void)EpisodeLoader::ResolveAsset(temporary.path(), "images//prompt.png", false); });

  TempDir tracked_annotation;
  CreateEpisode(tracked_annotation.path());
  Replace(
      tracked_annotation.path() / "timeline.jsonl", "\"label\":\"tomato\"",
      "\"label\":\"tomato\",\"track_id\":\"track-7\","
      "\"association_id\":\"association-8\",\"source_mask_id\":\"mask-9\","
      "\"track_sample_index\":3,\"track_sample_role\":\"movement_end\"");
  const Episode tracked_episode =
      EpisodeLoader().Load(tracked_annotation.path());
  const auto& tracked_bbox =
      std::get<AnnotationPayload>(tracked_episode.events[3].payload);
  CHECK(tracked_bbox.track_id == std::optional<std::string>("track-7"));
  CHECK(tracked_bbox.association_id ==
        std::optional<std::string>("association-8"));
  CHECK(tracked_bbox.source_mask_id ==
        std::optional<std::string>("mask-9"));
  CHECK(tracked_bbox.track_sample_index == std::optional<int>(3));
  CHECK(tracked_bbox.track_sample_role ==
        std::optional<std::string>("movement_end"));
}

void TestOptionalTrackingSidecarLoad() {
  TempDir legacy;
  CreateEpisode(legacy.path());
  CHECK(!EpisodeLoader().Load(legacy.path()).tracking_data.has_value());

  TempDir tracked;
  CreateEpisode(tracked.path());
  AddTrackingSidecars(tracked.path());
  const Episode episode = EpisodeLoader().Load(tracked.path());
  CHECK(episode.tracking_data.has_value());
  const TrackingData& tracking = *episode.tracking_data;
  CHECK(tracking.coordinate_system == "hd_epic_multi_slam_world");
  CHECK(tracking.camera_calibration.projection_model == "FisheyeRadTanThinPrism");
  CHECK((tracking.camera_calibration.target_image_size == std::array<int, 2>{2, 2}));
  CHECK(tracking.camera_calibration.image_rotation_degrees_cw == 0);
  CHECK(tracking.camera_calibration.projection_parameters[0] == 1.0);
  CHECK(tracking.camera_poses.size() == 3U);
  CHECK(tracking.camera_poses[0].valid && tracking.camera_poses[0].T_world_camera);
  CHECK(!tracking.camera_poses[1].valid && !tracking.camera_poses[1].T_world_camera);
  CHECK(tracking.camera_poses[1].invalid_reason == "no_pose");
  CHECK(tracking.object_tracks.size() == 1U);
  CHECK(tracking.object_tracks[0].track_id == "track-1");
  CHECK(tracking.object_tracks[0].association_id == "association-1");
  CHECK(!tracking.object_tracks[0].interpolation_is_ground_truth);
  CHECK(tracking.object_tracks[0].keyframes[0].world_position_m.has_value());

  TempDir legacy_rotation;
  CreateEpisode(legacy_rotation.path());
  AddTrackingSidecars(legacy_rotation.path());
  Replace(legacy_rotation.path() / "tracking/camera_calibration.json",
          ",\"image_rotation_degrees_cw\":0", "");
  const Episode legacy_rotation_episode = EpisodeLoader().Load(legacy_rotation.path());
  CHECK(legacy_rotation_episode.tracking_data->camera_calibration.image_rotation_degrees_cw == 90);

  TempDir invalid_rotation;
  CreateEpisode(invalid_rotation.path());
  AddTrackingSidecars(invalid_rotation.path());
  Replace(invalid_rotation.path() / "tracking/camera_calibration.json",
          "\"image_rotation_degrees_cw\":0", "\"image_rotation_degrees_cw\":45");
  CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(invalid_rotation.path()); });

  TempDir nonsquare_quarter_turn;
  CreateEpisode(nonsquare_quarter_turn.path());
  AddTrackingSidecars(nonsquare_quarter_turn.path());
  Replace(nonsquare_quarter_turn.path() / "manifest.json",
          "\"width\":2,\"height\":2", "\"width\":3,\"height\":2");
  Replace(nonsquare_quarter_turn.path() / "tracking/camera_calibration.json",
          "\"target_image_size\":[2,2]", "\"target_image_size\":[3,2]");
  Replace(nonsquare_quarter_turn.path() / "tracking/camera_calibration.json",
          "\"image_rotation_degrees_cw\":0", "\"image_rotation_degrees_cw\":90");
  CheckThrows<EpisodeError>([&] {
    (void)EpisodeLoader().Load(nonsquare_quarter_turn.path());
  });

  TempDir duplicate_pose;
  CreateEpisode(duplicate_pose.path());
  AddTrackingSidecars(duplicate_pose.path());
  Replace(duplicate_pose.path() / "tracking/camera_poses.jsonl",
          "\"frame_index\":1,\"source_pts_ns\":100000000",
          "\"frame_index\":1,\"source_pts_ns\":0");
  CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(duplicate_pose.path()); });

  TempDir out_of_order_keyframe;
  CreateEpisode(out_of_order_keyframe.path());
  AddTrackingSidecars(out_of_order_keyframe.path());
  Replace(out_of_order_keyframe.path() / "tracking/object_tracks.jsonl",
          "\"frame_index\":0,\"source_pts_ns\":0",
          "\"frame_index\":0,\"source_pts_ns\":250000000");
  CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(out_of_order_keyframe.path()); });
}

void TestSchemaFailures() {
  for (const std::string& invalid_tracking_metadata : {
           "\"track_id\":7",
           "\"association_id\":false",
           "\"source_mask_id\":[]",
           "\"track_sample_index\":\"zero\"",
           "\"track_sample_role\":null",
       }) {
    TempDir temporary;
    CreateEpisode(temporary.path());
    Replace(temporary.path() / "timeline.jsonl", "\"label\":\"tomato\"",
            "\"label\":\"tomato\"," + invalid_tracking_metadata);
    CheckThrows<EpisodeError>(
        [&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary;
    CreateEpisode(temporary.path());
    Replace(temporary.path() / "timeline.jsonl", "\"label\":\"tomato\"",
            "\"label\":\"tomato\",\"track_sample_index\":-1");
    CheckThrows<EpisodeError>(
        [&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "manifest.json", "\"width\":2", "\"width\":0");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "timeline.jsonl", "\"primitive\":\"bbox\"",
            "\"primitive\":\"region\"");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "manifest.json", "\"AUDIO\"", "\"GAZE\"");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "timeline.jsonl", "[0.1,0.2,0.7,0.8]", "[0.1,0.2,1.7,0.8]");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "timeline.jsonl", "\"presentation\":\"both\"", "\"presentation\":\"silent\"");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    std::filesystem::remove(temporary.path() / "images/prompt.png");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    auto lines = TimelineLines();
    std::swap(lines[0], lines[5]);
    std::ostringstream timeline;
    for (const auto& line : lines) timeline << line << '\n';
    WriteFile(temporary.path() / "timeline.jsonl", timeline.str());
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "timeline.jsonl", "\"duration_ns\":100000000", "\"duration_ns\":0");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "manifest.json", "\"authentic_hd_epic_ground_truth\":false",
            "\"authentic_hd_epic_ground_truth\":true");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "timeline.jsonl", "\"priority\":0", "\"priority\":-1");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "timeline.jsonl", "\"type\":\"PRIMARY_VIDEO\",\"role\":\"egocentric_camera_input\"",
            "\"type\":\"PRIMARY_VIDEO\",\"role\":\"camera\"");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "timeline.jsonl",
            "\"coordinate_space\":\"video_uv\",\"geometry\":[0.1,0.2,0.7,0.8]",
            "\"coordinate_space\":\"video_pixel\",\"geometry\":[0,0,3,2]");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "timeline.jsonl", "\"placement\":\"picture_in_picture\"",
            "\"placement\":\"pip_top_right\"");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "manifest.json", "\"width\":2,\"height\":2",
            "\"width\":20000,\"height\":20000");
    CheckThrows<EpisodeError>([&] { (void)EpisodeLoader().Load(temporary.path()); });
  }
}

void TestQueuesAndCleanShutdown() {
  BoundedQueue<EncodedVideoPacket> packets(1);
  EncodedVideoPacket first; first.packet_id = 1;
  EncodedVideoPacket second; second.packet_id = 2;
  CHECK(packets.TryPush(first));
  CHECK(!packets.TryPush(second));
  CHECK(packets.Pop()->packet_id == 1U);
  CHECK(packets.TryPush(second));
  packets.Close();
  CHECK(!packets.Push(first));
  CHECK(packets.Pop()->packet_id == 2U);
  CHECK(!packets.Pop());

  BoundedQueue<VideoFrame> frames(2);
  VideoFrame frame; frame.frame_id = 7;
  CHECK(frames.Push(frame));
  CHECK(frames.Pop()->frame_id == 7U);

  BoundedQueue<int> waiting(1);
  auto blocked_pop = std::async(std::launch::async, [&] { return waiting.Pop(); });
  CHECK(blocked_pop.wait_for(std::chrono::milliseconds(10)) == std::future_status::timeout);
  waiting.Close();
  CHECK(blocked_pop.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
  CHECK(!blocked_pop.get());
}

void TestFileSourceAndDecoder() {
  TempDir temporary;
  CreateEpisode(temporary.path());
  VideoSourceConfig config{temporary.path() / "video/primary.y4m", "y4m", "rawvideo",
                           2, 2, 10.0, 0, 300'000'000, 1024};
  FileVideoSource source;
  CHECK(source.Open(config));
  auto packet = source.ReadPacket();
  CHECK(packet && packet->packet_id == 0U && packet->bytes.size() == 6U);
  Y4mCpuDecoder decoder;
  CHECK(decoder.Open(VideoStreamInfo{"y4m", "rawvideo", 2, 2, 10.0}));
  auto frames = decoder.Decode(*packet);
  CHECK(frames && frames->size() == 1U);
  CHECK(frames->front().pixel_format == PixelFormat::Rgba8);
  CHECK(frames->front().frame_buffer.bytes.size() == 16U);
  CHECK(frames->front().frame_buffer.bytes[0] == 0U);
  CHECK(source.ReadPacket()->source_pts_ns == 100'000'000);
  CHECK(source.Seek(100'000'000));
  CHECK(source.ReadPacket()->source_pts_ns == 100'000'000);
  source.Close();
  CHECK(!source.ReadPacket());
  CHECK(!source.LastError().empty());

  for (const std::string& bad_header : {
           std::string("YUV4MPEG2 W2junk H2 F10:1 C420jpeg\n"),
           std::string("YUV4MPEG2 W2 H2 F10:1 C420p10\n"),
           std::string("YUV4MPEG2 W2 H2 C420jpeg\n")}) {
    const auto bad_path = temporary.path() / ("video/bad-" + std::to_string(bad_header.size()) +
                                               "-" + std::to_string(bad_header[12]) + ".y4m");
    WriteFile(bad_path, bad_header + "FRAME\n" + std::string(6, '\0'));
    config.path = bad_path;
    CHECK(!source.Open(config));
    CHECK(!source.LastError().empty());
  }

  const auto huge_path = temporary.path() / "video/huge.y4m";
  WriteFile(huge_path, "YUV4MPEG2 W20000 H20000 F10:1 C420jpeg\n");
  config.path = huge_path;
  config.width = 20'000;
  config.height = 20'000;
  CHECK(!source.Open(config));
  CHECK(source.LastError().find("frame-pixel limit") != std::string::npos);
  CHECK(!decoder.Open(VideoStreamInfo{"y4m", "rawvideo", 20'000, 20'000, 10.0}));

  MockVideoDecoder model;
  CHECK(model.Open(VideoStreamInfo{"mp4", "h264", 2, 2, 10.0}));
  CHECK(!model.ProducesDecodedPixels());
  const auto modeled_frames = model.Decode(*packet);
  CHECK(modeled_frames && modeled_frames->size() == 1U);
  CHECK(modeled_frames->front().pixel_format == PixelFormat::EncodedBytes);
}

void TestRationalFileSourceTiming() {
  TempDir temporary;
  const auto y4m_path = temporary.path() / "video/one-second-30fps.y4m";
  WriteY4m(y4m_path, 30, 1, 30);

  VideoSourceConfig config{y4m_path, "y4m", "rawvideo", 2, 2, 30.0,
                           0, 1'000'000'000, 1024};
  FileVideoSource source;
  CHECK(source.Open(config));
  for (std::uint64_t frame = 0; frame < 30U; ++frame) {
    const auto packet = source.ReadPacket();
    const auto expected_pts = static_cast<Nanoseconds>(frame * 1'000'000'000ULL / 30U);
    const auto expected_end = static_cast<Nanoseconds>((frame + 1U) * 1'000'000'000ULL / 30U);
    CHECK(packet && packet->packet_id == frame);
    CHECK(packet->source_pts_ns == expected_pts);
    CHECK(packet->duration_ns == expected_end - expected_pts);
  }
  CHECK(!source.ReadPacket());
  CHECK(source.LastError().empty());

  CHECK(source.Seek(33'333'333));
  auto packet = source.ReadPacket();
  CHECK(packet && packet->packet_id == 1U && packet->source_pts_ns == 33'333'333);
  CHECK(source.Seek(999'999'999));
  packet = source.ReadPacket();
  CHECK(packet && packet->packet_id == 29U && packet->source_pts_ns == 966'666'666);
  CHECK(source.Seek(1'000'000'000));
  CHECK(!source.ReadPacket());
  CHECK(source.LastError().empty());

  const auto fractional_path = temporary.path() / "video/fractional-rate.y4m";
  WriteY4m(fractional_path, 30'000, 1'001, 3);
  config.path = fractional_path;
  config.frame_rate = 30'000.0 / 1'001.0;
  config.duration_ns = 100'100'000;
  CHECK(source.Open(config));
  const std::array<Nanoseconds, 3> expected_pts{0, 33'366'666, 66'733'333};
  const std::array<Nanoseconds, 3> expected_durations{33'366'666, 33'366'667, 33'366'667};
  for (std::size_t frame = 0; frame < expected_pts.size(); ++frame) {
    packet = source.ReadPacket();
    CHECK(packet && packet->source_pts_ns == expected_pts[frame]);
    CHECK(packet->duration_ns == expected_durations[frame]);
  }
  CHECK(!source.ReadPacket());
  CHECK(source.LastError().empty());

  const auto compressed_path = temporary.path() / "video/modeled.mp4";
  WriteFile(compressed_path, std::string(300, 'x'));
  config.path = compressed_path;
  config.container = "mp4";
  config.codec = "h264";
  config.frame_rate = 30.0;
  config.duration_ns = 1'000'000'000;
  config.modeled_packet_count = 30;
  CHECK(source.Open(config));
  for (std::uint64_t frame = 0; frame < 30U; ++frame) {
    packet = source.ReadPacket();
    CHECK(packet && packet->packet_id == frame);
    CHECK(packet->source_pts_ns ==
          static_cast<Nanoseconds>(frame * 1'000'000'000ULL / 30U));
  }
  CHECK(!source.ReadPacket());
  CHECK(source.LastError().empty());
}

void TestSchedulerAndReplayControl() {
  std::vector<TimelineEvent> events;
  events.push_back(MakeEvent("low", InputType::Text, 0, 100, 1));
  events.push_back(MakeEvent("high", InputType::Text, 0, 200, 5));
  events.push_back(MakeEvent("later", InputType::Text, 150, 100, 1));
  TimelineScheduler scheduler(events);
  auto update = scheduler.Update(0);
  CHECK(update.activated.size() == 2U && update.activated[0]->event_id == "high");
  CHECK(update.active.size() == 2U);
  update = scheduler.Update(100);
  CHECK(update.expired.size() == 1U && update.expired[0]->event_id == "low");
  scheduler.Pause();
  update = scheduler.Update(175);
  CHECK(update.master_pts_ns == 100);
  scheduler.Resume();
  update = scheduler.Update(175);
  CHECK(update.activated.size() == 1U && update.activated[0]->event_id == "later");
  update = scheduler.Seek(50);
  CHECK(update.active.size() == 2U);
  CheckThrows<std::invalid_argument>([&] { (void)scheduler.Update(25); });

  ReplayClock realtime(ReplayMode::Realtime, 1000);
  realtime.Start(10'000);
  CHECK(realtime.CurrentPts(10'100) == 100);
  realtime.Pause(10'200);
  CHECK(realtime.CurrentPts(99'000) == 200);
  realtime.Resume(20'000);
  CHECK(realtime.CurrentPts(20'100) == 300);
  realtime.Seek(50, 30'000);
  realtime.Pause(30'000);
  CHECK(realtime.Step(100) == 150);
  ReplayClock deterministic(ReplayMode::Deterministic, 1000);
  deterministic.Start(0);
  deterministic.AdvanceDeterministic(500);
  CHECK(deterministic.CurrentPts(100'000) == 500);
}

void TestReplayWindowControlsFiltersAndGenerations() {
  const ReplayWindow whole = ResolveReplayWindow(1'000, 0);
  CHECK(whole.begin_ns == 0 && whole.end_ns == 1'000);
  const ReplayWindow clipped = ResolveReplayWindow(1'000, 250, 300);
  CHECK(clipped.begin_ns == 250 && clipped.end_ns == 550);
  const ReplayWindow capped = ResolveReplayWindow(1'000, 250, 5'000);
  CHECK(capped.begin_ns == 250 && capped.end_ns == 1'000);
  CheckThrows<std::invalid_argument>([] { (void)ResolveReplayWindow(0, 0); });
  CheckThrows<std::out_of_range>([] { (void)ResolveReplayWindow(1'000, -1); });
  CheckThrows<std::out_of_range>([] { (void)ResolveReplayWindow(1'000, 1'000); });
  CheckThrows<std::invalid_argument>([] {
    (void)ResolveReplayWindow(1'000, 0, Nanoseconds{0});
  });

  ReplayControlState state;
  const ReplayWindow window{100, 1'000};
  auto update = ApplyReplayControl(
      state, {ReplayControlAction::TogglePause, 0}, 500, window, 30);
  CHECK(state.paused && update.pause_changed && update.redraw_requested);
  update = ApplyReplayControl(
      state, {ReplayControlAction::StepForward, 0}, 500, window, 30);
  CHECK(update.seek_target_ns == 530);
  update = ApplyReplayControl(
      state,
      {ReplayControlAction::SeekRelative, std::numeric_limits<Nanoseconds>::max()},
      500, window, 30);
  CHECK(update.seek_target_ns == 999);
  update = ApplyReplayControl(
      state,
      {ReplayControlAction::SeekRelative, std::numeric_limits<Nanoseconds>::min()},
      500, window, 30);
  CHECK(update.seek_target_ns == 100);

  update = ApplyReplayControl(
      state, {ReplayControlAction::TogglePause, 0}, 500, window, 30);
  CHECK(!state.paused && update.pause_changed && update.redraw_requested);
  update = ApplyReplayControl(
      state, {ReplayControlAction::StepForward, 0}, 500, window, 30);
  CHECK(!update.seek_target_ns);
  update = ApplyReplayControl(
      state, {ReplayControlAction::ToggleGeometry, 0}, 500, window, 30);
  CHECK(!state.show_annotation_geometry && update.redraw_requested);
  update = ApplyReplayControl(
      state, {ReplayControlAction::ToggleLabels, 0}, 500, window, 30);
  CHECK(!state.show_annotation_labels && update.redraw_requested);
  update = ApplyReplayControl(
      state, {ReplayControlAction::RequestClose, 0}, 500, window, 30);
  CHECK(state.close_requested);
  CheckThrows<std::invalid_argument>([&] {
    (void)ApplyReplayControl(state, {ReplayControlAction::TogglePause, 0},
                             500, {100, 100}, 30);
  });
  CheckThrows<std::invalid_argument>([&] {
    (void)ApplyReplayControl(state, {ReplayControlAction::TogglePause, 0},
                             500, window, 0);
  });

  TimelineEvent annotation;
  annotation.type = InputType::Annotation;
  AnnotationPayload annotation_payload;
  annotation_payload.label = "Tomato";
  annotation.payload = annotation_payload;
  CHECK(MatchesAnnotationLabelFilter(annotation, {}));
  CHECK(MatchesAnnotationLabelFilter(annotation, {"knife", "tOmAtO"}));
  CHECK(!MatchesAnnotationLabelFilter(annotation, {"tom", "tomatoes"}));
  TimelineEvent text;
  text.type = InputType::Text;
  text.payload = TextPayload{"Tomato", TextPresentation::Visual};
  CHECK(MatchesAnnotationLabelFilter(text, {"not-a-match"}));

  ReplayGenerationGate generations;
  CHECK(!generations.Accepts(0));
  const std::uint64_t first = generations.BeginNext();
  CHECK(first == 1U && generations.Accepts(first));
  const std::uint64_t second = generations.BeginNext();
  CHECK(second == 2U && generations.Accepts(second));
  CHECK(!generations.Accepts(first));
}

void TestFrameSynchronization() {
  FrameSynchronizer synchronizer(2);
  VideoFrame zero; zero.frame_id = 0; zero.source_pts_ns = 0;
  VideoFrame hundred; hundred.frame_id = 1; hundred.source_pts_ns = 100;
  synchronizer.Push(zero);
  synchronizer.Push(hundred);
  CHECK(synchronizer.Select(50)->frame_id == 0U);
  CHECK(synchronizer.Select(100)->frame_id == 1U);
  VideoFrame old; old.source_pts_ns = 50;
  CheckThrows<std::invalid_argument>([&] { synchronizer.Push(old); });
  synchronizer.Reset();
  VideoFrame future; future.frame_id = 3; future.source_pts_ns = 110;
  synchronizer.Push(future);
  CHECK(!synchronizer.Select(100, 5));
  CHECK(synchronizer.Select(100, 10)->frame_id == 3U);
}

void TestProjectedTrackingAnchorRenderModel() {
  Episode episode;
  MockRendererBackend renderer;
  CHECK(renderer.Initialize(episode));

  VideoFrame frame;
  frame.frame_id = 4;
  RenderModel tracked;
  tracked.primary_frame = &frame;
  tracked.tracked_anchors.push_back(
      TrackedAnchorRender{"track-7", "tracked mug", 0.25, 0.75, true});
  const RenderResult first = renderer.Present(tracked);
  CHECK(first.rendered_event_ids.size() == 1U);
  CHECK(first.rendered_event_ids.front() == "tracking:track-7");
  CHECK(renderer.presentations().back().tracked_anchor_ids ==
        std::vector<std::string>{"track-7"});
  CHECK(renderer.presentations().back().tracked_anchor_labels ==
        std::vector<std::string>{"tracked mug (approx.)"});
  CHECK(renderer.presentations().back().tracked_anchor_inside_active_bbox ==
        std::vector<std::optional<bool>>{std::nullopt});
  CHECK(first.tracked_anchors_inside_bbox == 0U);
  CHECK(first.tracked_anchors_outside_bbox == 0U);
  CHECK(TrackedAnchorDisplayLabel(
            TrackedAnchorRender{"endpoint", "tracked mug", 0.25, 0.75, false}) ==
        "tracked mug");

  RenderModel classified;
  classified.primary_frame = &frame;
  classified.tracked_anchors.push_back(
      TrackedAnchorRender{"inside", "tracked mug", 0.20, 0.30, false, true});
  classified.tracked_anchors.push_back(
      TrackedAnchorRender{"outside", "tracked mug", 0.80, 0.70, false, false});
  const RenderResult classified_result = renderer.Present(classified);
  CHECK(classified_result.tracked_anchors_inside_bbox == 1U);
  CHECK(classified_result.tracked_anchors_outside_bbox == 1U);
  CHECK(renderer.presentations().back().tracked_anchor_inside_active_bbox ==
        std::vector<std::optional<bool>>({true, false}));

  RenderModel hidden = tracked;
  hidden.show_annotation_geometry = false;
  hidden.show_annotation_labels = false;
  const RenderResult hidden_result = renderer.Present(hidden);
  CHECK(hidden_result.rendered_event_ids.empty());
  CHECK(hidden_result.tracked_anchors_inside_bbox == 0U);
  CHECK(hidden_result.tracked_anchors_outside_bbox == 0U);
  RenderModel filtered = tracked;
  filtered.annotation_label_filters = {"different object"};
  const RenderResult filtered_result = renderer.Present(filtered);
  CHECK(filtered_result.rendered_event_ids.empty());
  CHECK(filtered_result.tracked_anchors_inside_bbox == 0U);
  CHECK(filtered_result.tracked_anchors_outside_bbox == 0U);

  // A missing/invalid current-frame pose is represented by a freshly empty
  // collection; the renderer must not carry the prior frame's anchor forward.
  RenderModel invalid_pose_frame;
  invalid_pose_frame.primary_frame = &frame;
  const RenderResult second = renderer.Present(invalid_pose_frame);
  CHECK(second.rendered_event_ids.empty());
  CHECK(second.tracked_anchors_inside_bbox == 0U);
  CHECK(second.tracked_anchors_outside_bbox == 0U);
  CHECK(renderer.presentations().back().tracked_anchor_ids.empty());
}

void TestDispatchAndTrace() {
  TempDir temporary;
  CreateEpisode(temporary.path());
  const Episode episode = EpisodeLoader().Load(temporary.path());
  MockRendererBackend renderer;
  MockAudioBackend audio;
  CHECK(renderer.Initialize(episode));
  CHECK(audio.Initialize(episode));
  MultimodalEventDispatcher dispatcher(renderer, audio);
  TimelineScheduler scheduler(episode.events);
  const auto update = scheduler.Update(0);
  const auto audio_dispatch = dispatcher.DispatchActivated(update.activated);
  CHECK(dispatcher.dispatch_count(InputType::PrimaryVideo) == 1U);
  CHECK(dispatcher.dispatch_count(InputType::Text) == 1U);
  CHECK(audio_dispatch.size() == 1U);
  VideoFrame frame; frame.frame_id = 10; frame.source_pts_ns = 0;
  frame.pixel_format = PixelFormat::Rgba8;
  auto render = dispatcher.Present(frame, 0, update.active);
  CHECK(render.render_done_ns >= render.render_start_ns);
  CHECK(render.presented);
  CHECK(render.rendered_event_ids.size() == 2U);
  CHECK(renderer.presentations().size() == 1U);
  CHECK(renderer.presentations()[0].visual_event_ids.size() == 2U);  // text + image, never PrimaryVideo
  render.tracked_anchors_inside_bbox = 2U;
  render.tracked_anchors_outside_bbox = 3U;

  const auto trace_path = temporary.path() / "trace/output.jsonl";
  {
    TraceLogger trace(trace_path);
    // Zero is the explicit unavailable sentinel for a packet-to-frame
    // association that a reordered decoder could not establish.
    frame.packet_ingress_ns = 0;
    frame.decode_start_ns = 2;
    frame.decode_done_ns = 3;
    frame.frame_queue_enter_ns = 4;
    trace.RecordFrame(frame, 7, 5, render, "mock");
    EventTraceTimes event_times; event_times.cpu_ready_ns = 6;
    trace.RecordEvent(episode.events.front(), event_times, "mock");
    trace.RecordAudio(*audio_dispatch.front().event, audio_dispatch.front().result, "mock_audio");
    CHECK(trace.records_written() == 3U);
  }
  std::ifstream lines(trace_path);
  std::string line;
  std::size_t count = 0;
  bool saw_missing_gpu = false;
  bool saw_missing_packet_association = false;
  bool saw_truthful_frame = false;
  bool saw_truthful_audio = false;
  while (std::getline(lines, line)) {
    const auto record = json::Parse(line);
    if (record.Find("t_gpu_ready_ns")) saw_missing_gpu = record.At("t_gpu_ready_ns").IsNull();
    if (record.At("record_type").AsString() == "primary_video_frame") {
      saw_missing_packet_association = record.At("t_packet_ingress_ns").IsNull();
      saw_truthful_frame = record.At("master_pts_ns").AsInt() == 7 &&
                           record.At("decoded_pixels").AsBool() &&
                           !record.At("decode_modeled").AsBool() &&
                           record.At("tracking_anchors_inside_bbox").AsInt() == 2 &&
                           record.At("tracking_anchors_outside_bbox").AsInt() == 3;
    }
    if (record.At("record_type").AsString() == "audio_event") {
      saw_truthful_audio = record.At("t_audio_decode_start_ns").IsNull() &&
                            record.At("t_audio_decode_done_ns").IsNull() &&
                            record.At("audio_callback_simulated").AsBool();
    }
    ++count;
  }
  CHECK(count == 3U);
  CHECK(saw_missing_gpu);
  CHECK(saw_missing_packet_association);
  CHECK(saw_truthful_frame);
  CHECK(saw_truthful_audio);
  audio.Shutdown();
  renderer.Shutdown();
}

void TestEndToEndApplication() {
  TempDir temporary;
  CreateEpisode(temporary.path() / "episode");
  ApplicationConfig config;
  config.episode_path = temporary.path() / "episode";
  config.trace_path = temporary.path() / "run-trace.jsonl";
  config.packet_queue_capacity = 1;
  config.frame_queue_capacity = 1;
  const RunSummary summary = MockApplication().Run(config);
  CHECK(summary.decoder == "y4m_cpu_rgba");
  CHECK(summary.decoded_pixels);
  CHECK(summary.completed);
  CHECK(summary.packets_read == 3U && summary.frames_decoded == 3U);
  CHECK(summary.frames_presented == 4U);  // 3 frame PTS plus the 250 ms tail-event checkpoint.
  CHECK(summary.active_events_at_end == 0U);
  CHECK(summary.dispatched_by_type[0] == 1U);
  CHECK(summary.dispatched_by_type[1] == 1U);
  CHECK(summary.dispatched_by_type[2] == 1U);
  CHECK(summary.dispatched_by_type[3] == 1U);
  CHECK(summary.dispatched_by_type[4] == 1U);
  CHECK(summary.dispatched_by_type[5] == 1U);
  CHECK(summary.trace_records >= 9U);
  CHECK(std::filesystem::is_regular_file(config.trace_path));

  std::ifstream trace(config.trace_path);
  std::string line;
  bool saw_tail_presentation = false;
  bool saw_tail_audio = false;
  while (std::getline(trace, line)) {
    const auto record = json::Parse(line);
    const auto type = record.At("record_type").AsString();
    if (type == "primary_video_frame" && record.At("master_pts_ns").AsInt() == 250'000'000) {
      saw_tail_presentation = record.At("source_pts_ns").AsInt() == 200'000'000;
    }
    if (type == "audio_event" && record.At("event_id").AsString() == "audio") {
      saw_tail_audio = record.At("source_pts_ns").AsInt() == 250'000'000 &&
                       record.At("audio_callback_simulated").AsBool() &&
                       record.At("t_audio_decode_start_ns").IsNull();
    }
  }
  CHECK(saw_tail_presentation);
  CHECK(saw_tail_audio);
}

void TestGroundTruthGatedTrackingApplication() {
  TempDir temporary;
  const auto episode_path = temporary.path() / "episode";
  CreateEpisode(episode_path);
  AddTrackingSidecars(episode_path);

  // Put the first exact world sample on the middle decoded frame, give that
  // frame a valid pose, and bind the existing bbox to the track by provenance.
  // Frames at 0 and 200 ms are therefore immediately before and after the
  // half-open [100, 200) ms gate.
  Replace(episode_path / "tracking/object_tracks.jsonl",
          "\"frame_index\":0,\"source_pts_ns\":0",
          "\"frame_index\":1,\"source_pts_ns\":100000000");
  Replace(
      episode_path / "tracking/camera_poses.jsonl",
      R"JSON({"schema_version":1,"frame_index":1,"source_pts_ns":100000000,"vrs_device_time_ns":100001000,"valid":false,"invalid_reason":"no_pose"})JSON",
      R"JSON({"schema_version":1,"frame_index":1,"source_pts_ns":100000000,"vrs_device_time_ns":100001000,"valid":true,"T_world_device":{"translation_m":[0,0,0],"quaternion_xyzw":[0,0,0,1]},"T_world_camera":{"translation_m":[0,0,0],"quaternion_xyzw":[0,0,0,1]}})JSON");
  Replace(episode_path / "manifest.json",
          "\"valid_pose_count\":2,\"invalid_pose_count\":1",
          "\"valid_pose_count\":3,\"invalid_pose_count\":0");
  Replace(
      episode_path / "timeline.jsonl", "\"label\":\"tomato\"",
      "\"label\":\"cup\",\"track_id\":\"track-1\","
      "\"association_id\":\"association-1\",\"source_mask_id\":\"mask-1\","
      "\"track_sample_index\":0,\"track_sample_role\":\"movement_start\"");

  ApplicationConfig gated;
  gated.episode_path = episode_path;
  gated.trace_path = temporary.path() / "gated-trace.jsonl";
  gated.ground_truth_gated_tracking = true;
  const RunSummary gated_summary = MockApplication().Run(gated);
  CHECK(gated_summary.tracking_anchors_rendered == 1U);
  CHECK(gated_summary.tracking_anchors_inside_bbox == 1U);
  CHECK(gated_summary.tracking_anchors_outside_bbox == 0U);

  std::ifstream trace(gated.trace_path);
  std::string line;
  std::size_t before_count = 0;
  std::size_t during_count = 0;
  std::size_t after_count = 0;
  while (std::getline(trace, line)) {
    const auto record = json::Parse(line);
    if (record.At("record_type").AsString() != "primary_video_frame") continue;
    const auto source_pts_ns = record.At("source_pts_ns").AsInt();
    const auto classified =
        static_cast<std::size_t>(
            record.At("tracking_anchors_inside_bbox").AsInt() +
            record.At("tracking_anchors_outside_bbox").AsInt());
    if (source_pts_ns == 0) before_count += classified;
    if (source_pts_ns == 100'000'000) during_count += classified;
    if (source_pts_ns == 200'000'000) after_count += classified;
  }
  CHECK(before_count == 0U);
  CHECK(during_count == 1U);
  CHECK(after_count == 0U);

  // The opt-in flag deliberately leaves the existing projection behavior
  // untouched for callers that have not selected this demo mode.
  ApplicationConfig legacy = gated;
  legacy.trace_path = temporary.path() / "legacy-trace.jsonl";
  legacy.ground_truth_gated_tracking = false;
  const RunSummary legacy_summary = MockApplication().Run(legacy);
  CHECK(legacy_summary.tracking_anchors_rendered >
        gated_summary.tracking_anchors_rendered);
  CHECK(legacy_summary.tracking_anchors_inside_bbox == 0U);
  CHECK(legacy_summary.tracking_anchors_outside_bbox == 0U);
}

void TestBoundedReplayStopsWithoutDeadlock() {
  TempDir temporary;
  CreateEpisode(temporary.path() / "episode");
  ApplicationConfig config;
  config.episode_path = temporary.path() / "episode";
  config.trace_path = temporary.path() / "bounded-trace.jsonl";
  config.packet_queue_capacity = 1;
  config.frame_queue_capacity = 1;
  config.max_presented_frames = 1;

  auto run = std::async(std::launch::async, [config] {
    return ReplayApplication().Run(config);
  });
  CHECK(run.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  const RunSummary summary = run.get();
  CHECK(summary.backend == "mock");
  CHECK(summary.frames_presented == 1U);
  CHECK(!summary.completed);
  CHECK(summary.trace_records > 0U);
}

void TestModeledCompressedPacketCountRoundingAndValidation() {
  CHECK(CalculateModeledPacketCount(1'000'000'000, 30.0) == 30U);
  CHECK(CalculateModeledPacketCount(396'266'666'667, 30.0) == 11'888U);
  CHECK(CalculateModeledPacketCount(1'001'000'000, 30'000.0 / 1'001.0) == 30U);

  // A one-nanosecond serialization error on either side of an exact frame
  // boundary must not create or remove a modeled packet.
  CHECK(CalculateModeledPacketCount(999'999'999, 30.0) == 30U);
  CHECK(CalculateModeledPacketCount(1'000'000'001, 30.0) == 30U);

  // Verify nearest-frame behavior on either side of the half-frame threshold.
  CHECK(CalculateModeledPacketCount(983'333'333, 30.0) == 29U);
  CHECK(CalculateModeledPacketCount(983'333'334, 30.0) == 30U);
  CHECK(CalculateModeledPacketCount(1, 0.001) == 1U);

  CheckThrows<std::invalid_argument>([] { (void)CalculateModeledPacketCount(0, 30.0); });
  CheckThrows<std::invalid_argument>([] { (void)CalculateModeledPacketCount(-1, 30.0); });
  CheckThrows<std::invalid_argument>([] { (void)CalculateModeledPacketCount(1, 0.0); });
  CheckThrows<std::invalid_argument>([] { (void)CalculateModeledPacketCount(1, -30.0); });
  CheckThrows<std::invalid_argument>([] {
    (void)CalculateModeledPacketCount(1, std::numeric_limits<double>::infinity());
  });
  CheckThrows<std::invalid_argument>([] {
    (void)CalculateModeledPacketCount(1, std::numeric_limits<double>::quiet_NaN());
  });
  CheckThrows<std::overflow_error>([] {
    (void)CalculateModeledPacketCount(std::numeric_limits<Nanoseconds>::max(),
                                      std::numeric_limits<double>::max());
  });

  TempDir temporary;
  const auto episode_path = temporary.path() / "episode";
  CreateEpisode(episode_path);
  Replace(episode_path / "manifest.json", "\"path\":\"video/primary.y4m\"",
          "\"path\":\"video/primary.mp4\"");
  Replace(episode_path / "manifest.json", "\"container\":\"y4m\",\"codec\":\"rawvideo\"",
          "\"container\":\"mp4\",\"codec\":\"h264\"");
  Replace(episode_path / "manifest.json", "\"frame_rate\":10.0", "\"frame_rate\":30.0");
  Replace(episode_path / "manifest.json", "\"duration_ns\":300000000",
          "\"duration_ns\":396266666667");
  Replace(episode_path / "timeline.jsonl", "\"duration_ns\":300000000",
          "\"duration_ns\":396266666667");
  Replace(episode_path / "timeline.jsonl", "\"asset_path\":\"video/primary.y4m\"",
          "\"asset_path\":\"video/primary.mp4\"");
  WriteFile(episode_path / "video/primary.mp4", std::string(11'888, 'x'));

  ApplicationConfig config;
  config.episode_path = episode_path;
  config.trace_path = temporary.path() / "modeled-trace.jsonl";
  config.packet_queue_capacity = 1;
  config.frame_queue_capacity = 1;
#if MMD_ENABLE_FFMPEG_DECODER
  // An FFmpeg-enabled build must not silently route malformed compressed
  // media through the modeled-byte path. Genuine demux/decode is selected and
  // its failure is propagated; the separate disabled build below preserves
  // coverage of the explicitly non-pixel mock workflow.
  CheckThrows<std::runtime_error>([&] { (void)MockApplication().Run(config); });
#else
  const RunSummary summary = MockApplication().Run(config);
  CHECK(summary.decoder == "compressed_stage_model_no_pixels");
  CHECK(!summary.decoded_pixels);
  CHECK(summary.packets_read == 11'888U);
  CHECK(summary.frames_decoded == 11'888U);
#endif
}

void TestTraceCannotOverwriteEpisodeInputs() {
  TempDir temporary;
  const auto episode_path = temporary.path() / "episode";
  CreateEpisode(episode_path);
  Replace(episode_path / "timeline.jsonl", "\"primitive\":\"bbox\"", "\"primitive\":\"mask\"");
  Replace(episode_path / "timeline.jsonl", "\"label\":\"tomato\"",
          "\"label\":\"tomato\",\"mask_path\":\"masks/target.png\"");
  WriteFile(episode_path / "masks/target.png", "mask-placeholder");

  ApplicationConfig config;
  config.episode_path = episode_path;
  config.packet_queue_capacity = 1;
  config.frame_queue_capacity = 1;

  const auto check_rejected_without_mutation = [&](const std::filesystem::path& trace_path,
                                                    const std::filesystem::path& input_path) {
    const std::string before = ReadFile(input_path);
    config.trace_path = trace_path;
    CheckThrows<std::invalid_argument>([&] { (void)MockApplication().Run(config); });
    CHECK(ReadFile(input_path) == before);
  };

  for (const auto& input_path : {
           episode_path / "manifest.json",
           episode_path / "timeline.jsonl",
           episode_path / "video/primary.y4m",
           episode_path / "masks/target.png",
           episode_path / "images/prompt.png",
           episode_path / "prompt_videos/prompt.y4m",
           episode_path / "audio/prompt.wav"}) {
    check_rejected_without_mutation(input_path, input_path);
  }

  const auto symlink_alias = temporary.path() / "manifest-trace-alias.jsonl";
  std::filesystem::create_symlink(episode_path / "manifest.json", symlink_alias);
  check_rejected_without_mutation(symlink_alias, episode_path / "manifest.json");

  const auto hard_link_alias = temporary.path() / "audio-trace-alias.jsonl";
  std::filesystem::create_hard_link(episode_path / "audio/prompt.wav", hard_link_alias);
  check_rejected_without_mutation(hard_link_alias, episode_path / "audio/prompt.wav");
}

void TestVulkanAspectAndCoordinateTransforms() {
  const auto equal = vulkan::AspectFitViewport(640, 480, 800, 600);
  CheckNear(equal.x, 0.0F);
  CheckNear(equal.y, 0.0F);
  CheckNear(equal.width, 800.0F);
  CheckNear(equal.height, 600.0F);

  const auto letterboxed = vulkan::AspectFitViewport(1920, 1080, 800, 600);
  CheckNear(letterboxed.x, 0.0F);
  CheckNear(letterboxed.y, 75.0F);
  CheckNear(letterboxed.width, 800.0F);
  CheckNear(letterboxed.height, 450.0F);

  const auto pillarboxed = vulkan::AspectFitViewport(640, 480, 1280, 720);
  CheckNear(pillarboxed.x, 160.0F);
  CheckNear(pillarboxed.y, 0.0F);
  CheckNear(pillarboxed.width, 960.0F);
  CheckNear(pillarboxed.height, 720.0F);

  CheckThrows<std::invalid_argument>([] {
    (void)vulkan::AspectFitViewport(0, 480, 800, 600);
  });
  CheckThrows<std::invalid_argument>([] {
    (void)vulkan::AspectFitViewport(640, -1, 800, 600);
  });
  CheckThrows<std::invalid_argument>([] {
    (void)vulkan::AspectFitViewport(640, 480, 0, 600);
  });
  CheckThrows<std::invalid_argument>([] {
    (void)vulkan::AspectFitViewport(640, 480, 800, -1);
  });

  CheckVec2(vulkan::VideoUvToViewport({0.0F, 0.0F}, letterboxed), 0.0F, 75.0F);
  CheckVec2(vulkan::VideoUvToViewport({0.25F, 0.5F}, letterboxed), 200.0F, 300.0F);
  CheckVec2(vulkan::VideoUvToViewport({1.0F, 1.0F}, letterboxed), 800.0F, 525.0F);
  CheckVec2(vulkan::VideoPixelToViewport({480.0F, 540.0F}, 1920, 1080, letterboxed),
            200.0F, 300.0F);
  CheckVec2(vulkan::VideoPixelToViewport({1920.0F, 1080.0F}, 1920, 1080,
                                         letterboxed),
            800.0F, 525.0F);

  // Vulkan uses a positive-height viewport, so framebuffer top-left maps to
  // (-1, -1), while the bottom-right maps to (+1, +1).
  CheckVec2(vulkan::ViewportToNdc({0.0F, 0.0F}, 800, 600), -1.0F, -1.0F);
  CheckVec2(vulkan::ViewportToNdc({400.0F, 300.0F}, 800, 600), 0.0F, 0.0F);
  CheckVec2(vulkan::ViewportToNdc({800.0F, 600.0F}, 800, 600), 1.0F, 1.0F);
  CheckVec2(vulkan::VideoUvToNdc({0.0F, 0.0F}, 1920, 1080, 800, 600), -1.0F,
            -0.75F);
  CheckVec2(vulkan::VideoUvToNdc({1.0F, 1.0F}, 1920, 1080, 800, 600), 1.0F,
            0.75F);
  CheckVec2(vulkan::VideoPixelToNdc({960.0F, 540.0F}, 1920, 1080, 800, 600),
            0.0F, 0.0F);

  const float nan = std::numeric_limits<float>::quiet_NaN();
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::VideoUvToViewport({nan, 0.0F}, letterboxed);
  });
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::VideoUvToViewport({-0.01F, 0.0F}, letterboxed);
  });
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::VideoUvToViewport({0.0F, 1.01F}, letterboxed);
  });
  CheckThrows<std::invalid_argument>([] {
    (void)vulkan::VideoUvToViewport({0.5F, 0.5F}, {0.0F, 0.0F, 0.0F, 1.0F});
  });
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::VideoPixelToViewport({nan, 0.0F}, 1920, 1080, letterboxed);
  });
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::VideoPixelToViewport({1921.0F, 0.0F}, 1920, 1080, letterboxed);
  });
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::ViewportToNdc({0.0F, nan}, 800, 600);
  });
  CheckThrows<std::invalid_argument>([] {
    (void)vulkan::ViewportToNdc({0.0F, 0.0F}, 0, 600);
  });
}

void TestVulkanBboxPointAndAnchorMeshes() {
  vulkan::AnnotationStyle bbox_style;
  bbox_style.line_width_pixels = 2.0F;
  bbox_style.outline = {0.2F, 0.4F, 0.6F, 0.8F};
  const auto bbox = vulkan::BuildAnnotationMesh(
      MakeAnnotation(AnnotationPrimitive::Bbox, CoordinateSpace::VideoPixel,
                     {10.0, 20.0, 30.0, 40.0}),
      100, 100, 100, 100, bbox_style);
  CHECK(bbox.vertices.size() == 16U);
  CHECK(bbox.indices.size() == 24U);
  CheckVec2(bbox.vertices[0].position, -0.8F, -0.58F);
  CheckVec2(bbox.vertices[1].position, -0.8F, -0.62F);
  CheckVec2(bbox.vertices[2].position, -0.4F, -0.58F);
  CheckVec2(bbox.vertices[3].position, -0.4F, -0.62F);
  const std::vector<std::uint32_t> expected_bbox_indices{
      0U, 1U, 2U, 2U, 1U, 3U, 4U, 5U, 6U, 6U, 5U, 7U,
      8U, 9U, 10U, 10U, 9U, 11U, 12U, 13U, 14U, 14U, 13U, 15U};
  CHECK(bbox.indices == expected_bbox_indices);
  for (const auto& vertex : bbox.vertices) CheckColor(vertex.color, bbox_style.outline);

  const auto point = vulkan::BuildAnnotationMesh(
      MakeAnnotation(AnnotationPrimitive::Point, CoordinateSpace::VideoUv, {0.5, 0.5}),
      200, 100, 200, 100);
  CHECK(point.vertices.size() == 21U);
  CHECK(point.indices.size() == 60U);
  CheckVec2(point.vertices[0].position, 0.0F, 0.0F);
  CheckVec2(point.vertices[1].position, 0.07F, 0.0F);
  CHECK(point.indices[0] == 0U && point.indices[1] == 1U && point.indices[2] == 2U);
  CHECK(point.indices[57] == 0U && point.indices[58] == 20U && point.indices[59] == 1U);
  const auto point_style = vulkan::DefaultAnnotationStyle(AnnotationPrimitive::Point);
  for (const auto& vertex : point.vertices) CheckColor(vertex.color, point_style.outline);

  // Three-component anchors intentionally ignore z while preserving x/y.
  const auto anchor = vulkan::BuildAnnotationMesh(
      MakeAnnotation(AnnotationPrimitive::Anchor, CoordinateSpace::VideoUv,
                     {0.25, 0.75, 0.42}),
      200, 100, 200, 100);
  CHECK(anchor.vertices.size() == 29U);
  CHECK(anchor.indices.size() == 72U);
  CheckVec2(anchor.vertices[8].position, -0.5F, 0.5F);
  CHECK(anchor.indices[12] == 8U && anchor.indices[13] == 9U &&
        anchor.indices[14] == 10U);
  CHECK(anchor.indices[69] == 8U && anchor.indices[70] == 28U &&
        anchor.indices[71] == 9U);
  const auto anchor_style = vulkan::DefaultAnnotationStyle(AnnotationPrimitive::Anchor);
  for (const auto& vertex : anchor.vertices) CheckColor(vertex.color, anchor_style.outline);
  CHECK(anchor_style.outline.blue > point_style.outline.blue);
  CHECK(anchor_style.outline.red < point_style.outline.red);
  const auto inside_anchor_style = vulkan::ProjectedAnchorStyle(true);
  const auto legacy_anchor_style = vulkan::ProjectedAnchorStyle(std::nullopt);
  const auto outside_anchor_style = vulkan::ProjectedAnchorStyle(false);
  CheckColor(inside_anchor_style.outline, anchor_style.outline);
  CheckColor(legacy_anchor_style.outline, anchor_style.outline);
  CHECK(outside_anchor_style.outline.red > outside_anchor_style.outline.blue);
  CHECK(outside_anchor_style.outline.red > inside_anchor_style.outline.red);
  const auto outside_anchor = vulkan::BuildAnnotationMesh(
      MakeAnnotation(AnnotationPrimitive::Anchor, CoordinateSpace::VideoUv,
                     {0.25, 0.25}),
      100, 100, 200, 100, outside_anchor_style);
  for (const auto& vertex : outside_anchor.vertices) {
    CheckColor(vertex.color, outside_anchor_style.outline);
  }
}

void TestVulkanOrderedArrowPolylineAndRegionMeshes() {
  const auto arrow_2d = vulkan::BuildAnnotationMesh(
      MakeAnnotation(AnnotationPrimitive::Arrow, CoordinateSpace::VideoPixel,
                     {10.0, 20.0, 80.0, 20.0}),
      100, 100, 100, 100);
  const auto arrow_3d = vulkan::BuildAnnotationMesh(
      MakeAnnotation(AnnotationPrimitive::Arrow, CoordinateSpace::VideoPixel,
                     {10.0, 20.0, 12.0, 80.0, 20.0, 99.0}),
      100, 100, 100, 100);
  CHECK(arrow_2d.vertices.size() == 7U);
  CHECK(arrow_2d.indices.size() == 9U);
  CHECK(arrow_3d.vertices.size() == arrow_2d.vertices.size());
  CHECK(arrow_3d.indices == arrow_2d.indices);
  for (std::size_t index = 0; index < arrow_2d.vertices.size(); ++index) {
    CheckVec2(arrow_3d.vertices[index].position, arrow_2d.vertices[index].position.x,
              arrow_2d.vertices[index].position.y);
    CheckColor(arrow_3d.vertices[index].color, arrow_2d.vertices[index].color);
  }
  CheckVec2(arrow_2d.vertices[0].position, -0.8F, -0.57F);
  CheckVec2(arrow_2d.vertices[1].position, -0.8F, -0.63F);
  CheckVec2(arrow_2d.vertices[4].position, 0.6F, -0.6F);
  CheckVec2(arrow_2d.vertices[5].position, 0.3F, -0.46F);
  CheckVec2(arrow_2d.vertices[6].position, 0.3F, -0.74F);
  CHECK(arrow_2d.indices[6] == 4U && arrow_2d.indices[7] == 5U &&
        arrow_2d.indices[8] == 6U);
  const auto arrow_style = vulkan::DefaultAnnotationStyle(AnnotationPrimitive::Arrow);
  for (const auto& vertex : arrow_2d.vertices) CheckColor(vertex.color, arrow_style.outline);

  const auto polyline_4d = vulkan::BuildAnnotationMesh(
      MakeAnnotation(AnnotationPrimitive::Polyline, CoordinateSpace::VideoPixel,
                     {10.0, 10.0, 30.0, 10.0}),
      100, 100, 100, 100);
  const auto polyline = vulkan::BuildAnnotationMesh(
      MakeAnnotation(AnnotationPrimitive::Polyline, CoordinateSpace::VideoPixel,
                     {10.0, 10.0, 30.0, 10.0, 30.0, 40.0}),
      100, 100, 100, 100);
  CHECK(polyline_4d.vertices.size() == 4U);
  CHECK(polyline_4d.indices.size() == 6U);
  CHECK(polyline.vertices.size() == 8U);
  CHECK(polyline.indices.size() == 12U);
  for (std::size_t index = 0; index < polyline_4d.vertices.size(); ++index) {
    CheckVec2(polyline_4d.vertices[index].position, polyline.vertices[index].position.x,
              polyline.vertices[index].position.y);
  }
  CHECK(std::equal(polyline_4d.indices.begin(), polyline_4d.indices.end(),
                   polyline.indices.begin()));
  CheckVec2(polyline.vertices[0].position, -0.8F, -0.77F);
  CheckVec2(polyline.vertices[1].position, -0.8F, -0.83F);
  CheckVec2(polyline.vertices[2].position, -0.4F, -0.77F);
  CheckVec2(polyline.vertices[3].position, -0.4F, -0.83F);
  CheckVec2(polyline.vertices[4].position, -0.43F, -0.8F);
  CheckVec2(polyline.vertices[5].position, -0.37F, -0.8F);
  CheckVec2(polyline.vertices[6].position, -0.43F, -0.2F);
  CheckVec2(polyline.vertices[7].position, -0.37F, -0.2F);
  const auto polyline_style = vulkan::DefaultAnnotationStyle(AnnotationPrimitive::Polyline);
  for (const auto& vertex : polyline_4d.vertices) {
    CheckColor(vertex.color, polyline_style.outline);
  }
  for (const auto& vertex : polyline.vertices) {
    CheckColor(vertex.color, polyline_style.outline);
  }

  const auto region = vulkan::BuildAnnotationMesh(
      MakeAnnotation(AnnotationPrimitive::Region, CoordinateSpace::VideoPixel,
                     {10.0, 10.0, 90.0, 10.0, 90.0, 90.0, 50.0, 50.0, 10.0, 90.0}),
      100, 100, 100, 100);
  CHECK(region.vertices.size() == 25U);
  CHECK(region.indices.size() == 39U);
  const std::array<vulkan::Vec2, 5> expected_region_positions{{
      {-0.8F, -0.8F}, {0.8F, -0.8F}, {0.8F, 0.8F}, {0.0F, 0.0F}, {-0.8F, 0.8F}}};
  const auto region_style = vulkan::DefaultAnnotationStyle(AnnotationPrimitive::Region);
  for (std::size_t index = 0; index < expected_region_positions.size(); ++index) {
    CheckVec2(region.vertices[index].position, expected_region_positions[index].x,
              expected_region_positions[index].y);
    CheckColor(region.vertices[index].color, region_style.fill);
  }
  for (std::size_t index = 0; index < 9U; ++index) CHECK(region.indices[index] < 5U);
  CheckVec2(region.vertices[5].position, -0.8F, -0.77F);
  CheckVec2(region.vertices[6].position, -0.8F, -0.83F);
  CheckVec2(region.vertices[7].position, 0.8F, -0.77F);
  for (std::size_t index = 5; index < region.vertices.size(); ++index) {
    CheckColor(region.vertices[index].color, region_style.outline);
  }
  for (const std::uint32_t index : region.indices) CHECK(index < region.vertices.size());
}

void TestVulkanAnnotationRejection() {
  const auto reject = [](AnnotationPrimitive primitive, CoordinateSpace coordinate_space,
                         std::vector<double> geometry) {
    CheckThrows<std::invalid_argument>([&] {
      (void)vulkan::BuildAnnotationMesh(
          MakeAnnotation(primitive, coordinate_space, std::move(geometry)),
          100, 100, 100, 100);
    });
  };

  reject(AnnotationPrimitive::Bbox, CoordinateSpace::VideoUv, {0.1, 0.2, 0.8});
  reject(AnnotationPrimitive::Point, CoordinateSpace::VideoUv, {0.1});
  reject(AnnotationPrimitive::Anchor, CoordinateSpace::VideoUv, {0.1, 0.2, 0.3, 0.4});
  reject(AnnotationPrimitive::Arrow, CoordinateSpace::VideoUv,
         {0.1, 0.2, 0.3, 0.4, 0.5});
  reject(AnnotationPrimitive::Polyline, CoordinateSpace::VideoUv, {0.1, 0.2, 0.3});
  reject(AnnotationPrimitive::Region, CoordinateSpace::VideoUv,
         {0.1, 0.2, 0.8, 0.2});

  reject(AnnotationPrimitive::Point, CoordinateSpace::VideoUv,
         {std::numeric_limits<double>::quiet_NaN(), 0.5});
  reject(AnnotationPrimitive::Anchor, CoordinateSpace::VideoUv, {0.5, 0.5, 1.01});
  reject(AnnotationPrimitive::Arrow, CoordinateSpace::VideoPixel,
         {10.0, 20.0, -0.01, 80.0, 20.0, 99.0});
  reject(AnnotationPrimitive::Point, CoordinateSpace::VideoUv, {-0.01, 0.5});
  reject(AnnotationPrimitive::Point, CoordinateSpace::VideoUv, {0.5, 1.01});
  reject(AnnotationPrimitive::Anchor, CoordinateSpace::VideoUv, {0.5, 0.5, 1.01});
  reject(AnnotationPrimitive::Point, CoordinateSpace::VideoPixel, {101.0, 50.0});
  reject(AnnotationPrimitive::Arrow, CoordinateSpace::VideoPixel,
         {10.0, 20.0, -1.0, 80.0, 20.0, 1.0});
  reject(AnnotationPrimitive::Bbox, CoordinateSpace::VideoUv, {0.5, 0.2, 0.5, 0.8});
  reject(AnnotationPrimitive::Arrow, CoordinateSpace::VideoUv, {0.2, 0.2, 0.2, 0.2});
  reject(AnnotationPrimitive::Polyline, CoordinateSpace::VideoUv,
         {0.1, 0.1, 0.1, 0.1});
  reject(AnnotationPrimitive::Region, CoordinateSpace::VideoUv,
         {0.1, 0.1, 0.5, 0.5, 0.9, 0.9});
  reject(AnnotationPrimitive::Region, CoordinateSpace::VideoUv,
         {0.1, 0.1, 0.9, 0.9, 0.1, 0.9, 0.9, 0.1});
  reject(AnnotationPrimitive::Mask, CoordinateSpace::VideoUv, {});
  reject(AnnotationPrimitive::Point, CoordinateSpace::ViewSpace, {0.5, 0.5});
  reject(AnnotationPrimitive::Point, CoordinateSpace::World, {0.5, 0.5});

  const auto bbox = MakeAnnotation(AnnotationPrimitive::Bbox, CoordinateSpace::VideoUv,
                                   {0.1, 0.1, 0.9, 0.9});
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::BuildAnnotationMesh(bbox, 0, 100, 100, 100);
  });
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::BuildAnnotationMesh(bbox, 100, 100, 100, 0);
  });

  vulkan::AnnotationStyle invalid_style;
  invalid_style.line_width_pixels = 0.0F;
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::BuildAnnotationMesh(bbox, 100, 100, 100, 100, invalid_style);
  });
  invalid_style = vulkan::AnnotationStyle{};
  invalid_style.point_radius_pixels = std::numeric_limits<float>::quiet_NaN();
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::BuildAnnotationMesh(bbox, 100, 100, 100, 100, invalid_style);
  });
  invalid_style = vulkan::AnnotationStyle{};
  invalid_style.outline.alpha = 1.01F;
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::BuildAnnotationMesh(bbox, 100, 100, 100, 100, invalid_style);
  });
}

void TestVulkanAnnotationLabelLayoutAndSelection() {
  const vulkan::ViewportRect video_viewport{100.0F, 50.0F, 600.0F, 400.0F};
  const vulkan::LabelLayout above = vulkan::LayoutAnnotationLabel(
      video_viewport, {200.0F, 200.0F, 100.0F, 80.0F}, 80.0F, 20.0F, 15.0F);
  CHECK(above.placed_above);
  CHECK(!above.clipped);
  CheckNear(above.background.x, 200.0F);
  CheckNear(above.background.y, 171.0F);
  CheckNear(above.background.width, 90.0F);
  CheckNear(above.background.height, 26.0F);
  CheckVec2(above.baseline_origin, 205.0F, 189.0F);

  const vulkan::LabelLayout inside = vulkan::LayoutAnnotationLabel(
      video_viewport, {200.0F, 52.0F, 100.0F, 80.0F}, 80.0F, 20.0F, 15.0F);
  CHECK(!inside.placed_above);
  CheckNear(inside.background.x, 200.0F);
  CheckNear(inside.background.y, 55.0F);
  CHECK(inside.background.y >= 52.0F);
  CHECK(inside.background.y + inside.background.height <=
        video_viewport.y + video_viewport.height);

  const vulkan::LabelLayout right_clamped = vulkan::LayoutAnnotationLabel(
      video_viewport, {690.0F, 200.0F, 10.0F, 20.0F}, 150.0F, 20.0F, 15.0F);
  CheckNear(right_clamped.background.x, 540.0F);
  CheckNear(right_clamped.background.x + right_clamped.background.width, 700.0F);
  CHECK(!right_clamped.clipped);

  const vulkan::LabelLayout viewport_width = vulkan::LayoutAnnotationLabel(
      video_viewport, {690.0F, 200.0F, 10.0F, 20.0F}, 900.0F, 20.0F, 15.0F);
  CHECK(viewport_width.clipped);
  CheckNear(viewport_width.background.x, video_viewport.x);
  CheckNear(viewport_width.background.width, video_viewport.width);
  CheckNear(viewport_width.background.x + viewport_width.background.width,
            video_viewport.x + video_viewport.width);

  CHECK(vulkan::AnnotationLabelMatches("Tomato", {}));
  CHECK(vulkan::AnnotationLabelMatches("Tomato", {"other", "tOmAtO"}));
  CHECK(!vulkan::AnnotationLabelMatches("Tomato", {"tom"}));
  CHECK(!vulkan::AnnotationLabelMatches("Tomato", {"tomatoes"}));
  CHECK(vulkan::AnnotationLabelMatches("", {}));
  CHECK(vulkan::AnnotationLabelMatches("", {""}));

  const auto geometry_only = vulkan::SelectAnnotationRepresentations(
      "Tomato", {}, true, false, true);
  CHECK(geometry_only.filter_matched && geometry_only.geometry && !geometry_only.label);
  const auto label_only = vulkan::SelectAnnotationRepresentations(
      "Tomato", {}, false, true, true);
  CHECK(label_only.filter_matched && !label_only.geometry && label_only.label);
  const auto both = vulkan::SelectAnnotationRepresentations(
      "Tomato", {"TOMATO"}, true, true, true);
  CHECK(both.filter_matched && both.geometry && both.label);
  const auto no_text_renderer = vulkan::SelectAnnotationRepresentations(
      "Tomato", {}, true, true, false);
  CHECK(no_text_renderer.filter_matched && no_text_renderer.geometry &&
        !no_text_renderer.label);
  const auto filtered = vulkan::SelectAnnotationRepresentations(
      "Tomato", {"tom"}, true, true, true);
  CHECK(!filtered.filter_matched && !filtered.geometry && !filtered.label);
}

void TestVulkanDecodedFrameValidation() {
  VideoFrame frame;
  frame.pixel_format = PixelFormat::Rgba8;
  frame.width = 2;
  frame.height = 3;
  frame.frame_buffer.bytes.resize(24U, 0x7fU);
  auto validation = vulkan::ValidateDecodedRgbaFrame(frame);
  CHECK(validation);
  CHECK(validation.expected_bytes == 24U);
  CHECK(validation.error.empty());

  frame.pixel_format = PixelFormat::EncodedBytes;
  validation = vulkan::ValidateDecodedRgbaFrame(frame);
  CHECK(!validation);
  CHECK(validation.error.find("PixelFormat::Rgba8") != std::string::npos);

  frame.pixel_format = PixelFormat::Rgba8;
  frame.width = 0;
  validation = vulkan::ValidateDecodedRgbaFrame(frame);
  CHECK(!validation && !validation.error.empty());
  frame.width = 2;
  frame.height = -1;
  validation = vulkan::ValidateDecodedRgbaFrame(frame);
  CHECK(!validation && !validation.error.empty());

  frame.height = 3;
  frame.frame_buffer.bytes.resize(23U);
  validation = vulkan::ValidateDecodedRgbaFrame(frame);
  CHECK(!validation && validation.expected_bytes == 24U);
  CHECK(validation.error.find("23 bytes") != std::string::npos);
  frame.frame_buffer.bytes.resize(25U);
  validation = vulkan::ValidateDecodedRgbaFrame(frame);
  CHECK(!validation && validation.expected_bytes == 24U);
  CHECK(validation.error.find("25 bytes") != std::string::npos);
  frame.frame_buffer.bytes.clear();
  validation = vulkan::ValidateDecodedRgbaFrame(frame);
  CHECK(!validation && validation.expected_bytes == 24U);
  CHECK(validation.error.find("0 bytes") != std::string::npos);
}

void TestVulkanSwapchainSelectionPolicies() {
  using SurfaceFormat = vulkan::SurfaceFormatChoice;
  const std::vector<SurfaceFormat> formats{{10U, 1U}, {20U, 2U}, {30U, 2U}};
  auto selected_format = vulkan::SelectSwapchainSurfaceFormat(formats, 20U, 2U);
  CHECK(selected_format.format == 20U && selected_format.color_space == 2U);
  selected_format = vulkan::SelectSwapchainSurfaceFormat(formats, 99U, 9U);
  CHECK(selected_format.format == 10U && selected_format.color_space == 1U);
  const auto undefined_format = std::numeric_limits<std::uint32_t>::max();
  selected_format = vulkan::SelectSwapchainSurfaceFormat(
      {{undefined_format, 77U}}, 44U, 55U, undefined_format);
  CHECK(selected_format.format == 44U && selected_format.color_space == 77U);
  CheckThrows<std::invalid_argument>([] {
    (void)vulkan::SelectSwapchainSurfaceFormat({}, 1U, 2U);
  });

  constexpr std::uint32_t mailbox = 10U;
  constexpr std::uint32_t fifo = 20U;
  CHECK(vulkan::SelectSwapchainPresentMode({fifo, 30U, mailbox}, mailbox, fifo) == mailbox);
  CHECK(vulkan::SelectSwapchainPresentMode({30U, fifo}, mailbox, fifo) == fifo);
  CHECK(vulkan::SelectSwapchainPresentMode({30U, 40U}, mailbox, fifo) == 30U);
  CheckThrows<std::invalid_argument>([&] {
    (void)vulkan::SelectSwapchainPresentMode({}, mailbox, fifo);
  });

  CHECK(vulkan::SelectSwapchainCompositeAlpha(0b1010U, {1U, 8U, 2U}) == 8U);
  CHECK(vulkan::SelectSwapchainCompositeAlpha(0b1010U, {0U, 4U, 2U}) == 2U);
  CheckThrows<std::invalid_argument>([] {
    (void)vulkan::SelectSwapchainCompositeAlpha(0b1010U, {1U, 4U});
  });
  CheckThrows<std::invalid_argument>([] {
    (void)vulkan::SelectSwapchainCompositeAlpha(0b1010U, {});
  });
  CheckThrows<std::invalid_argument>([] {
    (void)vulkan::SelectSwapchainCompositeAlpha(0U, {1U, 2U});
  });
}

void TestDisabledVulkanRendererContract() {
#if MMD_ENABLE_VULKAN
  // The enabled backend has a separate runtime smoke test. This unit exercises
  // the dependency-free implementation compiled when Vulkan is disabled.
  return;
#else
  CHECK(!VulkanRendererBackend::IsCompiled());
  VulkanRendererBackend renderer;
  CHECK(renderer.Name() == "vulkan");
  CHECK(!renderer.ShouldClose());

  Episode episode;
  CHECK(!renderer.Initialize(episode));
  CHECK(renderer.LastError().find("Vulkan support was not compiled") != std::string::npos);
  CHECK(renderer.LastError().find("ENABLE_VULKAN=ON") != std::string::npos);
  CHECK(!renderer.ShouldClose());

  RenderModel model;
  bool threw_clear_error = false;
  try {
    (void)renderer.Present(model);
  } catch (const std::logic_error& error) {
    const std::string message = error.what();
    threw_clear_error = message.find("Vulkan support was not compiled") != std::string::npos &&
                        message.find("ENABLE_VULKAN=ON") != std::string::npos;
  }
  CHECK(threw_clear_error);

  renderer.Shutdown();
  renderer.Shutdown();
  CHECK(!renderer.ShouldClose());
#endif
}

void TestWorkerFailurePropagatesWithoutDeadlock() {
  TempDir temporary;
  CreateEpisode(temporary.path() / "episode");
  const auto video_path = temporary.path() / "episode/video/primary.y4m";
  std::filesystem::resize_file(video_path, std::filesystem::file_size(video_path) - 1U);
  ApplicationConfig config;
  config.episode_path = temporary.path() / "episode";
  config.trace_path = temporary.path() / "failed-run-trace.jsonl";
  config.packet_queue_capacity = 1;
  config.frame_queue_capacity = 1;
  auto run = std::async(std::launch::async, [config] { return MockApplication().Run(config); });
  CHECK(run.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CheckThrows<std::runtime_error>([&] { (void)run.get(); });
}

}  // namespace

int main() {
  const std::vector<std::pair<std::string, std::function<void()>>> tests = {
      {"frozen types and JSON", TestFrozenTypesAndJson},
      {"timestamp conversion", TestTimestampConversion},
      {"renderer backend selection", TestRendererBackendSelection},
      {"episode load and payloads", TestEpisodeLoadAndPayloads},
      {"optional tracking sidecar load", TestOptionalTrackingSidecarLoad},
      {"schema failures", TestSchemaFailures},
      {"bounded queues and shutdown", TestQueuesAndCleanShutdown},
      {"file source and decoder", TestFileSourceAndDecoder},
      {"rational file-source timing", TestRationalFileSourceTiming},
      {"scheduler and replay control", TestSchedulerAndReplayControl},
      {"replay window, controls, filters, and generations",
       TestReplayWindowControlsFiltersAndGenerations},
      {"frame synchronization", TestFrameSynchronization},
      {"projected tracking anchor render model", TestProjectedTrackingAnchorRenderModel},
      {"dispatch and trace", TestDispatchAndTrace},
      {"end-to-end mock application", TestEndToEndApplication},
      {"ground-truth-gated tracking application",
       TestGroundTruthGatedTrackingApplication},
      {"bounded replay shutdown", TestBoundedReplayStopsWithoutDeadlock},
      {"modeled compressed packet count", TestModeledCompressedPacketCountRoundingAndValidation},
      {"trace output protects episode inputs", TestTraceCannotOverwriteEpisodeInputs},
      {"Vulkan aspect and coordinate transforms", TestVulkanAspectAndCoordinateTransforms},
      {"Vulkan bbox, point, and anchor meshes", TestVulkanBboxPointAndAnchorMeshes},
      {"Vulkan ordered path and region meshes", TestVulkanOrderedArrowPolylineAndRegionMeshes},
      {"Vulkan annotation rejection", TestVulkanAnnotationRejection},
      {"Vulkan annotation label layout and selection",
       TestVulkanAnnotationLabelLayoutAndSelection},
      {"Vulkan decoded-frame validation", TestVulkanDecodedFrameValidation},
      {"Vulkan swapchain selection policies", TestVulkanSwapchainSelectionPolicies},
      {"disabled Vulkan renderer contract", TestDisabledVulkanRendererContract},
      {"worker failure propagation", TestWorkerFailurePropagatesWithoutDeadlock},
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
