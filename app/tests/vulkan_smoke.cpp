#include "mmd/vulkan_renderer.hpp"

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

namespace {

constexpr int kSkip = 77;

bool HasDesktopEnvironment() {
  const char* wayland = std::getenv("WAYLAND_DISPLAY");
  const char* x11 = std::getenv("DISPLAY");
  return (wayland != nullptr && *wayland != '\0') || (x11 != nullptr && *x11 != '\0');
}

bool ValidationWasRequested() {
  const char* value = std::getenv("MMD_VULKAN_VALIDATION");
  return value != nullptr && std::string_view(value) == "1";
}

bool IsUnavailableRuntime(std::string_view error) {
  constexpr std::string_view unavailable_messages[] = {
      "GLFW initialization failed",
      "Vulkan window-surface support is unavailable",
      "could not create the Vulkan desktop window",
      "glfwCreateWindowSurface failed",
      "vkCreateInstance failed (VkResult -9)",  // VK_ERROR_INCOMPATIBLE_DRIVER
      "vkCreateInstance failed (VkResult -7)",  // VK_ERROR_EXTENSION_NOT_PRESENT
      "no Vulkan physical device is available",
      "no Vulkan device supports graphics, presentation",
      "window surface exposes no usable swapchain",
  };
  return std::any_of(std::begin(unavailable_messages), std::end(unavailable_messages),
                     [&](std::string_view message) { return error.find(message) != error.npos; });
}

int Fail(const std::string& message) {
  std::cerr << "Vulkan smoke test failed: " << message << '\n';
  return 1;
}

}  // namespace

int main() {
  if (!HasDesktopEnvironment()) {
    std::cout << "Vulkan smoke test skipped: no Wayland or X11 display environment\n";
    return kSkip;
  }

  mmd::Episode episode;
  episode.manifest.episode_id = "vulkan_smoke";
  episode.manifest.primary_video.width = 64;
  episode.manifest.primary_video.height = 48;

  mmd::VulkanRendererBackend renderer;
  try {
    if (!renderer.Initialize(episode)) {
      if (!ValidationWasRequested() && IsUnavailableRuntime(renderer.LastError())) {
        std::cout << "Vulkan smoke test skipped: " << renderer.LastError() << '\n';
        return kSkip;
      }
      return Fail("renderer initialization: " + renderer.LastError());
    }

    mmd::VideoFrame frame;
    frame.frame_id = 1;
    frame.pixel_format = mmd::PixelFormat::Rgba8;
    frame.width = 64;
    frame.height = 48;
    frame.frame_buffer.bytes.resize(64U * 48U * 4U, 0x30U);
    for (std::size_t offset = 3U; offset < frame.frame_buffer.bytes.size(); offset += 4U) {
      frame.frame_buffer.bytes[offset] = 0xffU;
    }

    mmd::TimelineEvent event;
    event.event_id = "smoke-bbox";
    event.type = mmd::InputType::Annotation;
    event.payload = mmd::AnnotationPayload{mmd::AnnotationPrimitive::Bbox,
                                           mmd::CoordinateSpace::VideoUv,
                                           {0.15, 0.20, 0.80, 0.75},
                                           "smoke",
                                           std::nullopt};

    mmd::RenderModel model;
    model.primary_frame = &frame;
    model.show_annotation_geometry = true;
    model.show_annotation_labels = true;
    model.visual_events.push_back(&event);
    model.tracked_anchors.push_back(
        mmd::TrackedAnchorRender{"world-smoke-inside", "world anchor", 0.40, 0.40,
                                 false, true});
    model.tracked_anchors.push_back(
        mmd::TrackedAnchorRender{"world-smoke-outside", "world anchor", 0.60, 0.40,
                                 false, false});

    mmd::RenderResult result;
    int presented_frames = 0;
    for (int attempt = 0; attempt < 8 && presented_frames < 3; ++attempt) {
      if (renderer.ShouldClose()) return Fail("window closed before a frame was presented");
      frame.frame_id = static_cast<std::uint64_t>(attempt + 1);
      result = renderer.Present(model);
      if (result.presented) ++presented_frames;
    }

    if (presented_frames < 3) return Fail("fewer than three swapchain images were presented");
    if (!result.gpu_upload_start_ns || !result.runtime_or_present_ns) {
      return Fail("real upload or present observations are missing");
    }
    if (result.gpu_ready_ns) {
      return Fail("asynchronous renderer attributed delayed fence completion to the current frame");
    }
    if (result.render_start_ns <= 0 || result.render_done_ns < result.render_start_ns ||
        *result.gpu_upload_start_ns < result.render_start_ns ||
        *result.runtime_or_present_ns < *result.gpu_upload_start_ns) {
      return Fail("host-observation timestamps are inconsistent");
    }
    if (result.xr_submit_ns) return Fail("desktop Vulkan populated xr_submit_ns");
    if (std::find(result.rendered_event_ids.begin(), result.rendered_event_ids.end(),
                  event.event_id) == result.rendered_event_ids.end()) {
      return Fail("submitted bbox was not reported as rendered");
    }
    if (std::find(result.rendered_event_ids.begin(), result.rendered_event_ids.end(),
                  "tracking:world-smoke-inside") == result.rendered_event_ids.end() ||
        std::find(result.rendered_event_ids.begin(), result.rendered_event_ids.end(),
                  "tracking:world-smoke-outside") == result.rendered_event_ids.end()) {
      return Fail("submitted projected world anchors were not reported as rendered");
    }
    if (result.tracked_anchors_inside_bbox != 1U ||
        result.tracked_anchors_outside_bbox != 1U) {
      return Fail("projected world anchor inside/outside diagnostics are incorrect");
    }

    renderer.Shutdown();
    if (!renderer.LastError().empty()) {
      return Fail("explicit renderer shutdown: " + renderer.LastError());
    }
    std::cout << "Vulkan smoke test presented three decoded RGBA frames with a labeled bbox "
                 "and cyan-inside/red-outside projected world anchors\n";
    return 0;
  } catch (const std::exception& error) {
    const std::string present_error = error.what();
    renderer.Shutdown();
    if (!renderer.LastError().empty()) {
      return Fail(present_error + "; explicit renderer shutdown: " + renderer.LastError());
    }
    return Fail(present_error);
  }
}
