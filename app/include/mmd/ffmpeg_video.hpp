#pragma once

#include "mmd/video_decoder.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace mmd {

[[nodiscard]] bool FfmpegVideoSupportCompiled() noexcept;

struct FfmpegVideoSourceConfig {
  std::filesystem::path path;
  int expected_width{};
  int expected_height{};
  Nanoseconds timeline_start_ns{};
  Nanoseconds duration_ns{};
  std::size_t max_frame_pixels{kMaxCpuFramePixels};
};

// Move-only ownership of one genuine libavformat-demuxed AVPacket. No FFmpeg
// type appears in this header, keeping disabled builds dependency-free.
class FfmpegPacket {
 public:
  FfmpegPacket();
  ~FfmpegPacket();
  FfmpegPacket(FfmpegPacket&&) noexcept;
  FfmpegPacket& operator=(FfmpegPacket&&) noexcept;
  FfmpegPacket(const FfmpegPacket&) = delete;
  FfmpegPacket& operator=(const FfmpegPacket&) = delete;

  [[nodiscard]] bool IsValid() const noexcept;
  [[nodiscard]] std::uint64_t PacketId() const noexcept;
  [[nodiscard]] Nanoseconds PacketIngressNs() const noexcept;
  [[nodiscard]] bool IsKeyframe() const noexcept;
  [[nodiscard]] std::optional<Nanoseconds> PresentationOffsetNs() const noexcept;
  [[nodiscard]] std::optional<Nanoseconds> DecodeOffsetNs() const noexcept;

 private:
  class Impl;
  explicit FfmpegPacket(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;

  friend class FfmpegPacketSource;
  friend class FfmpegVideoDecoder;
};

// libavformat packet source for the FFmpeg branch. This source must replace
// FileVideoSource for compressed inputs: arbitrary file chunks are not valid
// AVPackets and must never be passed to FfmpegVideoDecoder.
class FfmpegPacketSource {
 public:
  FfmpegPacketSource();
  ~FfmpegPacketSource();
  FfmpegPacketSource(FfmpegPacketSource&&) noexcept;
  FfmpegPacketSource& operator=(FfmpegPacketSource&&) noexcept;
  FfmpegPacketSource(const FfmpegPacketSource&) = delete;
  FfmpegPacketSource& operator=(const FfmpegPacketSource&) = delete;

  bool Open(const FfmpegVideoSourceConfig& config);
  [[nodiscard]] std::optional<FfmpegPacket> ReadPacket();
  // Seeks to a keyframe at or before timeline_pts_ns and flushes libavformat's
  // buffered demux state. Call FfmpegVideoDecoder::ResetAfterSeek afterward.
  bool Seek(Nanoseconds timeline_pts_ns);
  void Close() noexcept;

  [[nodiscard]] bool IsOpen() const noexcept;
  [[nodiscard]] bool EndOfStream() const noexcept;
  [[nodiscard]] std::string LastError() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  std::string last_error_;

  friend class FfmpegVideoDecoder;
};

// libavcodec + libswscale decoder paired with FfmpegPacketSource. Decode may
// successfully return an empty batch for a delayed/reordered codec. Flush
// sends the codec's null packet once and returns all delayed display frames.
class FfmpegVideoDecoder {
 public:
  FfmpegVideoDecoder();
  ~FfmpegVideoDecoder();
  FfmpegVideoDecoder(FfmpegVideoDecoder&&) noexcept;
  FfmpegVideoDecoder& operator=(FfmpegVideoDecoder&&) noexcept;
  FfmpegVideoDecoder(const FfmpegVideoDecoder&) = delete;
  FfmpegVideoDecoder& operator=(const FfmpegVideoDecoder&) = delete;

  bool Open(const FfmpegPacketSource& source);
  [[nodiscard]] std::optional<VideoFrameBatch> Decode(FfmpegPacket packet);
  [[nodiscard]] std::optional<VideoFrameBatch> Flush();
  bool ResetAfterSeek();
  void Close() noexcept;

  [[nodiscard]] bool IsOpen() const noexcept;
  [[nodiscard]] std::string LastError() const;
  [[nodiscard]] bool ProducesDecodedPixels() const noexcept { return true; }

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  std::string last_error_;
};

}  // namespace mmd
