#pragma once

#include "mmd/types.hpp"

#include <optional>
#include <string>
#include <vector>

namespace mmd {

struct VideoStreamInfo {
  std::string container;
  std::string codec;
  int width{};
  int height{};
  double frame_rate{};
};

using VideoFrameBatch = std::vector<VideoFrame>;

class IVideoDecoder {
 public:
  virtual ~IVideoDecoder() = default;
  virtual bool Open(const VideoStreamInfo& info) = 0;
  // A present-but-empty batch is a successful decode that produced no output
  // yet (normal for reordered codecs). nullopt from Decode is a failure and
  // must have a non-empty LastError().
  virtual std::optional<VideoFrameBatch> Decode(EncodedVideoPacket packet) = 0;
  // Flush may return a final batch, then nullopt with an empty LastError() once
  // fully drained. A null result with a non-empty error is a flush failure.
  virtual std::optional<VideoFrameBatch> Flush() = 0;
  virtual void Close() = 0;
  [[nodiscard]] virtual std::string LastError() const = 0;
  [[nodiscard]] virtual bool ProducesDecodedPixels() const = 0;
};

// Dependency-free, genuine CPU conversion for raw YUV4MPEG2 C420 frames.
class Y4mCpuDecoder final : public IVideoDecoder {
 public:
  bool Open(const VideoStreamInfo& info) override;
  std::optional<VideoFrameBatch> Decode(EncodedVideoPacket packet) override;
  std::optional<VideoFrameBatch> Flush() override { return std::nullopt; }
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
  std::optional<VideoFrameBatch> Decode(EncodedVideoPacket packet) override;
  std::optional<VideoFrameBatch> Flush() override { return std::nullopt; }
  void Close() override { open_ = false; }
  [[nodiscard]] std::string LastError() const override { return last_error_; }
  [[nodiscard]] bool ProducesDecodedPixels() const override { return false; }

 private:
  VideoStreamInfo info_;
  std::string last_error_;
  bool open_{false};
};

}  // namespace mmd
