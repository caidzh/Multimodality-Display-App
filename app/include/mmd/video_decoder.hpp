#pragma once

#include "mmd/types.hpp"

#include <optional>
#include <string>

namespace mmd {

struct VideoStreamInfo {
  std::string container;
  std::string codec;
  int width{};
  int height{};
  double frame_rate{};
};

class IVideoDecoder {
 public:
  virtual ~IVideoDecoder() = default;
  virtual bool Open(const VideoStreamInfo& info) = 0;
  virtual std::optional<VideoFrame> Decode(EncodedVideoPacket packet) = 0;
  virtual std::optional<VideoFrame> Flush() = 0;
  virtual void Close() = 0;
  [[nodiscard]] virtual std::string LastError() const = 0;
  [[nodiscard]] virtual bool ProducesDecodedPixels() const = 0;
};

// Dependency-free, genuine CPU conversion for raw YUV4MPEG2 C420 frames.
class Y4mCpuDecoder final : public IVideoDecoder {
 public:
  bool Open(const VideoStreamInfo& info) override;
  std::optional<VideoFrame> Decode(EncodedVideoPacket packet) override;
  std::optional<VideoFrame> Flush() override { return std::nullopt; }
  void Close() override;
  [[nodiscard]] std::string LastError() const override { return last_error_; }
  [[nodiscard]] bool ProducesDecodedPixels() const override { return true; }

 private:
  VideoStreamInfo info_;
  std::string last_error_;
  bool open_{false};
};

// Explicit test/stage-model decoder. It never claims compressed bytes are pixels.
class MockVideoDecoder final : public IVideoDecoder {
 public:
  bool Open(const VideoStreamInfo& info) override;
  std::optional<VideoFrame> Decode(EncodedVideoPacket packet) override;
  std::optional<VideoFrame> Flush() override { return std::nullopt; }
  void Close() override { open_ = false; }
  [[nodiscard]] std::string LastError() const override { return last_error_; }
  [[nodiscard]] bool ProducesDecodedPixels() const override { return false; }

 private:
  VideoStreamInfo info_;
  std::string last_error_;
  bool open_{false};
};

}  // namespace mmd
