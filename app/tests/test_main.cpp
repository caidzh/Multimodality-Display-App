#include "mmd/application.hpp"
#include "mmd/backends.hpp"
#include "mmd/bounded_queue.hpp"
#include "mmd/episode.hpp"
#include "mmd/frame_synchronizer.hpp"
#include "mmd/json.hpp"
#include "mmd/scheduler.hpp"
#include "mmd/trace.hpp"
#include "mmd/video_decoder.hpp"
#include "mmd/video_source.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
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
  CHECK(EpisodeLoader::ResolveAsset(temporary.path(), "images/prompt.png").is_absolute());
  CheckThrows<EpisodeError>([&] { (void)EpisodeLoader::ResolveAsset(temporary.path(), "../escape.png", false); });
  CheckThrows<EpisodeError>([&] { (void)EpisodeLoader::ResolveAsset(temporary.path(), "/absolute.png", false); });
  CheckThrows<EpisodeError>([&] { (void)EpisodeLoader::ResolveAsset(temporary.path(), "images//prompt.png", false); });
}

void TestSchemaFailures() {
  {
    TempDir temporary; CreateEpisode(temporary.path());
    Replace(temporary.path() / "manifest.json", "\"width\":2", "\"width\":0");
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
  auto frame = decoder.Decode(*packet);
  CHECK(frame && frame->pixel_format == PixelFormat::Rgba8);
  CHECK(frame->frame_buffer.bytes.size() == 16U);
  CHECK(frame->frame_buffer.bytes[0] == 0U);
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
  CHECK(model.Decode(*packet)->pixel_format == PixelFormat::EncodedBytes);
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
  const auto render = dispatcher.Present(frame, 0, update.active);
  CHECK(render.render_done_ns >= render.render_start_ns);
  CHECK(renderer.presentations().size() == 1U);
  CHECK(renderer.presentations()[0].visual_event_ids.size() == 2U);  // text + image, never PrimaryVideo

  const auto trace_path = temporary.path() / "trace/output.jsonl";
  {
    TraceLogger trace(trace_path);
    frame.packet_ingress_ns = 1; frame.decode_start_ns = 2; frame.decode_done_ns = 3; frame.frame_queue_enter_ns = 4;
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
  bool saw_truthful_frame = false;
  bool saw_truthful_audio = false;
  while (std::getline(lines, line)) {
    const auto record = json::Parse(line);
    if (record.Find("t_gpu_ready_ns")) saw_missing_gpu = record.At("t_gpu_ready_ns").IsNull();
    if (record.At("record_type").AsString() == "primary_video_frame") {
      saw_truthful_frame = record.At("master_pts_ns").AsInt() == 7 &&
                           record.At("decoded_pixels").AsBool() &&
                           !record.At("decode_modeled").AsBool();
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
      {"episode load and payloads", TestEpisodeLoadAndPayloads},
      {"schema failures", TestSchemaFailures},
      {"bounded queues and shutdown", TestQueuesAndCleanShutdown},
      {"file source and decoder", TestFileSourceAndDecoder},
      {"scheduler and replay control", TestSchedulerAndReplayControl},
      {"frame synchronization", TestFrameSynchronization},
      {"dispatch and trace", TestDispatchAndTrace},
      {"end-to-end mock application", TestEndToEndApplication},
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
