#include "mmd/vulkan_renderer.hpp"

#include "mmd/vulkan_helpers.hpp"
#include "mmd/vulkan_shaders.hpp"
#include "mmd/vulkan_text.hpp"

#ifndef MMD_ENABLE_VULKAN
#define MMD_ENABLE_VULKAN 0
#endif
#ifndef MMD_ENABLE_VULKAN_TEXT
#define MMD_ENABLE_VULKAN_TEXT 0
#endif

#if MMD_ENABLE_VULKAN

#include <vulkan/vulkan.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mmd {
namespace {

constexpr std::size_t kFramesInFlight = 2U;
constexpr int kDefaultWindowWidth = 1280;
constexpr int kDefaultWindowHeight = 720;
constexpr const char* kWindowTitle = "Multimodality Display - Vulkan";

void CheckVk(VkResult result, std::string_view operation) {
  if (result != VK_SUCCESS) {
    throw std::runtime_error(std::string(operation) + " failed (VkResult " +
                             std::to_string(static_cast<std::int32_t>(result)) + ")");
  }
}

[[nodiscard]] const char* DeviceTypeName(VkPhysicalDeviceType type) {
  switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_OTHER: return "other";
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return "cpu/software";
    default: return "unknown";
  }
}

struct VideoVertex {
  float x{};
  float y{};
  float u{};
  float v{};
};

static_assert(sizeof(VideoVertex) == sizeof(float) * 4U);
static_assert(sizeof(vulkan::OverlayVertex) == sizeof(float) * 6U);
static_assert(sizeof(vulkan::TextVertex) == sizeof(float) * 8U);

struct AnnotationDrawBatch {
  std::uint32_t overlay_first_index{};
  std::uint32_t overlay_index_count{};
  std::uint32_t text_first_index{};
  std::uint32_t text_index_count{};
};

struct AnnotationScene {
  vulkan::OverlayMesh overlay;
  vulkan::TextMesh text;
  std::vector<AnnotationDrawBatch> batches;
  std::vector<std::string> rendered_event_ids;
  std::size_t tracked_anchors_inside_bbox{};
  std::size_t tracked_anchors_outside_bbox{};
};

struct QueueFamilies {
  std::optional<std::uint32_t> graphics;
  std::optional<std::uint32_t> present;

  [[nodiscard]] bool Complete() const noexcept {
    return graphics.has_value() && present.has_value();
  }
};

struct SwapchainSupport {
  VkSurfaceCapabilitiesKHR capabilities{};
  std::vector<VkSurfaceFormatKHR> formats;
  std::vector<VkPresentModeKHR> present_modes;
};

struct BufferResource {
  VkBuffer buffer{VK_NULL_HANDLE};
  VkDeviceMemory memory{VK_NULL_HANDLE};
  VkDeviceSize capacity{};
};

struct FrameResources {
  BufferResource staging;
  BufferResource readback;
  BufferResource video_vertices;
  BufferResource video_indices;
  BufferResource overlay_vertices;
  BufferResource overlay_indices;
  BufferResource text_vertices;
  BufferResource text_indices;
  VkSemaphore image_available{VK_NULL_HANDLE};
  VkFence fence{VK_NULL_HANDLE};
  VkCommandBuffer command_buffer{VK_NULL_HANDLE};
  bool in_flight{false};
  std::optional<std::uint32_t> swapchain_image_index;
};

}  // namespace

class VulkanRendererBackend::Impl {
 public:
  ~Impl() noexcept { (void)Cleanup(); }

  void Initialize(const Episode&) {
    ConfigureCapture();
    ConfigureText();
    if (glfwInit() != GLFW_TRUE) {
      throw std::runtime_error("GLFW initialization failed (a desktop display server is required)");
    }
    glfw_initialized_ = true;
    if (glfwVulkanSupported() != GLFW_TRUE) {
      throw std::runtime_error("GLFW reports that Vulkan window-surface support is unavailable");
    }
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    window_ = glfwCreateWindow(kDefaultWindowWidth, kDefaultWindowHeight, kWindowTitle, nullptr,
                               nullptr);
    if (window_ == nullptr) {
      throw std::runtime_error("GLFW could not create the Vulkan desktop window");
    }
    glfwSetWindowUserPointer(window_, this);
    glfwSetFramebufferSizeCallback(window_, [](GLFWwindow* window, int, int) {
      auto* self = static_cast<Impl*>(glfwGetWindowUserPointer(window));
      if (self != nullptr) self->framebuffer_resized_ = true;
    });
    glfwSetKeyCallback(window_, [](GLFWwindow* window, int key, int, int action, int) {
      if (action != GLFW_PRESS) return;
      auto* self = static_cast<Impl*>(glfwGetWindowUserPointer(window));
      if (self != nullptr) self->HandleKeyPress(key);
    });

    CreateInstance();
    CreateSurface();
    SelectPhysicalDevice();
    CreateLogicalDevice();
    CreateCommandPool();
    CreateDescriptorResources();
    CreateSampler();
#if MMD_ENABLE_VULKAN_TEXT
    CreateGlyphAtlasImage();
#endif
    CreateFrameResources();
    CreateSwapchainResources();
    ThrowIfValidationError("Vulkan initialization");
    initialized_ = true;
  }

  [[nodiscard]] const std::optional<std::string>& Cleanup() noexcept {
    if (cleanup_complete_) return cleanup_error_;
    cleanup_complete_ = true;
    initialized_ = false;
    if (device_ != VK_NULL_HANDLE) {
      const VkResult idle_result = vkDeviceWaitIdle(device_);
      if (idle_result != VK_SUCCESS) {
        try {
          std::cerr << "[mmd:vulkan] vkDeviceWaitIdle during cleanup failed (VkResult "
                    << static_cast<std::int32_t>(idle_result) << ")\n";
        } catch (...) {
        }
        RecordCleanupError("vkDeviceWaitIdle during cleanup failed; see stderr");
      } else {
        MarkAllFrameSlotsComplete();
      }
    }
    DestroySwapchainResources();
    if (device_ != VK_NULL_HANDLE) {
      for (auto& frame : frames_) {
        DestroyBuffer(frame.readback);
        DestroyBuffer(frame.text_indices);
        DestroyBuffer(frame.text_vertices);
        DestroyBuffer(frame.overlay_indices);
        DestroyBuffer(frame.overlay_vertices);
        DestroyBuffer(frame.video_indices);
        DestroyBuffer(frame.video_vertices);
        DestroyBuffer(frame.staging);
        if (frame.image_available != VK_NULL_HANDLE) {
          vkDestroySemaphore(device_, frame.image_available, nullptr);
          frame.image_available = VK_NULL_HANDLE;
        }
        if (frame.fence != VK_NULL_HANDLE) {
          vkDestroyFence(device_, frame.fence, nullptr);
          frame.fence = VK_NULL_HANDLE;
        }
      }
      DestroyVideoImage();
      DestroyBuffer(glyph_atlas_staging_);
      DestroyGlyphAtlasImage();
      if (sampler_ != VK_NULL_HANDLE) vkDestroySampler(device_, sampler_, nullptr);
      sampler_ = VK_NULL_HANDLE;
      if (descriptor_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(device_, descriptor_pool_, nullptr);
      }
      descriptor_pool_ = VK_NULL_HANDLE;
      if (pipeline_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(device_, pipeline_layout_, nullptr);
      }
      pipeline_layout_ = VK_NULL_HANDLE;
      if (descriptor_set_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(device_, descriptor_set_layout_, nullptr);
      }
      descriptor_set_layout_ = VK_NULL_HANDLE;
      if (command_pool_ != VK_NULL_HANDLE) vkDestroyCommandPool(device_, command_pool_, nullptr);
      command_pool_ = VK_NULL_HANDLE;
      vkDestroyDevice(device_, nullptr);
      device_ = VK_NULL_HANDLE;
    }
    if (surface_ != VK_NULL_HANDLE && instance_ != VK_NULL_HANDLE) {
      vkDestroySurfaceKHR(instance_, surface_, nullptr);
      surface_ = VK_NULL_HANDLE;
    }
    // Resource-destruction diagnostics are delivered through the debug
    // messenger. Inspect the latch only after all Vulkan child objects and the
    // surface are gone, but before destroying the messenger itself.
    if (validation_enabled_ && validation_error_.load(std::memory_order_acquire)) {
      try {
        RecordCleanupError(ValidationErrorMessage("Vulkan explicit shutdown"));
      } catch (...) {
        RecordCleanupError("Vulkan explicit shutdown encountered a validation-layer error; "
                           "see stderr");
      }
    }
    if (debug_messenger_ != VK_NULL_HANDLE && instance_ != VK_NULL_HANDLE) {
      const auto destroy_debug = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
          vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT"));
      if (destroy_debug != nullptr) destroy_debug(instance_, debug_messenger_, nullptr);
      debug_messenger_ = VK_NULL_HANDLE;
    }
    if (instance_ != VK_NULL_HANDLE) {
      vkDestroyInstance(instance_, nullptr);
      instance_ = VK_NULL_HANDLE;
    }
    if (window_ != nullptr) {
      glfwDestroyWindow(window_);
      window_ = nullptr;
    }
    if (glfw_initialized_) {
      glfwTerminate();
      glfw_initialized_ = false;
    }
    if (cleanup_error_) {
      try {
        std::cerr << "[mmd:vulkan] cleanup failed: " << *cleanup_error_ << '\n';
      } catch (...) {
      }
    }
    return cleanup_error_;
  }

  [[nodiscard]] bool ShouldClose() {
    if (window_ == nullptr) return false;
    glfwPollEvents();
    return glfwWindowShouldClose(window_) == GLFW_TRUE;
  }

  std::vector<ReplayControlEvent> PollControls() {
    if (window_ == nullptr) return {};
    glfwPollEvents();
    return std::exchange(pending_controls_, {});
  }

  RenderResult Present(const RenderModel& model) {
    if (!initialized_) throw std::logic_error("Vulkan renderer is not initialized");
    RenderResult result;
    result.render_start_ns = MonotonicNowNs();
    ThrowIfValidationError("before Vulkan frame preparation");
    glfwPollEvents();
    UpdateWindowTitle(model);
    if (glfwWindowShouldClose(window_) == GLFW_TRUE) {
      result.render_done_ns = MonotonicNowNs();
      return result;
    }
    if (model.primary_frame == nullptr) {
      throw std::invalid_argument("Vulkan rendering requires a primary video frame");
    }
    const VideoFrame& video_frame = *model.primary_frame;
    const vulkan::DecodedFrameValidation validation =
        vulkan::ValidateDecodedRgbaFrame(video_frame);
    if (!validation) throw std::invalid_argument(validation.error);

    FrameResources& frame = frames_[current_frame_];
    WaitForFrameSlot(frame, "vkWaitForFences(frame-slot reuse)");
    ThrowIfValidationError("waiting for Vulkan frame-slot reuse");

    if (!WaitForUsableFramebuffer()) {
      result.render_done_ns = MonotonicNowNs();
      return result;
    }
    if (framebuffer_resized_) RecreateSwapchain();

    std::uint32_t image_index = 0U;
    VkResult acquire_result = VK_SUCCESS;
    for (;;) {
      acquire_result = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX,
                                             frame.image_available, VK_NULL_HANDLE, &image_index);
      if (acquire_result != VK_ERROR_OUT_OF_DATE_KHR) break;
      RecreateSwapchain();
      if (!WaitForUsableFramebuffer()) {
        result.render_done_ns = MonotonicNowNs();
        return result;
      }
    }
    if (acquire_result != VK_SUCCESS && acquire_result != VK_SUBOPTIMAL_KHR) {
      CheckVk(acquire_result, "vkAcquireNextImageKHR");
    }
    if (image_index >= images_in_flight_.size()) {
      throw std::runtime_error("vkAcquireNextImageKHR returned an invalid swapchain image index");
    }
    if (images_in_flight_[image_index] != VK_NULL_HANDLE) {
      WaitForFenceAndReleaseOwner(images_in_flight_[image_index],
                                  "vkWaitForFences(swapchain image)");
      ThrowIfValidationError("waiting for a Vulkan swapchain image");
    }

    EnsureVideoImage(video_frame.width, video_frame.height);
    result.gpu_upload_start_ns = MonotonicNowNs();
    EnsureBuffer(frame.staging, static_cast<VkDeviceSize>(validation.expected_bytes),
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    CopyToBuffer(frame.staging, video_frame.frame_buffer.bytes.data(),
                 validation.expected_bytes);

    AnnotationScene annotation_scene =
        BuildAnnotationScene(model, video_frame.width, video_frame.height);
    const auto video_geometry = BuildVideoQuad(video_frame.width, video_frame.height);
    constexpr std::array<std::uint32_t, 6> video_indices{0U, 1U, 2U, 2U, 3U, 0U};
    EnsureAndCopy(frame.video_vertices, video_geometry.data(), sizeof(video_geometry),
                  VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    EnsureAndCopy(frame.video_indices, video_indices.data(), sizeof(video_indices),
                  VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    if (!annotation_scene.overlay.vertices.empty()) {
      EnsureAndCopy(frame.overlay_vertices, annotation_scene.overlay.vertices.data(),
                    annotation_scene.overlay.vertices.size() * sizeof(vulkan::OverlayVertex),
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
      EnsureAndCopy(frame.overlay_indices, annotation_scene.overlay.indices.data(),
                    annotation_scene.overlay.indices.size() * sizeof(std::uint32_t),
                    VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    }
#if MMD_ENABLE_VULKAN_TEXT
    if (!annotation_scene.text.vertices.empty()) {
      EnsureAndCopy(frame.text_vertices, annotation_scene.text.vertices.data(),
                    annotation_scene.text.vertices.size() * sizeof(vulkan::TextVertex),
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
      EnsureAndCopy(frame.text_indices, annotation_scene.text.indices.data(),
                    annotation_scene.text.indices.size() * sizeof(std::uint32_t),
                    VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    }
#endif
    if (capture_enabled_) {
      EnsureBuffer(frame.readback, CaptureByteCount(),
                   VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    }

    CheckVk(vkResetCommandBuffer(frame.command_buffer, 0U), "vkResetCommandBuffer");
    RecordCommands(frame, image_index, video_frame, annotation_scene);
    CheckVk(vkResetFences(device_, 1U, &frame.fence), "vkResetFences");

    constexpr VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit_info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit_info.waitSemaphoreCount = 1U;
    submit_info.pWaitSemaphores = &frame.image_available;
    submit_info.pWaitDstStageMask = &wait_stage;
    submit_info.commandBufferCount = 1U;
    submit_info.pCommandBuffers = &frame.command_buffer;
    submit_info.signalSemaphoreCount = 1U;
    submit_info.pSignalSemaphores = &render_finished_[image_index];
    CheckVk(vkQueueSubmit(graphics_queue_, 1U, &submit_info, frame.fence), "vkQueueSubmit");
    frame.in_flight = true;
    frame.swapchain_image_index = image_index;
    images_in_flight_[image_index] = frame.fence;
    video_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    result.rendered_event_ids = std::move(annotation_scene.rendered_event_ids);
    result.tracked_anchors_inside_bbox =
        annotation_scene.tracked_anchors_inside_bbox;
    result.tracked_anchors_outside_bbox =
        annotation_scene.tracked_anchors_outside_bbox;

    VkPresentInfoKHR present_info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present_info.waitSemaphoreCount = 1U;
    present_info.pWaitSemaphores = &render_finished_[image_index];
    present_info.swapchainCount = 1U;
    present_info.pSwapchains = &swapchain_;
    present_info.pImageIndices = &image_index;
    const VkResult present_result = vkQueuePresentKHR(present_queue_, &present_info);
    result.runtime_or_present_ns = MonotonicNowNs();
    result.presented = present_result == VK_SUCCESS || present_result == VK_SUBOPTIMAL_KHR;

    if (capture_enabled_) {
      WaitForFrameSlot(frame, "vkWaitForFences(frame capture)");
      SaveCapturedFrame(frame.readback, video_frame.frame_id);
      ThrowIfValidationError("capturing a Vulkan frame");
    }

    // This call returns after the presentation request is queued. Completion
    // is observed only when this frame slot (or its swapchain image) is reused.
    // RenderResult has no way to update the original frame asynchronously, so
    // gpu_ready_ns intentionally remains null instead of attributing a later
    // fence observation to the current or another frame.
    ThrowIfValidationError("Vulkan frame submission");

    const bool recreate = framebuffer_resized_ || acquire_result == VK_SUBOPTIMAL_KHR ||
                          present_result == VK_ERROR_OUT_OF_DATE_KHR ||
                          present_result == VK_SUBOPTIMAL_KHR;
    if (present_result != VK_SUCCESS && present_result != VK_SUBOPTIMAL_KHR &&
        present_result != VK_ERROR_OUT_OF_DATE_KHR) {
      CheckVk(present_result, "vkQueuePresentKHR");
    }
    if (recreate && glfwWindowShouldClose(window_) != GLFW_TRUE) {
      RecreateSwapchain();
      ThrowIfValidationError("end-of-frame swapchain recreation");
    }

    current_frame_ = (current_frame_ + 1U) % kFramesInFlight;
    result.render_done_ns = MonotonicNowNs();
    return result;
  }

 private:
  void HandleKeyPress(int key) {
    constexpr Nanoseconds five_seconds_ns = 5'000'000'000LL;
    switch (key) {
      case GLFW_KEY_SPACE:
        pending_controls_.push_back({ReplayControlAction::TogglePause, 0});
        break;
      case GLFW_KEY_LEFT:
        pending_controls_.push_back({ReplayControlAction::SeekRelative, -five_seconds_ns});
        break;
      case GLFW_KEY_RIGHT:
        pending_controls_.push_back({ReplayControlAction::SeekRelative, five_seconds_ns});
        break;
      case GLFW_KEY_N:
      case GLFW_KEY_PERIOD:
      case GLFW_KEY_KP_DECIMAL:
        pending_controls_.push_back({ReplayControlAction::StepForward, 0});
        break;
      case GLFW_KEY_B:
        pending_controls_.push_back({ReplayControlAction::ToggleGeometry, 0});
        break;
      case GLFW_KEY_L:
        pending_controls_.push_back({ReplayControlAction::ToggleLabels, 0});
        break;
      case GLFW_KEY_ESCAPE:
      case GLFW_KEY_Q:
        pending_controls_.push_back({ReplayControlAction::RequestClose, 0});
        glfwSetWindowShouldClose(window_, GLFW_TRUE);
        break;
      default:
        break;
    }
  }

  void UpdateWindowTitle(const RenderModel& model) {
    const Nanoseconds nonnegative_ns = std::max<Nanoseconds>(model.master_pts_ns, 0);
    const std::uint64_t total_milliseconds =
        static_cast<std::uint64_t>(nonnegative_ns / 1'000'000);
    const std::uint64_t milliseconds = total_milliseconds % 1'000U;
    const std::uint64_t total_seconds = total_milliseconds / 1'000U;
    const std::uint64_t seconds = total_seconds % 60U;
    const std::uint64_t total_minutes = total_seconds / 60U;
    const std::uint64_t minutes = total_minutes % 60U;
    const std::uint64_t hours = total_minutes / 60U;
    std::ostringstream title;
    title << kWindowTitle << " | " << std::setfill('0') << std::setw(2) << hours << ':'
          << std::setw(2) << minutes << ':' << std::setw(2) << seconds << '.'
          << std::setw(3) << milliseconds << " | "
          << (model.replay_paused ? "Paused" : "Running");
    const std::string next = title.str();
    if (next != current_window_title_) {
      glfwSetWindowTitle(window_, next.c_str());
      current_window_title_ = next;
    }
  }

  void ConfigureCapture() {
    const char* value = std::getenv("MMD_VULKAN_CAPTURE_DIR");
    if (value == nullptr || *value == '\0') return;
    capture_directory_ = std::filesystem::path(value);
    std::error_code error;
    std::filesystem::create_directories(capture_directory_, error);
    if (error || !std::filesystem::is_directory(capture_directory_, error) || error) {
      throw std::runtime_error("could not create Vulkan capture directory: " +
                               capture_directory_.string());
    }
    capture_enabled_ = true;
  }

  void ConfigureText() {
#if MMD_ENABLE_VULKAN_TEXT
    constexpr int glyph_height_pixels = 20;
    const std::filesystem::path font_path = vulkan::ResolveVulkanFontPath();
    glyph_atlas_.emplace(
        vulkan::CachedAsciiGlyphAtlas::Build(font_path, glyph_height_pixels));
    std::cerr << "[mmd:vulkan] annotation labels use cached font atlas from "
              << font_path << '\n';
#endif
  }

  [[nodiscard]] static bool IsCapturableSwapchainFormat(VkFormat format) noexcept {
    return format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_B8G8R8A8_UNORM ||
           format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_R8G8B8A8_UNORM;
  }

  [[nodiscard]] VkDeviceSize CaptureByteCount() const {
    constexpr VkDeviceSize bytes_per_pixel = 4U;
    if (swapchain_extent_.width == 0U || swapchain_extent_.height == 0U) {
      throw std::logic_error("cannot capture a zero-sized Vulkan framebuffer");
    }
    const VkDeviceSize pixels = static_cast<VkDeviceSize>(swapchain_extent_.width) *
                                static_cast<VkDeviceSize>(swapchain_extent_.height);
    if (pixels > std::numeric_limits<VkDeviceSize>::max() / bytes_per_pixel) {
      throw std::length_error("Vulkan capture byte count overflows VkDeviceSize");
    }
    return pixels * bytes_per_pixel;
  }

  void SaveCapturedFrame(const BufferResource& readback, std::uint64_t source_frame_id) {
    const VkDeviceSize byte_count = CaptureByteCount();
    if (readback.buffer == VK_NULL_HANDLE || readback.memory == VK_NULL_HANDLE ||
        readback.capacity < byte_count) {
      throw std::logic_error("Vulkan capture readback buffer is unavailable");
    }
    if (byte_count > static_cast<VkDeviceSize>(std::numeric_limits<std::size_t>::max())) {
      throw std::length_error("Vulkan capture is too large for host address space");
    }

    const std::uint64_t sequence = capture_sequence_ + 1U;
    const std::filesystem::path output_path =
        capture_directory_ /
        ("frame_" + std::to_string(sequence) + "_source_" +
         std::to_string(source_frame_id) + ".ppm");
    std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
    if (!output) {
      throw std::runtime_error("could not open Vulkan capture output: " +
                               output_path.string());
    }
    output << "P6\n" << swapchain_extent_.width << ' ' << swapchain_extent_.height
           << "\n255\n";

    const std::size_t width = static_cast<std::size_t>(swapchain_extent_.width);
    const std::size_t height = static_cast<std::size_t>(swapchain_extent_.height);
    std::vector<std::uint8_t> rgb_row(width * 3U);
    void* mapped = nullptr;
    CheckVk(vkMapMemory(device_, readback.memory, 0U, byte_count, 0U, &mapped),
            "vkMapMemory(frame capture)");
    const auto* pixels = static_cast<const std::uint8_t*>(mapped);
    const bool bgra = swapchain_format_ == VK_FORMAT_B8G8R8A8_SRGB ||
                      swapchain_format_ == VK_FORMAT_B8G8R8A8_UNORM;
    for (std::size_t y = 0U; y < height; ++y) {
      const std::uint8_t* source_row = pixels + y * width * 4U;
      for (std::size_t x = 0U; x < width; ++x) {
        const std::uint8_t* source = source_row + x * 4U;
        std::uint8_t* destination = rgb_row.data() + x * 3U;
        if (bgra) {
          destination[0] = source[2];
          destination[1] = source[1];
          destination[2] = source[0];
        } else {
          destination[0] = source[0];
          destination[1] = source[1];
          destination[2] = source[2];
        }
      }
      output.write(reinterpret_cast<const char*>(rgb_row.data()),
                   static_cast<std::streamsize>(rgb_row.size()));
    }
    vkUnmapMemory(device_, readback.memory);
    output.close();
    if (!output) {
      throw std::runtime_error("could not write Vulkan capture output: " +
                               output_path.string());
    }
    capture_sequence_ = sequence;
    std::cerr << "[mmd:vulkan] captured frame to " << output_path << '\n';
  }

  static VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(
      VkDebugUtilsMessageSeverityFlagBitsEXT severity,
      VkDebugUtilsMessageTypeFlagsEXT,
      const VkDebugUtilsMessengerCallbackDataEXT* callback_data, void* user_data) {
    auto* self = static_cast<Impl*>(user_data);
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0U && self != nullptr) {
      try {
        std::lock_guard<std::mutex> lock(self->validation_message_mutex_);
        if (self->first_validation_error_.empty()) {
          self->first_validation_error_ =
              callback_data != nullptr && callback_data->pMessage != nullptr
                  ? callback_data->pMessage
                  : "(no validation message)";
        }
      } catch (...) {
        // Never allow an allocation or locking failure to escape a Vulkan C callback.
      }
      self->validation_error_.store(true, std::memory_order_release);
    }
    const char* level =
        (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0U ? "error" : "warning";
    try {
      std::cerr << "[mmd:vulkan-validation:" << level << "] "
                << (callback_data != nullptr && callback_data->pMessage != nullptr
                        ? callback_data->pMessage
                        : "(no validation message)")
                << '\n';
    } catch (...) {
      // Diagnostics must not cross the Vulkan callback boundary as exceptions.
    }
    return VK_FALSE;
  }

  [[nodiscard]] VkDebugUtilsMessengerCreateInfoEXT DebugCreateInfo() {
    VkDebugUtilsMessengerCreateInfoEXT info{
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    info.pfnUserCallback = DebugCallback;
    info.pUserData = this;
    return info;
  }

  void CreateInstance() {
    const char* validation_environment = std::getenv("MMD_VULKAN_VALIDATION");
    validation_enabled_ = validation_environment != nullptr &&
                          std::string_view(validation_environment) == "1";
    if (validation_enabled_ && !HasInstanceLayer("VK_LAYER_KHRONOS_validation")) {
      throw std::runtime_error(
          "MMD_VULKAN_VALIDATION=1 was requested, but VK_LAYER_KHRONOS_validation is unavailable");
    }

    std::uint32_t glfw_extension_count = 0U;
    const char** glfw_extensions = glfwGetRequiredInstanceExtensions(&glfw_extension_count);
    if (glfw_extensions == nullptr || glfw_extension_count == 0U) {
      throw std::runtime_error("GLFW returned no required Vulkan instance extensions");
    }
    std::vector<const char*> extensions(glfw_extensions,
                                        glfw_extensions + glfw_extension_count);
    if (validation_enabled_) extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

    VkApplicationInfo application_info{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application_info.pApplicationName = "Multimodality Display App";
    application_info.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    application_info.pEngineName = "mmd_vulkan";
    application_info.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    application_info.apiVersion = VK_API_VERSION_1_0;

    const char* validation_layer = "VK_LAYER_KHRONOS_validation";
    VkInstanceCreateInfo create_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    create_info.pApplicationInfo = &application_info;
    create_info.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
    create_info.ppEnabledExtensionNames = extensions.data();
    VkDebugUtilsMessengerCreateInfoEXT debug_info{};
    if (validation_enabled_) {
      create_info.enabledLayerCount = 1U;
      create_info.ppEnabledLayerNames = &validation_layer;
      debug_info = DebugCreateInfo();
      create_info.pNext = &debug_info;
    }
    CheckVk(vkCreateInstance(&create_info, nullptr, &instance_), "vkCreateInstance");

    if (validation_enabled_) {
      const auto create_debug = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
          vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"));
      if (create_debug == nullptr) {
        throw std::runtime_error("VK_EXT_debug_utils was enabled but its entry point is unavailable");
      }
      debug_info = DebugCreateInfo();
      CheckVk(create_debug(instance_, &debug_info, nullptr, &debug_messenger_),
              "vkCreateDebugUtilsMessengerEXT");
    }
  }

  [[nodiscard]] bool HasInstanceLayer(const char* requested) const {
    std::uint32_t count = 0U;
    CheckVk(vkEnumerateInstanceLayerProperties(&count, nullptr),
            "vkEnumerateInstanceLayerProperties(count)");
    std::vector<VkLayerProperties> layers(count);
    CheckVk(vkEnumerateInstanceLayerProperties(&count, layers.data()),
            "vkEnumerateInstanceLayerProperties(values)");
    layers.resize(count);
    return std::any_of(layers.begin(), layers.end(), [&](const VkLayerProperties& layer) {
      return std::strcmp(layer.layerName, requested) == 0;
    });
  }

  void CreateSurface() {
    CheckVk(glfwCreateWindowSurface(instance_, window_, nullptr, &surface_),
            "glfwCreateWindowSurface");
  }

  [[nodiscard]] QueueFamilies FindQueueFamilies(VkPhysicalDevice physical_device) const {
    std::uint32_t count = 0U;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> properties(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &count, properties.data());
    QueueFamilies result;
    for (std::uint32_t index = 0U; index < count; ++index) {
      if (properties[index].queueCount > 0U &&
          (properties[index].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0U &&
          !result.graphics.has_value()) {
        result.graphics = index;
      }
      VkBool32 supports_present = VK_FALSE;
      CheckVk(vkGetPhysicalDeviceSurfaceSupportKHR(physical_device, index, surface_,
                                                   &supports_present),
              "vkGetPhysicalDeviceSurfaceSupportKHR");
      if (properties[index].queueCount > 0U && supports_present == VK_TRUE &&
          !result.present.has_value()) {
        result.present = index;
      }
      if (result.Complete()) break;
    }
    return result;
  }

  [[nodiscard]] bool HasDeviceExtension(VkPhysicalDevice physical_device,
                                        const char* requested) const {
    std::uint32_t count = 0U;
    CheckVk(vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, nullptr),
            "vkEnumerateDeviceExtensionProperties(count)");
    std::vector<VkExtensionProperties> extensions(count);
    CheckVk(vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count,
                                                 extensions.data()),
            "vkEnumerateDeviceExtensionProperties(values)");
    extensions.resize(count);
    return std::any_of(extensions.begin(), extensions.end(),
                       [&](const VkExtensionProperties& extension) {
                         return std::strcmp(extension.extensionName, requested) == 0;
                       });
  }

  [[nodiscard]] SwapchainSupport QuerySwapchainSupport(
      VkPhysicalDevice physical_device) const {
    SwapchainSupport support;
    CheckVk(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface_,
                                                       &support.capabilities),
            "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    std::uint32_t format_count = 0U;
    CheckVk(vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface_, &format_count,
                                                 nullptr),
            "vkGetPhysicalDeviceSurfaceFormatsKHR(count)");
    support.formats.resize(format_count);
    if (format_count > 0U) {
      CheckVk(vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface_, &format_count,
                                                   support.formats.data()),
              "vkGetPhysicalDeviceSurfaceFormatsKHR(values)");
      support.formats.resize(format_count);
    }
    std::uint32_t mode_count = 0U;
    CheckVk(vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface_, &mode_count,
                                                      nullptr),
            "vkGetPhysicalDeviceSurfacePresentModesKHR(count)");
    support.present_modes.resize(mode_count);
    if (mode_count > 0U) {
      CheckVk(vkGetPhysicalDeviceSurfacePresentModesKHR(
                  physical_device, surface_, &mode_count, support.present_modes.data()),
              "vkGetPhysicalDeviceSurfacePresentModesKHR(values)");
      support.present_modes.resize(mode_count);
    }
    return support;
  }

  void SelectPhysicalDevice() {
    std::uint32_t count = 0U;
    CheckVk(vkEnumeratePhysicalDevices(instance_, &count, nullptr),
            "vkEnumeratePhysicalDevices(count)");
    if (count == 0U) throw std::runtime_error("no Vulkan physical device is available");
    std::vector<VkPhysicalDevice> devices(count);
    CheckVk(vkEnumeratePhysicalDevices(instance_, &count, devices.data()),
            "vkEnumeratePhysicalDevices(values)");
    devices.resize(count);

    std::uint64_t best_score = 0U;
    for (const VkPhysicalDevice candidate : devices) {
      const QueueFamilies families = FindQueueFamilies(candidate);
      if (!families.Complete() ||
          !HasDeviceExtension(candidate, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        continue;
      }
      const SwapchainSupport support = QuerySwapchainSupport(candidate);
      if (support.formats.empty() || support.present_modes.empty()) continue;
      VkPhysicalDeviceProperties properties{};
      vkGetPhysicalDeviceProperties(candidate, &properties);
      std::uint64_t score = properties.limits.maxImageDimension2D;
      if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 10'000U;
      if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 5'000U;
      if (physical_device_ == VK_NULL_HANDLE || score > best_score) {
        physical_device_ = candidate;
        queue_families_ = families;
        physical_device_properties_ = properties;
        best_score = score;
      }
    }
    if (physical_device_ == VK_NULL_HANDLE) {
      throw std::runtime_error(
          "no Vulkan device supports graphics, presentation, and VK_KHR_swapchain for this window");
    }
    std::cerr << "[mmd:vulkan] device=\"" << physical_device_properties_.deviceName
              << "\" type=" << DeviceTypeName(physical_device_properties_.deviceType)
              << " api=" << VK_VERSION_MAJOR(physical_device_properties_.apiVersion) << '.'
              << VK_VERSION_MINOR(physical_device_properties_.apiVersion) << '.'
              << VK_VERSION_PATCH(physical_device_properties_.apiVersion)
              << " validation=" << (validation_enabled_ ? "enabled" : "disabled") << '\n';
  }

  void CreateLogicalDevice() {
    const std::set<std::uint32_t> unique_families{*queue_families_.graphics,
                                                  *queue_families_.present};
    constexpr float priority = 1.0F;
    std::vector<VkDeviceQueueCreateInfo> queues;
    queues.reserve(unique_families.size());
    for (const std::uint32_t family : unique_families) {
      VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
      queue_info.queueFamilyIndex = family;
      queue_info.queueCount = 1U;
      queue_info.pQueuePriorities = &priority;
      queues.push_back(queue_info);
    }
    const char* extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkPhysicalDeviceFeatures features{};
    VkDeviceCreateInfo create_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    create_info.queueCreateInfoCount = static_cast<std::uint32_t>(queues.size());
    create_info.pQueueCreateInfos = queues.data();
    create_info.enabledExtensionCount = 1U;
    create_info.ppEnabledExtensionNames = &extension;
    create_info.pEnabledFeatures = &features;
    CheckVk(vkCreateDevice(physical_device_, &create_info, nullptr, &device_),
            "vkCreateDevice");
    vkGetDeviceQueue(device_, *queue_families_.graphics, 0U, &graphics_queue_);
    vkGetDeviceQueue(device_, *queue_families_.present, 0U, &present_queue_);
  }

  void CreateCommandPool() {
    VkCommandPoolCreateInfo info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    info.queueFamilyIndex = *queue_families_.graphics;
    CheckVk(vkCreateCommandPool(device_, &info, nullptr, &command_pool_),
            "vkCreateCommandPool");
  }

  void CreateDescriptorResources() {
    std::array<VkDescriptorSetLayoutBinding, 2> sampler_bindings{};
    sampler_bindings[0].binding = 0U;
    sampler_bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    sampler_bindings[0].descriptorCount = 1U;
    sampler_bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    std::uint32_t binding_count = 1U;
#if MMD_ENABLE_VULKAN_TEXT
    sampler_bindings[1].binding = 1U;
    sampler_bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    sampler_bindings[1].descriptorCount = 1U;
    sampler_bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    binding_count = 2U;
#endif
    VkDescriptorSetLayoutCreateInfo layout_info{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layout_info.bindingCount = binding_count;
    layout_info.pBindings = sampler_bindings.data();
    CheckVk(vkCreateDescriptorSetLayout(device_, &layout_info, nullptr,
                                        &descriptor_set_layout_),
            "vkCreateDescriptorSetLayout");

    VkPipelineLayoutCreateInfo pipeline_layout_info{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipeline_layout_info.setLayoutCount = 1U;
    pipeline_layout_info.pSetLayouts = &descriptor_set_layout_;
    CheckVk(vkCreatePipelineLayout(device_, &pipeline_layout_info, nullptr,
                                   &pipeline_layout_),
            "vkCreatePipelineLayout");

    VkDescriptorPoolSize pool_size{};
    pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_size.descriptorCount =
        static_cast<std::uint32_t>(kFramesInFlight) * binding_count;
    VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.maxSets = static_cast<std::uint32_t>(kFramesInFlight);
    pool_info.poolSizeCount = 1U;
    pool_info.pPoolSizes = &pool_size;
    CheckVk(vkCreateDescriptorPool(device_, &pool_info, nullptr, &descriptor_pool_),
            "vkCreateDescriptorPool");

    std::array<VkDescriptorSetLayout, kFramesInFlight> layouts{};
    layouts.fill(descriptor_set_layout_);
    VkDescriptorSetAllocateInfo allocation_info{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation_info.descriptorPool = descriptor_pool_;
    allocation_info.descriptorSetCount = static_cast<std::uint32_t>(layouts.size());
    allocation_info.pSetLayouts = layouts.data();
    CheckVk(vkAllocateDescriptorSets(device_, &allocation_info, descriptor_sets_.data()),
            "vkAllocateDescriptorSets");
  }

  void CreateSampler() {
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = VK_FILTER_LINEAR;
    info.minFilter = VK_FILTER_LINEAR;
    info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.maxLod = 0.0F;
    CheckVk(vkCreateSampler(device_, &info, nullptr, &sampler_), "vkCreateSampler");
  }

  void CreateFrameResources() {
    std::array<VkCommandBuffer, kFramesInFlight> commands{};
    VkCommandBufferAllocateInfo allocation_info{
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocation_info.commandPool = command_pool_;
    allocation_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocation_info.commandBufferCount = static_cast<std::uint32_t>(commands.size());
    CheckVk(vkAllocateCommandBuffers(device_, &allocation_info, commands.data()),
            "vkAllocateCommandBuffers");
    VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (std::size_t index = 0; index < kFramesInFlight; ++index) {
      frames_[index].command_buffer = commands[index];
      CheckVk(vkCreateSemaphore(device_, &semaphore_info, nullptr,
                                &frames_[index].image_available),
              "vkCreateSemaphore(image available)");
      CheckVk(vkCreateFence(device_, &fence_info, nullptr, &frames_[index].fence),
              "vkCreateFence");
    }
  }

  [[nodiscard]] VkSurfaceFormatKHR ChooseSurfaceFormat(
      const std::vector<VkSurfaceFormatKHR>& formats) const {
    std::vector<vulkan::SurfaceFormatChoice> choices;
    choices.reserve(formats.size());
    for (const VkSurfaceFormatKHR format : formats) {
      choices.push_back({static_cast<std::uint32_t>(format.format),
                         static_cast<std::uint32_t>(format.colorSpace)});
    }
    const vulkan::SurfaceFormatChoice selected = vulkan::SelectSwapchainSurfaceFormat(
        choices, static_cast<std::uint32_t>(VK_FORMAT_B8G8R8A8_SRGB),
        static_cast<std::uint32_t>(VK_COLOR_SPACE_SRGB_NONLINEAR_KHR),
        static_cast<std::uint32_t>(VK_FORMAT_UNDEFINED));
    if (selected.format != static_cast<std::uint32_t>(VK_FORMAT_B8G8R8A8_SRGB)) {
      const auto rgba_srgb = std::find_if(formats.begin(), formats.end(),
                                         [](const VkSurfaceFormatKHR& format) {
        return format.format == VK_FORMAT_R8G8B8A8_SRGB &&
               format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
      });
      if (rgba_srgb != formats.end()) return *rgba_srgb;
    }
    return {static_cast<VkFormat>(selected.format),
            static_cast<VkColorSpaceKHR>(selected.color_space)};
  }

  [[nodiscard]] VkPresentModeKHR ChoosePresentMode(
      const std::vector<VkPresentModeKHR>& modes) const {
    std::vector<std::uint32_t> choices;
    choices.reserve(modes.size());
    for (const VkPresentModeKHR mode : modes) {
      choices.push_back(static_cast<std::uint32_t>(mode));
    }
    return static_cast<VkPresentModeKHR>(vulkan::SelectSwapchainPresentMode(
        choices, static_cast<std::uint32_t>(VK_PRESENT_MODE_MAILBOX_KHR),
        static_cast<std::uint32_t>(VK_PRESENT_MODE_FIFO_KHR)));
  }

  [[nodiscard]] VkExtent2D ChooseExtent(const VkSurfaceCapabilitiesKHR& capabilities) const {
    if (capabilities.currentExtent.width != UINT32_MAX) return capabilities.currentExtent;
    int framebuffer_width = 0;
    int framebuffer_height = 0;
    glfwGetFramebufferSize(window_, &framebuffer_width, &framebuffer_height);
    const auto nonnegative_width = static_cast<std::uint32_t>(std::max(framebuffer_width, 0));
    const auto nonnegative_height = static_cast<std::uint32_t>(std::max(framebuffer_height, 0));
    return {std::clamp(nonnegative_width, capabilities.minImageExtent.width,
                       capabilities.maxImageExtent.width),
            std::clamp(nonnegative_height, capabilities.minImageExtent.height,
                       capabilities.maxImageExtent.height)};
  }

  void CreateSwapchainResources() {
    const SwapchainSupport support = QuerySwapchainSupport(physical_device_);
    if (support.formats.empty() || support.present_modes.empty()) {
      throw std::runtime_error("window surface exposes no usable swapchain format or present mode");
    }
    const VkSurfaceFormatKHR surface_format = ChooseSurfaceFormat(support.formats);
    const VkPresentModeKHR present_mode = ChoosePresentMode(support.present_modes);
    const VkExtent2D extent = ChooseExtent(support.capabilities);
    if (extent.width == 0U || extent.height == 0U) {
      throw std::runtime_error("cannot create a swapchain for a zero-sized framebuffer");
    }
    if (extent.width > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        extent.height > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
      throw std::runtime_error("swapchain extent cannot be represented by GLFW framebuffer coordinates");
    }
    if ((support.capabilities.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0U) {
      throw std::runtime_error("window surface swapchain images do not support color attachments");
    }
    if (capture_enabled_ &&
        (support.capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0U) {
      throw std::runtime_error(
          "Vulkan frame capture requires swapchain transfer-source support");
    }
    if (capture_enabled_ && !IsCapturableSwapchainFormat(surface_format.format)) {
      throw std::runtime_error("Vulkan frame capture does not support the selected swapchain format");
    }
    std::uint32_t image_count = support.capabilities.minImageCount + 1U;
    if (support.capabilities.maxImageCount > 0U) {
      image_count = std::min(image_count, support.capabilities.maxImageCount);
    }
    constexpr std::array<std::uint32_t, 4> alpha_order{
        static_cast<std::uint32_t>(VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR),
        static_cast<std::uint32_t>(VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR),
        static_cast<std::uint32_t>(VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR),
        static_cast<std::uint32_t>(VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)};
    const auto composite_alpha = static_cast<VkCompositeAlphaFlagBitsKHR>(
        vulkan::SelectSwapchainCompositeAlpha(
            static_cast<std::uint32_t>(support.capabilities.supportedCompositeAlpha),
            {alpha_order.begin(), alpha_order.end()}));

    VkSwapchainCreateInfoKHR create_info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    create_info.surface = surface_;
    create_info.minImageCount = image_count;
    create_info.imageFormat = surface_format.format;
    create_info.imageColorSpace = surface_format.colorSpace;
    create_info.imageExtent = extent;
    create_info.imageArrayLayers = 1U;
    create_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                             (capture_enabled_ ? static_cast<VkImageUsageFlags>(
                                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
                                               : VkImageUsageFlags{0U});
    const std::array<std::uint32_t, 2> queue_indices{*queue_families_.graphics,
                                                    *queue_families_.present};
    if (queue_indices[0] != queue_indices[1]) {
      create_info.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
      create_info.queueFamilyIndexCount = static_cast<std::uint32_t>(queue_indices.size());
      create_info.pQueueFamilyIndices = queue_indices.data();
    } else {
      create_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }
    create_info.preTransform = support.capabilities.currentTransform;
    create_info.compositeAlpha = composite_alpha;
    create_info.presentMode = present_mode;
    create_info.clipped = VK_TRUE;
    CheckVk(vkCreateSwapchainKHR(device_, &create_info, nullptr, &swapchain_),
            "vkCreateSwapchainKHR");
    swapchain_format_ = surface_format.format;
    swapchain_extent_ = extent;

    std::uint32_t actual_image_count = 0U;
    CheckVk(vkGetSwapchainImagesKHR(device_, swapchain_, &actual_image_count, nullptr),
            "vkGetSwapchainImagesKHR(count)");
    swapchain_images_.resize(actual_image_count);
    CheckVk(vkGetSwapchainImagesKHR(device_, swapchain_, &actual_image_count,
                                    swapchain_images_.data()),
            "vkGetSwapchainImagesKHR(values)");
    swapchain_images_.resize(actual_image_count);
    if (swapchain_images_.empty()) throw std::runtime_error("swapchain contains no images");

    swapchain_image_views_.reserve(swapchain_images_.size());
    for (const VkImage image : swapchain_images_) {
      VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view_info.image = image;
      view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view_info.format = swapchain_format_;
      view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      view_info.subresourceRange.levelCount = 1U;
      view_info.subresourceRange.layerCount = 1U;
      VkImageView view = VK_NULL_HANDLE;
      CheckVk(vkCreateImageView(device_, &view_info, nullptr, &view),
              "vkCreateImageView(swapchain)");
      swapchain_image_views_.push_back(view);
    }
    CreateRenderPass();
    CreatePipelines();
    CreateFramebuffers();

    VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    render_finished_.resize(swapchain_images_.size(), VK_NULL_HANDLE);
    for (VkSemaphore& semaphore : render_finished_) {
      CheckVk(vkCreateSemaphore(device_, &semaphore_info, nullptr, &semaphore),
              "vkCreateSemaphore(render finished)");
    }
    images_in_flight_.assign(swapchain_images_.size(), VK_NULL_HANDLE);
    framebuffer_resized_ = false;
  }

  void CreateRenderPass() {
    VkAttachmentDescription color_attachment{};
    color_attachment.format = swapchain_format_;
    color_attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    color_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color_attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color_attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color_attachment.finalLayout = capture_enabled_
                                       ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                       : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference color_reference{};
    color_reference.attachment = 0U;
    color_reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1U;
    subpass.pColorAttachments = &color_reference;
    std::array<VkSubpassDependency, 2> dependencies{};
    dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[0].dstSubpass = 0U;
    dependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    std::uint32_t dependency_count = 1U;
    if (capture_enabled_) {
      dependencies[1].srcSubpass = 0U;
      dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
      dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      dependencies[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
      dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      dependencies[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      dependency_count = 2U;
    }
    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = 1U;
    info.pAttachments = &color_attachment;
    info.subpassCount = 1U;
    info.pSubpasses = &subpass;
    info.dependencyCount = dependency_count;
    info.pDependencies = dependencies.data();
    CheckVk(vkCreateRenderPass(device_, &info, nullptr, &render_pass_),
            "vkCreateRenderPass");
  }

  [[nodiscard]] VkShaderModule CreateShaderModule(
      std::span<const std::uint32_t> code, std::string_view label) const {
    if (code.empty()) {
      throw std::runtime_error("embedded SPIR-V shader is empty: " + std::string(label));
    }
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = code.size_bytes();
    info.pCode = code.data();
    VkShaderModule module = VK_NULL_HANDLE;
    CheckVk(vkCreateShaderModule(device_, &info, nullptr, &module),
            "vkCreateShaderModule(" + std::string(label) + ")");
    return module;
  }

  void CreatePipelines() {
    VkShaderModule video_vertex = VK_NULL_HANDLE;
    VkShaderModule video_fragment = VK_NULL_HANDLE;
    VkShaderModule overlay_vertex = VK_NULL_HANDLE;
    VkShaderModule overlay_fragment = VK_NULL_HANDLE;
#if MMD_ENABLE_VULKAN_TEXT
    VkShaderModule label_vertex = VK_NULL_HANDLE;
    VkShaderModule label_fragment = VK_NULL_HANDLE;
#endif
    auto destroy_modules = [&] {
#if MMD_ENABLE_VULKAN_TEXT
      if (label_fragment != VK_NULL_HANDLE) vkDestroyShaderModule(device_, label_fragment, nullptr);
      if (label_vertex != VK_NULL_HANDLE) vkDestroyShaderModule(device_, label_vertex, nullptr);
#endif
      if (overlay_fragment != VK_NULL_HANDLE) vkDestroyShaderModule(device_, overlay_fragment, nullptr);
      if (overlay_vertex != VK_NULL_HANDLE) vkDestroyShaderModule(device_, overlay_vertex, nullptr);
      if (video_fragment != VK_NULL_HANDLE) vkDestroyShaderModule(device_, video_fragment, nullptr);
      if (video_vertex != VK_NULL_HANDLE) vkDestroyShaderModule(device_, video_vertex, nullptr);
    };
    try {
      video_vertex = CreateShaderModule(vulkan::embedded_shaders::VideoVertexSpirv(),
                                        "video vertex");
      video_fragment = CreateShaderModule(vulkan::embedded_shaders::VideoFragmentSpirv(),
                                          "video fragment");
      overlay_vertex = CreateShaderModule(vulkan::embedded_shaders::OverlayVertexSpirv(),
                                          "overlay vertex");
      overlay_fragment = CreateShaderModule(vulkan::embedded_shaders::OverlayFragmentSpirv(),
                                            "overlay fragment");
#if MMD_ENABLE_VULKAN_TEXT
      label_vertex = CreateShaderModule(vulkan::embedded_shaders::LabelVertexSpirv(),
                                        "label vertex");
      label_fragment = CreateShaderModule(vulkan::embedded_shaders::LabelFragmentSpirv(),
                                          "label fragment");
#endif

      const auto make_stages = [](VkShaderModule vertex, VkShaderModule fragment) {
        std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertex;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fragment;
        stages[1].pName = "main";
        return stages;
      };
      VkPipelineInputAssemblyStateCreateInfo input_assembly{
          VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      VkPipelineViewportStateCreateInfo viewport_state{
          VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      viewport_state.viewportCount = 1U;
      viewport_state.scissorCount = 1U;
      VkPipelineRasterizationStateCreateInfo rasterizer{
          VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
      rasterizer.cullMode = VK_CULL_MODE_NONE;
      rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
      rasterizer.lineWidth = 1.0F;
      VkPipelineMultisampleStateCreateInfo multisampling{
          VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
      const std::array<VkDynamicState, 2> dynamic_states{VK_DYNAMIC_STATE_VIEWPORT,
                                                        VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo dynamic_state{
          VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      dynamic_state.dynamicStateCount = static_cast<std::uint32_t>(dynamic_states.size());
      dynamic_state.pDynamicStates = dynamic_states.data();

      VkVertexInputBindingDescription video_binding{};
      video_binding.binding = 0U;
      video_binding.stride = static_cast<std::uint32_t>(sizeof(VideoVertex));
      video_binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
      const std::array<VkVertexInputAttributeDescription, 2> video_attributes{
          VkVertexInputAttributeDescription{0U, 0U, VK_FORMAT_R32G32_SFLOAT,
                                            static_cast<std::uint32_t>(offsetof(VideoVertex, x))},
          VkVertexInputAttributeDescription{1U, 0U, VK_FORMAT_R32G32_SFLOAT,
                                            static_cast<std::uint32_t>(offsetof(VideoVertex, u))}};
      VkPipelineVertexInputStateCreateInfo video_input{
          VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      video_input.vertexBindingDescriptionCount = 1U;
      video_input.pVertexBindingDescriptions = &video_binding;
      video_input.vertexAttributeDescriptionCount =
          static_cast<std::uint32_t>(video_attributes.size());
      video_input.pVertexAttributeDescriptions = video_attributes.data();
      VkPipelineColorBlendAttachmentState video_blend{};
      video_blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                   VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
      VkPipelineColorBlendStateCreateInfo video_blend_state{
          VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      video_blend_state.attachmentCount = 1U;
      video_blend_state.pAttachments = &video_blend;
      const auto video_stages = make_stages(video_vertex, video_fragment);
      VkGraphicsPipelineCreateInfo video_info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      video_info.stageCount = static_cast<std::uint32_t>(video_stages.size());
      video_info.pStages = video_stages.data();
      video_info.pVertexInputState = &video_input;
      video_info.pInputAssemblyState = &input_assembly;
      video_info.pViewportState = &viewport_state;
      video_info.pRasterizationState = &rasterizer;
      video_info.pMultisampleState = &multisampling;
      video_info.pColorBlendState = &video_blend_state;
      video_info.pDynamicState = &dynamic_state;
      video_info.layout = pipeline_layout_;
      video_info.renderPass = render_pass_;
      video_info.subpass = 0U;
      CheckVk(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1U, &video_info, nullptr,
                                        &video_pipeline_),
              "vkCreateGraphicsPipelines(video)");

      VkVertexInputBindingDescription overlay_binding{};
      overlay_binding.binding = 0U;
      overlay_binding.stride = static_cast<std::uint32_t>(sizeof(vulkan::OverlayVertex));
      overlay_binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
      const std::array<VkVertexInputAttributeDescription, 2> overlay_attributes{
          VkVertexInputAttributeDescription{
              0U, 0U, VK_FORMAT_R32G32_SFLOAT,
              static_cast<std::uint32_t>(offsetof(vulkan::OverlayVertex, position))},
          VkVertexInputAttributeDescription{
              1U, 0U, VK_FORMAT_R32G32B32A32_SFLOAT,
              static_cast<std::uint32_t>(offsetof(vulkan::OverlayVertex, color))}};
      VkPipelineVertexInputStateCreateInfo overlay_input{
          VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      overlay_input.vertexBindingDescriptionCount = 1U;
      overlay_input.pVertexBindingDescriptions = &overlay_binding;
      overlay_input.vertexAttributeDescriptionCount =
          static_cast<std::uint32_t>(overlay_attributes.size());
      overlay_input.pVertexAttributeDescriptions = overlay_attributes.data();
      VkPipelineColorBlendAttachmentState overlay_blend{};
      overlay_blend.blendEnable = VK_TRUE;
      overlay_blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
      overlay_blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      overlay_blend.colorBlendOp = VK_BLEND_OP_ADD;
      overlay_blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
      overlay_blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      overlay_blend.alphaBlendOp = VK_BLEND_OP_ADD;
      overlay_blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
      VkPipelineColorBlendStateCreateInfo overlay_blend_state{
          VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      overlay_blend_state.attachmentCount = 1U;
      overlay_blend_state.pAttachments = &overlay_blend;
      const auto overlay_stages = make_stages(overlay_vertex, overlay_fragment);
      VkGraphicsPipelineCreateInfo overlay_info = video_info;
      overlay_info.pStages = overlay_stages.data();
      overlay_info.pVertexInputState = &overlay_input;
      overlay_info.pColorBlendState = &overlay_blend_state;
      CheckVk(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1U, &overlay_info, nullptr,
                                        &overlay_pipeline_),
              "vkCreateGraphicsPipelines(overlay)");

#if MMD_ENABLE_VULKAN_TEXT
      VkVertexInputBindingDescription text_binding{};
      text_binding.binding = 0U;
      text_binding.stride = static_cast<std::uint32_t>(sizeof(vulkan::TextVertex));
      text_binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
      const std::array<VkVertexInputAttributeDescription, 3> text_attributes{
          VkVertexInputAttributeDescription{
              0U, 0U, VK_FORMAT_R32G32_SFLOAT,
              static_cast<std::uint32_t>(offsetof(vulkan::TextVertex, position))},
          VkVertexInputAttributeDescription{
              1U, 0U, VK_FORMAT_R32G32_SFLOAT,
              static_cast<std::uint32_t>(offsetof(vulkan::TextVertex, uv))},
          VkVertexInputAttributeDescription{
              2U, 0U, VK_FORMAT_R32G32B32A32_SFLOAT,
              static_cast<std::uint32_t>(offsetof(vulkan::TextVertex, color))}};
      VkPipelineVertexInputStateCreateInfo text_input{
          VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      text_input.vertexBindingDescriptionCount = 1U;
      text_input.pVertexBindingDescriptions = &text_binding;
      text_input.vertexAttributeDescriptionCount =
          static_cast<std::uint32_t>(text_attributes.size());
      text_input.pVertexAttributeDescriptions = text_attributes.data();
      const auto label_stages = make_stages(label_vertex, label_fragment);
      VkGraphicsPipelineCreateInfo label_info = overlay_info;
      label_info.pStages = label_stages.data();
      label_info.pVertexInputState = &text_input;
      CheckVk(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1U, &label_info, nullptr,
                                        &label_pipeline_),
              "vkCreateGraphicsPipelines(label)");
#endif
    } catch (...) {
      destroy_modules();
      throw;
    }
    destroy_modules();
  }

  void CreateFramebuffers() {
    swapchain_framebuffers_.reserve(swapchain_image_views_.size());
    for (const VkImageView view : swapchain_image_views_) {
      VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      info.renderPass = render_pass_;
      info.attachmentCount = 1U;
      info.pAttachments = &view;
      info.width = swapchain_extent_.width;
      info.height = swapchain_extent_.height;
      info.layers = 1U;
      VkFramebuffer framebuffer = VK_NULL_HANDLE;
      CheckVk(vkCreateFramebuffer(device_, &info, nullptr, &framebuffer),
              "vkCreateFramebuffer");
      swapchain_framebuffers_.push_back(framebuffer);
    }
  }

  void DestroySwapchainResources() noexcept {
    if (device_ == VK_NULL_HANDLE) return;
    for (const VkSemaphore semaphore : render_finished_) {
      if (semaphore != VK_NULL_HANDLE) vkDestroySemaphore(device_, semaphore, nullptr);
    }
    render_finished_.clear();
    images_in_flight_.clear();
    for (const VkFramebuffer framebuffer : swapchain_framebuffers_) {
      if (framebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(device_, framebuffer, nullptr);
    }
    swapchain_framebuffers_.clear();
    if (label_pipeline_ != VK_NULL_HANDLE) {
      vkDestroyPipeline(device_, label_pipeline_, nullptr);
      label_pipeline_ = VK_NULL_HANDLE;
    }
    if (overlay_pipeline_ != VK_NULL_HANDLE) {
      vkDestroyPipeline(device_, overlay_pipeline_, nullptr);
      overlay_pipeline_ = VK_NULL_HANDLE;
    }
    if (video_pipeline_ != VK_NULL_HANDLE) {
      vkDestroyPipeline(device_, video_pipeline_, nullptr);
      video_pipeline_ = VK_NULL_HANDLE;
    }
    if (render_pass_ != VK_NULL_HANDLE) {
      vkDestroyRenderPass(device_, render_pass_, nullptr);
      render_pass_ = VK_NULL_HANDLE;
    }
    for (const VkImageView view : swapchain_image_views_) {
      if (view != VK_NULL_HANDLE) vkDestroyImageView(device_, view, nullptr);
    }
    swapchain_image_views_.clear();
    swapchain_images_.clear();
    if (swapchain_ != VK_NULL_HANDLE) {
      vkDestroySwapchainKHR(device_, swapchain_, nullptr);
      swapchain_ = VK_NULL_HANDLE;
    }
  }

  [[nodiscard]] bool WaitForUsableFramebuffer() {
    int width = 0;
    int height = 0;
    glfwGetFramebufferSize(window_, &width, &height);
    while ((width == 0 || height == 0) && glfwWindowShouldClose(window_) != GLFW_TRUE) {
      glfwWaitEvents();
      glfwGetFramebufferSize(window_, &width, &height);
    }
    return width > 0 && height > 0 && glfwWindowShouldClose(window_) != GLFW_TRUE;
  }

  void RecreateSwapchain() {
    if (!WaitForUsableFramebuffer()) return;
    CheckVk(vkDeviceWaitIdle(device_), "vkDeviceWaitIdle(swapchain recreation)");
    MarkAllFrameSlotsComplete();
    DestroySwapchainResources();
    CreateSwapchainResources();
  }

  [[nodiscard]] std::uint32_t FindMemoryType(std::uint32_t type_filter,
                                             VkMemoryPropertyFlags properties) const {
    VkPhysicalDeviceMemoryProperties memory_properties{};
    vkGetPhysicalDeviceMemoryProperties(physical_device_, &memory_properties);
    for (std::uint32_t index = 0U; index < memory_properties.memoryTypeCount; ++index) {
      if ((type_filter & (1U << index)) != 0U &&
          (memory_properties.memoryTypes[index].propertyFlags & properties) == properties) {
        return index;
      }
    }
    throw std::runtime_error("Vulkan device exposes no compatible memory type");
  }

  void CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                    VkMemoryPropertyFlags memory_properties, BufferResource& output) {
    if (size == 0U) throw std::invalid_argument("cannot create a zero-sized Vulkan buffer");
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = size;
    buffer_info.usage = usage;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    CheckVk(vkCreateBuffer(device_, &buffer_info, nullptr, &output.buffer),
            "vkCreateBuffer");
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device_, output.buffer, &requirements);
    VkMemoryAllocateInfo allocation_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation_info.allocationSize = requirements.size;
    allocation_info.memoryTypeIndex =
        FindMemoryType(requirements.memoryTypeBits, memory_properties);
    CheckVk(vkAllocateMemory(device_, &allocation_info, nullptr, &output.memory),
            "vkAllocateMemory(buffer)");
    CheckVk(vkBindBufferMemory(device_, output.buffer, output.memory, 0U),
            "vkBindBufferMemory");
    output.capacity = size;
  }

  void DestroyBuffer(BufferResource& resource) noexcept {
    if (device_ != VK_NULL_HANDLE && resource.buffer != VK_NULL_HANDLE) {
      vkDestroyBuffer(device_, resource.buffer, nullptr);
    }
    if (device_ != VK_NULL_HANDLE && resource.memory != VK_NULL_HANDLE) {
      vkFreeMemory(device_, resource.memory, nullptr);
    }
    resource = {};
  }

  void EnsureBuffer(BufferResource& resource, VkDeviceSize needed, VkBufferUsageFlags usage) {
    if (needed == 0U) throw std::invalid_argument("cannot upload zero bytes to a Vulkan buffer");
    if (resource.buffer != VK_NULL_HANDLE && resource.capacity >= needed) return;
    DestroyBuffer(resource);
    CreateBuffer(needed, usage,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 resource);
  }

  void CopyToBuffer(const BufferResource& resource, const void* data, std::size_t byte_count) {
    if (data == nullptr || byte_count == 0U ||
        static_cast<VkDeviceSize>(byte_count) > resource.capacity) {
      throw std::invalid_argument("invalid host-to-Vulkan buffer copy");
    }
    void* mapped = nullptr;
    CheckVk(vkMapMemory(device_, resource.memory, 0U, static_cast<VkDeviceSize>(byte_count), 0U,
                        &mapped),
            "vkMapMemory");
    std::memcpy(mapped, data, byte_count);
    vkUnmapMemory(device_, resource.memory);
  }

  void EnsureAndCopy(BufferResource& resource, const void* data, std::size_t byte_count,
                     VkBufferUsageFlags usage) {
    EnsureBuffer(resource, static_cast<VkDeviceSize>(byte_count), usage);
    CopyToBuffer(resource, data, byte_count);
  }

  void DestroyGlyphAtlasImage() noexcept {
    if (device_ == VK_NULL_HANDLE) return;
    if (glyph_atlas_image_view_ != VK_NULL_HANDLE) {
      vkDestroyImageView(device_, glyph_atlas_image_view_, nullptr);
      glyph_atlas_image_view_ = VK_NULL_HANDLE;
    }
    if (glyph_atlas_image_ != VK_NULL_HANDLE) {
      vkDestroyImage(device_, glyph_atlas_image_, nullptr);
      glyph_atlas_image_ = VK_NULL_HANDLE;
    }
    if (glyph_atlas_image_memory_ != VK_NULL_HANDLE) {
      vkFreeMemory(device_, glyph_atlas_image_memory_, nullptr);
      glyph_atlas_image_memory_ = VK_NULL_HANDLE;
    }
  }

#if MMD_ENABLE_VULKAN_TEXT
  void CreateGlyphAtlasImage() {
    if (!glyph_atlas_ || glyph_atlas_->width() <= 0 || glyph_atlas_->height() <= 0 ||
        glyph_atlas_->pixels().empty()) {
      throw std::logic_error("cached annotation glyph atlas is unavailable");
    }
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(physical_device_, VK_FORMAT_R8_UNORM, &properties);
    constexpr VkFormatFeatureFlags required =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((properties.optimalTilingFeatures & required) != required) {
      throw std::runtime_error("selected Vulkan device cannot linearly sample an R8 glyph atlas");
    }
    VkImageFormatProperties image_properties{};
    const VkResult format_result = vkGetPhysicalDeviceImageFormatProperties(
        physical_device_, VK_FORMAT_R8_UNORM, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0U,
        &image_properties);
    if (format_result == VK_ERROR_FORMAT_NOT_SUPPORTED) {
      throw std::runtime_error("selected Vulkan device cannot upload an R8 glyph atlas");
    }
    CheckVk(format_result, "vkGetPhysicalDeviceImageFormatProperties(glyph atlas)");
    if (static_cast<std::uint32_t>(glyph_atlas_->width()) > image_properties.maxExtent.width ||
        static_cast<std::uint32_t>(glyph_atlas_->height()) > image_properties.maxExtent.height) {
      throw std::runtime_error("cached glyph atlas exceeds the Vulkan image-format limit");
    }

    const VkDeviceSize atlas_bytes =
        static_cast<VkDeviceSize>(glyph_atlas_->pixels().size());
    CreateBuffer(atlas_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 glyph_atlas_staging_);
    CopyToBuffer(glyph_atlas_staging_, glyph_atlas_->pixels().data(),
                 glyph_atlas_->pixels().size());

    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.extent = {static_cast<std::uint32_t>(glyph_atlas_->width()),
                         static_cast<std::uint32_t>(glyph_atlas_->height()), 1U};
    image_info.mipLevels = 1U;
    image_info.arrayLayers = 1U;
    image_info.format = VK_FORMAT_R8_UNORM;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    image_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    CheckVk(vkCreateImage(device_, &image_info, nullptr, &glyph_atlas_image_),
            "vkCreateImage(glyph atlas)");
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device_, glyph_atlas_image_, &requirements);
    VkMemoryAllocateInfo allocation_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation_info.allocationSize = requirements.size;
    allocation_info.memoryTypeIndex =
        FindMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    CheckVk(vkAllocateMemory(device_, &allocation_info, nullptr, &glyph_atlas_image_memory_),
            "vkAllocateMemory(glyph atlas)");
    CheckVk(vkBindImageMemory(device_, glyph_atlas_image_, glyph_atlas_image_memory_, 0U),
            "vkBindImageMemory(glyph atlas)");

    VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_info.image = glyph_atlas_image_;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = VK_FORMAT_R8_UNORM;
    view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view_info.subresourceRange.levelCount = 1U;
    view_info.subresourceRange.layerCount = 1U;
    CheckVk(vkCreateImageView(device_, &view_info, nullptr, &glyph_atlas_image_view_),
            "vkCreateImageView(glyph atlas)");

    VkCommandBufferAllocateInfo command_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    command_info.commandPool = command_pool_;
    command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command_info.commandBufferCount = 1U;
    VkCommandBuffer command = VK_NULL_HANDLE;
    CheckVk(vkAllocateCommandBuffers(device_, &command_info, &command),
            "vkAllocateCommandBuffers(glyph atlas)");
    VkCommandBufferBeginInfo begin_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CheckVk(vkBeginCommandBuffer(command, &begin_info),
            "vkBeginCommandBuffer(glyph atlas)");
    VkImageMemoryBarrier to_transfer{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_transfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_transfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_transfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_transfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_transfer.image = glyph_atlas_image_;
    to_transfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    to_transfer.subresourceRange.levelCount = 1U;
    to_transfer.subresourceRange.layerCount = 1U;
    to_transfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0U, 0U, nullptr, 0U, nullptr, 1U,
                         &to_transfer);
    VkBufferImageCopy copy{};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1U;
    copy.imageExtent = image_info.extent;
    vkCmdCopyBufferToImage(command, glyph_atlas_staging_.buffer, glyph_atlas_image_,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1U, &copy);
    VkImageMemoryBarrier to_shader{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_shader.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_shader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    to_shader.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_shader.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    to_shader.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_shader.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_shader.image = glyph_atlas_image_;
    to_shader.subresourceRange = to_transfer.subresourceRange;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0U, 0U, nullptr, 0U, nullptr,
                         1U, &to_shader);
    CheckVk(vkEndCommandBuffer(command), "vkEndCommandBuffer(glyph atlas)");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1U;
    submit.pCommandBuffers = &command;
    CheckVk(vkQueueSubmit(graphics_queue_, 1U, &submit, VK_NULL_HANDLE),
            "vkQueueSubmit(glyph atlas)");
    CheckVk(vkQueueWaitIdle(graphics_queue_), "vkQueueWaitIdle(glyph atlas)");
    vkFreeCommandBuffers(device_, command_pool_, 1U, &command);
    DestroyBuffer(glyph_atlas_staging_);
    UpdateGlyphAtlasDescriptors();
  }

  void UpdateGlyphAtlasDescriptors() {
    VkDescriptorImageInfo image_info{};
    image_info.sampler = sampler_;
    image_info.imageView = glyph_atlas_image_view_;
    image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    std::array<VkWriteDescriptorSet, kFramesInFlight> writes{};
    for (std::size_t index = 0U; index < writes.size(); ++index) {
      writes[index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[index].dstSet = descriptor_sets_[index];
      writes[index].dstBinding = 1U;
      writes[index].descriptorCount = 1U;
      writes[index].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[index].pImageInfo = &image_info;
    }
    vkUpdateDescriptorSets(device_, static_cast<std::uint32_t>(writes.size()), writes.data(), 0U,
                           nullptr);
  }
#endif

  void DestroyVideoImage() noexcept {
    if (device_ == VK_NULL_HANDLE) return;
    if (video_image_view_ != VK_NULL_HANDLE) {
      vkDestroyImageView(device_, video_image_view_, nullptr);
      video_image_view_ = VK_NULL_HANDLE;
    }
    if (video_image_ != VK_NULL_HANDLE) {
      vkDestroyImage(device_, video_image_, nullptr);
      video_image_ = VK_NULL_HANDLE;
    }
    if (video_image_memory_ != VK_NULL_HANDLE) {
      vkFreeMemory(device_, video_image_memory_, nullptr);
      video_image_memory_ = VK_NULL_HANDLE;
    }
    video_width_ = 0;
    video_height_ = 0;
    video_image_format_ = VK_FORMAT_UNDEFINED;
    video_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
  }

  [[nodiscard]] VkFormat DesiredVideoImageFormat() const noexcept {
    // sRGB sampling decodes ordinary nonlinear RGBA video bytes to linear for
    // an sRGB swapchain attachment, which re-encodes them on store.  A rare
    // non-sRGB swapchain fallback uses UNORM sampling so the byte-domain signal
    // is passed through instead of being decoded without a matching encode.
    switch (swapchain_format_) {
      case VK_FORMAT_R8_SRGB:
      case VK_FORMAT_R8G8_SRGB:
      case VK_FORMAT_R8G8B8_SRGB:
      case VK_FORMAT_B8G8R8_SRGB:
      case VK_FORMAT_R8G8B8A8_SRGB:
      case VK_FORMAT_B8G8R8A8_SRGB:
      case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        return VK_FORMAT_R8G8B8A8_SRGB;
      default:
        return VK_FORMAT_R8G8B8A8_UNORM;
    }
  }

  void EnsureVideoImage(int width, int height) {
    const VkFormat desired_format = DesiredVideoImageFormat();
    if (video_image_ != VK_NULL_HANDLE && width == video_width_ && height == video_height_ &&
        video_image_format_ == desired_format) {
      return;
    }
    if (width <= 0 || height <= 0) {
      throw std::invalid_argument("video image dimensions must be positive");
    }
    if (static_cast<std::uint32_t>(width) > physical_device_properties_.limits.maxImageDimension2D ||
        static_cast<std::uint32_t>(height) > physical_device_properties_.limits.maxImageDimension2D) {
      throw std::runtime_error("decoded video resolution exceeds the selected Vulkan device limit");
    }
    VkFormatProperties format_properties{};
    vkGetPhysicalDeviceFormatProperties(physical_device_, desired_format,
                                        &format_properties);
    constexpr VkFormatFeatureFlags required_features =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((format_properties.optimalTilingFeatures & required_features) != required_features) {
      throw std::runtime_error(
          "selected Vulkan device cannot linearly sample RGBA8 optimal-tiled images");
    }
    VkImageFormatProperties image_format_properties{};
    const VkResult image_format_result = vkGetPhysicalDeviceImageFormatProperties(
        physical_device_, desired_format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0U,
        &image_format_properties);
    if (image_format_result == VK_ERROR_FORMAT_NOT_SUPPORTED) {
      throw std::runtime_error(
          "selected Vulkan device cannot create a transfer-destination sampled RGBA8 image");
    }
    CheckVk(image_format_result, "vkGetPhysicalDeviceImageFormatProperties(video)");
    if (static_cast<std::uint32_t>(width) > image_format_properties.maxExtent.width ||
        static_cast<std::uint32_t>(height) > image_format_properties.maxExtent.height) {
      throw std::runtime_error("decoded video resolution exceeds the selected image-format limit");
    }
    if (video_image_ != VK_NULL_HANDLE) {
      CheckVk(vkDeviceWaitIdle(device_), "vkDeviceWaitIdle(video resolution change)");
      MarkAllFrameSlotsComplete();
      DestroyVideoImage();
    }

    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.extent = {static_cast<std::uint32_t>(width),
                         static_cast<std::uint32_t>(height), 1U};
    image_info.mipLevels = 1U;
    image_info.arrayLayers = 1U;
    image_info.format = desired_format;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    image_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    CheckVk(vkCreateImage(device_, &image_info, nullptr, &video_image_), "vkCreateImage(video)");
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device_, video_image_, &requirements);
    VkMemoryAllocateInfo allocation_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation_info.allocationSize = requirements.size;
    allocation_info.memoryTypeIndex = FindMemoryType(requirements.memoryTypeBits,
                                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    CheckVk(vkAllocateMemory(device_, &allocation_info, nullptr, &video_image_memory_),
            "vkAllocateMemory(video image)");
    CheckVk(vkBindImageMemory(device_, video_image_, video_image_memory_, 0U),
            "vkBindImageMemory(video)");
    VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_info.image = video_image_;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = desired_format;
    view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view_info.subresourceRange.levelCount = 1U;
    view_info.subresourceRange.layerCount = 1U;
    CheckVk(vkCreateImageView(device_, &view_info, nullptr, &video_image_view_),
            "vkCreateImageView(video)");
    video_width_ = width;
    video_height_ = height;
    video_image_format_ = desired_format;
    video_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    UpdateVideoDescriptors();
  }

  void UpdateVideoDescriptors() {
    VkDescriptorImageInfo image_info{};
    image_info.sampler = sampler_;
    image_info.imageView = video_image_view_;
    image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    std::array<VkWriteDescriptorSet, kFramesInFlight> writes{};
    for (std::size_t index = 0; index < kFramesInFlight; ++index) {
      writes[index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[index].dstSet = descriptor_sets_[index];
      writes[index].dstBinding = 0U;
      writes[index].descriptorCount = 1U;
      writes[index].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[index].pImageInfo = &image_info;
    }
    vkUpdateDescriptorSets(device_, static_cast<std::uint32_t>(writes.size()), writes.data(), 0U,
                           nullptr);
  }

  [[nodiscard]] std::array<VideoVertex, 4> BuildVideoQuad(int width, int height) const {
    const vulkan::ViewportRect fit = vulkan::AspectFitViewport(
        width, height, static_cast<int>(swapchain_extent_.width),
        static_cast<int>(swapchain_extent_.height));
    const vulkan::Vec2 top_left = vulkan::ViewportToNdc(
        {fit.x, fit.y}, static_cast<int>(swapchain_extent_.width),
        static_cast<int>(swapchain_extent_.height));
    const vulkan::Vec2 bottom_right = vulkan::ViewportToNdc(
        {fit.x + fit.width, fit.y + fit.height}, static_cast<int>(swapchain_extent_.width),
        static_cast<int>(swapchain_extent_.height));
    // UV (0,0) and video/overlay coordinate (0,0) both land at the framebuffer top-left.
    return {{{top_left.x, top_left.y, 0.0F, 0.0F},
             {bottom_right.x, top_left.y, 1.0F, 0.0F},
             {bottom_right.x, bottom_right.y, 1.0F, 1.0F},
             {top_left.x, bottom_right.y, 0.0F, 1.0F}}};
  }

  void WarnUnsupportedOnce(const TimelineEvent& event, std::string_view reason) {
    const std::string key = event.event_id + "|" + std::string(reason);
    if (!warned_events_.insert(key).second) return;
    std::cerr << "[mmd:vulkan] event '" << event.event_id << "' (" << ToString(event.type)
              << ") was not rendered: " << reason << '\n';
  }

  [[nodiscard]] static std::uint32_t CheckedDrawIndex(std::size_t value,
                                                       std::string_view description) {
    if (value > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
      throw std::length_error(std::string(description) + " exceeds the 32-bit draw limit");
    }
    return static_cast<std::uint32_t>(value);
  }

  static void AppendOverlayMesh(vulkan::OverlayMesh& target,
                                const vulkan::OverlayMesh& source) {
    constexpr std::size_t maximum =
        static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max());
    if (source.vertices.empty() != source.indices.empty()) {
      throw std::logic_error("annotation overlay mesh has incomplete geometry");
    }
    if (source.vertices.size() > maximum || source.indices.size() > maximum ||
        target.vertices.size() > maximum - source.vertices.size() ||
        target.indices.size() > maximum - source.indices.size()) {
      throw std::length_error("combined annotation overlay exceeds the 32-bit draw limit");
    }
    const std::uint32_t vertex_base = static_cast<std::uint32_t>(target.vertices.size());
    for (const std::uint32_t index : source.indices) {
      if (index >= source.vertices.size() ||
          index > std::numeric_limits<std::uint32_t>::max() - vertex_base) {
        throw std::logic_error("annotation overlay mesh contains an invalid vertex index");
      }
    }
    target.vertices.insert(target.vertices.end(), source.vertices.begin(),
                           source.vertices.end());
    for (const std::uint32_t index : source.indices) {
      target.indices.push_back(vertex_base + index);
    }
  }

  static void AppendTextMesh(vulkan::TextMesh& target,
                             const vulkan::TextMesh& source) {
    constexpr std::size_t maximum =
        static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max());
    if (source.vertices.empty() != source.indices.empty()) {
      throw std::logic_error("annotation text mesh has incomplete geometry");
    }
    if (source.vertices.size() > maximum || source.indices.size() > maximum ||
        target.vertices.size() > maximum - source.vertices.size() ||
        target.indices.size() > maximum - source.indices.size()) {
      throw std::length_error("combined annotation text exceeds the 32-bit draw limit");
    }
    const std::uint32_t vertex_base = static_cast<std::uint32_t>(target.vertices.size());
    for (const std::uint32_t index : source.indices) {
      if (index >= source.vertices.size() ||
          index > std::numeric_limits<std::uint32_t>::max() - vertex_base) {
        throw std::logic_error("annotation text mesh contains an invalid vertex index");
      }
    }
    target.vertices.insert(target.vertices.end(), source.vertices.begin(),
                           source.vertices.end());
    for (const std::uint32_t index : source.indices) {
      target.indices.push_back(vertex_base + index);
    }
  }

  void WarnTextUnavailableOnce() {
    if (warned_text_unavailable_) return;
    warned_text_unavailable_ = true;
    std::cerr << "[mmd:vulkan] annotation labels were requested, but Vulkan text "
                 "support was not compiled\n";
  }

  [[nodiscard]] AnnotationScene BuildAnnotationScene(const RenderModel& model,
                                                      int video_width,
                                                      int video_height) {
    AnnotationScene scene;
    const int framebuffer_width = static_cast<int>(swapchain_extent_.width);
    const int framebuffer_height = static_cast<int>(swapchain_extent_.height);
#if MMD_ENABLE_VULKAN_TEXT
    const vulkan::ViewportRect video_viewport = vulkan::AspectFitViewport(
        video_width, video_height, framebuffer_width, framebuffer_height);
#endif

    // The scheduler supplies highest priority first. Draw whole event batches
    // in reverse so every representation of a higher-priority event wins blending.
    for (auto iterator = model.visual_events.rbegin(); iterator != model.visual_events.rend();
         ++iterator) {
      const TimelineEvent* event = *iterator;
      if (event == nullptr) continue;
      if (event->type != InputType::Annotation) {
        switch (event->type) {
          case InputType::Text:
            WarnUnsupportedOnce(*event, "visual text composition is not implemented");
            break;
          case InputType::Image:
            WarnUnsupportedOnce(*event,
                                "auxiliary image decoding/composition is not implemented");
            break;
          case InputType::PromptVideo:
            WarnUnsupportedOnce(*event,
                                "prompt-video decoding/composition is not implemented");
            break;
          case InputType::PrimaryVideo:
            WarnUnsupportedOnce(
                *event, "PRIMARY_VIDEO must be supplied through RenderModel::primary_frame");
            break;
          case InputType::Audio:
            WarnUnsupportedOnce(*event, "audio is not a visual Vulkan modality");
            break;
          case InputType::Annotation:
            break;
        }
        continue;
      }

      const AnnotationPayload& annotation = std::get<AnnotationPayload>(event->payload);
      constexpr bool label_renderer_available = MMD_ENABLE_VULKAN_TEXT != 0;
      const vulkan::AnnotationDisplaySelection selection =
          vulkan::SelectAnnotationRepresentations(
              annotation.label, model.annotation_label_filters,
              model.show_annotation_geometry, model.show_annotation_labels,
              label_renderer_available);
      if (!selection.filter_matched) continue;
      if (!model.show_annotation_geometry && !model.show_annotation_labels) continue;
      if (annotation.primitive == AnnotationPrimitive::Mask) {
        WarnUnsupportedOnce(*event,
                            "mask rendering requires decoded mask pixels, which are not provided");
        continue;
      }
      if (annotation.coordinate_space == CoordinateSpace::ViewSpace) {
        WarnUnsupportedOnce(*event,
                            "view_space rendering requires a view/projection transform");
        continue;
      }
      if (annotation.coordinate_space == CoordinateSpace::World) {
        WarnUnsupportedOnce(*event,
                            "world rendering requires tracking and a world/view transform");
        continue;
      }

#if !MMD_ENABLE_VULKAN_TEXT
      if (model.show_annotation_labels) WarnTextUnavailableOnce();
#endif
      if (!selection.geometry && !selection.label) continue;

      vulkan::OverlayMesh event_overlay;
      vulkan::TextMesh event_text;
      try {
        if (selection.geometry) {
          const vulkan::OverlayMesh geometry = vulkan::BuildAnnotationMesh(
              annotation, video_width, video_height, framebuffer_width,
              framebuffer_height);
          if (geometry.vertices.empty() || geometry.indices.empty()) {
            throw std::invalid_argument("supported geometry generated no triangles");
          }
          AppendOverlayMesh(event_overlay, geometry);
        }
#if MMD_ENABLE_VULKAN_TEXT
        if (selection.label) {
          if (!glyph_atlas_) {
            throw std::logic_error("cached annotation glyph atlas is unavailable");
          }
          const vulkan::ViewportRect annotation_bounds =
              vulkan::AnnotationViewportBounds(annotation, video_width, video_height,
                                               framebuffer_width, framebuffer_height);
          const vulkan::TextExtent extent = glyph_atlas_->Measure(annotation.label);
          const vulkan::LabelLayout layout = vulkan::LayoutAnnotationLabel(
              video_viewport, annotation_bounds, extent.width, extent.line_height,
              extent.ascender);
          const vulkan::OverlayMesh background = vulkan::BuildSolidRectMesh(
              layout.background, framebuffer_width, framebuffer_height,
              {0.015F, 0.02F, 0.025F, 0.78F});
          AppendOverlayMesh(event_overlay, background);
          event_text = glyph_atlas_->BuildMesh(
              annotation.label, layout.baseline_origin, layout.clip, framebuffer_width,
              framebuffer_height, {1.0F, 1.0F, 1.0F, 0.98F});
        }
#endif
      } catch (const std::invalid_argument& error) {
        const std::string reason = std::string("invalid annotation geometry: ") + error.what();
        WarnUnsupportedOnce(*event, reason);
        continue;
      }

      const std::uint32_t overlay_first =
          CheckedDrawIndex(scene.overlay.indices.size(), "annotation overlay index offset");
      const std::uint32_t text_first =
          CheckedDrawIndex(scene.text.indices.size(), "annotation text index offset");
      AppendOverlayMesh(scene.overlay, event_overlay);
      AppendTextMesh(scene.text, event_text);
      const std::uint32_t overlay_end =
          CheckedDrawIndex(scene.overlay.indices.size(), "annotation overlay index count");
      const std::uint32_t text_end =
          CheckedDrawIndex(scene.text.indices.size(), "annotation text index count");
      const AnnotationDrawBatch batch{overlay_first, overlay_end - overlay_first,
                                      text_first, text_end - text_first};
      if (batch.overlay_index_count == 0U && batch.text_index_count == 0U) continue;
      scene.batches.push_back(batch);
      scene.rendered_event_ids.push_back(event->event_id);
    }

    // World tracking yields a single projected point, not an object extent.
    // Render it explicitly as an anchor so the UI cannot imply that a
    // projection is an accurate per-frame bounding box.
    for (auto iterator = model.tracked_anchors.rbegin();
         iterator != model.tracked_anchors.rend(); ++iterator) {
      const TrackedAnchorRender& tracked = *iterator;
      const vulkan::AnnotationDisplaySelection selection =
          vulkan::SelectAnnotationRepresentations(
              tracked.label, model.annotation_label_filters,
              model.show_annotation_geometry, model.show_annotation_labels,
              MMD_ENABLE_VULKAN_TEXT != 0);
      if (!selection.filter_matched || (!selection.geometry && !selection.label)) continue;

#if !MMD_ENABLE_VULKAN_TEXT
      if (model.show_annotation_labels) WarnTextUnavailableOnce();
#endif
      AnnotationPayload annotation;
      annotation.primitive = AnnotationPrimitive::Anchor;
      annotation.coordinate_space = CoordinateSpace::VideoUv;
      annotation.geometry = {tracked.video_u, tracked.video_v};
      annotation.label = TrackedAnchorDisplayLabel(tracked);

      vulkan::OverlayMesh anchor_overlay;
      vulkan::TextMesh anchor_text;
      try {
        if (selection.geometry) {
          const vulkan::AnnotationStyle anchor_style =
              vulkan::ProjectedAnchorStyle(
                  tracked.projection_inside_active_bbox);
          AppendOverlayMesh(anchor_overlay, vulkan::BuildAnnotationMesh(
              annotation, video_width, video_height, framebuffer_width,
              framebuffer_height, anchor_style));
        }
#if MMD_ENABLE_VULKAN_TEXT
        if (selection.label) {
          if (!glyph_atlas_) {
            throw std::logic_error("cached annotation glyph atlas is unavailable");
          }
          const vulkan::ViewportRect anchor_bounds =
              vulkan::AnnotationViewportBounds(annotation, video_width, video_height,
                                               framebuffer_width, framebuffer_height);
          const vulkan::TextExtent extent = glyph_atlas_->Measure(annotation.label);
          const vulkan::LabelLayout layout = vulkan::LayoutAnnotationLabel(
              video_viewport, anchor_bounds, extent.width, extent.line_height,
              extent.ascender);
          AppendOverlayMesh(anchor_overlay, vulkan::BuildSolidRectMesh(
              layout.background, framebuffer_width, framebuffer_height,
              {0.015F, 0.02F, 0.025F, 0.78F}));
          anchor_text = glyph_atlas_->BuildMesh(
              annotation.label, layout.baseline_origin, layout.clip,
              framebuffer_width, framebuffer_height,
              {1.0F, 1.0F, 1.0F, 0.98F});
        }
#endif
      } catch (const std::invalid_argument& error) {
        std::cerr << "[mmd:vulkan] skipped invalid projected tracking anchor "
                  << tracked.track_id << ": " << error.what() << '\n';
        continue;
      }

      const std::uint32_t overlay_first =
          CheckedDrawIndex(scene.overlay.indices.size(), "tracking anchor overlay offset");
      const std::uint32_t text_first =
          CheckedDrawIndex(scene.text.indices.size(), "tracking anchor text offset");
      AppendOverlayMesh(scene.overlay, anchor_overlay);
      AppendTextMesh(scene.text, anchor_text);
      const AnnotationDrawBatch batch{
          overlay_first,
          CheckedDrawIndex(scene.overlay.indices.size(), "tracking anchor overlay count") -
              overlay_first,
          text_first,
          CheckedDrawIndex(scene.text.indices.size(), "tracking anchor text count") - text_first};
      if (batch.overlay_index_count == 0U && batch.text_index_count == 0U) continue;
      scene.batches.push_back(batch);
      scene.rendered_event_ids.push_back("tracking:" + tracked.track_id);
      if (tracked.projection_inside_active_bbox == true) {
        ++scene.tracked_anchors_inside_bbox;
      } else if (tracked.projection_inside_active_bbox == false) {
        ++scene.tracked_anchors_outside_bbox;
      }
    }
    return scene;
  }

  void RecordCommands(const FrameResources& frame, std::uint32_t image_index,
                      const VideoFrame& video_frame,
                      const AnnotationScene& annotation_scene) {
    VkCommandBufferBeginInfo begin_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CheckVk(vkBeginCommandBuffer(frame.command_buffer, &begin_info), "vkBeginCommandBuffer");

    // Both frame slots share the video image, and every upload is submitted to
    // graphics_queue_. For an existing image, this barrier's first scope
    // includes fragment reads in earlier submissions on that queue, so the
    // next transfer cannot overwrite pixels while the prior frame samples them.
    VkImageMemoryBarrier to_transfer{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_transfer.oldLayout = video_layout_;
    to_transfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_transfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_transfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_transfer.image = video_image_;
    to_transfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    to_transfer.subresourceRange.levelCount = 1U;
    to_transfer.subresourceRange.layerCount = 1U;
    VkPipelineStageFlags source_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    if (video_layout_ == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
      to_transfer.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
      source_stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    } else if (video_layout_ != VK_IMAGE_LAYOUT_UNDEFINED) {
      throw std::logic_error("video texture has an unsupported previous image layout");
    }
    to_transfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(frame.command_buffer, source_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0U,
                         0U, nullptr, 0U, nullptr, 1U, &to_transfer);

    VkBufferImageCopy copy{};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1U;
    copy.imageExtent = {static_cast<std::uint32_t>(video_frame.width),
                        static_cast<std::uint32_t>(video_frame.height), 1U};
    vkCmdCopyBufferToImage(frame.command_buffer, frame.staging.buffer, video_image_,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1U, &copy);

    VkImageMemoryBarrier to_shader{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_shader.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_shader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    to_shader.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_shader.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    to_shader.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_shader.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_shader.image = video_image_;
    to_shader.subresourceRange = to_transfer.subresourceRange;
    vkCmdPipelineBarrier(frame.command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0U, 0U, nullptr, 0U, nullptr,
                         1U, &to_shader);

    const VkClearValue clear{{{0.015F, 0.015F, 0.02F, 1.0F}}};
    VkRenderPassBeginInfo render_pass_info{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    render_pass_info.renderPass = render_pass_;
    render_pass_info.framebuffer = swapchain_framebuffers_.at(image_index);
    render_pass_info.renderArea.extent = swapchain_extent_;
    render_pass_info.clearValueCount = 1U;
    render_pass_info.pClearValues = &clear;
    vkCmdBeginRenderPass(frame.command_buffer, &render_pass_info, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{};
    viewport.width = static_cast<float>(swapchain_extent_.width);
    viewport.height = static_cast<float>(swapchain_extent_.height);
    viewport.minDepth = 0.0F;
    viewport.maxDepth = 1.0F;
    vkCmdSetViewport(frame.command_buffer, 0U, 1U, &viewport);
    VkRect2D scissor{};
    scissor.extent = swapchain_extent_;
    vkCmdSetScissor(frame.command_buffer, 0U, 1U, &scissor);

    vkCmdBindPipeline(frame.command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, video_pipeline_);
    const VkDeviceSize offset = 0U;
    vkCmdBindVertexBuffers(frame.command_buffer, 0U, 1U, &frame.video_vertices.buffer, &offset);
    vkCmdBindIndexBuffer(frame.command_buffer, frame.video_indices.buffer, 0U,
                         VK_INDEX_TYPE_UINT32);
    vkCmdBindDescriptorSets(frame.command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            pipeline_layout_, 0U, 1U, &descriptor_sets_[current_frame_], 0U,
                            nullptr);
    vkCmdDrawIndexed(frame.command_buffer, 6U, 1U, 0U, 0, 0U);

    for (const AnnotationDrawBatch& batch : annotation_scene.batches) {
      if (batch.overlay_index_count > 0U) {
        vkCmdBindPipeline(frame.command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          overlay_pipeline_);
        vkCmdBindVertexBuffers(frame.command_buffer, 0U, 1U,
                               &frame.overlay_vertices.buffer, &offset);
        vkCmdBindIndexBuffer(frame.command_buffer, frame.overlay_indices.buffer, 0U,
                             VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(frame.command_buffer, batch.overlay_index_count, 1U,
                         batch.overlay_first_index, 0, 0U);
      }
#if MMD_ENABLE_VULKAN_TEXT
      if (batch.text_index_count > 0U) {
        vkCmdBindPipeline(frame.command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          label_pipeline_);
        vkCmdBindVertexBuffers(frame.command_buffer, 0U, 1U,
                               &frame.text_vertices.buffer, &offset);
        vkCmdBindIndexBuffer(frame.command_buffer, frame.text_indices.buffer, 0U,
                             VK_INDEX_TYPE_UINT32);
        vkCmdBindDescriptorSets(frame.command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                pipeline_layout_, 0U, 1U,
                                &descriptor_sets_[current_frame_], 0U, nullptr);
        vkCmdDrawIndexed(frame.command_buffer, batch.text_index_count, 1U,
                         batch.text_first_index, 0, 0U);
      }
#endif
    }
    vkCmdEndRenderPass(frame.command_buffer);

    if (capture_enabled_) {
      VkBufferImageCopy capture_copy{};
      capture_copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      capture_copy.imageSubresource.layerCount = 1U;
      capture_copy.imageExtent = {swapchain_extent_.width, swapchain_extent_.height, 1U};
      vkCmdCopyImageToBuffer(frame.command_buffer, swapchain_images_.at(image_index),
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             frame.readback.buffer, 1U, &capture_copy);

      VkImageMemoryBarrier to_present{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      to_present.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
      to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      to_present.image = swapchain_images_.at(image_index);
      to_present.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      to_present.subresourceRange.levelCount = 1U;
      to_present.subresourceRange.layerCount = 1U;
      vkCmdPipelineBarrier(frame.command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0U,
                           0U, nullptr, 0U, nullptr, 1U, &to_present);
    }

    CheckVk(vkEndCommandBuffer(frame.command_buffer), "vkEndCommandBuffer");
  }

  void ThrowIfValidationError(std::string_view operation) const {
    if (validation_enabled_ && validation_error_.load(std::memory_order_acquire)) {
      throw std::runtime_error(ValidationErrorMessage(operation));
    }
  }

  [[nodiscard]] std::string ValidationErrorMessage(std::string_view operation) const {
    std::string message;
    {
      std::lock_guard<std::mutex> lock(validation_message_mutex_);
      message = first_validation_error_;
    }
    std::string result = std::string(operation) +
                         " encountered a Vulkan validation-layer error; see stderr";
    if (!message.empty()) result += ": " + message;
    return result;
  }

  void RecordCleanupError(std::string_view message) noexcept {
    try {
      if (!cleanup_error_) {
        cleanup_error_.emplace(message);
      } else if (cleanup_error_->find(message) == std::string::npos) {
        cleanup_error_->append("; ");
        cleanup_error_->append(message);
      }
    } catch (...) {
      // Cleanup remains best-effort and non-throwing even under allocation failure.
    }
  }

  void MarkFrameSlotComplete(FrameResources& frame) noexcept {
    if (frame.swapchain_image_index &&
        *frame.swapchain_image_index < images_in_flight_.size() &&
        images_in_flight_[*frame.swapchain_image_index] == frame.fence) {
      images_in_flight_[*frame.swapchain_image_index] = VK_NULL_HANDLE;
    }
    frame.swapchain_image_index.reset();
    frame.in_flight = false;
  }

  void MarkAllFrameSlotsComplete() noexcept {
    for (FrameResources& frame : frames_) MarkFrameSlotComplete(frame);
  }

  void WaitForFrameSlot(FrameResources& frame, std::string_view operation) {
    if (!frame.in_flight) return;
    CheckVk(vkWaitForFences(device_, 1U, &frame.fence, VK_TRUE, UINT64_MAX), operation);
    MarkFrameSlotComplete(frame);
  }

  void WaitForFenceAndReleaseOwner(VkFence fence, std::string_view operation) {
    if (fence == VK_NULL_HANDLE) return;
    CheckVk(vkWaitForFences(device_, 1U, &fence, VK_TRUE, UINT64_MAX), operation);
    for (FrameResources& frame : frames_) {
      if (frame.fence == fence) {
        MarkFrameSlotComplete(frame);
        return;
      }
    }
    throw std::logic_error("swapchain image references an unknown frame fence");
  }

  bool initialized_{false};
  bool cleanup_complete_{false};
  std::optional<std::string> cleanup_error_;
  bool glfw_initialized_{false};
  GLFWwindow* window_{};
  bool framebuffer_resized_{false};
  std::string current_window_title_{kWindowTitle};
  std::vector<ReplayControlEvent> pending_controls_;

  bool capture_enabled_{false};
  std::filesystem::path capture_directory_;
  std::uint64_t capture_sequence_{};

  VkInstance instance_{VK_NULL_HANDLE};
  VkDebugUtilsMessengerEXT debug_messenger_{VK_NULL_HANDLE};
  VkSurfaceKHR surface_{VK_NULL_HANDLE};
  bool validation_enabled_{false};
  std::atomic_bool validation_error_{false};
  mutable std::mutex validation_message_mutex_;
  std::string first_validation_error_;

  VkPhysicalDevice physical_device_{VK_NULL_HANDLE};
  VkPhysicalDeviceProperties physical_device_properties_{};
  QueueFamilies queue_families_;
  VkDevice device_{VK_NULL_HANDLE};
  VkQueue graphics_queue_{VK_NULL_HANDLE};
  VkQueue present_queue_{VK_NULL_HANDLE};
  VkCommandPool command_pool_{VK_NULL_HANDLE};

  VkDescriptorSetLayout descriptor_set_layout_{VK_NULL_HANDLE};
  VkDescriptorPool descriptor_pool_{VK_NULL_HANDLE};
  std::array<VkDescriptorSet, kFramesInFlight> descriptor_sets_{};
  VkPipelineLayout pipeline_layout_{VK_NULL_HANDLE};
  VkSampler sampler_{VK_NULL_HANDLE};

  VkSwapchainKHR swapchain_{VK_NULL_HANDLE};
  VkFormat swapchain_format_{VK_FORMAT_UNDEFINED};
  VkExtent2D swapchain_extent_{};
  std::vector<VkImage> swapchain_images_;
  std::vector<VkImageView> swapchain_image_views_;
  VkRenderPass render_pass_{VK_NULL_HANDLE};
  VkPipeline video_pipeline_{VK_NULL_HANDLE};
  VkPipeline overlay_pipeline_{VK_NULL_HANDLE};
  VkPipeline label_pipeline_{VK_NULL_HANDLE};
  std::vector<VkFramebuffer> swapchain_framebuffers_;
  std::vector<VkSemaphore> render_finished_;
  std::vector<VkFence> images_in_flight_;

  VkImage video_image_{VK_NULL_HANDLE};
  VkDeviceMemory video_image_memory_{VK_NULL_HANDLE};
  VkImageView video_image_view_{VK_NULL_HANDLE};
  VkFormat video_image_format_{VK_FORMAT_UNDEFINED};
  VkImageLayout video_layout_{VK_IMAGE_LAYOUT_UNDEFINED};
  int video_width_{};
  int video_height_{};

  std::optional<vulkan::CachedAsciiGlyphAtlas> glyph_atlas_;
  BufferResource glyph_atlas_staging_;
  VkImage glyph_atlas_image_{VK_NULL_HANDLE};
  VkDeviceMemory glyph_atlas_image_memory_{VK_NULL_HANDLE};
  VkImageView glyph_atlas_image_view_{VK_NULL_HANDLE};

  std::array<FrameResources, kFramesInFlight> frames_{};
  std::size_t current_frame_{};
  std::unordered_set<std::string> warned_events_;
  bool warned_text_unavailable_{false};
};

#else

namespace mmd {
class VulkanRendererBackend::Impl {};
#endif

bool VulkanRendererBackend::IsCompiled() noexcept {
#if MMD_ENABLE_VULKAN
  return true;
#else
  return false;
#endif
}

VulkanRendererBackend::VulkanRendererBackend() = default;
VulkanRendererBackend::~VulkanRendererBackend() { Shutdown(); }
VulkanRendererBackend::VulkanRendererBackend(VulkanRendererBackend&&) noexcept = default;
VulkanRendererBackend& VulkanRendererBackend::operator=(VulkanRendererBackend&&) noexcept = default;

bool VulkanRendererBackend::Initialize(const Episode& episode) {
  Shutdown();
#if !MMD_ENABLE_VULKAN
  (void)episode;
  last_error_ =
      "Vulkan support was not compiled; configure with -DENABLE_VULKAN=ON and install Vulkan/GLFW";
  return false;
#else
  try {
    impl_ = std::make_unique<Impl>();
    impl_->Initialize(episode);
    last_error_.clear();
    return true;
  } catch (const std::exception& error) {
    last_error_ = error.what();
    if (impl_) {
      if (const std::optional<std::string>& cleanup_error = impl_->Cleanup()) {
        last_error_ += "; cleanup: " + *cleanup_error;
      }
    }
    impl_.reset();
    std::cerr << "[mmd:vulkan] initialization failed: " << last_error_ << '\n';
    return false;
  }
#endif
}

RenderResult VulkanRendererBackend::Present(const RenderModel& model) {
#if !MMD_ENABLE_VULKAN
  (void)model;
  throw std::logic_error(
      "Vulkan support was not compiled; configure with -DENABLE_VULKAN=ON");
#else
  if (!impl_) throw std::logic_error("Vulkan renderer is not initialized");
  return impl_->Present(model);
#endif
}

std::vector<ReplayControlEvent> VulkanRendererBackend::PollControls() {
#if MMD_ENABLE_VULKAN
  return impl_ != nullptr ? impl_->PollControls() : std::vector<ReplayControlEvent>{};
#else
  return {};
#endif
}

void VulkanRendererBackend::Shutdown() noexcept {
#if MMD_ENABLE_VULKAN
  if (impl_) {
    if (const std::optional<std::string>& cleanup_error = impl_->Cleanup()) {
      try {
        last_error_ = *cleanup_error;
      } catch (...) {
        // Shutdown is deliberately non-throwing. The same diagnostic has
        // already been written to stderr by Impl::Cleanup().
      }
    }
  }
#endif
  impl_.reset();
}

bool VulkanRendererBackend::ShouldClose() {
#if MMD_ENABLE_VULKAN
  return impl_ != nullptr && impl_->ShouldClose();
#else
  return false;
#endif
}

}  // namespace mmd
