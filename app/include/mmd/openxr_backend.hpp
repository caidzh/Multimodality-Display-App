#pragma once

#include <cstddef>
#include <string>

namespace mmd {

struct OpenXrProbeResult {
  bool success{false};
  std::size_t frames_submitted{};
  std::string message;
};

class OpenXrBackend {
 public:
  [[nodiscard]] static bool IsCompiled();
  // Exercises the loader/core lifecycle using XR_MND_headless. It does not claim
  // to be the not-yet-implemented Vulkan video composition backend.
  OpenXrProbeResult RunLifecycleProbe() const;
};

}  // namespace mmd
