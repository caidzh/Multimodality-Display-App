#pragma once

#include "mmd/types.hpp"

#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace mmd {

class EpisodeError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

class EpisodeLoader {
 public:
  Episode Load(const std::filesystem::path& episode_root) const;
  static std::filesystem::path ResolveAsset(const std::filesystem::path& episode_root,
                                            const std::filesystem::path& relative_path,
                                            bool require_exists = true);
};

Nanoseconds SecondsToNanoseconds(double seconds);

}  // namespace mmd
