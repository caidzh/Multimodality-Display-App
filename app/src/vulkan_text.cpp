#include "mmd/vulkan_text.hpp"

#ifndef MMD_ENABLE_VULKAN_TEXT
#define MMD_ENABLE_VULKAN_TEXT 0
#endif

#if MMD_ENABLE_VULKAN_TEXT
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace mmd::vulkan {
namespace {

constexpr std::size_t kFirstPrintableAscii = 32U;
constexpr std::size_t kLastPrintableAscii = 126U;
constexpr int kAtlasWidth = 512;
constexpr int kAtlasPadding = 1;

[[nodiscard]] bool IsRegularFile(const std::filesystem::path& path) {
  std::error_code error;
  const bool regular = std::filesystem::is_regular_file(path, error);
  return regular && !error;
}

[[nodiscard]] std::uint32_t DecodeNextUtf8(std::string_view text, std::size_t& offset) {
  const auto replacement = [&] {
    ++offset;
    return kReplacementCodepoint;
  };
  const auto first = static_cast<std::uint8_t>(text[offset]);
  if (first < 0x80U) {
    ++offset;
    return first;
  }
  std::size_t length = 0U;
  std::uint32_t codepoint = 0U;
  if ((first & 0xE0U) == 0xC0U) {
    length = 2U;
    codepoint = first & 0x1FU;
  } else if ((first & 0xF0U) == 0xE0U) {
    length = 3U;
    codepoint = first & 0x0FU;
  } else if ((first & 0xF8U) == 0xF0U) {
    length = 4U;
    codepoint = first & 0x07U;
  } else {
    return replacement();
  }
  if (offset + length > text.size()) return replacement();
  for (std::size_t index = 1U; index < length; ++index) {
    const auto continuation = static_cast<std::uint8_t>(text[offset + index]);
    if ((continuation & 0xC0U) != 0x80U) return replacement();
    codepoint = (codepoint << 6U) | (continuation & 0x3FU);
  }
  const bool overlong = (length == 2U && codepoint < 0x80U) ||
                        (length == 3U && codepoint < 0x800U) ||
                        (length == 4U && codepoint < 0x10000U);
  if (overlong || codepoint > 0x10FFFFU ||
      (codepoint >= 0xD800U && codepoint <= 0xDFFFU)) {
    return replacement();
  }
  offset += length;
  return codepoint;
}

[[nodiscard]] std::uint32_t CheckedIndex(std::size_t index) {
  if (index > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
    throw std::length_error("text mesh exceeds the 32-bit index limit");
  }
  return static_cast<std::uint32_t>(index);
}

[[nodiscard]] bool ValidColor(const Color& color) {
  const std::array<float, 4> values{color.red, color.green, color.blue, color.alpha};
  return std::all_of(values.begin(), values.end(), [](float value) {
    return std::isfinite(value) && value >= 0.0F && value <= 1.0F;
  });
}

#if MMD_ENABLE_VULKAN_TEXT

struct RasterGlyph {
  GlyphMetrics metrics;
  int width{};
  int height{};
  std::vector<std::uint8_t> pixels;
};

class FreeTypeLibrary {
 public:
  FreeTypeLibrary() {
    if (FT_Init_FreeType(&value_) != 0) {
      throw std::runtime_error("FreeType library initialization failed");
    }
  }
  ~FreeTypeLibrary() {
    if (value_ != nullptr) (void)FT_Done_FreeType(value_);
  }
  FreeTypeLibrary(const FreeTypeLibrary&) = delete;
  FreeTypeLibrary& operator=(const FreeTypeLibrary&) = delete;
  [[nodiscard]] FT_Library get() const noexcept { return value_; }

 private:
  FT_Library value_{};
};

class FreeTypeFace {
 public:
  FreeTypeFace(FT_Library library, const std::filesystem::path& path) {
    const std::string native_path = path.string();
    if (FT_New_Face(library, native_path.c_str(), 0, &value_) != 0) {
      throw std::runtime_error("FreeType could not open font: " + path.string());
    }
  }
  ~FreeTypeFace() {
    if (value_ != nullptr) (void)FT_Done_Face(value_);
  }
  FreeTypeFace(const FreeTypeFace&) = delete;
  FreeTypeFace& operator=(const FreeTypeFace&) = delete;
  [[nodiscard]] FT_Face get() const noexcept { return value_; }

 private:
  FT_Face value_{};
};

[[nodiscard]] RasterGlyph RasterizeGlyph(FT_Face face, std::uint32_t requested_codepoint) {
  FT_UInt glyph_index = FT_Get_Char_Index(face, requested_codepoint);
  if (glyph_index == 0U && requested_codepoint != static_cast<std::uint32_t>('?')) {
    glyph_index = FT_Get_Char_Index(face, static_cast<FT_ULong>('?'));
  }
  if (FT_Load_Glyph(face, glyph_index, FT_LOAD_DEFAULT) != 0 ||
      FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0) {
    throw std::runtime_error("FreeType could not rasterize a cached annotation glyph");
  }
  const FT_GlyphSlot slot = face->glyph;
  const FT_Bitmap& bitmap = slot->bitmap;
  if (bitmap.pixel_mode != FT_PIXEL_MODE_GRAY && bitmap.width != 0U && bitmap.rows != 0U) {
    throw std::runtime_error("FreeType returned a non-grayscale annotation glyph");
  }
  if (bitmap.width > static_cast<unsigned int>(std::numeric_limits<int>::max()) ||
      bitmap.rows > static_cast<unsigned int>(std::numeric_limits<int>::max())) {
    throw std::runtime_error("FreeType annotation glyph dimensions are too large");
  }
  RasterGlyph result;
  result.width = static_cast<int>(bitmap.width);
  result.height = static_cast<int>(bitmap.rows);
  result.metrics.width = static_cast<float>(result.width);
  result.metrics.height = static_cast<float>(result.height);
  result.metrics.bearing_x = static_cast<float>(slot->bitmap_left);
  result.metrics.bearing_y = static_cast<float>(slot->bitmap_top);
  result.metrics.advance = static_cast<float>(slot->advance.x) / 64.0F;
  if (result.metrics.advance <= 0.0F) {
    result.metrics.advance = static_cast<float>(std::max(result.width, 1));
  }
  if (result.width == 0 || result.height == 0) return result;
  if (bitmap.buffer == nullptr || std::abs(bitmap.pitch) < result.width) {
    throw std::runtime_error("FreeType returned an invalid annotation glyph bitmap");
  }
  const std::size_t pixel_count = static_cast<std::size_t>(result.width) *
                                  static_cast<std::size_t>(result.height);
  result.pixels.resize(pixel_count);
  const unsigned int maximum_gray = bitmap.num_grays > 1U ? bitmap.num_grays - 1U : 255U;
  for (int row = 0; row < result.height; ++row) {
    const int source_row = bitmap.pitch >= 0 ? row : result.height - 1 - row;
    const auto* source = bitmap.buffer +
                         static_cast<std::ptrdiff_t>(source_row) *
                             static_cast<std::ptrdiff_t>(std::abs(bitmap.pitch));
    for (int column = 0; column < result.width; ++column) {
      const unsigned int gray = source[column];
      result.pixels[static_cast<std::size_t>(row) * static_cast<std::size_t>(result.width) +
                    static_cast<std::size_t>(column)] =
          static_cast<std::uint8_t>((gray * 255U) / maximum_gray);
    }
  }
  return result;
}

#endif

}  // namespace

std::filesystem::path ResolveVulkanFontPath() {
  if (const char* configured = std::getenv("MMD_FONT_PATH");
      configured != nullptr && *configured != '\0') {
    const std::filesystem::path path(configured);
    if (!IsRegularFile(path)) {
      throw std::runtime_error("MMD_FONT_PATH does not name a regular font file: " +
                               path.string());
    }
    return path;
  }
  constexpr std::array<const char*, 5> fallbacks{
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      "/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf",
      "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
      "/usr/share/fonts/TTF/DejaVuSans.ttf",
      "/usr/local/share/fonts/DejaVuSans.ttf"};
  for (const char* fallback : fallbacks) {
    const std::filesystem::path path(fallback);
    if (IsRegularFile(path)) return path;
  }
  throw std::runtime_error(
      "no annotation font was found; set MMD_FONT_PATH to a readable TrueType/OpenType font");
}

CachedAsciiGlyphAtlas CachedAsciiGlyphAtlas::Build(const std::filesystem::path& font_path,
                                                   int pixel_height) {
#if !MMD_ENABLE_VULKAN_TEXT
  (void)font_path;
  (void)pixel_height;
  throw std::logic_error(
      "Vulkan annotation text was not compiled; enable MMD_ENABLE_VULKAN_TEXT with FreeType");
#else
  if (!IsRegularFile(font_path)) {
    throw std::invalid_argument("annotation font path is not a regular file: " +
                                font_path.string());
  }
  if (pixel_height < 8 || pixel_height > 128) {
    throw std::invalid_argument("annotation font pixel height must be in [8, 128]");
  }
  FreeTypeLibrary library;
  FreeTypeFace face(library.get(), font_path);
  if (FT_Set_Pixel_Sizes(face.get(), 0U, static_cast<FT_UInt>(pixel_height)) != 0) {
    throw std::runtime_error("FreeType could not select the annotation font pixel size");
  }

  std::array<RasterGlyph, 128> ascii;
  for (std::size_t codepoint = kFirstPrintableAscii;
       codepoint <= kLastPrintableAscii; ++codepoint) {
    ascii[codepoint] = RasterizeGlyph(face.get(), static_cast<std::uint32_t>(codepoint));
  }
  RasterGlyph replacement = RasterizeGlyph(face.get(), kReplacementCodepoint);

  struct PackedGlyph {
    RasterGlyph* raster{};
    int x{};
    int y{};
  };
  std::vector<PackedGlyph> packed;
  packed.reserve((kLastPrintableAscii - kFirstPrintableAscii + 1U) + 1U);
  int cursor_x = kAtlasPadding;
  int cursor_y = kAtlasPadding;
  int row_height = 0;
  const auto pack = [&](RasterGlyph& glyph) {
    if (glyph.width + kAtlasPadding * 2 > kAtlasWidth) {
      throw std::runtime_error("annotation glyph is wider than the fixed atlas");
    }
    if (cursor_x + glyph.width + kAtlasPadding > kAtlasWidth) {
      cursor_x = kAtlasPadding;
      cursor_y += row_height + kAtlasPadding;
      row_height = 0;
    }
    packed.push_back({&glyph, cursor_x, cursor_y});
    cursor_x += glyph.width + kAtlasPadding;
    row_height = std::max(row_height, glyph.height);
  };
  for (std::size_t codepoint = kFirstPrintableAscii;
       codepoint <= kLastPrintableAscii; ++codepoint) {
    pack(ascii[codepoint]);
  }
  pack(replacement);
  const int used_height = cursor_y + row_height + kAtlasPadding;
  int atlas_height = 1;
  while (atlas_height < used_height) {
    if (atlas_height > 2048) throw std::runtime_error("annotation glyph atlas is too tall");
    atlas_height *= 2;
  }

  CachedAsciiGlyphAtlas atlas;
  atlas.width_ = kAtlasWidth;
  atlas.height_ = atlas_height;
  atlas.font_path_ = font_path;
  atlas.line_height_ = static_cast<float>(face.get()->size->metrics.height) / 64.0F;
  atlas.ascender_ = static_cast<float>(face.get()->size->metrics.ascender) / 64.0F;
  atlas.line_height_ = std::max(atlas.line_height_, static_cast<float>(pixel_height));
  atlas.ascender_ = std::clamp(atlas.ascender_, 0.0F, atlas.line_height_);
  atlas.pixels_.assign(static_cast<std::size_t>(atlas.width_) *
                           static_cast<std::size_t>(atlas.height_),
                       0U);
  for (const PackedGlyph& glyph : packed) {
    for (int row = 0; row < glyph.raster->height; ++row) {
      const std::size_t destination =
          static_cast<std::size_t>(glyph.y + row) * static_cast<std::size_t>(atlas.width_) +
          static_cast<std::size_t>(glyph.x);
      const std::size_t source = static_cast<std::size_t>(row) *
                                 static_cast<std::size_t>(glyph.raster->width);
      std::copy_n(glyph.raster->pixels.begin() + static_cast<std::ptrdiff_t>(source),
                  glyph.raster->width,
                  atlas.pixels_.begin() + static_cast<std::ptrdiff_t>(destination));
    }
    GlyphMetrics& metrics = glyph.raster->metrics;
    metrics.u0 = static_cast<float>(glyph.x) / static_cast<float>(atlas.width_);
    metrics.v0 = static_cast<float>(glyph.y) / static_cast<float>(atlas.height_);
    metrics.u1 = static_cast<float>(glyph.x + glyph.raster->width) /
                 static_cast<float>(atlas.width_);
    metrics.v1 = static_cast<float>(glyph.y + glyph.raster->height) /
                 static_cast<float>(atlas.height_);
  }
  for (std::size_t codepoint = kFirstPrintableAscii;
       codepoint <= kLastPrintableAscii; ++codepoint) {
    atlas.ascii_[codepoint] = ascii[codepoint].metrics;
  }
  atlas.replacement_ = replacement.metrics;
  return atlas;
#endif
}

const GlyphMetrics& CachedAsciiGlyphAtlas::Lookup(std::uint32_t codepoint) const noexcept {
  if (codepoint >= kFirstPrintableAscii && codepoint <= kLastPrintableAscii) {
    return ascii_[codepoint];
  }
  return replacement_;
}

TextExtent CachedAsciiGlyphAtlas::Measure(std::string_view utf8) const {
  double width = 0.0;
  std::size_t offset = 0U;
  while (offset < utf8.size()) {
    width += static_cast<double>(Lookup(DecodeNextUtf8(utf8, offset)).advance);
    if (width >= static_cast<double>(std::numeric_limits<float>::max())) {
      width = static_cast<double>(std::numeric_limits<float>::max());
      break;
    }
  }
  return {static_cast<float>(width), line_height_, ascender_};
}

TextMesh CachedAsciiGlyphAtlas::BuildMesh(std::string_view utf8, Vec2 baseline_origin,
                                         ViewportRect clip, int framebuffer_width,
                                         int framebuffer_height, Color color) const {
  if (width_ <= 0 || height_ <= 0 || pixels_.empty()) {
    throw std::logic_error("annotation glyph atlas is not initialized");
  }
  if (framebuffer_width <= 0 || framebuffer_height <= 0 ||
      !std::isfinite(baseline_origin.x) || !std::isfinite(baseline_origin.y) ||
      !std::isfinite(clip.x) || !std::isfinite(clip.y) || !std::isfinite(clip.width) ||
      !std::isfinite(clip.height) || clip.width <= 0.0F || clip.height <= 0.0F ||
      !ValidColor(color)) {
    throw std::invalid_argument("invalid annotation text-mesh parameters");
  }
  const float clip_right = clip.x + clip.width;
  const float clip_bottom = clip.y + clip.height;
  TextMesh mesh;
  float pen_x = baseline_origin.x;
  std::size_t offset = 0U;
  while (offset < utf8.size()) {
    const GlyphMetrics& glyph = Lookup(DecodeNextUtf8(utf8, offset));
    const float left = pen_x + glyph.bearing_x;
    const float top = baseline_origin.y - glyph.bearing_y;
    const float right = left + glyph.width;
    const float bottom = top + glyph.height;
    const float clipped_left = std::max(left, clip.x);
    const float clipped_top = std::max(top, clip.y);
    const float clipped_right = std::min(right, clip_right);
    const float clipped_bottom = std::min(bottom, clip_bottom);
    if (glyph.width > 0.0F && glyph.height > 0.0F &&
        clipped_left < clipped_right && clipped_top < clipped_bottom) {
      const float horizontal = glyph.u1 - glyph.u0;
      const float vertical = glyph.v1 - glyph.v0;
      const float u0 = glyph.u0 + (clipped_left - left) * horizontal / glyph.width;
      const float v0 = glyph.v0 + (clipped_top - top) * vertical / glyph.height;
      const float u1 = glyph.u1 - (right - clipped_right) * horizontal / glyph.width;
      const float v1 = glyph.v1 - (bottom - clipped_bottom) * vertical / glyph.height;
      const std::uint32_t base = CheckedIndex(mesh.vertices.size());
      mesh.vertices.push_back(
          {ViewportToNdc({clipped_left, clipped_top}, framebuffer_width, framebuffer_height),
           {u0, v0}, color});
      mesh.vertices.push_back(
          {ViewportToNdc({clipped_left, clipped_bottom}, framebuffer_width, framebuffer_height),
           {u0, v1}, color});
      mesh.vertices.push_back(
          {ViewportToNdc({clipped_right, clipped_top}, framebuffer_width, framebuffer_height),
           {u1, v0}, color});
      mesh.vertices.push_back(
          {ViewportToNdc({clipped_right, clipped_bottom}, framebuffer_width, framebuffer_height),
           {u1, v1}, color});
      mesh.indices.insert(mesh.indices.end(),
                          {base, base + 1U, base + 2U, base + 2U, base + 1U, base + 3U});
    }
    pen_x += glyph.advance;
    if (pen_x > clip_right + line_height_) break;
  }
  return mesh;
}

}  // namespace mmd::vulkan
