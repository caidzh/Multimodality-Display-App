#include "mmd/ffmpeg_video.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

constexpr int kSkip = 77;
constexpr int kFixtureWidth = 64;
constexpr int kFixtureHeight = 48;
constexpr mmd::Nanoseconds kTimelineStartNs = 3'000'000'000;
constexpr mmd::Nanoseconds kTimelineDurationNs = 5'000'000'000;

class AssertionError final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

void Check(bool condition, std::string_view message) {
  if (!condition) throw AssertionError(std::string(message));
}

void Append(mmd::VideoFrameBatch& destination, mmd::VideoFrameBatch source) {
  destination.insert(destination.end(),
                     std::make_move_iterator(source.begin()),
                     std::make_move_iterator(source.end()));
}

mmd::FfmpegVideoSourceConfig FixtureConfig(const std::filesystem::path& path) {
  mmd::FfmpegVideoSourceConfig config;
  config.path = path;
  config.expected_width = kFixtureWidth;
  config.expected_height = kFixtureHeight;
  config.timeline_start_ns = kTimelineStartNs;
  config.duration_ns = kTimelineDurationNs;
  return config;
}

void CheckFailurePaths(const std::filesystem::path& fixture_path) {
  mmd::FfmpegPacketSource closed_source;
  mmd::FfmpegVideoDecoder decoder;
  Check(!decoder.Open(closed_source), "opening a decoder with a closed source succeeded");
  Check(!decoder.LastError().empty(), "closed-source decoder failure has no error");

  auto wrong_dimensions = FixtureConfig(fixture_path);
  ++wrong_dimensions.expected_width;
  mmd::FfmpegPacketSource source;
  Check(!source.Open(wrong_dimensions), "manifest dimension mismatch was accepted");
  Check(!source.IsOpen(), "failed source open retained partial FFmpeg state");
  Check(source.LastError().find("manifest") != std::string::npos,
        "dimension mismatch error does not identify the manifest contract");
}

void CheckDecodedFrames(const mmd::VideoFrameBatch& frames) {
  Check(!frames.empty(), "the FFmpeg fixture produced no decoded frames");
  Check(frames.front().source_pts_ns == kTimelineStartNs,
        "the first decoded PTS was not normalized to the episode start");

  const std::size_t expected_bytes =
      static_cast<std::size_t>(kFixtureWidth) *
      static_cast<std::size_t>(kFixtureHeight) * 4U;
  for (std::size_t index = 0; index < frames.size(); ++index) {
    const mmd::VideoFrame& frame = frames[index];
    Check(frame.frame_id == static_cast<std::uint64_t>(index),
          "decoded frame IDs are not assigned in display order");
    Check(frame.width == kFixtureWidth && frame.height == kFixtureHeight,
          "decoded frame dimensions differ from the manifest");
    Check(frame.pixel_format == mmd::PixelFormat::Rgba8,
          "decoded frame is not RGBA8");
    Check(frame.frame_buffer.bytes.size() == expected_bytes,
          "decoded RGBA frame is not tightly packed");
    Check(frame.source_pts_ns >= kTimelineStartNs &&
              frame.source_pts_ns < kTimelineStartNs + kTimelineDurationNs,
          "decoded frame PTS is outside the episode timeline");
    Check((frame.packet_ingress_ns == 0) == (frame.decode_start_ns == 0),
          "partial packet-to-frame observations were reported");
    Check(frame.decode_start_ns == 0 || frame.decode_done_ns >= frame.decode_start_ns,
          "decoder observations are not monotonic");
    if (index > 0U) {
      Check(frames[index - 1U].source_pts_ns <= frame.source_pts_ns,
            "decoded frames are not in display timestamp order");
    }
  }
}

void CheckSeek(mmd::FfmpegPacketSource& source,
               mmd::FfmpegVideoDecoder& decoder) {
  constexpr mmd::Nanoseconds target_ns = kTimelineStartNs + 500'000'000;
  Check(source.Seek(target_ns), "keyframe-backward seek failed: " + source.LastError());
  Check(decoder.ResetAfterSeek(),
        "decoder reset after seek failed: " + decoder.LastError());

  bool saw_packet = false;
  bool saw_frame_at_or_after_target = false;
  std::optional<mmd::Nanoseconds> previous_pts;
  while (!saw_frame_at_or_after_target) {
    auto packet = source.ReadPacket();
    if (!packet) break;
    if (!saw_packet) {
      Check(packet->PacketId() == 0U, "seek did not reset packet sequence ownership");
      Check(packet->IsKeyframe(), "backward seek did not resume from a keyframe");
      saw_packet = true;
    }
    auto decoded = decoder.Decode(std::move(*packet));
    Check(decoded.has_value(), "decode after seek failed: " + decoder.LastError());
    for (const mmd::VideoFrame& frame : *decoded) {
      if (previous_pts) {
        Check(frame.source_pts_ns >= *previous_pts,
              "post-seek frames are not in display order");
      }
      previous_pts = frame.source_pts_ns;
      saw_frame_at_or_after_target |= frame.source_pts_ns >= target_ns;
    }
  }
  Check(saw_packet, "seek produced no demuxed packets");
  Check(saw_frame_at_or_after_target,
        "backward seek never decoded through the requested timestamp");
}

void Run(const std::filesystem::path& fixture_path) {
  CheckFailurePaths(fixture_path);

  mmd::FfmpegPacketSource source;
  const auto config = FixtureConfig(fixture_path);
  Check(source.Open(config), "FFmpeg source open failed: " + source.LastError());
  Check(source.IsOpen(), "successful source open did not retain demux state");
  Check(source.LastError().empty(), "successful source open retained an error");

  mmd::FfmpegVideoDecoder decoder;
  Check(decoder.Open(source), "FFmpeg decoder open failed: " + decoder.LastError());
  Check(decoder.IsOpen(), "successful decoder open did not retain codec state");
  Check(decoder.ProducesDecodedPixels(),
        "FFmpeg decoder did not truthfully report decoded pixels");

  mmd::VideoFrameBatch frames;
  std::optional<mmd::Nanoseconds> previous_packet_pts;
  std::size_t packet_count = 0;
  bool saw_keyframe = false;
  bool saw_reordered_timestamps = false;
  bool saw_delayed_decode = false;
  for (;;) {
    auto packet = source.ReadPacket();
    if (!packet) break;
    Check(packet->IsValid(), "demuxer returned an invalid FFmpeg packet");
    Check(packet->PacketId() == static_cast<std::uint64_t>(packet_count),
          "demuxed packet IDs are not contiguous");
    Check(packet->PacketIngressNs() > 0, "demuxed packet lacks an ingress observation");
    saw_keyframe |= packet->IsKeyframe();

    const auto presentation = packet->PresentationOffsetNs();
    const auto decode = packet->DecodeOffsetNs();
    if (presentation && decode && *presentation != *decode) {
      saw_reordered_timestamps = true;
    }
    if (presentation && previous_packet_pts && *presentation < *previous_packet_pts) {
      saw_reordered_timestamps = true;
    }
    if (presentation) previous_packet_pts = presentation;

    auto decoded = decoder.Decode(std::move(*packet));
    Check(decoded.has_value(), "packet decode failed: " + decoder.LastError());
    saw_delayed_decode |= decoded->empty();
    Append(frames, std::move(*decoded));
    ++packet_count;
  }
  Check(packet_count > 0U, "fixture contained no video packets");
  Check(source.EndOfStream(), "null packet was not truthful end-of-stream");
  Check(source.LastError().empty(), "end-of-stream was reported as a demux failure");
  Check(saw_keyframe, "fixture contained no keyframe");
  Check(saw_reordered_timestamps,
        "fixture did not expose B-frame/reordered packet timestamps");
  Check(saw_delayed_decode,
        "fixture did not exercise a successful zero-frame Decode call");

  auto delayed = decoder.Flush();
  Check(delayed.has_value(), "decoder drain failed: " + decoder.LastError());
  const std::size_t delayed_frame_count = delayed->size();
  Append(frames, std::move(*delayed));
  Check(delayed_frame_count > 0U, "EOF drain returned no delayed B-frames");

  const auto drained = decoder.Flush();
  Check(!drained.has_value(), "fully drained decoder returned another batch");
  Check(decoder.LastError().empty(), "normal decoder EOF was reported as a failure");
  CheckDecodedFrames(frames);

  CheckSeek(source, decoder);

  decoder.Close();
  source.Close();
  Check(!decoder.IsOpen(), "decoder close retained codec state");
  Check(!source.IsOpen(), "source close retained demux state");

  auto invalid_decode = decoder.Decode(mmd::FfmpegPacket{});
  Check(!invalid_decode.has_value(), "closed decoder accepted an invalid packet");
  Check(!decoder.LastError().empty(), "closed decoder failure has no error");
}

}  // namespace

int main(int argc, char** argv) {
  if (!mmd::FfmpegVideoSupportCompiled()) {
    std::cout << "FFmpeg decoder test skipped: support was not compiled\n";
    return kSkip;
  }
  if (argc != 2) {
    std::cerr << "usage: mmd_ffmpeg_decoder_test <64x48 H.264 B-frame MP4>\n";
    return 2;
  }

  try {
    const std::filesystem::path fixture_path(argv[1]);
    Check(std::filesystem::is_regular_file(fixture_path),
          "FFmpeg fixture path is not a regular file");
    Run(fixture_path);
    std::cout << "FFmpeg decoder integration test passed\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FFmpeg decoder integration test failed: " << error.what() << '\n';
    return 1;
  }
}
