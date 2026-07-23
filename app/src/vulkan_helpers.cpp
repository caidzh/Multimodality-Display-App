#include "mmd/vulkan_helpers.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace mmd::vulkan {
namespace {

constexpr float kGeometryEpsilon = 1.0e-5F;
constexpr std::size_t kPointSegments = 20U;

[[nodiscard]] bool IsFinite(float value) { return std::isfinite(value); }

[[nodiscard]] bool IsValidColor(const Color& color) {
  const std::array<float, 4> components{color.red, color.green, color.blue, color.alpha};
  return std::all_of(components.begin(), components.end(), [](float component) {
    return IsFinite(component) && component >= 0.0F && component <= 1.0F;
  });
}

void ValidateRect(const ViewportRect& rect, const char* description,
                  bool allow_zero_size = false) {
  if (!IsFinite(rect.x) || !IsFinite(rect.y) || !IsFinite(rect.width) ||
      !IsFinite(rect.height) || rect.width < 0.0F || rect.height < 0.0F ||
      (!allow_zero_size && (rect.width <= 0.0F || rect.height <= 0.0F))) {
    throw std::invalid_argument(std::string(description) +
                                " must be finite with non-negative size");
  }
}

void ValidateDimensions(int width, int height, const char* description) {
  if (width <= 0 || height <= 0) {
    throw std::invalid_argument(std::string(description) + " dimensions must be positive");
  }
}

[[nodiscard]] std::uint32_t CheckedVertexIndex(std::size_t index) {
  if (index > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
    throw std::length_error("annotation mesh exceeds the 32-bit index limit");
  }
  return static_cast<std::uint32_t>(index);
}

void AppendQuad(OverlayMesh& mesh, Vec2 a, Vec2 b, Vec2 c, Vec2 d, Color color) {
  const std::uint32_t base = CheckedVertexIndex(mesh.vertices.size());
  mesh.vertices.push_back({a, color});
  mesh.vertices.push_back({b, color});
  mesh.vertices.push_back({c, color});
  mesh.vertices.push_back({d, color});
  constexpr std::array<std::uint32_t, 6> local_indices{0U, 1U, 2U, 2U, 1U, 3U};
  for (const std::uint32_t index : local_indices) mesh.indices.push_back(base + index);
}

[[nodiscard]] Vec2 ToNdc(Vec2 framebuffer_point, int framebuffer_width,
                         int framebuffer_height) {
  return ViewportToNdc(framebuffer_point, framebuffer_width, framebuffer_height);
}

void AppendLine(OverlayMesh& mesh, Vec2 from, Vec2 to, float width_pixels, Color color,
                int framebuffer_width, int framebuffer_height) {
  const float dx = to.x - from.x;
  const float dy = to.y - from.y;
  const float length = std::hypot(dx, dy);
  if (length <= kGeometryEpsilon) {
    throw std::invalid_argument("annotation line contains a zero-length segment");
  }
  const float half_width = width_pixels * 0.5F;
  const Vec2 normal{-dy * half_width / length, dx * half_width / length};
  AppendQuad(mesh, ToNdc({from.x + normal.x, from.y + normal.y}, framebuffer_width,
                         framebuffer_height),
             ToNdc({from.x - normal.x, from.y - normal.y}, framebuffer_width,
                   framebuffer_height),
             ToNdc({to.x + normal.x, to.y + normal.y}, framebuffer_width,
                   framebuffer_height),
             ToNdc({to.x - normal.x, to.y - normal.y}, framebuffer_width,
                   framebuffer_height),
             color);
}

void AppendDisk(OverlayMesh& mesh, Vec2 center, float radius_pixels, Color color,
                int framebuffer_width, int framebuffer_height) {
  const std::uint32_t base = CheckedVertexIndex(mesh.vertices.size());
  mesh.vertices.push_back({ToNdc(center, framebuffer_width, framebuffer_height), color});
  constexpr float two_pi = 6.28318530717958647692F;
  for (std::size_t index = 0; index < kPointSegments; ++index) {
    const float angle = two_pi * static_cast<float>(index) /
                        static_cast<float>(kPointSegments);
    const Vec2 edge{center.x + radius_pixels * std::cos(angle),
                    center.y + radius_pixels * std::sin(angle)};
    mesh.vertices.push_back({ToNdc(edge, framebuffer_width, framebuffer_height), color});
  }
  for (std::size_t index = 0; index < kPointSegments; ++index) {
    const auto current = static_cast<std::uint32_t>(index) + 1U;
    const auto next = static_cast<std::uint32_t>((index + 1U) % kPointSegments) + 1U;
    mesh.indices.push_back(base);
    mesh.indices.push_back(base + current);
    mesh.indices.push_back(base + next);
  }
}

[[nodiscard]] float Cross(Vec2 a, Vec2 b, Vec2 c) {
  return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

[[nodiscard]] float SignedDoubleArea(const std::vector<Vec2>& points) {
  float area = 0.0F;
  for (std::size_t index = 0; index < points.size(); ++index) {
    const Vec2 current = points[index];
    const Vec2 next = points[(index + 1U) % points.size()];
    area += current.x * next.y - next.x * current.y;
  }
  return area;
}

[[nodiscard]] bool PointInTriangle(Vec2 point, Vec2 a, Vec2 b, Vec2 c,
                                   float orientation) {
  const float ab = Cross(a, b, point) * orientation;
  const float bc = Cross(b, c, point) * orientation;
  const float ca = Cross(c, a, point) * orientation;
  return ab >= -kGeometryEpsilon && bc >= -kGeometryEpsilon &&
         ca >= -kGeometryEpsilon;
}

void AppendPolygonFill(OverlayMesh& mesh, const std::vector<Vec2>& framebuffer_points,
                       Color color, int framebuffer_width, int framebuffer_height) {
  if (framebuffer_points.size() < 3U) {
    throw std::invalid_argument("region geometry must contain at least three points");
  }
  const float area = SignedDoubleArea(framebuffer_points);
  if (std::abs(area) <= kGeometryEpsilon) {
    throw std::invalid_argument("region polygon has zero area");
  }
  const float orientation = area > 0.0F ? 1.0F : -1.0F;
  const std::uint32_t base = CheckedVertexIndex(mesh.vertices.size());
  for (const Vec2 point : framebuffer_points) {
    mesh.vertices.push_back({ToNdc(point, framebuffer_width, framebuffer_height), color});
  }

  std::vector<std::size_t> remaining(framebuffer_points.size());
  for (std::size_t index = 0; index < remaining.size(); ++index) remaining[index] = index;
  while (remaining.size() > 3U) {
    bool clipped = false;
    for (std::size_t index = 0; index < remaining.size(); ++index) {
      const std::size_t previous_index = remaining[(index + remaining.size() - 1U) % remaining.size()];
      const std::size_t current_index = remaining[index];
      const std::size_t next_index = remaining[(index + 1U) % remaining.size()];
      const Vec2 previous = framebuffer_points[previous_index];
      const Vec2 current = framebuffer_points[current_index];
      const Vec2 next = framebuffer_points[next_index];
      if (Cross(previous, current, next) * orientation <= kGeometryEpsilon) continue;

      bool contains_point = false;
      for (const std::size_t candidate : remaining) {
        if (candidate == previous_index || candidate == current_index || candidate == next_index) {
          continue;
        }
        if (PointInTriangle(framebuffer_points[candidate], previous, current, next, orientation)) {
          contains_point = true;
          break;
        }
      }
      if (contains_point) continue;
      mesh.indices.push_back(base + CheckedVertexIndex(previous_index));
      mesh.indices.push_back(base + CheckedVertexIndex(current_index));
      mesh.indices.push_back(base + CheckedVertexIndex(next_index));
      remaining.erase(remaining.begin() + static_cast<std::ptrdiff_t>(index));
      clipped = true;
      break;
    }
    if (!clipped) {
      throw std::invalid_argument("region polygon is self-intersecting or cannot be triangulated");
    }
  }
  mesh.indices.push_back(base + CheckedVertexIndex(remaining[0]));
  mesh.indices.push_back(base + CheckedVertexIndex(remaining[1]));
  mesh.indices.push_back(base + CheckedVertexIndex(remaining[2]));
}

[[nodiscard]] std::vector<Vec2> AnnotationPoints(const AnnotationPayload& annotation,
                                                 int video_width, int video_height,
                                                 const ViewportRect& viewport) {
  const auto& geometry = annotation.geometry;
  for (const double coordinate : geometry) {
    if (!std::isfinite(coordinate)) {
      throw std::invalid_argument("annotation coordinates must be finite");
    }
    if (annotation.coordinate_space == CoordinateSpace::VideoUv &&
        (coordinate < 0.0 || coordinate > 1.0)) {
      throw std::invalid_argument("video_uv annotation coordinates must be in [0, 1]");
    }
    if (annotation.coordinate_space == CoordinateSpace::VideoPixel && coordinate < 0.0) {
      throw std::invalid_argument("video_pixel annotation coordinates cannot be negative");
    }
  }

  auto convert = [&](double x, double y) {
    if (annotation.coordinate_space == CoordinateSpace::VideoUv) {
      if (x < 0.0 || x > 1.0 || y < 0.0 || y > 1.0) {
        throw std::invalid_argument("video_uv annotation coordinates must be in [0, 1]");
      }
      return VideoUvToViewport({static_cast<float>(x), static_cast<float>(y)}, viewport);
    }
    if (annotation.coordinate_space == CoordinateSpace::VideoPixel) {
      if (x < 0.0 || x > static_cast<double>(video_width) || y < 0.0 ||
          y > static_cast<double>(video_height)) {
        throw std::invalid_argument("video_pixel annotation coordinates are outside the video");
      }
      return VideoPixelToViewport({static_cast<float>(x), static_cast<float>(y)}, video_width,
                                  video_height, viewport);
    }
    throw std::invalid_argument("only video_uv and video_pixel annotation spaces are renderable");
  };

  std::vector<Vec2> points;
  switch (annotation.primitive) {
    case AnnotationPrimitive::Bbox:
      if (geometry.size() != 4U || geometry[0] >= geometry[2] || geometry[1] >= geometry[3]) {
        throw std::invalid_argument("bbox geometry must be [x0,y0,x1,y1] with positive area");
      }
      points.push_back(convert(geometry[0], geometry[1]));
      points.push_back(convert(geometry[2], geometry[3]));
      break;
    case AnnotationPrimitive::Point:
    case AnnotationPrimitive::Anchor:
      if (geometry.size() != 2U && geometry.size() != 3U) {
        throw std::invalid_argument("point/anchor geometry must contain [x,y] or [x,y,z]");
      }
      points.push_back(convert(geometry[0], geometry[1]));
      break;
    case AnnotationPrimitive::Arrow:
      if (geometry.size() != 4U && geometry.size() != 6U) {
        throw std::invalid_argument("arrow geometry must contain two 2D or two 3D points");
      }
      points.push_back(convert(geometry[0], geometry[1]));
      if (geometry.size() == 4U) {
        points.push_back(convert(geometry[2], geometry[3]));
      } else {
        points.push_back(convert(geometry[3], geometry[4]));
      }
      break;
    case AnnotationPrimitive::Polyline:
      if (geometry.size() < 4U || geometry.size() % 2U != 0U) {
        throw std::invalid_argument("polyline geometry must contain at least two point pairs");
      }
      for (std::size_t offset = 0; offset < geometry.size(); offset += 2U) {
        points.push_back(convert(geometry[offset], geometry[offset + 1U]));
      }
      break;
    case AnnotationPrimitive::Region:
      if (geometry.size() < 6U || geometry.size() % 2U != 0U) {
        throw std::invalid_argument("region geometry must contain at least three point pairs");
      }
      for (std::size_t offset = 0; offset < geometry.size(); offset += 2U) {
        points.push_back(convert(geometry[offset], geometry[offset + 1U]));
      }
      break;
    case AnnotationPrimitive::Mask:
      throw std::invalid_argument("mask annotations require decoded mask data and are unsupported");
  }
  return points;
}

void ValidateStyle(const AnnotationStyle& style) {
  if (!IsFinite(style.line_width_pixels) || style.line_width_pixels <= 0.0F ||
      !IsFinite(style.point_radius_pixels) || style.point_radius_pixels <= 0.0F ||
      !IsFinite(style.arrow_head_length_pixels) || style.arrow_head_length_pixels <= 0.0F ||
      !IsFinite(style.arrow_head_half_width_pixels) || style.arrow_head_half_width_pixels <= 0.0F) {
    throw std::invalid_argument("annotation style dimensions must be finite and positive");
  }
  if (!IsValidColor(style.outline) || !IsValidColor(style.fill)) {
    throw std::invalid_argument("annotation colors must contain finite components in [0, 1]");
  }
}

}  // namespace

ViewportRect AspectFitViewport(int video_width, int video_height, int framebuffer_width,
                               int framebuffer_height) {
  ValidateDimensions(video_width, video_height, "video");
  ValidateDimensions(framebuffer_width, framebuffer_height, "framebuffer");
  const double scale = std::min(static_cast<double>(framebuffer_width) /
                                    static_cast<double>(video_width),
                                static_cast<double>(framebuffer_height) /
                                    static_cast<double>(video_height));
  const float width = static_cast<float>(static_cast<double>(video_width) * scale);
  const float height = static_cast<float>(static_cast<double>(video_height) * scale);
  return {(static_cast<float>(framebuffer_width) - width) * 0.5F,
          (static_cast<float>(framebuffer_height) - height) * 0.5F, width, height};
}

Vec2 VideoUvToViewport(Vec2 uv, const ViewportRect& viewport) {
  if (!IsFinite(uv.x) || !IsFinite(uv.y) || uv.x < 0.0F || uv.x > 1.0F || uv.y < 0.0F ||
      uv.y > 1.0F) {
    throw std::invalid_argument("video UV coordinates must be finite and in [0, 1]");
  }
  if (!IsFinite(viewport.x) || !IsFinite(viewport.y) || !IsFinite(viewport.width) ||
      !IsFinite(viewport.height) || viewport.width <= 0.0F || viewport.height <= 0.0F) {
    throw std::invalid_argument("video viewport must be finite and have positive size");
  }
  return {viewport.x + uv.x * viewport.width, viewport.y + uv.y * viewport.height};
}

Vec2 VideoPixelToViewport(Vec2 pixel, int video_width, int video_height,
                          const ViewportRect& viewport) {
  ValidateDimensions(video_width, video_height, "video");
  if (!IsFinite(pixel.x) || !IsFinite(pixel.y) || pixel.x < 0.0F || pixel.y < 0.0F ||
      pixel.x > static_cast<float>(video_width) || pixel.y > static_cast<float>(video_height)) {
    throw std::invalid_argument("video pixel coordinates are outside the video");
  }
  return VideoUvToViewport({pixel.x / static_cast<float>(video_width),
                            pixel.y / static_cast<float>(video_height)},
                           viewport);
}

Vec2 ViewportToNdc(Vec2 point, int framebuffer_width, int framebuffer_height) {
  ValidateDimensions(framebuffer_width, framebuffer_height, "framebuffer");
  if (!IsFinite(point.x) || !IsFinite(point.y)) {
    throw std::invalid_argument("framebuffer coordinates must be finite");
  }
  return {point.x * 2.0F / static_cast<float>(framebuffer_width) - 1.0F,
          point.y * 2.0F / static_cast<float>(framebuffer_height) - 1.0F};
}

Vec2 VideoUvToNdc(Vec2 uv, int video_width, int video_height, int framebuffer_width,
                  int framebuffer_height) {
  const ViewportRect viewport =
      AspectFitViewport(video_width, video_height, framebuffer_width, framebuffer_height);
  return ViewportToNdc(VideoUvToViewport(uv, viewport), framebuffer_width, framebuffer_height);
}

Vec2 VideoPixelToNdc(Vec2 pixel, int video_width, int video_height, int framebuffer_width,
                     int framebuffer_height) {
  const ViewportRect viewport =
      AspectFitViewport(video_width, video_height, framebuffer_width, framebuffer_height);
  return ViewportToNdc(VideoPixelToViewport(pixel, video_width, video_height, viewport),
                       framebuffer_width, framebuffer_height);
}

DecodedFrameValidation ValidateDecodedRgbaFrame(const VideoFrame& frame) {
  DecodedFrameValidation result;
  if (frame.pixel_format != PixelFormat::Rgba8) {
    result.error = "Vulkan rendering requires genuine decoded PixelFormat::Rgba8 pixels";
    return result;
  }
  if (frame.width <= 0 || frame.height <= 0) {
    result.error = "decoded RGBA frame dimensions must be positive";
    return result;
  }
  const auto width = static_cast<std::size_t>(frame.width);
  const auto height = static_cast<std::size_t>(frame.height);
  if (width > std::numeric_limits<std::size_t>::max() / height) {
    result.error = "decoded RGBA frame byte size overflows size_t";
    return result;
  }
  const std::size_t pixels = width * height;
  if (pixels > kMaxCpuFramePixels) {
    result.error = "decoded RGBA frame exceeds the CPU frame-pixel safety limit";
    return result;
  }
  if (pixels > std::numeric_limits<std::size_t>::max() / 4U) {
    result.error = "decoded RGBA frame byte size overflows size_t";
    return result;
  }
  result.expected_bytes = pixels * 4U;
  if (frame.frame_buffer.bytes.size() != result.expected_bytes) {
    result.error = "decoded RGBA frame contains " +
                   std::to_string(frame.frame_buffer.bytes.size()) + " bytes; expected " +
                   std::to_string(result.expected_bytes);
    return result;
  }
  result.valid = true;
  return result;
}

AnnotationStyle DefaultAnnotationStyle(AnnotationPrimitive primitive) {
  AnnotationStyle style;
  switch (primitive) {
    case AnnotationPrimitive::Bbox:
      style.outline = {1.0F, 0.20F, 0.08F, 0.98F};
      style.fill = {1.0F, 0.20F, 0.08F, 0.16F};
      break;
    case AnnotationPrimitive::Point:
      style.outline = {1.0F, 0.92F, 0.05F, 0.98F};
      style.fill = style.outline;
      break;
    case AnnotationPrimitive::Anchor:
      style.outline = {0.05F, 0.95F, 1.0F, 0.98F};
      style.fill = style.outline;
      break;
    case AnnotationPrimitive::Arrow:
      style.outline = {0.25F, 1.0F, 0.18F, 0.98F};
      style.fill = style.outline;
      break;
    case AnnotationPrimitive::Polyline:
      style.outline = {1.0F, 0.22F, 0.85F, 0.98F};
      style.fill = style.outline;
      break;
    case AnnotationPrimitive::Region:
      style.outline = {0.12F, 0.55F, 1.0F, 0.98F};
      style.fill = {0.12F, 0.55F, 1.0F, 0.24F};
      break;
    case AnnotationPrimitive::Mask:
      break;
  }
  return style;
}

AnnotationStyle ProjectedAnchorStyle(
    std::optional<bool> projection_inside_active_bbox) {
  AnnotationStyle style = DefaultAnnotationStyle(AnnotationPrimitive::Anchor);
  if (projection_inside_active_bbox == false) {
    style.outline = {1.0F, 0.05F, 0.05F, 0.98F};
    style.fill = style.outline;
  }
  return style;
}

ViewportRect AnnotationViewportBounds(const AnnotationPayload& annotation, int video_width,
                                      int video_height, int framebuffer_width,
                                      int framebuffer_height) {
  ValidateDimensions(video_width, video_height, "video");
  ValidateDimensions(framebuffer_width, framebuffer_height, "framebuffer");
  const ViewportRect viewport =
      AspectFitViewport(video_width, video_height, framebuffer_width, framebuffer_height);
  const std::vector<Vec2> points =
      AnnotationPoints(annotation, video_width, video_height, viewport);
  if (points.empty()) throw std::invalid_argument("annotation geometry contains no points");
  float minimum_x = points.front().x;
  float maximum_x = points.front().x;
  float minimum_y = points.front().y;
  float maximum_y = points.front().y;
  for (const Vec2 point : points) {
    minimum_x = std::min(minimum_x, point.x);
    maximum_x = std::max(maximum_x, point.x);
    minimum_y = std::min(minimum_y, point.y);
    maximum_y = std::max(maximum_y, point.y);
  }
  return {minimum_x, minimum_y, maximum_x - minimum_x, maximum_y - minimum_y};
}

OverlayMesh BuildAnnotationMesh(const AnnotationPayload& annotation, int video_width,
                                int video_height, int framebuffer_width,
                                int framebuffer_height,
                                std::optional<AnnotationStyle> requested_style) {
  ValidateDimensions(video_width, video_height, "video");
  ValidateDimensions(framebuffer_width, framebuffer_height, "framebuffer");
  const AnnotationStyle style =
      requested_style.value_or(DefaultAnnotationStyle(annotation.primitive));
  ValidateStyle(style);
  const ViewportRect viewport =
      AspectFitViewport(video_width, video_height, framebuffer_width, framebuffer_height);
  const std::vector<Vec2> points =
      AnnotationPoints(annotation, video_width, video_height, viewport);
  OverlayMesh mesh;

  switch (annotation.primitive) {
    case AnnotationPrimitive::Bbox: {
      const Vec2 top_left = points[0];
      const Vec2 bottom_right = points[1];
      const Vec2 top_right{bottom_right.x, top_left.y};
      const Vec2 bottom_left{top_left.x, bottom_right.y};
      AppendLine(mesh, top_left, top_right, style.line_width_pixels, style.outline,
                 framebuffer_width, framebuffer_height);
      AppendLine(mesh, top_right, bottom_right, style.line_width_pixels, style.outline,
                 framebuffer_width, framebuffer_height);
      AppendLine(mesh, bottom_right, bottom_left, style.line_width_pixels, style.outline,
                 framebuffer_width, framebuffer_height);
      AppendLine(mesh, bottom_left, top_left, style.line_width_pixels, style.outline,
                 framebuffer_width, framebuffer_height);
      break;
    }
    case AnnotationPrimitive::Point:
      AppendDisk(mesh, points[0], style.point_radius_pixels, style.outline,
                 framebuffer_width, framebuffer_height);
      break;
    case AnnotationPrimitive::Anchor: {
      const Vec2 center = points[0];
      const float radius = style.point_radius_pixels;
      AppendLine(mesh, {center.x - radius * 1.6F, center.y},
                 {center.x + radius * 1.6F, center.y}, style.line_width_pixels,
                 style.outline, framebuffer_width, framebuffer_height);
      AppendLine(mesh, {center.x, center.y - radius * 1.6F},
                 {center.x, center.y + radius * 1.6F}, style.line_width_pixels,
                 style.outline, framebuffer_width, framebuffer_height);
      AppendDisk(mesh, center, radius * 0.45F, style.outline, framebuffer_width,
                 framebuffer_height);
      break;
    }
    case AnnotationPrimitive::Arrow: {
      const Vec2 from = points[0];
      const Vec2 to = points[1];
      const float dx = to.x - from.x;
      const float dy = to.y - from.y;
      const float length = std::hypot(dx, dy);
      if (length <= kGeometryEpsilon) {
        throw std::invalid_argument("arrow endpoints must be distinct");
      }
      AppendLine(mesh, from, to, style.line_width_pixels, style.outline,
                 framebuffer_width, framebuffer_height);
      const Vec2 direction{dx / length, dy / length};
      const Vec2 normal{-direction.y, direction.x};
      const float head_length = std::min(style.arrow_head_length_pixels, length * 0.45F);
      const Vec2 head_base{to.x - direction.x * head_length,
                           to.y - direction.y * head_length};
      const Vec2 head_left{head_base.x + normal.x * style.arrow_head_half_width_pixels,
                           head_base.y + normal.y * style.arrow_head_half_width_pixels};
      const Vec2 head_right{head_base.x - normal.x * style.arrow_head_half_width_pixels,
                            head_base.y - normal.y * style.arrow_head_half_width_pixels};
      const std::uint32_t base = CheckedVertexIndex(mesh.vertices.size());
      mesh.vertices.push_back({ToNdc(to, framebuffer_width, framebuffer_height), style.outline});
      mesh.vertices.push_back({ToNdc(head_left, framebuffer_width, framebuffer_height), style.outline});
      mesh.vertices.push_back({ToNdc(head_right, framebuffer_width, framebuffer_height), style.outline});
      mesh.indices.insert(mesh.indices.end(), {base, base + 1U, base + 2U});
      break;
    }
    case AnnotationPrimitive::Polyline:
      for (std::size_t index = 1; index < points.size(); ++index) {
        AppendLine(mesh, points[index - 1U], points[index], style.line_width_pixels,
                   style.outline, framebuffer_width, framebuffer_height);
      }
      break;
    case AnnotationPrimitive::Region:
      AppendPolygonFill(mesh, points, style.fill, framebuffer_width, framebuffer_height);
      for (std::size_t index = 0; index < points.size(); ++index) {
        AppendLine(mesh, points[index], points[(index + 1U) % points.size()],
                   style.line_width_pixels, style.outline, framebuffer_width,
                   framebuffer_height);
      }
      break;
    case AnnotationPrimitive::Mask:
      throw std::invalid_argument("mask annotations require decoded mask data and are unsupported");
  }
  return mesh;
}

OverlayMesh BuildSolidRectMesh(ViewportRect rect, int framebuffer_width,
                               int framebuffer_height, Color color) {
  ValidateDimensions(framebuffer_width, framebuffer_height, "framebuffer");
  ValidateRect(rect, "solid rectangle");
  if (!IsValidColor(color)) {
    throw std::invalid_argument("solid rectangle color components must be in [0, 1]");
  }
  constexpr float epsilon = 1.0e-3F;
  if (rect.x < -epsilon || rect.y < -epsilon ||
      rect.x + rect.width > static_cast<float>(framebuffer_width) + epsilon ||
      rect.y + rect.height > static_cast<float>(framebuffer_height) + epsilon) {
    throw std::invalid_argument("solid rectangle lies outside the framebuffer");
  }
  OverlayMesh mesh;
  AppendQuad(mesh, ViewportToNdc({rect.x, rect.y}, framebuffer_width, framebuffer_height),
             ViewportToNdc({rect.x, rect.y + rect.height}, framebuffer_width,
                           framebuffer_height),
             ViewportToNdc({rect.x + rect.width, rect.y}, framebuffer_width,
                           framebuffer_height),
             ViewportToNdc({rect.x + rect.width, rect.y + rect.height}, framebuffer_width,
                           framebuffer_height),
             color);
  return mesh;
}

LabelLayout LayoutAnnotationLabel(ViewportRect video_viewport,
                                  ViewportRect annotation_bounds,
                                  float text_width_pixels, float line_height_pixels,
                                  float ascender_pixels, float horizontal_padding_pixels,
                                  float vertical_padding_pixels, float gap_pixels) {
  ValidateRect(video_viewport, "video viewport");
  ValidateRect(annotation_bounds, "annotation bounds", true);
  const std::array<float, 6> dimensions{text_width_pixels, line_height_pixels,
                                        ascender_pixels, horizontal_padding_pixels,
                                        vertical_padding_pixels, gap_pixels};
  if (!std::all_of(dimensions.begin(), dimensions.end(), [](float value) {
        return IsFinite(value) && value >= 0.0F;
      }) || line_height_pixels <= 0.0F || ascender_pixels > line_height_pixels) {
    throw std::invalid_argument("label metrics must be finite, non-negative, and consistent");
  }
  constexpr float epsilon = 1.0e-3F;
  const float video_right = video_viewport.x + video_viewport.width;
  const float video_bottom = video_viewport.y + video_viewport.height;
  const float annotation_right = annotation_bounds.x + annotation_bounds.width;
  const float annotation_bottom = annotation_bounds.y + annotation_bounds.height;
  if (annotation_bounds.x < video_viewport.x - epsilon ||
      annotation_bounds.y < video_viewport.y - epsilon ||
      annotation_right > video_right + epsilon ||
      annotation_bottom > video_bottom + epsilon) {
    throw std::invalid_argument("annotation bounds lie outside the video viewport");
  }

  const float desired_width = text_width_pixels + horizontal_padding_pixels * 2.0F;
  const float desired_height = line_height_pixels + vertical_padding_pixels * 2.0F;
  const float width = std::min(desired_width, video_viewport.width);
  const float height = std::min(desired_height, video_viewport.height);
  const float maximum_x = video_right - width;
  const float x = std::clamp(annotation_bounds.x, video_viewport.x, maximum_x);
  const float above_y = annotation_bounds.y - gap_pixels - height;
  const bool placed_above = above_y >= video_viewport.y;
  const float desired_y = placed_above ? above_y : annotation_bounds.y + gap_pixels;
  const float y = std::clamp(desired_y, video_viewport.y, video_bottom - height);

  LabelLayout result;
  result.background = {x, y, width, height};
  result.baseline_origin = {x + horizontal_padding_pixels,
                            y + vertical_padding_pixels + ascender_pixels};
  result.clip = video_viewport;
  result.placed_above = placed_above;
  result.clipped = width + epsilon < desired_width || height + epsilon < desired_height;
  return result;
}

bool AnnotationLabelMatches(
    std::string_view label,
    const std::vector<std::string>& case_insensitive_exact_filters) {
  if (case_insensitive_exact_filters.empty()) return true;
  const auto equal_ascii_case_insensitive = [](std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
      const auto fold = [](unsigned char value) {
        if (value >= static_cast<unsigned char>('A') &&
            value <= static_cast<unsigned char>('Z')) {
          return static_cast<unsigned char>(value +
                                            (static_cast<unsigned char>('a') -
                                             static_cast<unsigned char>('A')));
        }
        return value;
      };
      if (fold(static_cast<unsigned char>(left[index])) !=
          fold(static_cast<unsigned char>(right[index]))) {
        return false;
      }
    }
    return true;
  };
  return std::any_of(case_insensitive_exact_filters.begin(),
                     case_insensitive_exact_filters.end(), [&](const std::string& filter) {
                     return equal_ascii_case_insensitive(label, filter);
                     });
}

AnnotationDisplaySelection SelectAnnotationRepresentations(
    std::string_view label,
    const std::vector<std::string>& case_insensitive_exact_filters,
    bool show_geometry, bool show_label, bool label_renderer_available) {
  AnnotationDisplaySelection selection;
  selection.filter_matched =
      AnnotationLabelMatches(label, case_insensitive_exact_filters);
  if (!selection.filter_matched) return selection;
  selection.geometry = show_geometry;
  selection.label = show_label && label_renderer_available;
  return selection;
}

SurfaceFormatChoice SelectSwapchainSurfaceFormat(
    const std::vector<SurfaceFormatChoice>& available, std::uint32_t preferred_format,
    std::uint32_t preferred_color_space, std::uint32_t undefined_format) {
  if (available.empty()) throw std::invalid_argument("surface exposes no swapchain formats");
  if (available.size() == 1U && available.front().format == undefined_format) {
    return {preferred_format, available.front().color_space};
  }
  const auto preferred = std::find(available.begin(), available.end(),
                                   SurfaceFormatChoice{preferred_format, preferred_color_space});
  if (preferred != available.end()) return *preferred;
  return available.front();
}

std::uint32_t SelectSwapchainPresentMode(const std::vector<std::uint32_t>& available,
                                         std::uint32_t mailbox_mode,
                                         std::uint32_t fifo_mode) {
  if (available.empty()) throw std::invalid_argument("surface exposes no present modes");
  if (std::find(available.begin(), available.end(), mailbox_mode) != available.end()) {
    return mailbox_mode;
  }
  if (std::find(available.begin(), available.end(), fifo_mode) != available.end()) {
    return fifo_mode;
  }
  return available.front();
}

std::uint32_t SelectSwapchainCompositeAlpha(
    std::uint32_t supported_flags, const std::vector<std::uint32_t>& preference_order) {
  for (const std::uint32_t candidate : preference_order) {
    if (candidate != 0U && (supported_flags & candidate) != 0U) return candidate;
  }
  throw std::invalid_argument("surface exposes no supported composite-alpha mode");
}

}  // namespace mmd::vulkan
