# CPU-safe multimodal replay application

This module consumes only the versioned processed-episode protocol. It never
parses original HD-EPIC annotations. `PrimaryVideo` is a prerecorded egocentric
video replayed as simulated AR camera input; `PromptVideo` is an auxiliary
picture-in-picture assistance event.

The frozen protocol contains exactly:

```text
PRIMARY_VIDEO  ANNOTATION  TEXT  IMAGE  PROMPT_VIDEO  AUDIO
```

## Implemented path

```text
manifest.json + timeline.jsonl
             ↓
        EpisodeLoader
             ↓
 Y4M FileVideoSource or FFmpeg demuxer → bounded encoded-packet queue
             ↓
 IVideoDecoder → bounded decoded-frame queue
             ↓
 FrameSynchronizer ← TimelineScheduler (primary-video PTS)
             ↓
  mock or desktop Vulkan renderer
             + mock host-audio backend + JSONL trace
```

The source layer is file-backed: Y4M uses `FileVideoSource`, while an enabled
compressed-video branch uses `FfmpegPacketSource` so libavcodec receives genuine
demuxed packets. This layer is the replacement boundary for a future real camera
source. No Camera2, CameraX, passthrough, vendor-camera, or Android camera code
exists here.

YUV4MPEG2 C420 (`.y4m`, `rawvideo`) is genuinely decoded on the CPU to RGBA8
without third-party libraries. With `ENABLE_FFMPEG_DECODER=ON`, compressed
primary video such as the checked-in H.264/MP4 episode is instead demuxed in
process with libavformat, decoded with libavcodec, and converted to RGBA8 with
libswscale. This is a pixel-producing decoder, not an invocation of the
`ffmpeg` command and not the legacy compressed-stage model. It validates the
decoded dimensions against the manifest, normalizes presentation timestamps to
the episode's integer-nanosecond timeline, emits delayed/B-frames in monotonic
display order, and drains delayed frames at end of stream.

When FFmpeg support is disabled, compressed input remains available only to the
explicitly named `compressed_stage_model_no_pixels` mock stage. Pass
`--require-decoded-pixels` to reject that stage. Selecting `--backend vulkan`
always implies the decoded-pixel requirement: the renderer accepts only genuine,
size-checked `RGBA8` frames and never falls back to modeled bytes or the mock
renderer. Schema v1 has no raw `.rgba` file container; RGBA8 is an in-memory
decoder output.

The dependency-free CPU Y4M path caps a frame at 32 Mi pixels (large enough
for an 8K frame) before allocating packet or RGBA storage. This is a defensive
local-input limit, not a recommended runtime resolution.

## Optional in-process FFmpeg decoder

`ENABLE_FFMPEG_DECODER` defaults to `OFF`. Enabling it requires development
files for `libavformat`, `libavcodec`, `libavutil`, and `libswscale`, all
discoverable through `pkg-config`. An FFmpeg-enabled test build additionally
uses the `ffmpeg` command only to generate a tiny synthetic H.264/B-frame test
fixture; runtime episode decoding remains entirely in process.
Typical Debian/Ubuntu package names are `libavformat-dev`, `libavcodec-dev`,
`libavutil-dev`, and `libswscale-dev` (plus `ffmpeg` for the generated test
fixture).

On Debian/Ubuntu, inspect the opt-in package set with:

```bash
./scripts/setup_system_dependencies.sh --with-ffmpeg-decoder
```

For the repository Conda environment, activate it and expose its `.pc` files if
they are not already on the search path:

```bash
export PKG_CONFIG_PATH="${CONDA_PREFIX}/lib/pkgconfig${PKG_CONFIG_PATH:+:${PKG_CONFIG_PATH}}"

cmake -S app -B build/app-ffmpeg \
  -DENABLE_OPENXR=OFF \
  -DENABLE_VULKAN=OFF \
  -DENABLE_FFMPEG_DECODER=ON \
  -DBUILD_TESTING=ON
cmake --build build/app-ffmpeg
ctest --test-dir build/app-ffmpeg --output-on-failure
```

The compressed branch uses genuine libavformat `AVPacket` ownership rather than
arbitrary file chunks. Its packet and decoded-frame queues remain bounded.
Seeking stops and joins the current workers, seeks demuxing backward to a
keyframe, flushes demuxer and decoder state, and starts fresh generation-tagged
queues. Keyframe pre-roll warms the decoder but is not presented, and frames
from an older generation are rejected.

The mock audio backend reads an audio asset, models queue insertion, and invokes
a software callback. It does not access an audio device and does not measure
physical sound-output latency. Speech-form text is queued without fabricating a
TTS decode stage.

## CPU-only build and test

The normal CPU-only build needs a C++20 compiler and CMake 3.20 or newer:

```bash
cmake -S app -B build/app-cpu \
  -DENABLE_OPENXR=OFF \
  -DENABLE_VULKAN=OFF \
  -DBUILD_TESTING=ON
cmake --build build/app-cpu
ctest --test-dir build/app-cpu --output-on-failure
```

It may also be built through the repository's root CMake project. Tests cover
schema and media metadata validation, safe asset resolution, timestamp
conversion, ordering, activation/expiration, coordinate and text validation,
missing assets, the file source, real Y4M decode, both bounded queues, frame
synchronization, dispatch, trace generation, and clean queue shutdown.
Clock/scheduler unit tests cover pause, resume, seek, and stepping primitives.
No GPU, display server, headset, Vulkan, Monado, ILLIXR, or audio device is
required.

## Vulkan build and test

The optional desktop renderer requires all of the following at configure time:

- Vulkan development headers and loader (`Vulkan::Vulkan`);
- GLFW 3.3 or newer, discovered through its CMake package or `pkg-config`; and
- either shaderc's `glslc` or Khronos `glslangValidator` to compile the
  checked-in GLSL shaders to SPIR-V.

Annotation labels are optional. Configure with `-DENABLE_VULKAN_TEXT=ON` to
compile the two label shaders and the cached printable-ASCII glyph-atlas path;
this additionally requires FreeType 2 development files discoverable as
`freetype2` through `pkg-config` (typically `libfreetype-dev` on Debian/Ubuntu).
`MMD_FONT_PATH` may name the font explicitly
and is authoritative when set. Otherwise the renderer checks a fixed Linux
fallback list (DejaVu Sans, Liberation Sans, then FreeSans). Font glyphs are
rasterized once at initialization, not once per frame. The atlas contains
printable ASCII plus U+FFFD; other Unicode code points and malformed UTF-8 use
the replacement glyph. This compact renderer does not perform shaping,
ligatures, bidirectional layout, wrapping, or multi-line layout.

CMake converts the compiled SPIR-V into generated `std::uint32_t` arrays and
links those arrays into the Vulkan target. The executable does not open shader
files at runtime, depend on the current working directory, or retain a path to
the build tree's intermediate `.spv` files.

On Ubuntu-family systems these are commonly supplied by `libvulkan-dev`,
`libglfw3-dev`, and either the `glslc` or `glslang-tools` package. A runtime
Vulkan ICD from Mesa or the GPU vendor is also required to run the application;
the development loader alone does not provide a device. Package names vary by
distribution. CMake reports a direct configuration error if any build-time
dependency is absent. Override shader discovery at configure time with
`-DMMD_GLSLC_EXECUTABLE=/absolute/path/to/glslc` or
`-DMMD_GLSLANG_VALIDATOR_EXECUTABLE=/absolute/path/to/glslangValidator`.

```bash
cmake -S app -B build/app-vulkan \
  -DENABLE_OPENXR=OFF \
  -DENABLE_VULKAN=ON \
  -DBUILD_TESTING=ON
cmake --build build/app-vulkan
ctest --test-dir build/app-vulkan --output-on-failure
```

`ENABLE_OPENXR` and `ENABLE_VULKAN` are independent. Turning Vulkan off does not
look for Vulkan, GLFW, a shader compiler, a display server, or a GPU. When
Vulkan is enabled, the separately labeled Vulkan smoke test skips with CTest's
skip status when no suitable runtime or window/display connection is available;
the CPU-testable geometry, aspect-fit, frame-validation, and swapchain-selection
helpers still run normally. A relocation preflight copies the smoke executable
(whose application core is linked statically) to a separate directory, rejects
any embedded intermediate shader-directory path, and launches the copy with
that directory as its working directory.

## Replay CLI and interactive Vulkan controls

```bash
./build/app-cpu/multimodality_display_app \
  --backend mock \
  --episode /path/to/processed/episode \
  --replay deterministic \
  --trace /tmp/replay-trace.jsonl
```

Useful options are `--replay realtime`, `--packet-queue N`, `--frame-queue N`,
`--max-frames N`, and `--require-decoded-pixels`. `--start-seconds S` selects a
non-negative start inside the episode and `--duration-seconds S` bounds the
window from that start. Repeated `--label LABEL` values form an OR filter using
exact ASCII case-insensitive equality; a matching decision admits or rejects
the whole annotation event, geometry and label together. `--hide-labels`
changes only the initial label state.

`--max-frames` bounds actual presentations for smoke runs; closing an
interactive Vulkan window also stops the shared replay loop and wakes its
bounded-queue workers. Deterministic mode advances at decoded primary-frame PTS
and intervening event-start checkpoints; real-time mode paces the same
checkpoints against a monotonic clock.

The Vulkan window accepts:

| Key | Action |
|---|---|
| Space | Pause or resume without advancing the media clock |
| Left / Right | Seek backward or forward five seconds, clamped to the selected replay window |
| N / period | Advance by one nominal source-frame interval while paused |
| B | Toggle annotation geometry |
| L | Toggle annotation labels independently of geometry |
| Escape / Q | Close and stop the replay |

The title shows the master PTS and `Paused`/`Running` state. A seek reconstructs
the scheduler and replay clock at the target and restarts generation-scoped
packet/decode workers, so queued work from before the seek is not presented.
Single-step has no effect while replay is running.

The final stdout line is JSON and reports decoder truthfulness, frame/packet
counts, and dispatch counts for all six input types.

## Direct P01 annotation showcase

The processed `P01-20240202-110250` episode is a 1408×1408 H.264/MP4 primary
track with 124 timed `video_uv` bounding boxes. It can be replayed directly by a
build with Vulkan, FFmpeg decoding, and Vulkan text enabled. From the repository
root, this creates a self-contained showcase build without changing the episode:

```bash
export PKG_CONFIG_PATH="${CONDA_PREFIX}/lib/pkgconfig${PKG_CONFIG_PATH:+:${PKG_CONFIG_PATH}}"

cmake -S app -B build/app-annotation-demo \
  -DENABLE_OPENXR=OFF \
  -DENABLE_VULKAN=ON \
  -DENABLE_FFMPEG_DECODER=ON \
  -DENABLE_VULKAN_TEXT=ON \
  -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Debug
cmake --build build/app-annotation-demo --parallel
mkdir -p build/annotation-showcase

MMD_FONT_PATH=/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf \
MMD_VULKAN_VALIDATION=1 \
  ./build/app-annotation-demo/multimodality_display_app \
  --backend vulkan \
  --episode "$(pwd)/data_processor/processed_episodes/P01-20240202-110250" \
  --replay realtime \
  --require-decoded-pixels \
  --start-seconds 20 \
  --duration-seconds 50 \
  --label "milk bottle" \
  --label "milk frother base" \
  --label "scissors" \
  --label "blue chopping board" \
  --trace "$(pwd)/build/annotation-showcase/p01-live.jsonl"
```

Omit `MMD_VULKAN_VALIDATION=1` only when a validation layer is intentionally
unavailable. If `MMD_FONT_PATH` is unset, the renderer checks a fixed Linux font
fallback list; if it is set, that path is authoritative and a missing file is a
clear initialization error. A software implementation reported as llvmpipe or
lavapipe is suitable for functional smoke work but is not a hardware-Vulkan
result.

The dependency-free synthetic Y4M episode remains useful for CPU and minimal
Vulkan checks, but it is no longer required to demonstrate H.264 annotation
replay when the optional FFmpeg decoder is enabled.

Set `MMD_VULKAN_CAPTURE_DIR` to save the final swapchain pixels after the video
and annotation passes have both completed:

```bash
capture_segment() {
  local slug="$1"
  local start_seconds="$2"
  local label="$3"
  local output="$(pwd)/build/annotation-showcase/${slug}"
  mkdir -p "${output}"
  MMD_FONT_PATH=/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf \
  MMD_VULKAN_VALIDATION=1 \
  MMD_VULKAN_CAPTURE_DIR="${output}/ppm" \
    ./build/app-annotation-demo/multimodality_display_app \
    --backend vulkan \
    --episode "$(pwd)/data_processor/processed_episodes/P01-20240202-110250" \
    --replay deterministic \
    --require-decoded-pixels \
    --start-seconds "${start_seconds}" \
    --duration-seconds 0.1 \
    --label "${label}" \
    --max-frames 4 \
    --trace "${output}/trace.jsonl"
}

capture_segment 01-milk-bottle 21.266666667 "milk bottle"
capture_segment 02-milk-frother-base 24.600000000 "milk frother base"
capture_segment 03-scissors 49.500000000 "scissors"
capture_segment 04-blue-chopping-board 65.066666667 "blue chopping board"

for ppm in build/annotation-showcase/*/ppm/*.ppm; do
  ffmpeg -nostdin -hide_banner -loglevel error -y \
    -i "${ppm}" "${ppm%.ppm}.png"
done
```

Captured frames are lossless binary PPM files named with a capture sequence and
source-frame id. Capture is opt-in because it requires swapchain
transfer-source support and synchronously waits for each captured frame before
mapping its readback buffer. The ordinary presentation path remains
asynchronous when the environment variable is absent. The four commands above
keep PPM, converted PNG, and trace output under `build/annotation-showcase/` and
leave the processed episode untouched. Inspect the PNG pixels; a zero exit code
or trace alone does not establish that a box and label are visually correct.

The desktop renderer preserves the primary video's aspect ratio with black
letterboxing or pillarboxing. For framebuffer extent `(W,H)` and video extent
`(Vw,Vh)`, it uses `s = min(W/Vw, H/Vh)` and the centered video rectangle
`((W-Vw*s)/2, (H-Vh*s)/2, Vw*s, Vh*s)`. A `video_uv` point `(u,v)` maps to
`(left + u*width, top + v*height)` in that rectangle; a `video_pixel` point
`(x,y)` first maps through `(x/Vw,y/Vh)`. Video sampling and every overlay use
this same top-left-origin transform.

| Input or feature | Desktop Vulkan status |
|---|---|
| Primary Y4M C420 | Dependency-free CPU decode to validated RGBA8, staged to a sampled Vulkan image |
| Primary H.264/MP4 | With `ENABLE_FFMPEG_DECODER=ON`, libavformat/libavcodec decode plus libswscale RGBA conversion |
| `bbox`, `point`, `anchor` | Rendered in `video_uv` and `video_pixel` |
| `arrow`, `polyline`, `region` | Rendered in `video_uv` and `video_pixel`; portable triangle geometry supplies line thickness and outlines |
| Annotation labels | With `ENABLE_VULKAN_TEXT=ON`, rendered from a cached FreeType atlas over a dark translucent background, placed above or inside the annotation and clipped to the fitted video viewport |
| Optional `tracking_data` world positions | `--ground-truth-gated-tracking` projects an exact endpoint world point with the current frame's exact `T_world_camera` only during a same-`track_id` ground-truth bbox interval; rendered as an anchor/label, never a synthesized bbox |
| Priority and lifetime | Half-open event lifetimes; lower priority draws first and highest priority draws last/on top, with deterministic start/id tie ordering |
| `mask` | Unsupported: no decoded mask data path exists |
| Arbitrary timeline `view_space`/`world` geometry | Unsupported; only the declared tracking-sidecar world-position path is projected |
| Standalone visual `Text`, image, `PromptVideo` | Protocol events remain scheduled, but no standalone text-composition, image-decode, or secondary-video path exists |
| Audio | The existing software-only mock audio backend; no physical audio device output |

Unsupported visual events are not added to the backend's rendered-event set,
so their event trace does not borrow render or GPU timestamps from the primary
frame. Degenerate or topologically invalid annotation geometry is likewise
diagnosed and omitted instead of aborting the rest of the replay. Desktop
Vulkan is a GLFW window renderer; it is not an OpenXR graphics binding or
headset composition path.

The showcase is intentionally not a general-purpose media player. FFmpeg is
used only for the primary video path; prompt-video, image, mask, and audio asset
decoders are unchanged. Decode and color conversion are CPU operations followed
by a normal Vulkan staging upload, not hardware video decode or zero-copy GPU
import. Controls provide bounded replay-window navigation, not reverse playback,
a draggable timeline, frame-accurate random access independent of codec
keyframes, or mouse/touch UI. Annotation labels are not standalone protocol
`Text` events. The demo also does not add OpenXR composition, stereo
reconstruction, passthrough, spatial anchors, depth occlusion, physical audio,
or physical input-to-photon measurement.

When the manifest contains `tracking_data`, replay additionally loads
`camera_calibration.json`, `camera_poses.jsonl`, and `object_tracks.jsonl`.
The opt-in `--ground-truth-gated-tracking` mode finds, for every presented
decoded frame, an active timeline `bbox` whose `track_id` exactly matches the
object track. It uses the half-open interval
`bbox.source_pts_ns <= frame.source_pts_ns < bbox.source_pts_ns + bbox.duration_ns`.
The matching bbox gates visibility only: the renderer transforms that bbox
sample's exact SLAM-world endpoint through the current frame's exact
`inverse(T_world_camera)` and applies the 15-parameter Project Aria
`FisheyeRadTanThinPrism` model. It never substitutes the bbox center or claims
that the projected point is a per-frame bbox. It then applies the declared
`image_rotation_degrees_cw` so raw sideways camera coordinates align with the
natural-view primary video. Schema-v1 sidecars produced before that field was
added default to 90 degrees clockwise. It never carries a prior pose or anchor
forward: a missing/mismatched bbox or exact world endpoint, an absent/invalid
pose, a point at or behind the camera, or an out-of-image projection yields no
tracked representation for that frame.

Object tracks contain sparse endpoint positions, not dense per-frame object
extents. Ground-truth-gated mode never interpolates between those endpoints; it
may hold an endpoint's exact world point only for its matching short bbox
interval. The renderer draws a cyan point/anchor when the projection lies
inside that bbox and a red point/anchor when it lies outside, without clamping
or repositioning. It reports the synthetic id `tracking:<track_id>` plus
inside/outside counts in each frame trace and the final summary.

For compatibility, omitting `--ground-truth-gated-tracking` retains the earlier
default behavior, including explicitly non-ground-truth interpolation between
endpoints and the `(approx.)` label. That legacy behavior is not part of this
ground-truth-gated projection demo and is not dense or continuous HD-EPIC
ground-truth tracking.

The provided tracking episode can be exercised with either backend:

```bash
./build/app-annotation-demo/multimodality_display_app \
  --backend mock \
  --episode "$(pwd)/data_processor/processed_episodes/P01-20240202-110250-tracking" \
  --ground-truth-gated-tracking \
  --replay deterministic \
  --start-seconds 21.2 \
  --duration-seconds 0.5 \
  --label "milk bottle" \
  --max-frames 20 \
  --trace "$(pwd)/build/tracking-mock-trace.jsonl"
```

### Real milk-bottle boundary captures

The milk-bottle track has two ground-truth bbox intervals:
`[21.266666667s, 21.366666667s)` and
`[37.866666667s, 37.966666667s)`. The following captures one decoded FFmpeg
frame immediately before, at the start of, and at the exclusive end of each
interval. It writes only under `build/` and does not modify the processed
episode.

```bash
capture_ground_truth_frame() {
  local name="$1"
  local start_seconds="$2"
  local output="$(pwd)/build/ground-truth-gated-captures/${name}"
  mkdir -p "${output}"
  MMD_FONT_PATH=/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf \
  MMD_VULKAN_VALIDATION=1 \
  MMD_VULKAN_CAPTURE_DIR="${output}" \
    ./build/app-annotation-demo/multimodality_display_app \
      --backend vulkan \
      --episode "$(pwd)/data_processor/processed_episodes/P01-20240202-110250-tracking" \
      --ground-truth-gated-tracking \
      --replay deterministic \
      --require-decoded-pixels \
      --start-seconds "${start_seconds}" \
      --duration-seconds 0.034 \
      --label "milk bottle" \
      --max-frames 1 \
      --trace "${output}/trace.jsonl"
}

capture_ground_truth_frame first-before  21.233333333
capture_ground_truth_frame first-during  21.266666667
capture_ground_truth_frame first-after   21.366666667
capture_ground_truth_frame second-before 37.833333333
capture_ground_truth_frame second-during 37.866666667
capture_ground_truth_frame second-after  37.966666667

for ppm in build/ground-truth-gated-captures/*/*.ppm; do
  ffmpeg -nostdin -hide_banner -loglevel error -y \
    -i "${ppm}" "${ppm%.ppm}.png"
done
```

The two `during` traces should each report one inside-bbox anchor and zero
outside-bbox anchors. The four boundary traces should report zero anchors. A
longer replay through the gap must likewise remain at zero; sparse endpoint
annotations do not establish dense tracking there.

### Explicit non-goals

This showcase does not implement the following; they remain future platform or
renderer work:

- mask composition;
- arbitrary timeline `world`/`world_space` or `view_space` geometry beyond the
  optional tracking-sidecar anchor projection;
- Vulkan composition for `Image` or `PromptVideo` events;
- real audio-device output or TTS;
- an OpenXR Vulkan graphics binding;
- live camera capture or Android support;
- hardware-video-decoder optimization or zero-copy import; or
- physical-GPU performance claims. In particular, llvmpipe/lavapipe results are
  software-Vulkan results and must be reported that way.

### Validation and WSL/WSLg

Validation layers are optional at runtime. When
`VK_LAYER_KHRONOS_validation` is installed, enable it for a run with:

```bash
MMD_VULKAN_VALIDATION=1 \
MMD_FONT_PATH=/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf \
  ./build/app-annotation-demo/multimodality_display_app \
  --backend vulkan \
  --episode "$(pwd)/data_processor/processed_episodes/P01-20240202-110250" \
  --replay realtime \
  --require-decoded-pixels \
  --start-seconds 21.266666667 \
  --duration-seconds 0.1 \
  --label "milk bottle" \
  --trace "$(pwd)/build/annotation-showcase/p01-validation.jsonl"
```

Layer messages are reported through the Vulkan debug callback on stderr.
Warnings remain diagnostics; error-severity messages fail rendering and are
also checked during explicit shutdown before the debug messenger is destroyed.
The smoke test inspects `LastError()` after shutdown. An explicit validation
request must not be treated as successful if the requested layer or debug-utils
extension is unavailable.

GLFW needs a working desktop connection. Native Linux and WSLg can provide one;
plain/headless WSL, an SSH shell without forwarding, or a container with no
Wayland/X11 socket cannot present a window. WSLg support also depends on the
Windows, WSL, Mesa, and GPU-driver versions, so a successful CPU build does not
establish that Vulkan presentation works.

Use `vulkaninfo --summary` (when installed) to inspect the selected device and
driver. `lavapipe`/`llvmpipe` or a CPU device is software Vulkan. A discrete or
integrated device reported through a vendor driver is hardware-backed; WSLg may
instead expose a Mesa/D3D12 translation driver. Merely creating a Vulkan
`VkPhysicalDevice`, or rendering through software Vulkan, is not evidence that a
physical GPU was exercised.

## Trace semantics

The JSONL trace records packet ingress, decode start/completion, frame-queue
entry, selection, render, multimodal parsing/readiness, and mock audio stages.
Unavailable observations are JSON `null`; they are never synthesized. For the
desktop Vulkan backend, `render_start` is sampled immediately before frame
preparation, `gpu_upload_start` immediately before the real staging/upload work,
and `runtime_or_present` around the real `vkQueuePresentKHR` result. Two
fence-owned frame slots may overlap; each slot is waited only immediately before
reuse. Because a returned `RenderResult` cannot later be updated when that
slot's fence completes, desktop Vulkan deliberately leaves `gpu_ready` null
rather than assign delayed completion to the wrong frame. `render_done` is
sampled after the renderer's documented submission/presentation work and
`xr_submit` remains null. These are host-monotonic observations, not calibrated
GPU timestamps, scanout completion, compositor latency, or physical
input-to-photon measurements. A return from `vkQueuePresentKHR` means the
presentation request was handled by the API; it does not prove that a display
showed the image. The mock backend continues to leave GPU/present fields null.
The mock audio callback timestamp is a real host-clock observation of a software
simulation and is explicitly marked `audio_callback_simulated: true`, so it is
never presented as an audio-device observation. For this file replay, latency
begins when encoded bytes become available to application code. It does not
include camera exposure, sensor readout, ISP, driver, physical input-to-photon,
compositor, or physical audio-output latency.

## Optional OpenXR core

Configure with `-DENABLE_OPENXR=ON`. CMake compiles the OpenXR implementation
only when both Khronos headers and `openxr_loader` are found. An explicit `ON`
request fails configuration if either dependency is missing; use
`-DENABLE_OPENXR=OFF` for the CPU-only build. The `openxr` CLI mode validates the
episode and runs a bounded `XR_MND_headless` lifecycle probe covering instance,
system, session, reference space, checked event polling, runtime-supported blend
mode selection, wait/begin/end frame, view location, and verification that the
headless swapchain-format list is empty. It requests session exit, waits for
`XR_SESSION_STATE_STOPPING`, and only then calls `xrEndSession`.

```bash
./multimodality_display_app --backend openxr --episode /path/to/episode
```

This headless lifecycle probe is independent of the desktop Vulkan renderer. It
does not create an OpenXR Vulkan graphics binding, acquire OpenXR swapchain
images, or compose the primary frame and overlays for a headset. Desktop-window
success therefore says nothing about Monado, a headset compositor, ILLIXR,
Android XR, or physical latency. Vulkan-backed OpenXR rendering remains future
work.
