#include "mmd/ffmpeg_video.hpp"

#ifndef MMD_ENABLE_FFMPEG_DECODER
#define MMD_ENABLE_FFMPEG_DECODER 0
#endif

#if MMD_ENABLE_FFMPEG_DECODER
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}
#endif

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <utility>

namespace mmd {

#if MMD_ENABLE_FFMPEG_DECODER
namespace {

constexpr AVRational kNanosecondTimeBase{1, 1'000'000'000};

[[nodiscard]] std::string FfmpegError(int result) {
  std::array<char, AV_ERROR_MAX_STRING_SIZE> message{};
  if (av_strerror(result, message.data(), message.size()) < 0) {
    return "unknown FFmpeg error " + std::to_string(result);
  }
  return std::string(message.data());
}

[[nodiscard]] bool ValidateFrameDimensions(int width, int height,
                                           std::size_t max_frame_pixels,
                                           std::string& error) {
  if (width <= 0 || height <= 0 || max_frame_pixels == 0U ||
      max_frame_pixels > kMaxCpuFramePixels) {
    error = "invalid FFmpeg frame dimensions or pixel limit";
    return false;
  }
  const auto unsigned_width = static_cast<std::size_t>(width);
  const auto unsigned_height = static_cast<std::size_t>(height);
  if (unsigned_width > std::numeric_limits<std::size_t>::max() / unsigned_height ||
      unsigned_width * unsigned_height > max_frame_pixels ||
      width > std::numeric_limits<int>::max() / 4) {
    error = "FFmpeg frame dimensions exceed the CPU RGBA frame limit";
    return false;
  }
  return true;
}

[[nodiscard]] bool CheckedSubtract(std::int64_t value, std::int64_t origin,
                                   std::int64_t& difference) {
  if ((origin > 0 && value < std::numeric_limits<std::int64_t>::min() + origin) ||
      (origin < 0 && value > std::numeric_limits<std::int64_t>::max() + origin)) {
    return false;
  }
  difference = value - origin;
  return true;
}

[[nodiscard]] std::optional<Nanoseconds> TimestampOffsetNs(std::int64_t timestamp,
                                                           std::int64_t origin,
                                                           AVRational time_base) {
  if (timestamp == AV_NOPTS_VALUE || time_base.num <= 0 || time_base.den <= 0) {
    return std::nullopt;
  }
  std::int64_t delta = 0;
  if (!CheckedSubtract(timestamp, origin, delta)) return std::nullopt;
  const auto rounding = static_cast<AVRounding>(AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
  const std::int64_t scaled =
      av_rescale_q_rnd(delta, time_base, kNanosecondTimeBase, rounding);
  if ((scaled == std::numeric_limits<std::int64_t>::min() ||
       scaled == std::numeric_limits<std::int64_t>::max()) &&
      delta != scaled) {
    return std::nullopt;
  }
  return scaled;
}

[[nodiscard]] bool CheckedAddTimestamp(Nanoseconds left, Nanoseconds right,
                                       Nanoseconds& result) {
  if ((right > 0 && left > std::numeric_limits<Nanoseconds>::max() - right) ||
      (right < 0 && left < std::numeric_limits<Nanoseconds>::min() - right)) {
    return false;
  }
  result = left + right;
  return true;
}

}  // namespace

class FfmpegPacket::Impl {
 public:
  ~Impl() {
    if (packet != nullptr) av_packet_free(&packet);
  }

  AVPacket* packet{};
  std::uint64_t packet_id{};
  Nanoseconds packet_ingress_ns{};
  bool keyframe{false};
  std::optional<Nanoseconds> presentation_offset_ns;
  std::optional<Nanoseconds> decode_offset_ns;
};

class FfmpegPacketSource::Impl {
 public:
  ~Impl() {
    if (codec_parameters != nullptr) avcodec_parameters_free(&codec_parameters);
    if (format_context != nullptr) avformat_close_input(&format_context);
  }

  FfmpegVideoSourceConfig config;
  AVFormatContext* format_context{};
  AVCodecParameters* codec_parameters{};
  AVRational time_base{};
  int stream_index{-1};
  std::optional<std::int64_t> timestamp_origin;
  std::uint64_t next_packet_id{};
  bool end_of_stream{false};
};

class FfmpegVideoDecoder::Impl {
 public:
  struct PacketObservation {
    Nanoseconds packet_ingress_ns{};
    Nanoseconds decode_start_ns{};
  };

  ~Impl() {
    if (scale_context != nullptr) sws_freeContext(scale_context);
    if (decoded_frame != nullptr) av_frame_free(&decoded_frame);
    if (codec_context != nullptr) avcodec_free_context(&codec_context);
  }

  [[nodiscard]] bool ConvertCurrentFrame(VideoFrame& output, std::string& error) {
    if (decoded_frame->width != expected_width || decoded_frame->height != expected_height) {
      error = "decoded FFmpeg frame dimensions do not match the episode manifest";
      return false;
    }
    if (decoded_frame->format == AV_PIX_FMT_NONE) {
      error = "decoded FFmpeg frame has no pixel format";
      return false;
    }

    std::int64_t frame_timestamp = decoded_frame->best_effort_timestamp;
    if (frame_timestamp == AV_NOPTS_VALUE) frame_timestamp = decoded_frame->pts;
    if (frame_timestamp == AV_NOPTS_VALUE) {
      error = "decoded FFmpeg frame has no presentation timestamp";
      return false;
    }
    if (!timestamp_origin) timestamp_origin = frame_timestamp;
    const auto offset_ns = TimestampOffsetNs(frame_timestamp, *timestamp_origin, time_base);
    if (!offset_ns || *offset_ns < 0) {
      error = "decoded FFmpeg frame timestamp cannot be normalized to the episode timeline";
      return false;
    }
    Nanoseconds timeline_pts_ns = 0;
    if (!CheckedAddTimestamp(timeline_start_ns, *offset_ns, timeline_pts_ns) ||
        timeline_pts_ns < timeline_start_ns || timeline_pts_ns >= timeline_end_ns) {
      error = "decoded FFmpeg frame timestamp is outside the episode timeline";
      return false;
    }

    const auto width = static_cast<std::size_t>(expected_width);
    const auto height = static_cast<std::size_t>(expected_height);
    const std::size_t rgba_bytes = width * height * 4U;
    output.frame_buffer.bytes.resize(rgba_bytes);
    std::array<std::uint8_t*, 4> destination_data{
        output.frame_buffer.bytes.data(), nullptr, nullptr, nullptr};
    std::array<int, 4> destination_linesize{expected_width * 4, 0, 0, 0};
    scale_context = sws_getCachedContext(
        scale_context, decoded_frame->width, decoded_frame->height,
        static_cast<AVPixelFormat>(decoded_frame->format), expected_width, expected_height,
        AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (scale_context == nullptr) {
      error = "could not create the FFmpeg RGBA conversion context";
      return false;
    }
    const int converted_rows =
        sws_scale(scale_context, decoded_frame->data, decoded_frame->linesize, 0,
                  decoded_frame->height, destination_data.data(), destination_linesize.data());
    if (converted_rows != expected_height) {
      error = "FFmpeg RGBA conversion returned an incomplete frame";
      return false;
    }

    output.source_pts_ns = timeline_pts_ns;
    output.width = expected_width;
    output.height = expected_height;
    output.pixel_format = PixelFormat::Rgba8;
    output.decode_done_ns = MonotonicNowNs();

    const auto observation = packet_observations.find(frame_timestamp);
    if (observation != packet_observations.end()) {
      output.packet_ingress_ns = observation->second.packet_ingress_ns;
      output.decode_start_ns = observation->second.decode_start_ns;
      packet_observations.erase(observation);
    } else {
      // Zero means that FFmpeg did not expose a trustworthy packet-to-frame
      // correspondence for this reordered frame. Do not invent packet ingress
      // or packet-specific decode-start observations for it.
      output.packet_ingress_ns = 0;
      output.decode_start_ns = 0;
    }
    return true;
  }

  [[nodiscard]] std::optional<VideoFrameBatch> ReceiveAvailable(bool draining,
                                                                 std::string& error) {
    VideoFrameBatch frames;
    for (;;) {
      av_frame_unref(decoded_frame);
      const int result = avcodec_receive_frame(codec_context, decoded_frame);
      if (result == AVERROR(EAGAIN)) {
        if (draining) {
          error = "FFmpeg decoder requested another packet after drain started";
          return std::nullopt;
        }
        break;
      }
      if (result == AVERROR_EOF) {
        drain_complete = true;
        break;
      }
      if (result < 0) {
        error = "avcodec_receive_frame failed: " + FfmpegError(result);
        return std::nullopt;
      }
      VideoFrame frame;
      if (!ConvertCurrentFrame(frame, error)) return std::nullopt;
      frames.push_back(std::move(frame));
    }

    std::stable_sort(frames.begin(), frames.end(), [](const VideoFrame& left,
                                                       const VideoFrame& right) {
      return left.source_pts_ns < right.source_pts_ns;
    });
    for (VideoFrame& frame : frames) {
      if (last_output_pts_ns && frame.source_pts_ns < *last_output_pts_ns) {
        error = "FFmpeg decoder produced non-monotonic display timestamps";
        return std::nullopt;
      }
      frame.frame_id = next_frame_id++;
      last_output_pts_ns = frame.source_pts_ns;
    }
    return frames;
  }

  AVCodecContext* codec_context{};
  AVFrame* decoded_frame{};
  SwsContext* scale_context{};
  AVRational time_base{};
  int expected_width{};
  int expected_height{};
  Nanoseconds timeline_start_ns{};
  Nanoseconds timeline_end_ns{};
  std::optional<std::int64_t> configured_timestamp_origin;
  std::optional<std::int64_t> timestamp_origin;
  std::multimap<std::int64_t, PacketObservation> packet_observations;
  std::optional<Nanoseconds> last_output_pts_ns;
  std::uint64_t next_frame_id{};
  bool drain_started{false};
  bool drain_complete{false};
};

#else

class FfmpegPacket::Impl {};
class FfmpegPacketSource::Impl {};
class FfmpegVideoDecoder::Impl {};

#endif

bool FfmpegVideoSupportCompiled() noexcept {
#if MMD_ENABLE_FFMPEG_DECODER
  return true;
#else
  return false;
#endif
}

FfmpegPacket::FfmpegPacket() = default;
FfmpegPacket::FfmpegPacket(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
FfmpegPacket::~FfmpegPacket() = default;
FfmpegPacket::FfmpegPacket(FfmpegPacket&&) noexcept = default;
FfmpegPacket& FfmpegPacket::operator=(FfmpegPacket&&) noexcept = default;

bool FfmpegPacket::IsValid() const noexcept {
#if MMD_ENABLE_FFMPEG_DECODER
  return impl_ != nullptr && impl_->packet != nullptr;
#else
  return false;
#endif
}

std::uint64_t FfmpegPacket::PacketId() const noexcept {
#if MMD_ENABLE_FFMPEG_DECODER
  return impl_ != nullptr ? impl_->packet_id : 0U;
#else
  return 0U;
#endif
}

Nanoseconds FfmpegPacket::PacketIngressNs() const noexcept {
#if MMD_ENABLE_FFMPEG_DECODER
  return impl_ != nullptr ? impl_->packet_ingress_ns : 0;
#else
  return 0;
#endif
}

bool FfmpegPacket::IsKeyframe() const noexcept {
#if MMD_ENABLE_FFMPEG_DECODER
  return impl_ != nullptr && impl_->keyframe;
#else
  return false;
#endif
}

std::optional<Nanoseconds> FfmpegPacket::PresentationOffsetNs() const noexcept {
#if MMD_ENABLE_FFMPEG_DECODER
  return impl_ != nullptr ? impl_->presentation_offset_ns : std::nullopt;
#else
  return std::nullopt;
#endif
}

std::optional<Nanoseconds> FfmpegPacket::DecodeOffsetNs() const noexcept {
#if MMD_ENABLE_FFMPEG_DECODER
  return impl_ != nullptr ? impl_->decode_offset_ns : std::nullopt;
#else
  return std::nullopt;
#endif
}

FfmpegPacketSource::FfmpegPacketSource() = default;
FfmpegPacketSource::~FfmpegPacketSource() = default;
FfmpegPacketSource::FfmpegPacketSource(FfmpegPacketSource&&) noexcept = default;
FfmpegPacketSource& FfmpegPacketSource::operator=(FfmpegPacketSource&&) noexcept = default;

bool FfmpegPacketSource::Open(const FfmpegVideoSourceConfig& config) {
  Close();
  last_error_.clear();
#if !MMD_ENABLE_FFMPEG_DECODER
  (void)config;
  last_error_ =
      "FFmpeg video support was not compiled (MMD_ENABLE_FFMPEG_DECODER=0)";
  return false;
#else
  std::string dimension_error;
  if (config.path.empty() || config.timeline_start_ns < 0 || config.duration_ns <= 0 ||
      config.timeline_start_ns >
          std::numeric_limits<Nanoseconds>::max() - config.duration_ns ||
      !ValidateFrameDimensions(config.expected_width, config.expected_height,
                               config.max_frame_pixels, dimension_error)) {
    last_error_ = dimension_error.empty() ? "invalid FFmpeg source configuration"
                                          : dimension_error;
    return false;
  }

  auto candidate = std::make_unique<Impl>();
  candidate->config = config;
  const std::string input_path = config.path.string();
  int result = avformat_open_input(&candidate->format_context, input_path.c_str(), nullptr, nullptr);
  if (result < 0) {
    last_error_ = "avformat_open_input failed for " + input_path + ": " +
                  FfmpegError(result);
    return false;
  }
  result = avformat_find_stream_info(candidate->format_context, nullptr);
  if (result < 0) {
    last_error_ = "avformat_find_stream_info failed: " + FfmpegError(result);
    return false;
  }
  result = av_find_best_stream(candidate->format_context, AVMEDIA_TYPE_VIDEO, -1, -1,
                               nullptr, 0);
  if (result < 0) {
    last_error_ = "input has no decodable video stream: " + FfmpegError(result);
    return false;
  }
  candidate->stream_index = result;
  AVStream* video_stream = candidate->format_context->streams[candidate->stream_index];
  if (video_stream == nullptr || video_stream->codecpar == nullptr ||
      video_stream->time_base.num <= 0 || video_stream->time_base.den <= 0) {
    last_error_ = "FFmpeg video stream has invalid codec parameters or time base";
    return false;
  }
  if (video_stream->codecpar->width != config.expected_width ||
      video_stream->codecpar->height != config.expected_height) {
    last_error_ = "FFmpeg video dimensions do not match the episode manifest";
    return false;
  }
  if (!ValidateFrameDimensions(video_stream->codecpar->width, video_stream->codecpar->height,
                               config.max_frame_pixels, dimension_error)) {
    last_error_ = dimension_error;
    return false;
  }
  candidate->codec_parameters = avcodec_parameters_alloc();
  if (candidate->codec_parameters == nullptr) {
    last_error_ = "could not allocate FFmpeg codec parameters";
    return false;
  }
  result = avcodec_parameters_copy(candidate->codec_parameters, video_stream->codecpar);
  if (result < 0) {
    last_error_ = "could not copy FFmpeg codec parameters: " + FfmpegError(result);
    return false;
  }
  candidate->time_base = video_stream->time_base;
  if (video_stream->start_time != AV_NOPTS_VALUE) {
    candidate->timestamp_origin = video_stream->start_time;
  } else if (candidate->format_context->start_time != AV_NOPTS_VALUE) {
    candidate->timestamp_origin = av_rescale_q(candidate->format_context->start_time,
                                                AVRational{1, AV_TIME_BASE},
                                                candidate->time_base);
  }
  impl_ = std::move(candidate);
  return true;
#endif
}

std::optional<FfmpegPacket> FfmpegPacketSource::ReadPacket() {
#if !MMD_ENABLE_FFMPEG_DECODER
  last_error_ =
      "FFmpeg video support was not compiled (MMD_ENABLE_FFMPEG_DECODER=0)";
  return std::nullopt;
#else
  if (impl_ == nullptr || impl_->format_context == nullptr) {
    last_error_ = "FFmpeg packet source is not open";
    return std::nullopt;
  }
  if (impl_->end_of_stream) {
    last_error_.clear();
    return std::nullopt;
  }

  AVPacket* packet = av_packet_alloc();
  if (packet == nullptr) {
    last_error_ = "could not allocate an FFmpeg packet";
    return std::nullopt;
  }
  for (;;) {
    const int result = av_read_frame(impl_->format_context, packet);
    if (result == AVERROR_EOF) {
      av_packet_free(&packet);
      impl_->end_of_stream = true;
      last_error_.clear();
      return std::nullopt;
    }
    if (result < 0) {
      av_packet_free(&packet);
      last_error_ = "av_read_frame failed: " + FfmpegError(result);
      return std::nullopt;
    }
    if (packet->stream_index != impl_->stream_index) {
      av_packet_unref(packet);
      continue;
    }

    auto packet_impl = std::make_unique<FfmpegPacket::Impl>();
    packet_impl->packet = packet;
    packet_impl->packet_id = impl_->next_packet_id++;
    packet_impl->packet_ingress_ns = MonotonicNowNs();
    packet_impl->keyframe = (packet->flags & AV_PKT_FLAG_KEY) != 0;
    if (impl_->timestamp_origin) {
      packet_impl->presentation_offset_ns =
          TimestampOffsetNs(packet->pts, *impl_->timestamp_origin, impl_->time_base);
      packet_impl->decode_offset_ns =
          TimestampOffsetNs(packet->dts, *impl_->timestamp_origin, impl_->time_base);
    }
    last_error_.clear();
    return FfmpegPacket(std::move(packet_impl));
  }
#endif
}

bool FfmpegPacketSource::Seek(Nanoseconds timeline_pts_ns) {
#if !MMD_ENABLE_FFMPEG_DECODER
  (void)timeline_pts_ns;
  last_error_ =
      "FFmpeg video support was not compiled (MMD_ENABLE_FFMPEG_DECODER=0)";
  return false;
#else
  if (impl_ == nullptr || impl_->format_context == nullptr) {
    last_error_ = "FFmpeg packet source is not open";
    return false;
  }
  const Nanoseconds timeline_end_ns =
      impl_->config.timeline_start_ns + impl_->config.duration_ns;
  if (timeline_pts_ns < impl_->config.timeline_start_ns ||
      timeline_pts_ns > timeline_end_ns) {
    last_error_ = "FFmpeg seek timestamp is outside the episode timeline";
    return false;
  }
  if (!impl_->timestamp_origin) {
    last_error_ = "FFmpeg stream has no stable timestamp origin for seeking";
    return false;
  }
  const Nanoseconds offset_ns = timeline_pts_ns - impl_->config.timeline_start_ns;
  const std::int64_t stream_offset =
      av_rescale_q(offset_ns, kNanosecondTimeBase, impl_->time_base);
  std::int64_t stream_target = 0;
  if (!CheckedAddTimestamp(*impl_->timestamp_origin, stream_offset, stream_target)) {
    last_error_ = "FFmpeg seek timestamp overflows the stream time base";
    return false;
  }
  const int result = av_seek_frame(impl_->format_context, impl_->stream_index,
                                   stream_target, AVSEEK_FLAG_BACKWARD);
  if (result < 0) {
    last_error_ = "av_seek_frame failed: " + FfmpegError(result);
    return false;
  }
  avformat_flush(impl_->format_context);
  impl_->next_packet_id = 0;
  impl_->end_of_stream = false;
  last_error_.clear();
  return true;
#endif
}

void FfmpegPacketSource::Close() noexcept { impl_.reset(); }

bool FfmpegPacketSource::IsOpen() const noexcept {
#if MMD_ENABLE_FFMPEG_DECODER
  return impl_ != nullptr && impl_->format_context != nullptr;
#else
  return false;
#endif
}

bool FfmpegPacketSource::EndOfStream() const noexcept {
#if MMD_ENABLE_FFMPEG_DECODER
  return impl_ != nullptr && impl_->end_of_stream;
#else
  return false;
#endif
}

std::string FfmpegPacketSource::LastError() const { return last_error_; }

FfmpegVideoDecoder::FfmpegVideoDecoder() = default;
FfmpegVideoDecoder::~FfmpegVideoDecoder() = default;
FfmpegVideoDecoder::FfmpegVideoDecoder(FfmpegVideoDecoder&&) noexcept = default;
FfmpegVideoDecoder& FfmpegVideoDecoder::operator=(FfmpegVideoDecoder&&) noexcept = default;

bool FfmpegVideoDecoder::Open(const FfmpegPacketSource& source) {
  Close();
  last_error_.clear();
#if !MMD_ENABLE_FFMPEG_DECODER
  (void)source;
  last_error_ =
      "FFmpeg video support was not compiled (MMD_ENABLE_FFMPEG_DECODER=0)";
  return false;
#else
  if (source.impl_ == nullptr || source.impl_->codec_parameters == nullptr) {
    last_error_ = "FFmpeg decoder requires an open FfmpegPacketSource";
    return false;
  }
  const AVCodec* codec = avcodec_find_decoder(source.impl_->codec_parameters->codec_id);
  if (codec == nullptr) {
    last_error_ = "no FFmpeg decoder is available for the primary video codec";
    return false;
  }
  auto candidate = std::make_unique<Impl>();
  candidate->codec_context = avcodec_alloc_context3(codec);
  if (candidate->codec_context == nullptr) {
    last_error_ = "could not allocate the FFmpeg decoder context";
    return false;
  }
  int result = avcodec_parameters_to_context(candidate->codec_context,
                                              source.impl_->codec_parameters);
  if (result < 0) {
    last_error_ = "avcodec_parameters_to_context failed: " + FfmpegError(result);
    return false;
  }
  candidate->codec_context->pkt_timebase = source.impl_->time_base;
  result = avcodec_open2(candidate->codec_context, codec, nullptr);
  if (result < 0) {
    last_error_ = "avcodec_open2 failed: " + FfmpegError(result);
    return false;
  }
  candidate->decoded_frame = av_frame_alloc();
  if (candidate->decoded_frame == nullptr) {
    last_error_ = "could not allocate an FFmpeg decoded frame";
    return false;
  }
  candidate->time_base = source.impl_->time_base;
  candidate->expected_width = source.impl_->config.expected_width;
  candidate->expected_height = source.impl_->config.expected_height;
  candidate->timeline_start_ns = source.impl_->config.timeline_start_ns;
  candidate->timeline_end_ns = source.impl_->config.timeline_start_ns +
                               source.impl_->config.duration_ns;
  candidate->configured_timestamp_origin = source.impl_->timestamp_origin;
  candidate->timestamp_origin = candidate->configured_timestamp_origin;
  impl_ = std::move(candidate);
  return true;
#endif
}

std::optional<VideoFrameBatch> FfmpegVideoDecoder::Decode(FfmpegPacket packet) {
#if !MMD_ENABLE_FFMPEG_DECODER
  (void)packet;
  last_error_ =
      "FFmpeg video support was not compiled (MMD_ENABLE_FFMPEG_DECODER=0)";
  return std::nullopt;
#else
  if (impl_ == nullptr || impl_->codec_context == nullptr) {
    last_error_ = "FFmpeg decoder is not open";
    return std::nullopt;
  }
  if (!packet.IsValid()) {
    last_error_ = "FFmpeg decoder received an invalid packet";
    return std::nullopt;
  }
  if (impl_->drain_started) {
    last_error_ = "FFmpeg decoder cannot accept packets after drain started";
    return std::nullopt;
  }

  const Nanoseconds decode_start_ns = MonotonicNowNs();
  if (packet.impl_->packet->pts != AV_NOPTS_VALUE) {
    impl_->packet_observations.emplace(
        packet.impl_->packet->pts,
        Impl::PacketObservation{packet.impl_->packet_ingress_ns, decode_start_ns});
  }
  const int result = avcodec_send_packet(impl_->codec_context, packet.impl_->packet);
  if (result < 0) {
    last_error_ = "avcodec_send_packet failed: " + FfmpegError(result);
    return std::nullopt;
  }
  auto frames = impl_->ReceiveAvailable(false, last_error_);
  if (frames) last_error_.clear();
  return frames;
#endif
}

std::optional<VideoFrameBatch> FfmpegVideoDecoder::Flush() {
#if !MMD_ENABLE_FFMPEG_DECODER
  last_error_ =
      "FFmpeg video support was not compiled (MMD_ENABLE_FFMPEG_DECODER=0)";
  return std::nullopt;
#else
  if (impl_ == nullptr || impl_->codec_context == nullptr) {
    last_error_ = "FFmpeg decoder is not open";
    return std::nullopt;
  }
  if (impl_->drain_complete) {
    last_error_.clear();
    return std::nullopt;
  }
  if (!impl_->drain_started) {
    const int result = avcodec_send_packet(impl_->codec_context, nullptr);
    if (result < 0 && result != AVERROR_EOF) {
      last_error_ = "could not start FFmpeg decoder drain: " + FfmpegError(result);
      return std::nullopt;
    }
    impl_->drain_started = true;
    if (result == AVERROR_EOF) impl_->drain_complete = true;
  }
  if (impl_->drain_complete) {
    last_error_.clear();
    return VideoFrameBatch{};
  }
  auto frames = impl_->ReceiveAvailable(true, last_error_);
  if (frames) last_error_.clear();
  return frames;
#endif
}

bool FfmpegVideoDecoder::ResetAfterSeek() {
#if !MMD_ENABLE_FFMPEG_DECODER
  last_error_ =
      "FFmpeg video support was not compiled (MMD_ENABLE_FFMPEG_DECODER=0)";
  return false;
#else
  if (impl_ == nullptr || impl_->codec_context == nullptr) {
    last_error_ = "FFmpeg decoder is not open";
    return false;
  }
  avcodec_flush_buffers(impl_->codec_context);
  av_frame_unref(impl_->decoded_frame);
  impl_->packet_observations.clear();
  impl_->last_output_pts_ns.reset();
  impl_->timestamp_origin = impl_->configured_timestamp_origin;
  impl_->next_frame_id = 0;
  impl_->drain_started = false;
  impl_->drain_complete = false;
  last_error_.clear();
  return true;
#endif
}

void FfmpegVideoDecoder::Close() noexcept { impl_.reset(); }

bool FfmpegVideoDecoder::IsOpen() const noexcept {
#if MMD_ENABLE_FFMPEG_DECODER
  return impl_ != nullptr && impl_->codec_context != nullptr;
#else
  return false;
#endif
}

std::string FfmpegVideoDecoder::LastError() const { return last_error_; }

}  // namespace mmd
