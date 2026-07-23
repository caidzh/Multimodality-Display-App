#pragma once

#include "mmd/vulkan_helpers.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mmd::vulkan {

inline constexpr std::uint32_t kReplacementCodepoint = 0xFFFDU;

struct GlyphMetrics {
  float width{};
  float height{};
  float bearing_x{};
  float bearing_y{};
  float advance{};
  float u0{};
  float v0{};
  float u1{};
  float v1{};
};

struct TextExtent {
  float width{};
  float line_height{};
  float ascender{};
};

struct TextVertex {
  Vec2 position;
  Vec2 uv;
  Color color;
};

struct TextMesh {
  std::vector<TextVertex> vertices;
  std::vector<std::uint32_t> indices;
};

// Rasterization occurs exactly once in Build(). Present-time work only looks
// up cached metrics and emits clipped quads from the immutable atlas pixels.
class CachedAsciiGlyphAtlas {
 public:
  [[nodiscard]] static CachedAsciiGlyphAtlas Build(const std::filesystem::path& font_path,
                                                   int pixel_height);

  [[nodiscard]] int width() const noexcept { return width_; }
  [[nodiscard]] int height() const noexcept { return height_; }
  [[nodiscard]] float line_height() const noexcept { return line_height_; }
  [[nodiscard]] float ascender() const noexcept { return ascender_; }
  [[nodiscard]] const std::vector<std::uint8_t>& pixels() const noexcept { return pixels_; }
  [[nodiscard]] const std::filesystem::path& font_path() const noexcept { return font_path_; }

  [[nodiscard]] TextExtent Measure(std::string_view utf8) const;
  [[nodiscard]] TextMesh BuildMesh(std::string_view utf8, Vec2 baseline_origin,
                                   ViewportRect clip, int framebuffer_width,
                                   int framebuffer_height, Color color) const;

 private:
  [[nodiscard]] const GlyphMetrics& Lookup(std::uint32_t codepoint) const noexcept;

  int width_{};
  int height_{};
  float line_height_{};
  float ascender_{};
  std::filesystem::path font_path_;
  std::vector<std::uint8_t> pixels_;
  std::array<GlyphMetrics, 128> ascii_{};
  GlyphMetrics replacement_{};
};

// MMD_FONT_PATH is authoritative when non-empty. Otherwise the first regular
// file from a deterministic Linux font fallback list is returned.
[[nodiscard]] std::filesystem::path ResolveVulkanFontPath();

}  // namespace mmd::vulkan
