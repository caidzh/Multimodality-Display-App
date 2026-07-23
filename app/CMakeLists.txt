cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(multimodality_display_app LANGUAGES CXX)
  include(CTest)
endif()

option(ENABLE_OPENXR "Build the optional Khronos OpenXR headless lifecycle probe" OFF)
option(ENABLE_VULKAN "Build the optional desktop Vulkan renderer" OFF)
option(ENABLE_FFMPEG_DECODER "Build the optional in-process FFmpeg video decoder" OFF)
option(ENABLE_VULKAN_TEXT "Build FreeType-backed Vulkan annotation labels" OFF)

find_package(Threads REQUIRED)

set(MMD_FFMPEG_TARGET "")
if(ENABLE_FFMPEG_DECODER)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(MMD_FFMPEG QUIET IMPORTED_TARGET
      libavformat
      libavcodec
      libavutil
      libswscale
    )
  endif()
  if(TARGET PkgConfig::MMD_FFMPEG)
    set(MMD_FFMPEG_TARGET PkgConfig::MMD_FFMPEG)
  else()
    message(FATAL_ERROR
      "ENABLE_FFMPEG_DECODER=ON requires FFmpeg development packages for "
      "libavformat, libavcodec, libavutil, and libswscale discoverable through "
      "pkg-config. Install those development packages, set PKG_CONFIG_PATH to "
      "their prefix, or configure with -DENABLE_FFMPEG_DECODER=OFF.")
  endif()
endif()

set(MMD_FREETYPE_TARGET "")
if(ENABLE_VULKAN_TEXT)
  if(NOT ENABLE_VULKAN)
    message(FATAL_ERROR
      "ENABLE_VULKAN_TEXT=ON requires ENABLE_VULKAN=ON because the current "
      "FreeType glyph atlas is rendered by the desktop Vulkan backend.")
  endif()
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(MMD_FREETYPE QUIET IMPORTED_TARGET freetype2)
  endif()
  if(TARGET PkgConfig::MMD_FREETYPE)
    set(MMD_FREETYPE_TARGET PkgConfig::MMD_FREETYPE)
  else()
    message(FATAL_ERROR
      "ENABLE_VULKAN_TEXT=ON requires the FreeType development package "
      "discoverable as freetype2 through pkg-config. Install it, set "
      "PKG_CONFIG_PATH to its prefix, or configure with "
      "-DENABLE_VULKAN_TEXT=OFF.")
  endif()
endif()

set(MMD_GLFW_TARGET "")
set(MMD_VULKAN_SHADER_OUTPUTS "")
set(MMD_VULKAN_EMBEDDED_SHADER_SOURCES "")
if(ENABLE_VULKAN)
  find_package(Vulkan QUIET)
  if(NOT Vulkan_FOUND OR NOT TARGET Vulkan::Vulkan)
    message(FATAL_ERROR
      "ENABLE_VULKAN=ON requires the Vulkan development headers and loader. "
      "Install the Vulkan loader development package or configure with "
      "-DENABLE_VULKAN=OFF.")
  endif()

  # Prefer GLFW's CMake package. The pkg-config fallback covers distributions
  # that install GLFW development files without a CMake config package.
  find_package(glfw3 3.3 QUIET CONFIG)
  if(TARGET glfw)
    set(MMD_GLFW_TARGET glfw)
  elseif(TARGET glfw3::glfw)
    set(MMD_GLFW_TARGET glfw3::glfw)
  elseif(TARGET glfw3)
    set(MMD_GLFW_TARGET glfw3)
  endif()

  if(NOT MMD_GLFW_TARGET)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(MMD_GLFW3 QUIET IMPORTED_TARGET "glfw3>=3.3")
      if(TARGET PkgConfig::MMD_GLFW3)
        set(MMD_GLFW_TARGET PkgConfig::MMD_GLFW3)
      endif()
    endif()
  endif()

  if(NOT MMD_GLFW_TARGET)
    message(FATAL_ERROR
      "ENABLE_VULKAN=ON requires GLFW 3.3 or newer. Install the GLFW "
      "development package (with either CMake config or pkg-config metadata), "
      "or configure with -DENABLE_VULKAN=OFF.")
  endif()

  # Reuse SDK-aware discoveries made by FindVulkan, while keeping stable cache
  # variables that users can set explicitly on any supported CMake version.
  if(Vulkan_GLSLC_EXECUTABLE AND NOT MMD_GLSLC_EXECUTABLE)
    set(MMD_GLSLC_EXECUTABLE "${Vulkan_GLSLC_EXECUTABLE}" CACHE FILEPATH
        "Path to shaderc's glslc compiler" FORCE)
  endif()
  if(Vulkan_GLSLANG_VALIDATOR_EXECUTABLE AND
     NOT MMD_GLSLANG_VALIDATOR_EXECUTABLE)
    set(MMD_GLSLANG_VALIDATOR_EXECUTABLE
        "${Vulkan_GLSLANG_VALIDATOR_EXECUTABLE}" CACHE FILEPATH
        "Path to the Khronos glslangValidator compiler" FORCE)
  endif()

  find_program(MMD_GLSLC_EXECUTABLE
    NAMES glslc
    DOC "Path to shaderc's glslc compiler")
  find_program(MMD_GLSLANG_VALIDATOR_EXECUTABLE
    NAMES glslangValidator
    DOC "Path to the Khronos glslangValidator compiler")

  if(MMD_GLSLC_EXECUTABLE)
    set(MMD_SHADER_COMPILER "${MMD_GLSLC_EXECUTABLE}")
    set(MMD_SHADER_COMPILER_ARGUMENTS --target-env=vulkan1.0 -O)
    set(MMD_SHADER_COMPILER_NAME glslc)
  elseif(MMD_GLSLANG_VALIDATOR_EXECUTABLE)
    set(MMD_SHADER_COMPILER "${MMD_GLSLANG_VALIDATOR_EXECUTABLE}")
    set(MMD_SHADER_COMPILER_ARGUMENTS -V --target-env vulkan1.0)
    set(MMD_SHADER_COMPILER_NAME glslangValidator)
  else()
    message(FATAL_ERROR
      "ENABLE_VULKAN=ON requires a GLSL-to-SPIR-V compiler. Install glslc "
      "or glslangValidator, or set MMD_GLSLC_EXECUTABLE or "
      "MMD_GLSLANG_VALIDATOR_EXECUTABLE to its absolute path.")
  endif()
  message(STATUS
    "Vulkan renderer dependencies: loader=${Vulkan_LIBRARY}; "
    "GLFW target=${MMD_GLFW_TARGET}; shader compiler=${MMD_SHADER_COMPILER}")

  set(MMD_VULKAN_SHADER_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
  function(mmd_compile_vulkan_shader shader_name output_variable)
    set(shader_source "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${shader_name}")
    set(shader_output "${MMD_VULKAN_SHADER_OUTPUT_DIR}/${shader_name}.spv")
    add_custom_command(
      OUTPUT "${shader_output}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory
              "${MMD_VULKAN_SHADER_OUTPUT_DIR}"
      COMMAND "${MMD_SHADER_COMPILER}" ${MMD_SHADER_COMPILER_ARGUMENTS}
              -o "${shader_output}" "${shader_source}"
      DEPENDS "${shader_source}" "${MMD_SHADER_COMPILER}"
      COMMENT "Compiling ${shader_name} with ${MMD_SHADER_COMPILER_NAME}"
      VERBATIM
    )
    set(${output_variable} "${shader_output}" PARENT_SCOPE)
  endfunction()

  mmd_compile_vulkan_shader(video.vert MMD_VIDEO_VERT_SPV)
  mmd_compile_vulkan_shader(video.frag MMD_VIDEO_FRAG_SPV)
  mmd_compile_vulkan_shader(overlay.vert MMD_OVERLAY_VERT_SPV)
  mmd_compile_vulkan_shader(overlay.frag MMD_OVERLAY_FRAG_SPV)
  set(MMD_VULKAN_SHADER_OUTPUTS
    "${MMD_VIDEO_VERT_SPV}"
    "${MMD_VIDEO_FRAG_SPV}"
    "${MMD_OVERLAY_VERT_SPV}"
    "${MMD_OVERLAY_FRAG_SPV}"
  )
  if(ENABLE_VULKAN_TEXT)
    mmd_compile_vulkan_shader(label.vert MMD_LABEL_VERT_SPV)
    mmd_compile_vulkan_shader(label.frag MMD_LABEL_FRAG_SPV)
    list(APPEND MMD_VULKAN_SHADER_OUTPUTS
      "${MMD_LABEL_VERT_SPV}"
      "${MMD_LABEL_FRAG_SPV}"
    )
  endif()

  set(MMD_SPIRV_EMBED_SCRIPT
      "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_spirv.cmake")
  set(MMD_VULKAN_GENERATED_SOURCE_DIR
      "${CMAKE_CURRENT_BINARY_DIR}/generated/vulkan_shaders")
  function(mmd_embed_vulkan_shader shader_input embed_function output_variable)
    set(embed_output
        "${MMD_VULKAN_GENERATED_SOURCE_DIR}/${embed_function}.cpp")
    add_custom_command(
      OUTPUT "${embed_output}"
      COMMAND "${CMAKE_COMMAND}"
              "-DINPUT_FILE=${shader_input}"
              "-DOUTPUT_FILE=${embed_output}"
              "-DEMBED_FUNCTION=${embed_function}"
              -P "${MMD_SPIRV_EMBED_SCRIPT}"
      DEPENDS "${shader_input}" "${MMD_SPIRV_EMBED_SCRIPT}"
      COMMENT "Embedding ${shader_input} as ${embed_function}"
      VERBATIM
    )
    set(${output_variable} "${embed_output}" PARENT_SCOPE)
  endfunction()

  mmd_embed_vulkan_shader(
    "${MMD_VIDEO_VERT_SPV}" VideoVertexSpirv MMD_VIDEO_VERT_EMBEDDED_SOURCE)
  mmd_embed_vulkan_shader(
    "${MMD_VIDEO_FRAG_SPV}" VideoFragmentSpirv MMD_VIDEO_FRAG_EMBEDDED_SOURCE)
  mmd_embed_vulkan_shader(
    "${MMD_OVERLAY_VERT_SPV}" OverlayVertexSpirv MMD_OVERLAY_VERT_EMBEDDED_SOURCE)
  mmd_embed_vulkan_shader(
    "${MMD_OVERLAY_FRAG_SPV}" OverlayFragmentSpirv MMD_OVERLAY_FRAG_EMBEDDED_SOURCE)
  set(MMD_VULKAN_EMBEDDED_SHADER_SOURCES
    "${MMD_VIDEO_VERT_EMBEDDED_SOURCE}"
    "${MMD_VIDEO_FRAG_EMBEDDED_SOURCE}"
    "${MMD_OVERLAY_VERT_EMBEDDED_SOURCE}"
    "${MMD_OVERLAY_FRAG_EMBEDDED_SOURCE}"
  )
  if(ENABLE_VULKAN_TEXT)
    mmd_embed_vulkan_shader(
      "${MMD_LABEL_VERT_SPV}" LabelVertexSpirv MMD_LABEL_VERT_EMBEDDED_SOURCE)
    mmd_embed_vulkan_shader(
      "${MMD_LABEL_FRAG_SPV}" LabelFragmentSpirv MMD_LABEL_FRAG_EMBEDDED_SOURCE)
    list(APPEND MMD_VULKAN_EMBEDDED_SHADER_SOURCES
      "${MMD_LABEL_VERT_EMBEDDED_SOURCE}"
      "${MMD_LABEL_FRAG_EMBEDDED_SOURCE}"
    )
  endif()
  add_custom_target(mmd_vulkan_shaders
    DEPENDS
      ${MMD_VULKAN_SHADER_OUTPUTS}
      ${MMD_VULKAN_EMBEDDED_SHADER_SOURCES}
  )
endif()

set(MMD_OPENXR_AVAILABLE OFF)
if(ENABLE_OPENXR)
  find_path(MMD_OPENXR_INCLUDE_DIR openxr/openxr.h)
  find_library(MMD_OPENXR_LOADER_LIBRARY NAMES openxr_loader)
  if(MMD_OPENXR_INCLUDE_DIR AND MMD_OPENXR_LOADER_LIBRARY)
    set(MMD_OPENXR_AVAILABLE ON)
  else()
    message(FATAL_ERROR
      "ENABLE_OPENXR=ON requires both openxr/openxr.h and the Khronos "
      "openxr_loader library. Install them or configure explicitly with "
      "-DENABLE_OPENXR=OFF.")
  endif()
endif()

set(MMD_APP_CORE_SOURCES
  src/application.cpp
  src/backends.cpp
  src/episode.cpp
  src/ffmpeg_video.cpp
  src/file_video_source.cpp
  src/frame_synchronizer.cpp
  src/json.cpp
  src/openxr_backend.cpp
  src/scheduler.cpp
  src/trace.cpp
  src/tracking.cpp
  src/types.cpp
  src/video_decoder.cpp
  src/vulkan_helpers.cpp
  src/vulkan_renderer.cpp
  src/vulkan_text.cpp
)

if(ENABLE_VULKAN)
  list(APPEND MMD_APP_CORE_SOURCES
    ${MMD_VULKAN_EMBEDDED_SHADER_SOURCES}
  )
endif()

# The executables must own the embedded SPIR-V and remain relocatable even when
# a parent project sets BUILD_SHARED_LIBS=ON. This core has no installed shared
# library ABI, so make that linkage contract explicit.
add_library(mmd_app_core STATIC ${MMD_APP_CORE_SOURCES})
target_compile_features(mmd_app_core PUBLIC cxx_std_20)
target_include_directories(mmd_app_core PUBLIC include)
target_compile_options(mmd_app_core PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow>
)
target_compile_definitions(mmd_app_core PUBLIC
  MMD_ENABLE_FFMPEG_DECODER=$<BOOL:${ENABLE_FFMPEG_DECODER}>
  MMD_ENABLE_OPENXR=$<BOOL:${MMD_OPENXR_AVAILABLE}>
  MMD_ENABLE_VULKAN=$<BOOL:${ENABLE_VULKAN}>
  MMD_ENABLE_VULKAN_TEXT=$<BOOL:${ENABLE_VULKAN_TEXT}>
)
target_link_libraries(mmd_app_core PUBLIC Threads::Threads)
if(ENABLE_FFMPEG_DECODER)
  target_link_libraries(mmd_app_core PRIVATE ${MMD_FFMPEG_TARGET})
endif()
if(ENABLE_VULKAN)
  add_dependencies(mmd_app_core mmd_vulkan_shaders)
  target_link_libraries(mmd_app_core PRIVATE
    Vulkan::Vulkan
    ${MMD_GLFW_TARGET}
  )
endif()
if(ENABLE_VULKAN_TEXT)
  target_link_libraries(mmd_app_core PRIVATE ${MMD_FREETYPE_TARGET})
endif()
if(MMD_OPENXR_AVAILABLE)
  target_include_directories(mmd_app_core PRIVATE ${MMD_OPENXR_INCLUDE_DIR})
  target_link_libraries(mmd_app_core PRIVATE ${MMD_OPENXR_LOADER_LIBRARY})
endif()

add_executable(multimodality_display_app src/main.cpp)
target_link_libraries(multimodality_display_app PRIVATE mmd_app_core)

if(BUILD_TESTING)
  add_executable(mmd_app_tests tests/test_main.cpp)
  target_link_libraries(mmd_app_tests PRIVATE mmd_app_core)
  add_test(NAME mmd_app_cpu_tests COMMAND mmd_app_tests)

  add_executable(mmd_tracking_tests tests/tracking_test.cpp)
  target_link_libraries(mmd_tracking_tests PRIVATE mmd_app_core)
  add_test(NAME mmd_app_tracking_tests COMMAND mmd_tracking_tests)
  set_tests_properties(mmd_app_tracking_tests PROPERTIES LABELS "cpu;tracking")

  if(ENABLE_FFMPEG_DECODER)
    find_program(MMD_FFMPEG_CLI_EXECUTABLE
      NAMES ffmpeg
      DOC "FFmpeg command used only to generate the synthetic decoder test fixture")
    if(NOT MMD_FFMPEG_CLI_EXECUTABLE)
      message(FATAL_ERROR
        "BUILD_TESTING=ON with ENABLE_FFMPEG_DECODER=ON requires the ffmpeg "
        "command to generate a tiny synthetic H.264/B-frame test fixture. "
        "Install the FFmpeg command, set MMD_FFMPEG_CLI_EXECUTABLE, or "
        "configure without FFmpeg decoder tests.")
    endif()
    set(MMD_FFMPEG_TEST_FIXTURE_DIR
        "${CMAKE_CURRENT_BINARY_DIR}/generated/test-media")
    set(MMD_FFMPEG_TEST_FIXTURE
        "${MMD_FFMPEG_TEST_FIXTURE_DIR}/h264-bframes-64x48.mp4")
    add_custom_command(
      OUTPUT "${MMD_FFMPEG_TEST_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory
              "${MMD_FFMPEG_TEST_FIXTURE_DIR}"
      COMMAND "${MMD_FFMPEG_CLI_EXECUTABLE}"
              -nostdin -hide_banner -loglevel error -y
              -f lavfi -i "testsrc2=size=64x48:rate=10:duration=1"
              -c:v libx264 -pix_fmt yuv420p -bf 2 -g 10 -an
              "${MMD_FFMPEG_TEST_FIXTURE}"
      DEPENDS "${MMD_FFMPEG_CLI_EXECUTABLE}"
      COMMENT "Generating synthetic 64x48 H.264 B-frame decoder fixture"
      VERBATIM
    )
    add_custom_target(mmd_ffmpeg_test_fixture
      DEPENDS "${MMD_FFMPEG_TEST_FIXTURE}")
    add_executable(mmd_ffmpeg_decoder_test tests/ffmpeg_decoder_test.cpp)
    target_link_libraries(mmd_ffmpeg_decoder_test PRIVATE mmd_app_core)
    add_dependencies(mmd_ffmpeg_decoder_test mmd_ffmpeg_test_fixture)
    add_test(NAME mmd_app_ffmpeg_decoder
      COMMAND mmd_ffmpeg_decoder_test "${MMD_FFMPEG_TEST_FIXTURE}")
    set_tests_properties(mmd_app_ffmpeg_decoder PROPERTIES
      LABELS "cpu;ffmpeg;decoder"
    )
  endif()

  if(ENABLE_VULKAN)
    add_executable(mmd_vulkan_smoke_test tests/vulkan_smoke.cpp)
    target_link_libraries(mmd_vulkan_smoke_test PRIVATE mmd_app_core)

    set(MMD_VULKAN_SMOKE_RELOCATION_DIR
        "${CMAKE_CURRENT_BINARY_DIR}/vulkan-smoke-relocated")
    set(MMD_VULKAN_RELOCATED_SMOKE_EXECUTABLE
        "${MMD_VULKAN_SMOKE_RELOCATION_DIR}/$<TARGET_FILE_NAME:mmd_vulkan_smoke_test>")
    add_test(NAME mmd_app_vulkan_relocation_preflight
      COMMAND "${CMAKE_COMMAND}"
              "-DSOURCE_EXECUTABLE=$<TARGET_FILE:mmd_vulkan_smoke_test>"
              "-DRELOCATED_EXECUTABLE=${MMD_VULKAN_RELOCATED_SMOKE_EXECUTABLE}"
              "-DFORBIDDEN_SHADER_DIRECTORY=${MMD_VULKAN_SHADER_OUTPUT_DIR}"
              -P
              "${CMAKE_CURRENT_SOURCE_DIR}/cmake/prepare_relocated_vulkan_smoke.cmake"
    )
    set_tests_properties(mmd_app_vulkan_relocation_preflight PROPERTIES
      FIXTURES_SETUP mmd_vulkan_relocation
      LABELS "vulkan;smoke;relocation"
    )
    add_test(NAME mmd_app_vulkan_smoke
      COMMAND "${MMD_VULKAN_RELOCATED_SMOKE_EXECUTABLE}")
    set_tests_properties(mmd_app_vulkan_smoke PROPERTIES
      FIXTURES_REQUIRED mmd_vulkan_relocation
      LABELS "vulkan;smoke;relocation"
      SKIP_RETURN_CODE 77
      WORKING_DIRECTORY "${MMD_VULKAN_SMOKE_RELOCATION_DIR}"
    )
  endif()
endif()
