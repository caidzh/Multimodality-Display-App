cmake_minimum_required(VERSION 3.20)

project(multimodality_display_app LANGUAGES CXX)

# Keep the default configure path usable in WSL2 and headless CPU-only CI.
option(ENABLE_OPENXR "Build the optional Khronos OpenXR headless lifecycle probe" OFF)
option(ENABLE_VULKAN "Build the optional desktop Vulkan renderer" OFF)
option(ENABLE_FFMPEG_DECODER "Build the optional in-process FFmpeg video decoder" OFF)
option(ENABLE_VULKAN_TEXT "Build FreeType-backed Vulkan annotation labels" OFF)

include(CTest)
add_subdirectory(app)
