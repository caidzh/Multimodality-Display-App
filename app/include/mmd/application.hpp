#pragma once

#include "mmd/scheduler.hpp"
#include "mmd/types.hpp"

#include <array>
#include <cstddef>
#include <filesystem>
#include <string>

namespace mmd {

struct ApplicationConfig {
  std::filesystem::path episode_path;
  std::filesystem::path trace_path{"mmd_trace.jsonl"};
  ReplayMode replay_mode{ReplayMode::Deterministic};
  std::size_t packet_queue_capacity{4U};
  std::size_t frame_queue_capacity{4U};
  bool allow_model_decoder{true};
};

struct RunSummary {
  std::string episode_id;
  std::string backend;
  std::string decoder;
  bool decoded_pixels{};
  std::size_t packets_read{};
  std::size_t frames_decoded{};
  std::size_t frames_presented{};
  std::size_t active_events_at_end{};
  std::size_t trace_records{};
  std::array<std::size_t, 6> dispatched_by_type{};
};

class MockApplication {
 public:
  RunSummary Run(const ApplicationConfig& config) const;
};

}  // namespace mmd
