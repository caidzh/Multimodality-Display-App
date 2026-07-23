#pragma once

#include "mmd/backends.hpp"

#include <memory>
#include <string>

namespace mmd {

class VulkanRendererBackend final : public IRendererBackend {
 public:
  VulkanRendererBackend();
  ~VulkanRendererBackend() override;

  VulkanRendererBackend(const VulkanRendererBackend&) = delete;
  VulkanRendererBackend& operator=(const VulkanRendererBackend&) = delete;
  VulkanRendererBackend(VulkanRendererBackend&&) noexcept;
  VulkanRendererBackend& operator=(VulkanRendererBackend&&) noexcept;

  [[nodiscard]] static bool IsCompiled() noexcept;
  bool Initialize(const Episode& episode) override;
  RenderResult Present(const RenderModel& model) override;
  std::vector<ReplayControlEvent> PollControls() override;
  // Explicit shutdown is non-throwing. If cleanup observes a Vulkan failure or
  // validation-layer error, LastError() remains non-empty after this call.
  void Shutdown() noexcept override;
  [[nodiscard]] bool ShouldClose() override;
  [[nodiscard]] std::string Name() const override { return "vulkan"; }
  [[nodiscard]] const std::string& LastError() const noexcept { return last_error_; }

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  std::string last_error_;
};

}  // namespace mmd
