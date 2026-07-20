#include "mmd/types.hpp"

#include <chrono>

namespace mmd {

Nanoseconds MonotonicNowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace mmd
