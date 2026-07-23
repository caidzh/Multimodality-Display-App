#pragma once

#include <cstdint>
#include <span>

namespace mmd::vulkan::embedded_shaders {

// The returned words are linked into Vulkan-enabled binaries. They remain
// valid for the lifetime of the process and can be passed directly to
// VkShaderModuleCreateInfo::pCode; use span::size_bytes() for codeSize.
[[nodiscard]] std::span<const std::uint32_t> VideoVertexSpirv() noexcept;
[[nodiscard]] std::span<const std::uint32_t> VideoFragmentSpirv() noexcept;
[[nodiscard]] std::span<const std::uint32_t> OverlayVertexSpirv() noexcept;
[[nodiscard]] std::span<const std::uint32_t> OverlayFragmentSpirv() noexcept;
[[nodiscard]] std::span<const std::uint32_t> LabelVertexSpirv() noexcept;
[[nodiscard]] std::span<const std::uint32_t> LabelFragmentSpirv() noexcept;

}  // namespace mmd::vulkan::embedded_shaders
