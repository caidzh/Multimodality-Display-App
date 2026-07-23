#include "mmd/video_decoder.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace mmd {
namespace {

std::uint8_t ClampByte(int value) {
  return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

VideoFrame MakeFrameShell(const EncodedVideoPacket& packet, const VideoStreamInfo& info) {
  VideoFrame frame;
  frame.frame_id = packet.packet_id;
  frame.source_pts_ns = packet.source_pts_ns;
  frame.packet_ingress_ns = packet.packet_ingress_ns;
  frame.decode_start_ns = MonotonicNowNs();
  frame.width = info.width;
  frame.height = info.height;
  return frame;
}

}  // namespace

bool Y4mCpuDecoder::Open(const VideoStreamInfo& info) {
  Close();
  info_ = info;
  if (info.width <= 0 || info.height <= 0 || info.width % 2 != 0 || info.height % 2 != 0 ||
      !(info.container == "y4m" || info.codec == "rawvideo")) {
    last_error_ = "Y4mCpuDecoder requires even dimensions and y4m/rawvideo input";
    return false;
  }
  const auto width = static_cast<std::size_t>(info.width);
  const auto height = static_cast<std::size_t>(info.height);
  if (width > std::numeric_limits<std::size_t>::max() / height ||
      width * height > kMaxCpuFramePixels) {
    last_error_ = "Y4mCpuDecoder dimensions exceed the CPU frame-pixel limit";
    return false;
  }
  open_ = true;
  last_error_.clear();
  return true;
}

std::optional<VideoFrameBatch> Y4mCpuDecoder::Decode(EncodedVideoPacket packet) {
  if (!open_) {
    last_error_ = "decoder is not open";
    return std::nullopt;
  }
  const auto width = static_cast<std::size_t>(info_.width);
  const auto height = static_cast<std::size_t>(info_.height);
  const auto y_size = width * height;
  const auto uv_size = y_size / 4U;
  if (packet.bytes.size() != y_size + uv_size * 2U) {
    last_error_ = "raw Y4M packet has an unexpected payload size";
    return std::nullopt;
  }
  if (y_size > std::numeric_limits<std::size_t>::max() / 4U) {
    last_error_ = "decoded frame allocation would overflow";
    return std::nullopt;
  }
  VideoFrame frame = MakeFrameShell(packet, info_);
  frame.pixel_format = PixelFormat::Rgba8;
  frame.frame_buffer.bytes.resize(y_size * 4U);
  const std::uint8_t* y_plane = packet.bytes.data();
  const std::uint8_t* u_plane = y_plane + y_size;
  const std::uint8_t* v_plane = u_plane + uv_size;
  for (std::size_t y = 0; y < height; ++y) {
    for (std::size_t x = 0; x < width; ++x) {
      const int luma = static_cast<int>(y_plane[y * width + x]);
      const int u = static_cast<int>(u_plane[(y / 2U) * (width / 2U) + x / 2U]);
      const int v = static_cast<int>(v_plane[(y / 2U) * (width / 2U) + x / 2U]);
      const int c = std::max(0, luma - 16);
      const int d = u - 128;
      const int e = v - 128;
      const std::size_t output = (y * width + x) * 4U;
      frame.frame_buffer.bytes[output] = ClampByte((298 * c + 409 * e + 128) >> 8);
      frame.frame_buffer.bytes[output + 1U] = ClampByte((298 * c - 100 * d - 208 * e + 128) >> 8);
      frame.frame_buffer.bytes[output + 2U] = ClampByte((298 * c + 516 * d + 128) >> 8);
      frame.frame_buffer.bytes[output + 3U] = 255U;
    }
  }
  frame.decode_done_ns = MonotonicNowNs();
  last_error_.clear();
  VideoFrameBatch batch;
  batch.push_back(std::move(frame));
  return batch;
}

void Y4mCpuDecoder::Close() { open_ = false; }

bool MockVideoDecoder::Open(const VideoStreamInfo& info) {
  Close();
  if (info.width <= 0 || info.height <= 0) {
    last_error_ = "invalid mock decoder dimensions";
    return false;
  }
  info_ = info;
  open_ = true;
  last_error_.clear();
  return true;
}

std::optional<VideoFrameBatch> MockVideoDecoder::Decode(EncodedVideoPacket packet) {
  if (!open_) {
    last_error_ = "decoder is not open";
    return std::nullopt;
  }
  VideoFrame frame = MakeFrameShell(packet, info_);
  frame.pixel_format = PixelFormat::EncodedBytes;
  frame.frame_buffer.bytes = std::move(packet.bytes);
  frame.decode_done_ns = MonotonicNowNs();
  last_error_.clear();
  VideoFrameBatch batch;
  batch.push_back(std::move(frame));
  return batch;
}

}  // namespace mmd
