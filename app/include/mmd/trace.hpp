#pragma once

#include "mmd/backends.hpp"
#include "mmd/types.hpp"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>

namespace mmd {

struct EventTraceTimes {
  std::optional<Nanoseconds> asset_decode_start_ns;
  std::optional<Nanoseconds> asset_decode_done_ns;
  std::optional<Nanoseconds> cpu_ready_ns;
  std::optional<Nanoseconds> gpu_upload_start_ns;
  std::optional<Nanoseconds> gpu_ready_ns;
  std::optional<Nanoseconds> render_start_ns;
  std::optional<Nanoseconds> render_done_ns;
  std::optional<Nanoseconds> xr_submit_ns;
  std::optional<Nanoseconds> runtime_or_present_ns;
};

class TraceLogger {
 public:
  explicit TraceLogger(const std::filesystem::path& output_path);
  TraceLogger(const TraceLogger&) = delete;
  TraceLogger& operator=(const TraceLogger&) = delete;
  ~TraceLogger();

  void RecordFrame(const VideoFrame& frame, Nanoseconds master_pts_ns,
                   Nanoseconds selected_ns,
                   const RenderResult& render, std::string_view backend);
  void RecordEvent(const TimelineEvent& event, const EventTraceTimes& times,
                   std::string_view backend);
  void RecordAudio(const TimelineEvent& event, const AudioQueueResult& result,
                   std::string_view backend);
  void Flush();
  [[nodiscard]] std::size_t records_written() const { return records_written_; }
  [[nodiscard]] const std::filesystem::path& path() const { return path_; }

 private:
  static std::string OptionalNumber(std::optional<Nanoseconds> value);
  void WriteLine(std::string line);

  std::filesystem::path path_;
  std::ofstream output_;
  mutable std::mutex mutex_;
  std::size_t records_written_{};
};

}  // namespace mmd
