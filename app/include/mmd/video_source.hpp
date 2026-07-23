#pragma once

#include "mmd/types.hpp"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace mmd {

struct VideoSourceConfig {
  std::filesystem::path path;
  std::string container;
  std::string codec;
  int width{};
  int height{};
  double frame_rate{};
  Nanoseconds start_pts_ns{};
  Nanoseconds duration_ns{};
  std::size_t packet_size_bytes{64U * 1024U};
  // For compressed mock replay only: divide the entire file into this many
  // deterministic byte packets so the stage model spans the media timeline.
  std::size_t modeled_packet_count{};
  // Bounds CPU Y4M packet and decoded-RGBA allocation. The default admits an
  // 8K frame while rejecting crafted multi-gigabyte dimensions.
  std::size_t max_frame_pixels{kMaxCpuFramePixels};
};

class IPrimaryVideoSource {
 public:
  virtual ~IPrimaryVideoSource() = default;
  virtual bool Open(const VideoSourceConfig& config) = 0;
  virtual std::optional<EncodedVideoPacket> ReadPacket() = 0;
  virtual bool Seek(Nanoseconds source_pts_ns) = 0;
  virtual void Close() = 0;
  [[nodiscard]] virtual std::string LastError() const = 0;
};

class FileVideoSource final : public IPrimaryVideoSource {
 public:
  FileVideoSource() = default;
  ~FileVideoSource() override { Close(); }

  bool Open(const VideoSourceConfig& config) override;
  std::optional<EncodedVideoPacket> ReadPacket() override;
  bool Seek(Nanoseconds source_pts_ns) override;
  void Close() override;
  [[nodiscard]] std::string LastError() const override { return last_error_; }

 private:
  bool ParseY4mHeader();
  [[nodiscard]] std::optional<Nanoseconds> PacketOffsetNs(std::uint64_t packet_id) const;
  [[nodiscard]] std::uint64_t PacketAtOrBefore(Nanoseconds offset_ns) const;
  std::optional<EncodedVideoPacket> ReadY4mPacket();
  std::optional<EncodedVideoPacket> ReadBinaryPacket();

  VideoSourceConfig config_;
  std::ifstream stream_;
  std::string last_error_;
  std::streampos data_start_{};
  std::uint64_t next_packet_id_{};
  std::uint64_t y4m_fps_numerator_{};
  std::uint64_t y4m_frame_period_numerator_ns_{};
  std::size_t y4m_frame_size_{};
  std::uintmax_t binary_file_size_{};
  std::size_t binary_packet_count_{};
  std::uintmax_t binary_base_packet_size_{};
  std::uintmax_t binary_remainder_packets_{};
  bool is_y4m_{false};
  bool open_{false};
};

}  // namespace mmd
