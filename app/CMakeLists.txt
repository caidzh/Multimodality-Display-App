cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(multimodality_display_app LANGUAGES CXX)
  include(CTest)
endif()

option(ENABLE_OPENXR "Build the optional Khronos OpenXR headless lifecycle probe" OFF)
option(ENABLE_VULKAN "Reserved: a Vulkan renderer is not implemented" OFF)

if(ENABLE_VULKAN)
  message(FATAL_ERROR
    "ENABLE_VULKAN is reserved, but this revision has no Vulkan renderer. "
    "Configure with -DENABLE_VULKAN=OFF.")
endif()

find_package(Threads REQUIRED)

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

add_library(mmd_app_core
  src/application.cpp
  src/backends.cpp
  src/episode.cpp
  src/file_video_source.cpp
  src/frame_synchronizer.cpp
  src/json.cpp
  src/openxr_backend.cpp
  src/scheduler.cpp
  src/trace.cpp
  src/types.cpp
  src/video_decoder.cpp
)
target_compile_features(mmd_app_core PUBLIC cxx_std_20)
target_include_directories(mmd_app_core PUBLIC include)
target_compile_options(mmd_app_core PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow>
)
target_compile_definitions(mmd_app_core PUBLIC
  MMD_ENABLE_OPENXR=$<BOOL:${MMD_OPENXR_AVAILABLE}>
  MMD_ENABLE_VULKAN=$<BOOL:${ENABLE_VULKAN}>
)
target_link_libraries(mmd_app_core PUBLIC Threads::Threads)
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
endif()
