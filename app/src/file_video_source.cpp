#include "mmd/video_source.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <sstream>

namespace mmd {
namespace {

bool StartsWith(std::string_view value, std::string_view prefix) {
  return value.size() >= prefix.size() && value.substr(0, prefix.size()) == prefix;
}

bool ParsePositiveInt(std::string_view text, int& result) {
  if (text.empty()) return false;
  int parsed = 0;
  const auto conversion = std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (conversion.ec != std::errc{} || conversion.ptr != text.data() + text.size() || parsed <= 0) {
    return false;
  }
  result = parsed;
  return true;
}

bool IsY4mFrameMarker(std::string_view marker) {
  return marker == "FRAME" || StartsWith(marker, "FRAME ");
}

// Computes floor(value * multiplier / divisor) without requiring a non-standard
// wide integer. ParsePositiveInt bounds divisor to INT_MAX, so both products in
// the remainder term fit in uint64_t. The quotient term is checked explicitly.
bool CheckedScaleAndDivide(std::uint64_t value, std::uint64_t multiplier,
                           std::uint64_t divisor, std::uint64_t& result) {
  const std::uint64_t value_quotient = value / divisor;
  const std::uint64_t value_remainder = value % divisor;
  if (value_quotient > std::numeric_limits<std::uint64_t>::max() / multiplier) {
    return false;
  }

  const std::uint64_t multiplier_quotient = multiplier / divisor;
  const std::uint64_t multiplier_remainder = multiplier % divisor;
  const std::uint64_t remainder_term =
      value_remainder * multiplier_quotient +
      value_remainder * multiplier_remainder / divisor;
  const std::uint64_t quotient_term = value_quotient * multiplier;
  if (quotient_term > std::numeric_limits<std::uint64_t>::max() - remainder_term) {
    return false;
  }
  result = quotient_term + remainder_term;
  return true;
}

}  // namespace

bool FileVideoSource::Open(const VideoSourceConfig& config) {
  Close();
  config_ = config;
  last_error_.clear();
  if (config_.path.empty() || config_.width <= 0 || config_.height <= 0 ||
      !std::isfinite(config_.frame_rate) || config_.frame_rate <= 0.0 ||
      config_.frame_rate > 1'000'000'000.0 ||
      config_.start_pts_ns < 0 || config_.duration_ns <= 0 ||
      config_.start_pts_ns > std::numeric_limits<Nanoseconds>::max() - config_.duration_ns ||
      config_.packet_size_bytes == 0U ||
      config_.packet_size_bytes > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()) ||
      config_.max_frame_pixels == 0U || config_.max_frame_pixels > kMaxCpuFramePixels) {
    last_error_ = "invalid file video source configuration";
    return false;
  }
  stream_.open(config_.path, std::ios::binary);
  if (!stream_) {
    last_error_ = "cannot open primary video: " + config_.path.string();
    return false;
  }
  const long double frame_duration_ns =
      1'000'000'000.0L / static_cast<long double>(config_.frame_rate);
  if (!std::isfinite(frame_duration_ns) ||
      frame_duration_ns > static_cast<long double>(std::numeric_limits<Nanoseconds>::max())) {
    last_error_ = "primary video frame rate is outside nanosecond timeline precision";
    stream_.close();
    return false;
  }
  is_y4m_ = config_.container == "y4m" || config_.codec == "rawvideo" || config_.path.extension() == ".y4m";
  if (is_y4m_ && !ParseY4mHeader()) {
    stream_.close();
    return false;
  }
  if (!is_y4m_) {
    data_start_ = stream_.tellg();
    std::error_code error;
    binary_file_size_ = std::filesystem::file_size(config_.path, error);
    if (error || binary_file_size_ == 0U) {
      last_error_ = "compressed primary video is empty or unreadable";
      stream_.close();
      return false;
    }
    if (config_.modeled_packet_count > 0U) {
      binary_packet_count_ = static_cast<std::size_t>(std::min<std::uintmax_t>(
          config_.modeled_packet_count, binary_file_size_));
      binary_base_packet_size_ = binary_file_size_ / binary_packet_count_;
      binary_remainder_packets_ = binary_file_size_ % binary_packet_count_;
      const std::uintmax_t largest_packet_size =
          binary_base_packet_size_ + (binary_remainder_packets_ > 0U ? 1U : 0U);
      if (largest_packet_size >
          static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max())) {
        last_error_ = "modeled compressed packet size is not representable by the file reader";
        stream_.close();
        return false;
      }
    }
  }
  next_packet_id_ = 0;
  open_ = true;
  return true;
}

bool FileVideoSource::ParseY4mHeader() {
  std::string header;
  if (!std::getline(stream_, header)) {
    last_error_ = "cannot read Y4M header";
    return false;
  }
  if (!header.empty() && header.back() == '\r') header.pop_back();
  if (!StartsWith(header, "YUV4MPEG2 ")) {
    last_error_ = "invalid Y4M signature";
    return false;
  }
  int width = 0;
  int height = 0;
  int fps_numerator = 0;
  int fps_denominator = 0;
  bool supported_chroma = true;
  bool found_width = false;
  bool found_height = false;
  bool found_frame_rate = false;
  bool found_chroma = false;
  std::istringstream tokens(header.substr(10));
  std::string token;
  while (tokens >> token) {
    if (token.front() == 'W') {
      if (found_width || !ParsePositiveInt(std::string_view(token).substr(1U), width)) {
        last_error_ = "malformed or duplicate Y4M width token: " + token;
        return false;
      }
      found_width = true;
    } else if (token.front() == 'H') {
      if (found_height || !ParsePositiveInt(std::string_view(token).substr(1U), height)) {
        last_error_ = "malformed or duplicate Y4M height token: " + token;
        return false;
      }
      found_height = true;
    } else if (token.front() == 'F') {
      const auto separator = token.find(':', 1U);
      if (found_frame_rate || separator == std::string::npos ||
          token.find(':', separator + 1U) != std::string::npos ||
          !ParsePositiveInt(std::string_view(token).substr(1U, separator - 1U), fps_numerator) ||
          !ParsePositiveInt(std::string_view(token).substr(separator + 1U), fps_denominator)) {
        last_error_ = "malformed or duplicate Y4M frame-rate token: " + token;
        return false;
      }
      found_frame_rate = true;
    } else if (token.front() == 'C') {
      if (found_chroma) {
        last_error_ = "duplicate Y4M chroma token: " + token;
        return false;
      }
      supported_chroma = token == "C420" || token == "C420jpeg" ||
                         token == "C420mpeg2" || token == "C420paldv";
      found_chroma = true;
    }
  }
  if (!found_width || !found_height || !found_frame_rate) {
    last_error_ = "Y4M header must declare positive width, height, and frame rate";
    return false;
  }
  if (width != config_.width || height != config_.height ||
      width % 2 != 0 || height % 2 != 0) {
    last_error_ = "Y4M dimensions do not match manifest or are not even";
    return false;
  }
  if (!supported_chroma) {
    last_error_ = "only Y4M C420 chroma is supported";
    return false;
  }
  const double header_fps = static_cast<double>(fps_numerator) / static_cast<double>(fps_denominator);
  const double tolerance = std::max(1e-9, std::abs(config_.frame_rate) * 1e-6);
  if (std::abs(header_fps - config_.frame_rate) > tolerance) {
    last_error_ = "Y4M frame rate does not match manifest";
    return false;
  }
  constexpr std::uint64_t kNanosecondsPerSecond = 1'000'000'000ULL;
  y4m_fps_numerator_ = static_cast<std::uint64_t>(fps_numerator);
  y4m_frame_period_numerator_ns_ =
      static_cast<std::uint64_t>(fps_denominator) * kNanosecondsPerSecond;
  if (y4m_frame_period_numerator_ns_ < y4m_fps_numerator_) {
    last_error_ = "Y4M frame rate exceeds nanosecond timeline precision";
    return false;
  }
  const auto unsigned_width = static_cast<std::size_t>(width);
  const auto unsigned_height = static_cast<std::size_t>(height);
  if (unsigned_width > std::numeric_limits<std::size_t>::max() / unsigned_height) {
    last_error_ = "Y4M dimensions overflow frame size";
    return false;
  }
  const auto pixels = unsigned_width * unsigned_height;
  if (pixels > config_.max_frame_pixels) {
    last_error_ = "Y4M dimensions exceed the configured CPU frame-pixel limit";
    return false;
  }
  if (pixels > std::numeric_limits<std::size_t>::max() - pixels / 2U) {
    last_error_ = "Y4M dimensions overflow frame size";
    return false;
  }
  y4m_frame_size_ = pixels + pixels / 2U;
  if (y4m_frame_size_ > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max())) {
    last_error_ = "Y4M frame size is not representable by the file reader";
    return false;
  }
  if (y4m_frame_size_ > static_cast<std::size_t>(std::numeric_limits<std::streamoff>::max())) {
    last_error_ = "Y4M frame size is not seekable by the file reader";
    return false;
  }
  data_start_ = stream_.tellg();
  if (data_start_ == std::streampos(-1)) {
    last_error_ = "cannot determine the first Y4M frame position";
    return false;
  }
  return true;
}

std::optional<EncodedVideoPacket> FileVideoSource::ReadPacket() {
  if (!open_) {
    last_error_ = "video source is not open";
    return std::nullopt;
  }
  return is_y4m_ ? ReadY4mPacket() : ReadBinaryPacket();
}

std::optional<Nanoseconds> FileVideoSource::PacketOffsetNs(std::uint64_t packet_id) const {
  if (is_y4m_) {
    std::uint64_t offset = 0;
    if (!CheckedScaleAndDivide(packet_id, y4m_frame_period_numerator_ns_,
                               y4m_fps_numerator_, offset) ||
        offset > static_cast<std::uint64_t>(std::numeric_limits<Nanoseconds>::max())) {
      return std::nullopt;
    }
    return static_cast<Nanoseconds>(offset);
  }

  const long double offset = std::floor(
      static_cast<long double>(packet_id) * 1'000'000'000.0L /
      static_cast<long double>(config_.frame_rate));
  if (!std::isfinite(offset) || offset < 0.0L ||
      offset > static_cast<long double>(std::numeric_limits<Nanoseconds>::max())) {
    return std::nullopt;
  }
  return static_cast<Nanoseconds>(offset);
}

std::uint64_t FileVideoSource::PacketAtOrBefore(Nanoseconds offset_ns) const {
  std::uint64_t lower = 0;
  std::uint64_t upper = static_cast<std::uint64_t>(offset_ns);
  while (lower < upper) {
    const std::uint64_t middle = lower + (upper - lower) / 2U + 1U;
    const auto middle_offset = PacketOffsetNs(middle);
    if (middle_offset && *middle_offset <= offset_ns) {
      lower = middle;
    } else {
      upper = middle - 1U;
    }
  }
  return lower;
}

std::optional<EncodedVideoPacket> FileVideoSource::ReadY4mPacket() {
  const auto packet_offset = PacketOffsetNs(next_packet_id_);
  if (!packet_offset ||
      *packet_offset > std::numeric_limits<Nanoseconds>::max() - config_.start_pts_ns) {
    last_error_ = "packet PTS overflow";
    return std::nullopt;
  }
  const Nanoseconds pts = config_.start_pts_ns + *packet_offset;
  if (pts >= config_.start_pts_ns + config_.duration_ns) return std::nullopt;
  std::string marker;
  if (!std::getline(stream_, marker)) {
    last_error_ = "Y4M ended before the duration declared in the manifest";
    return std::nullopt;
  }
  if (!marker.empty() && marker.back() == '\r') marker.pop_back();
  if (!IsY4mFrameMarker(marker)) {
    last_error_ = "invalid Y4M frame marker at packet " + std::to_string(next_packet_id_);
    return std::nullopt;
  }
  EncodedVideoPacket packet;
  packet.packet_id = next_packet_id_++;
  packet.source_pts_ns = pts;
  packet.duration_ns = config_.start_pts_ns + config_.duration_ns - pts;
  if (const auto next_offset = PacketOffsetNs(next_packet_id_)) {
    if (*next_offset <= *packet_offset) {
      last_error_ = "packet duration is below nanosecond timeline precision";
      return std::nullopt;
    }
    packet.duration_ns = std::min(packet.duration_ns, *next_offset - *packet_offset);
  }
  packet.bytes.resize(y4m_frame_size_);
  stream_.read(reinterpret_cast<char*>(packet.bytes.data()), static_cast<std::streamsize>(packet.bytes.size()));
  if (stream_.gcount() != static_cast<std::streamsize>(packet.bytes.size())) {
    last_error_ = "truncated Y4M frame payload";
    return std::nullopt;
  }
  packet.packet_ingress_ns = MonotonicNowNs();
  return packet;
}

std::optional<EncodedVideoPacket> FileVideoSource::ReadBinaryPacket() {
  if (binary_packet_count_ > 0U && next_packet_id_ >= binary_packet_count_) return std::nullopt;
  const auto packet_offset = PacketOffsetNs(next_packet_id_);
  if (!packet_offset ||
      *packet_offset > std::numeric_limits<Nanoseconds>::max() - config_.start_pts_ns) {
    last_error_ = "packet PTS overflow";
    return std::nullopt;
  }
  const Nanoseconds pts = config_.start_pts_ns + *packet_offset;
  if (pts >= config_.start_pts_ns + config_.duration_ns) return std::nullopt;
  EncodedVideoPacket packet;
  std::size_t bytes_to_read = config_.packet_size_bytes;
  if (binary_packet_count_ > 0U) {
    const std::uintmax_t modeled_size = binary_base_packet_size_ +
        (next_packet_id_ < binary_remainder_packets_ ? 1U : 0U);
    bytes_to_read = static_cast<std::size_t>(modeled_size);
  }
  packet.bytes.resize(bytes_to_read);
  stream_.read(reinterpret_cast<char*>(packet.bytes.data()), static_cast<std::streamsize>(packet.bytes.size()));
  const auto count = stream_.gcount();
  if (count <= 0) {
    if (!stream_.eof()) last_error_ = "failed to read compressed primary video packet";
    return std::nullopt;
  }
  packet.bytes.resize(static_cast<std::size_t>(count));
  packet.packet_id = next_packet_id_++;
  packet.source_pts_ns = pts;
  packet.duration_ns = config_.start_pts_ns + config_.duration_ns - pts;
  if (const auto next_offset = PacketOffsetNs(next_packet_id_)) {
    if (*next_offset <= *packet_offset) {
      last_error_ = "packet duration is below nanosecond timeline precision";
      return std::nullopt;
    }
    packet.duration_ns = std::min(packet.duration_ns, *next_offset - *packet_offset);
  }
  packet.packet_ingress_ns = MonotonicNowNs();
  return packet;
}

bool FileVideoSource::Seek(Nanoseconds source_pts_ns) {
  if (!open_ || source_pts_ns < config_.start_pts_ns ||
      source_pts_ns > config_.start_pts_ns + config_.duration_ns) {
    last_error_ = "seek PTS is outside the open stream";
    return false;
  }
  const auto target_packet = PacketAtOrBefore(source_pts_ns - config_.start_pts_ns);
  stream_.clear();
  stream_.seekg(data_start_);
  if (!stream_) {
    last_error_ = "failed to seek primary video";
    return false;
  }
  next_packet_id_ = 0;
  if (is_y4m_) {
    std::string marker;
    for (std::uint64_t i = 0; i < target_packet; ++i) {
      if (!std::getline(stream_, marker)) {
        last_error_ = "Y4M ended while seeking to packet " + std::to_string(target_packet);
        return false;
      }
      if (!marker.empty() && marker.back() == '\r') marker.pop_back();
      if (!IsY4mFrameMarker(marker)) {
        last_error_ = "invalid Y4M frame marker while seeking at packet " + std::to_string(i);
        return false;
      }
      stream_.seekg(static_cast<std::streamoff>(y4m_frame_size_), std::ios::cur);
      if (!stream_) {
        last_error_ = "truncated Y4M frame payload while seeking to packet " +
                      std::to_string(target_packet);
        return false;
      }
      ++next_packet_id_;
    }
  } else {
    std::uintmax_t unsigned_offset = 0;
    if (binary_packet_count_ > 0U) {
      if (target_packet > binary_packet_count_) {
        last_error_ = "seek PTS is beyond the modeled packet timeline";
        return false;
      }
      unsigned_offset = static_cast<std::uintmax_t>(target_packet) * binary_base_packet_size_ +
                        std::min<std::uintmax_t>(target_packet, binary_remainder_packets_);
    } else {
      if (target_packet > std::numeric_limits<std::uintmax_t>::max() / config_.packet_size_bytes) {
        last_error_ = "binary seek offset overflow";
        return false;
      }
      unsigned_offset = static_cast<std::uintmax_t>(target_packet) * config_.packet_size_bytes;
    }
    if (unsigned_offset > static_cast<std::uintmax_t>(std::numeric_limits<std::streamoff>::max())) {
      last_error_ = "binary seek offset is not representable";
      return false;
    }
    const auto offset = static_cast<std::streamoff>(unsigned_offset);
    stream_.seekg(offset, std::ios::cur);
    if (!stream_) {
      last_error_ = "failed to seek compressed primary video";
      return false;
    }
    next_packet_id_ = target_packet;
  }
  last_error_.clear();
  return true;
}

void FileVideoSource::Close() {
  if (stream_.is_open()) stream_.close();
  open_ = false;
  is_y4m_ = false;
  y4m_fps_numerator_ = 0;
  y4m_frame_period_numerator_ns_ = 0;
  y4m_frame_size_ = 0;
  binary_file_size_ = 0;
  binary_packet_count_ = 0;
  binary_base_packet_size_ = 0;
  binary_remainder_packets_ = 0;
  next_packet_id_ = 0;
}

}  // namespace mmd
