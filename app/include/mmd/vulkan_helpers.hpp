#pragma once

#include "mmd/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mmd::vulkan {

// Coordinates in these helpers use the framebuffer convention: (0, 0) is the
// top-left.  The NDC conversion deliberately maps framebuffer top to y=-1 and
// bottom to y=+1, matching a positive-height Vulkan viewport.
struct Vec2 {
  float x{};
  float y{};
};

struct Color {
  float red{};
  float green{};
  float blue{};
  float alpha{1.0F};
};

struct ViewportRect {
  float x{};
  float y{};
  float width{};
  float height{};
};

struct OverlayVertex {
  Vec2 position;
  Color color;
};

struct OverlayMesh {
  std::vector<OverlayVertex> vertices;
  std::vector<std::uint32_t> indices;
};

struct AnnotationStyle {
  float line_width_pixels{3.0F};
  float point_radius_pixels{7.0F};
  float arrow_head_length_pixels{15.0F};
  float arrow_head_half_width_pixels{7.0F};
  Color outline{1.0F, 0.25F, 0.08F, 0.95F};
  Color fill{1.0F, 0.25F, 0.08F, 0.20F};
};

struct LabelLayout {
  ViewportRect background;
  // Baseline origin in framebuffer pixels. Glyph bearing offsets are applied
  // from this point; both background and glyph quads must be clipped to clip.
  Vec2 baseline_origin;
  ViewportRect clip;
  bool placed_above{false};
  bool clipped{false};
};

struct AnnotationDisplaySelection {
  bool filter_matched{false};
  bool geometry{false};
  bool label{false};
};

struct DecodedFrameValidation {
  bool valid{false};
  std::size_t expected_bytes{};
  std::string error;

  explicit operator bool() const noexcept { return valid; }
};

// API-independent forms of Vulkan swapchain choices keep these policies
// available to the CPU-only test target without pulling in Vulkan headers.
struct SurfaceFormatChoice {
  std::uint32_t format{};
  std::uint32_t color_space{};

  friend bool operator==(const SurfaceFormatChoice&, const SurfaceFormatChoice&) = default;
};

[[nodiscard]] ViewportRect AspectFitViewport(int video_width, int video_height,
                                             int framebuffer_width, int framebuffer_height);
[[nodiscard]] Vec2 VideoUvToViewport(Vec2 uv, const ViewportRect& viewport);
[[nodiscard]] Vec2 VideoPixelToViewport(Vec2 pixel, int video_width, int video_height,
                                        const ViewportRect& viewport);
[[nodiscard]] Vec2 ViewportToNdc(Vec2 point, int framebuffer_width, int framebuffer_height);
[[nodiscard]] Vec2 VideoUvToNdc(Vec2 uv, int video_width, int video_height,
                                int framebuffer_width, int framebuffer_height);
[[nodiscard]] Vec2 VideoPixelToNdc(Vec2 pixel, int video_width, int video_height,
                                   int framebuffer_width, int framebuffer_height);

[[nodiscard]] DecodedFrameValidation ValidateDecodedRgbaFrame(const VideoFrame& frame);
[[nodiscard]] AnnotationStyle DefaultAnnotationStyle(AnnotationPrimitive primitive);
// Ground-truth-gated projection diagnostics keep valid/legacy anchors cyan
// and make an outside-bbox projection red without modifying its coordinates.
[[nodiscard]] AnnotationStyle ProjectedAnchorStyle(
    std::optional<bool> projection_inside_active_bbox);
[[nodiscard]] ViewportRect AnnotationViewportBounds(const AnnotationPayload& annotation,
                                                     int video_width, int video_height,
                                                     int framebuffer_width,
                                                     int framebuffer_height);
[[nodiscard]] OverlayMesh BuildAnnotationMesh(const AnnotationPayload& annotation,
                                               int video_width, int video_height,
                                               int framebuffer_width, int framebuffer_height,
                                               std::optional<AnnotationStyle> style = std::nullopt);
[[nodiscard]] OverlayMesh BuildSolidRectMesh(ViewportRect rect, int framebuffer_width,
                                             int framebuffer_height, Color color);
[[nodiscard]] LabelLayout LayoutAnnotationLabel(
    ViewportRect video_viewport, ViewportRect annotation_bounds, float text_width_pixels,
    float line_height_pixels, float ascender_pixels, float horizontal_padding_pixels = 5.0F,
    float vertical_padding_pixels = 3.0F, float gap_pixels = 3.0F);
[[nodiscard]] bool AnnotationLabelMatches(
    std::string_view label, const std::vector<std::string>& case_insensitive_exact_filters);
[[nodiscard]] AnnotationDisplaySelection SelectAnnotationRepresentations(
    std::string_view label, const std::vector<std::string>& case_insensitive_exact_filters,
    bool show_geometry, bool show_label, bool label_renderer_available);

[[nodiscard]] SurfaceFormatChoice SelectSwapchainSurfaceFormat(
    const std::vector<SurfaceFormatChoice>& available, std::uint32_t preferred_format,
    std::uint32_t preferred_color_space,
    std::uint32_t undefined_format = UINT32_MAX);
[[nodiscard]] std::uint32_t SelectSwapchainPresentMode(
    const std::vector<std::uint32_t>& available, std::uint32_t mailbox_mode,
    std::uint32_t fifo_mode);
[[nodiscard]] std::uint32_t SelectSwapchainCompositeAlpha(
    std::uint32_t supported_flags, const std::vector<std::uint32_t>& preference_order);

}  // namespace mmd::vulkan
