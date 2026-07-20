#include "mmd/openxr_backend.hpp"

#if MMD_ENABLE_OPENXR
#include <openxr/openxr.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#endif

namespace mmd {

bool OpenXrBackend::IsCompiled() {
#if MMD_ENABLE_OPENXR
  return true;
#else
  return false;
#endif
}

OpenXrProbeResult OpenXrBackend::RunLifecycleProbe() const {
#if !MMD_ENABLE_OPENXR
  return {false, 0U, "OpenXR support was not compiled (configure with ENABLE_OPENXR=ON and install the Khronos loader)"};
#else
  XrInstance instance = XR_NULL_HANDLE;
  XrSession session = XR_NULL_HANDLE;
  XrSpace space = XR_NULL_HANDLE;
  bool frame_begun = false;
  bool session_running = false;
  XrTime frame_display_time = 0;
  XrEnvironmentBlendMode blend_mode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;

  auto result_error = [](const char* operation, XrResult code) {
    return std::string(operation) + " failed (XrResult " +
           std::to_string(static_cast<std::int32_t>(code)) + ")";
  };
  auto append_error = [](std::string& target, std::string message) {
    if (!target.empty()) target += "; ";
    target += std::move(message);
  };

  // Cleanup is best-effort on a failing path, but every result is retained in
  // the diagnostic. The success path ends the frame/session before reaching it.
  auto cleanup = [&]() {
    std::string errors;
    if (frame_begun && session != XR_NULL_HANDLE) {
      XrFrameEndInfo frame_end{XR_TYPE_FRAME_END_INFO};
      frame_end.displayTime = frame_display_time;
      frame_end.environmentBlendMode = blend_mode;
      frame_end.layerCount = 0;
      const XrResult end_frame_result = xrEndFrame(session, &frame_end);
      if (end_frame_result != XR_SUCCESS) {
        append_error(errors, result_error("xrEndFrame during cleanup", end_frame_result));
      }
      frame_begun = false;
    }
    if (space != XR_NULL_HANDLE) {
      const XrResult destroy_result = xrDestroySpace(space);
      if (XR_FAILED(destroy_result)) append_error(errors, result_error("xrDestroySpace", destroy_result));
      space = XR_NULL_HANDLE;
    }
    if (session != XR_NULL_HANDLE) {
      const XrResult destroy_result = xrDestroySession(session);
      if (XR_FAILED(destroy_result)) append_error(errors, result_error("xrDestroySession", destroy_result));
      session = XR_NULL_HANDLE;
      session_running = false;
    }
    if (instance != XR_NULL_HANDLE) {
      const XrResult destroy_result = xrDestroyInstance(instance);
      if (XR_FAILED(destroy_result)) append_error(errors, result_error("xrDestroyInstance", destroy_result));
      instance = XR_NULL_HANDLE;
    }
    return errors;
  };
  auto fail = [&](std::string message) {
    const std::string cleanup_errors = cleanup();
    if (!cleanup_errors.empty()) append_error(message, "cleanup: " + cleanup_errors);
    return OpenXrProbeResult{false, 0U, std::move(message)};
  };

  std::uint32_t extension_count = 0;
  XrResult xr_result = xrEnumerateInstanceExtensionProperties(nullptr, 0, &extension_count, nullptr);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrEnumerateInstanceExtensionProperties(count)", xr_result));
  std::vector<XrExtensionProperties> extensions(extension_count);
  for (auto& extension : extensions) extension = XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES};
  xr_result = xrEnumerateInstanceExtensionProperties(
      nullptr, extension_count, &extension_count, extensions.empty() ? nullptr : extensions.data());
  if (xr_result != XR_SUCCESS) return fail(result_error("xrEnumerateInstanceExtensionProperties(values)", xr_result));
  extensions.resize(extension_count);

  constexpr const char* headless_extension = "XR_MND_headless";
  const bool has_headless = std::any_of(extensions.begin(), extensions.end(), [&](const auto& extension) {
    return std::strcmp(extension.extensionName, headless_extension) == 0;
  });
  if (!has_headless) {
    return fail("runtime does not expose XR_MND_headless; a GPU graphics binding is not implemented in this CPU build");
  }

  XrInstanceCreateInfo instance_info{XR_TYPE_INSTANCE_CREATE_INFO};
  std::strncpy(instance_info.applicationInfo.applicationName, "MultimodalityDisplayApp",
               XR_MAX_APPLICATION_NAME_SIZE - 1U);
  instance_info.applicationInfo.applicationVersion = 1;
  std::strncpy(instance_info.applicationInfo.engineName, "mmd_cpu_core", XR_MAX_ENGINE_NAME_SIZE - 1U);
  instance_info.applicationInfo.engineVersion = 1;
  instance_info.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
  instance_info.enabledExtensionCount = 1;
  instance_info.enabledExtensionNames = &headless_extension;
  xr_result = xrCreateInstance(&instance_info, &instance);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrCreateInstance", xr_result));

  XrSystemGetInfo system_info{XR_TYPE_SYSTEM_GET_INFO};
  system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  XrSystemId system_id = XR_NULL_SYSTEM_ID;
  xr_result = xrGetSystem(instance, &system_info, &system_id);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrGetSystem", xr_result));

  XrSessionCreateInfo session_info{XR_TYPE_SESSION_CREATE_INFO};
  session_info.systemId = system_id;
  xr_result = xrCreateSession(instance, &session_info, &session);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrCreateSession", xr_result));

  XrReferenceSpaceCreateInfo space_info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  space_info.poseInReferenceSpace.orientation.w = 1.0F;
  xr_result = xrCreateReferenceSpace(session, &space_info, &space);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrCreateReferenceSpace", xr_result));

  std::uint32_t view_config_count = 0;
  xr_result = xrEnumerateViewConfigurationViews(
      instance, system_id, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &view_config_count, nullptr);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrEnumerateViewConfigurationViews(count)", xr_result));
  if (view_config_count == 0) return fail("PRIMARY_STEREO exposes no view configurations");
  std::vector<XrViewConfigurationView> view_configs(view_config_count);
  for (auto& view : view_configs) view = XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW};
  xr_result = xrEnumerateViewConfigurationViews(instance, system_id, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                view_config_count, &view_config_count, view_configs.data());
  if (xr_result != XR_SUCCESS) return fail(result_error("xrEnumerateViewConfigurationViews(values)", xr_result));
  if (view_config_count == 0) return fail("PRIMARY_STEREO view configuration became empty");
  view_configs.resize(view_config_count);

  std::uint32_t blend_mode_count = 0;
  xr_result = xrEnumerateEnvironmentBlendModes(instance, system_id, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                               0, &blend_mode_count, nullptr);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrEnumerateEnvironmentBlendModes(count)", xr_result));
  if (blend_mode_count == 0) return fail("PRIMARY_STEREO exposes no environment blend modes");
  std::vector<XrEnvironmentBlendMode> blend_modes(blend_mode_count);
  xr_result = xrEnumerateEnvironmentBlendModes(instance, system_id, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                               blend_mode_count, &blend_mode_count, blend_modes.data());
  if (xr_result != XR_SUCCESS) return fail(result_error("xrEnumerateEnvironmentBlendModes(values)", xr_result));
  if (blend_mode_count == 0) return fail("PRIMARY_STEREO blend-mode list became empty");
  blend_modes.resize(blend_mode_count);
  const auto opaque = std::find(blend_modes.begin(), blend_modes.end(), XR_ENVIRONMENT_BLEND_MODE_OPAQUE);
  blend_mode = opaque != blend_modes.end() ? *opaque : blend_modes.front();

  XrSessionState session_state = XR_SESSION_STATE_UNKNOWN;
  for (int attempt = 0; attempt < 100 && !session_running; ++attempt) {
    while (true) {
      XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
      xr_result = xrPollEvent(instance, &event);
      if (xr_result == XR_EVENT_UNAVAILABLE) break;
      if (xr_result != XR_SUCCESS) return fail(result_error("xrPollEvent while waiting for READY", xr_result));
      if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
        return fail("OpenXR instance loss was reported while waiting for READY");
      }
      if (event.type != XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) continue;
      const auto* changed = reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
      if (changed->session != session) continue;
      session_state = changed->state;
      if (session_state == XR_SESSION_STATE_LOSS_PENDING || session_state == XR_SESSION_STATE_EXITING) {
        return fail("OpenXR session became unavailable before READY");
      }
      if (session_state == XR_SESSION_STATE_READY) {
        XrSessionBeginInfo begin_info{XR_TYPE_SESSION_BEGIN_INFO};
        begin_info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        xr_result = xrBeginSession(session, &begin_info);
        if (xr_result != XR_SUCCESS) return fail(result_error("xrBeginSession", xr_result));
        session_running = true;
      }
    }
    if (!session_running) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!session_running) return fail("OpenXR session did not reach READY within the lifecycle-probe timeout");

  XrFrameWaitInfo wait_info{XR_TYPE_FRAME_WAIT_INFO};
  XrFrameState frame_state{XR_TYPE_FRAME_STATE};
  xr_result = xrWaitFrame(session, &wait_info, &frame_state);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrWaitFrame", xr_result));
  frame_display_time = frame_state.predictedDisplayTime;
  XrFrameBeginInfo frame_begin{XR_TYPE_FRAME_BEGIN_INFO};
  xr_result = xrBeginFrame(session, &frame_begin);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrBeginFrame", xr_result));
  frame_begun = true;

  std::vector<XrView> views(view_config_count);
  for (auto& view : views) view = XrView{XR_TYPE_VIEW};
  XrViewLocateInfo locate_info{XR_TYPE_VIEW_LOCATE_INFO};
  locate_info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
  locate_info.displayTime = frame_state.predictedDisplayTime;
  locate_info.space = space;
  XrViewState view_state{XR_TYPE_VIEW_STATE};
  std::uint32_t located_count = 0;
  xr_result = xrLocateViews(session, &locate_info, &view_state, view_config_count, &located_count, views.data());
  if (xr_result != XR_SUCCESS) return fail(result_error("xrLocateViews", xr_result));
  if (located_count == 0) return fail("xrLocateViews returned no PRIMARY_STEREO views");

  // XR_MND_headless requires an empty format list. Creating or manipulating a
  // swapchain without a graphics binding would be invalid, so verify that
  // contract rather than fabricating a graphics-specific image type.
  std::uint32_t format_count = 0;
  xr_result = xrEnumerateSwapchainFormats(session, 0, &format_count, nullptr);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrEnumerateSwapchainFormats(count)", xr_result));
  if (format_count != 0) {
    return fail("XR_MND_headless runtime exposed swapchain formats; refusing graphics operations without a graphics binding");
  }

  XrFrameEndInfo frame_end{XR_TYPE_FRAME_END_INFO};
  frame_end.displayTime = frame_state.predictedDisplayTime;
  frame_end.environmentBlendMode = blend_mode;
  frame_end.layerCount = 0;
  xr_result = xrEndFrame(session, &frame_end);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrEndFrame", xr_result));
  frame_begun = false;

  xr_result = xrRequestExitSession(session);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrRequestExitSession", xr_result));

  bool reached_stopping = false;
  for (int attempt = 0; attempt < 100 && !reached_stopping; ++attempt) {
    while (true) {
      XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
      xr_result = xrPollEvent(instance, &event);
      if (xr_result == XR_EVENT_UNAVAILABLE) break;
      if (xr_result != XR_SUCCESS) return fail(result_error("xrPollEvent while waiting for STOPPING", xr_result));
      if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
        return fail("OpenXR instance loss was reported while waiting for STOPPING");
      }
      if (event.type != XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) continue;
      const auto* changed = reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
      if (changed->session != session) continue;
      session_state = changed->state;
      if (session_state == XR_SESSION_STATE_STOPPING) {
        reached_stopping = true;
        break;
      }
      if (session_state == XR_SESSION_STATE_LOSS_PENDING || session_state == XR_SESSION_STATE_EXITING) {
        return fail("OpenXR session became unavailable before STOPPING");
      }
    }
    if (!reached_stopping) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!reached_stopping) return fail("OpenXR session did not reach STOPPING within the lifecycle-probe timeout");

  xr_result = xrEndSession(session);
  if (xr_result != XR_SUCCESS) return fail(result_error("xrEndSession", xr_result));
  session_running = false;

  const std::string cleanup_errors = cleanup();
  if (!cleanup_errors.empty()) {
    return {false, 0U, "OpenXR lifecycle completed, but cleanup failed: " + cleanup_errors};
  }
  std::string message = "OpenXR headless lifecycle completed with graceful session shutdown; no Vulkan video composition was performed";
  return {true, 1U, std::move(message)};
#endif
}

}  // namespace mmd
