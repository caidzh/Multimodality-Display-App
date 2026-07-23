# Multimodality Display App

An OpenXR-oriented research prototype for replaying a processed multimodal
episode derived from a small, permitted HD-EPIC subset. In this first version,
a prerecorded egocentric video simulates the RGB camera input of a future AR
headset. It is decoded by the application and supplies the master media
timeline. The mock backend simulates presentation; camera-background GPU
composition is available through the optional desktop Vulkan backend for
genuinely decoded RGBA frames and supported annotation geometry.

This repository does **not** implement a live camera path, does not contain the
HD-EPIC dataset, and must not be used to fetch the complete dataset.

## What is implemented

The project is split into two independent modules:

- `data_processor/` converts mock data or an explicitly supplied, small source
  subset into a portable processed episode. It owns all knowledge of source
  annotation formats.
- `app/` is the C++ application. It consumes only the processed episode format,
  replays its primary video, schedules generic events, and supports a CPU-only
  mock backend. An optional OpenXR lifecycle requires the Khronos headers and
  loader. Independently, `ENABLE_VULKAN=ON` builds a GLFW desktop Vulkan
  renderer; it is not an OpenXR graphics binding or headset compositor.

The CPU-only path is the reference development path in WSL2. A GPU, display
server, Monado, ILLIXR, and a headset are not required for its unit tests.
Monado and GPU behavior remain machine-dependent and are not validated merely
by passing the mock tests.

See [Architecture](docs/architecture.md), [episode format](docs/episode-format.md),
[latency definitions](docs/latency.md), [HD-EPIC access policy](docs/hd-epic-data.md),
and [Monado/ILLIXR notes](docs/monado.md) for details.

## Terminology and fixed input protocol

`PrimaryVideo` means the prerecorded egocentric video that simulates AR camera
input. It is not just an ordinary video panel: it travels through a camera-like
source, packet, decode, queue, synchronization, and background-rendering path.

`PromptVideo` means a short auxiliary assistance video, normally shown in a
fixed picture-in-picture region. It never replaces or pauses the master
`PrimaryVideo` timeline.

Version 1 freezes exactly six application input types:

1. `PrimaryVideo`
2. `Annotation`
3. `Text`
4. `Image`
5. `PromptVideo`
6. `Audio`

HD-EPIC concepts such as gaze, hands, recipes, and object movement are converted
by `data_processor` into these generic types. They are not C++ input types.

## Architecture at a glance

```text
Small, explicitly permitted HD-EPIC subset (or synthetic mock input)
                              |
                       data_processor
                              |
                 Processed multimodal episode
                              |
              Y4M file source or FFmpeg demuxer
                              |
          bounded packets -> decoder -> bounded RGBA queue
                              |
          timed events -> frame synchronizer
                              |
       camera background + overlays + audio scheduling
                              |
          mock, desktop Vulkan, or OpenXR lifecycle probe
                              |
                    Monado (Linux, later)
```

The replaceable source boundary is intentional:

```text
Initial: file/FFmpeg source edge -> prerecorded HD-EPIC video
Future:  AndroidArCameraSource -> real AR camera stream
```

The episode protocol, event scheduler, render model, and trace vocabulary stay
on the downstream side of that replacement. `AndroidArCameraSource` is a
roadmap item only; Camera2, CameraX, passthrough APIs, and vendor camera APIs are
out of scope for this version.

## Repository layout

```text
.
├── app/                    # Modern C++ application and CPU-only tests
├── data_processor/         # Python package, schemas, mock generator, tests
├── docs/                   # Protocol, architecture, latency, platform notes
├── scripts/                # Opt-in setup/build helpers
├── CMakeLists.txt          # CPU-safe top-level CMake entry point
└── environment.yml         # Conda environment for local development
```

No third-party source is vendored or initialized automatically. If a future
checkout adds pinned submodules under `third_party/`, initialize only the ones
you need; see `scripts/init_submodules.sh --help`.

## WSL2 CPU quick start

The commands below exercise the locally meaningful path. They do not require a
GPU or OpenXR runtime.

### 1. Inspect or install system tools

The helper is non-mutating unless `--install` is supplied:

```bash
./scripts/setup_system_dependencies.sh
./scripts/setup_system_dependencies.sh --install
```

The base list includes a compiler, CMake, Ninja, Python tooling, and FFmpeg.
Review the printed package list before opting in. Package names target Ubuntu
and Debian; on another distribution, install equivalent tools manually.
Optional package groups are reported separately:

```bash
./scripts/setup_system_dependencies.sh \
  --with-vulkan --with-ffmpeg-decoder --with-vulkan-text
```

### 2. Create the Conda environment

```bash
./scripts/setup_conda_environment.sh --create
conda activate multimodality-display
```

If the environment already exists, use `--update`. The script installs the
local processor package in editable mode after the environment operation.
It does not download any HD-EPIC data.

Equivalent manual setup:

```bash
conda env create -f environment.yml
conda activate multimodality-display
python -m pip install -e ./data_processor
```

### 3. Run tests

```bash
python -m pytest data_processor/tests

cmake -S . -B build \
  -DENABLE_OPENXR=OFF \
  -DENABLE_VULKAN=OFF
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

`ENABLE_OPENXR`, `ENABLE_VULKAN`, `ENABLE_FFMPEG_DECODER`, and
`ENABLE_VULKAN_TEXT` default to `OFF` at the repository root so the normal WSL2
build cannot acquire optional GPU/media dependencies accidentally. Explicit
`ON` requests fail configuration when their dependencies are missing. Vulkan
requires its development loader, GLFW 3.3+, and either `glslc` or
`glslangValidator`; FFmpeg decoding requires `libavformat`, `libavcodec`,
`libavutil`, and `libswscale` through `pkg-config`; Vulkan text requires Vulkan
plus FreeType 2 through `pkg-config`.

### 4. Generate and replay a mock episode

Use the processor's mock generator to create a clearly synthetic, small episode,
validate it, then run the application:

```bash
python data_processor/scripts/generate_mock_episode.py \
  --output sample_data/generated_episode \
  --media-backend stdlib
python data_processor/scripts/validate_episode.py \
  sample_data/generated_episode --require-all-input-types

./build/app/multimodality_display_app \
  --backend mock \
  --episode sample_data/generated_episode \
  --trace /tmp/mmd-mock-trace.jsonl \
  --require-decoded-pixels
```

Installed processor CLI equivalents are:

```bash
hd-epic-processor generate-mock \
  --output sample_data/generated_episode \
  --media-backend stdlib
hd-epic-processor validate \
  sample_data/generated_episode --require-all-input-types
```

### 5. Build and run the P01 Vulkan annotation showcase

Install your distribution's Vulkan loader/development headers, GLFW 3.3+
development package, a working Vulkan ICD, and either `glslc` (shaderc) or
`glslangValidator` (glslang). The Khronos validation layer is optional. Typical
Debian/Ubuntu package names include `libvulkan-dev`, `libglfw3-dev`,
`glslc` or `glslang-tools`, and `vulkan-validationlayers`.

The checked-in P01 primary track is H.264/MP4. Enable the in-process FFmpeg
decoder to demux with libavformat, decode with libavcodec, and convert genuine
frames to RGBA8 with libswscale. This path handles delayed/B-frames in display
order, drains at EOF, validates dimensions, and normalizes timestamps to the
episode nanosecond timeline. Add Vulkan text to build one printable-ASCII atlas
(plus a replacement glyph) at startup and reuse it every frame. Set
`MMD_FONT_PATH` to make a font authoritative; otherwise a deterministic Linux
fallback list is used.

The build converts compiled SPIR-V into linked C++ word arrays. A built
executable has no runtime dependency on the intermediate shader directory or
the working directory from which it is launched.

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
ctest --test-dir build/app-annotation-demo --output-on-failure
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

Omit `MMD_VULKAN_VALIDATION=1` when the validation layer is not installed. If
validation is explicitly requested but unavailable, startup fails clearly. The
renderer reports the selected physical-device name and type; Mesa lavapipe,
llvmpipe, and SwiftShader-style devices are software Vulkan, not evidence that
a physical GPU was exercised. WSL requires WSLg (or another functioning Linux
display path) plus a Vulkan ICD visible inside the distribution. Window creation
may work with software Vulkan while GPU/XR performance conclusions remain
invalid.

The Vulkan renderer supports `bbox`, `point`, `anchor`, `arrow`, `polyline`, and
`region` annotations in `video_uv` and `video_pixel` coordinates. It uses the
same deterministic aspect-fit rectangle for the video and overlays, producing
letterboxing or pillarboxing as needed. With `ENABLE_VULKAN_TEXT=ON`, annotation
labels use a cached FreeType atlas, a translucent dark background, and placement
clipped to that fitted video rectangle. A declared `tracking_data` sidecar can
add calibrated projected anchors as described below. Standalone `Text`
events, masks, images, prompt video, and arbitrary timeline
`view_space`/`world` geometry remain unsupported because their decoded assets or
transforms are unavailable.

The Vulkan window controls are Space to pause/resume, Left/Right to seek five
seconds, N or period to step one nominal frame while paused, B to toggle
geometry, L to toggle labels, and Escape/Q to close. Seek is clamped to the
selected replay window and restarts generation-scoped packet/decode queues, so
pre-seek frames cannot leak into the new playhead. Repeated `--label` values are
an exact ASCII case-insensitive OR filter over entire annotation events;
`--hide-labels` changes the initial label state.

Generated episodes and traces are ignored by Git. The default (and explicit)
`stdlib` backend produces Y4M so the application exercises its genuine CPU
C420-to-RGBA decoder. With `ENABLE_FFMPEG_DECODER=ON`, H.264/MP4 produces real
RGBA pixels in process. With that option off, the dependency-free compressed
path remains explicitly reported as a no-pixels stage model; pass
`--require-decoded-pixels` to reject it.

For exact P01 capture commands at four representative annotation timestamps,
PPM-to-PNG conversion, and expected output locations under
`build/annotation-showcase/`, see [the app showcase guide](app/README.md#direct-p01-annotation-showcase).

Mock assets and events must remain labeled synthetic; successful replay does
not authenticate them as HD-EPIC ground truth. FFmpeg generation is opt-in;
standard-library Y4M, PCM-WAV, and PNG generation keeps CPU testing independent
of it.

### 6. Run the optional ground-truth-gated projection demo

When an episode declares `tracking_data`, the C++ loader reads its calibrated
RGB camera, exact per-frame camera poses, and object-track endpoint positions.
With `--ground-truth-gated-tracking`, replay renders an object-track anchor only
while a timeline `bbox` annotation with the same `track_id` is active for the
presented frame's `source_pts_ns`. Bbox lifetimes are half-open: the start is
included and the end is excluded. The bbox is only a ground-truth lifetime
gate. The anchor position still comes from the exact endpoint
`world_position_m`, the current frame's exact `T_world_camera`, and calibrated
projection; it is never moved to the bbox center or presented as a per-frame
object extent.

The ground-truth-gated mode does not interpolate across the unsupported gap
between sparse HD-EPIC endpoint annotations. It may hold one endpoint's exact
world point only for that endpoint bbox's short active interval. Missing or
mismatched `track_id` metadata, no active bbox, no associated world endpoint,
an absent/invalid exact pose, or failed projection all suppress the anchor for
that frame, with no stale state carried forward.
The calibration's `image_rotation_degrees_cw` maps Project Aria's sideways raw
sensor coordinates into the natural-view primary video; older schema-v1
sidecars from this processor use the compatible 90-degree default.

```bash
MMD_FONT_PATH=/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf \
MMD_VULKAN_VALIDATION=1 \
./build/app-annotation-demo/multimodality_display_app \
  --backend vulkan \
  --episode "$(pwd)/data_processor/processed_episodes/P01-20240202-110250-tracking" \
  --ground-truth-gated-tracking \
  --replay deterministic \
  --require-decoded-pixels \
  --start-seconds 21.2 \
  --duration-seconds 0.5 \
  --label "milk bottle" \
  --trace "$(pwd)/build/tracking-vulkan-trace.jsonl"
```

An anchor projected inside its active ground-truth bbox is cyan; one projected
outside is red and is not clamped or moved. Per-frame trace records and the
final summary report inside/outside counts. Label filters and the B/L visibility
controls apply to these anchors as well as timeline annotations.

For the supplied milk-bottle episode, the two supported half-open bbox
intervals are `[21.266666667s, 21.366666667s)` and
`[37.866666667s, 37.966666667s)`. A correctly gated run has no anchor before,
between, or at/after those exclusive ends. Exact six-frame capture commands are
in the [app guide](app/README.md#real-milk-bottle-boundary-captures).

For compatibility, omitting `--ground-truth-gated-tracking` retains the earlier
default, including explicitly marked non-ground-truth endpoint interpolation
and the `(approx.)` label. That legacy path is not the ground-truth-gated
projection demo and must not be described as dense or continuous HD-EPIC
ground-truth tracking.

### Optional annotation preview

A processed H.264 episode can be inspected with the optional Python/OpenCV
preview tool. Install it with
`python -m pip install -e 'data_processor[preview]'`, then use WSLg window mode:

```bash
hd-epic-processor preview-annotations \
  data_processor/processed_episodes/P01-20240202-110250 \
  --start auto --duration 20 --show --show-text
```

Space pauses, Escape or Q quits, and the left/right arrow keys request a
five-second seek clamped to the selected interval. The tool verifies OpenCV's
effective frame position after seeking and fails if it cannot establish
trustworthy, monotonic progress. For a headless WSL session, export to a new
path visible to Windows. Bbox labels are always drawn; `--show-text` also
overlays active timeline `TEXT` events.

```bash
hd-epic-processor preview-annotations \
  data_processor/processed_episodes/P01-20240202-110250 \
  --start auto --duration 20 \
  --output /mnt/c/Users/USERNAME/Downloads/P01-annotation-preview.mp4 \
  --show-text
```

Every `--output` uses a separate forward-only pass over the selected interval.
When combined with `--show`, export begins after the window closes, and window
pause, seek, or early quit cannot reorder or truncate the file. Stable event
timing and label colors make frame/overlay decisions deterministic for the
same input and options, although OpenCV does not guarantee byte-identical
encoded MP4 files across codec backends.

The command validates first, refuses to overwrite output, and does not modify
the episode. This is a separate minimal Python inspection tool; it does not use
the C++ application's optional in-process FFmpeg/Vulkan path and does not
implement OpenXR, audio, or `PromptVideo`. See
[the processor guide](data_processor/README.md#preview-processed-bbox-annotations)
for supported annotation details and label filtering.

## Processed episode

An episode is self-contained and independent of original dataset paths:

```text
episode/
├── manifest.json
├── timeline.jsonl
├── video/primary.mp4        # or primary.y4m
├── images/
├── masks/
├── prompt_videos/
├── audio/
└── metadata/
```

`manifest.json` describes schema version 1 and the one `PrimaryVideo`, including
its role (`egocentric_camera_input`), codec, geometry, frame rate/time base,
start PTS, and duration. `timeline.jsonl` contains versioned timed events.
All episode timestamps are normalized to integer nanoseconds and the primary
video normally starts at episode PTS zero. Relative asset paths are resolved
inside the episode root and may not escape it.

Annotations use a generic primitive (`bbox`, `mask`, `point`, `arrow`,
`polyline`, `region`, or `anchor`) and a coordinate space (`video_uv`,
`video_pixel`, `view_space`, or `world`). Desktop Vulkan renders bbox, point,
anchor, arrow, polyline, and region geometry in `video_uv` or `video_pixel`.
Masks and arbitrary timeline `view_space`/`world` transforms remain explicitly
unsupported rather than being approximated or reported as rendered. The narrow
exception is optional tracking-sidecar world positions, which project only to
truthfully labeled anchors and never to inferred bboxes.

See [docs/episode-format.md](docs/episode-format.md) and the schemas in
`data_processor/` for the normative details implemented by the validator.

## HD-EPIC data: manual and minimal by policy

Use only the [official HD-EPIC site](https://hd-epic.github.io/) and its official
repositories/download mechanisms. Registration, authentication, license
acceptance, and manual approval are never bypassed.

Before any permitted download, determine the expected size when possible and
set an explicit maximum. A download must be refused if the expected or observed
size exceeds that maximum. Never request an entire participant archive or the
complete dataset for this project. Keep raw data and caches outside Git and
process only one short segment plus the annotations/assets needed by it.

When access is unavailable, use the generated mock episode. See
[docs/hd-epic-data.md](docs/hd-epic-data.md) for the guarded workflow.

## Monado and OpenXR

Monado is the first intended runtime, but the Khronos loader keeps application
code runtime-neutral. Build support and runtime execution are separate:
compiling against OpenXR headers/loader does not prove that Monado can create a
session, and a simulated HMD still needs a compatible Vulkan driver and display
environment.

On a suitable native Linux GPU machine:

```bash
./scripts/setup_system_dependencies.sh --with-openxr --with-monado-build
# After reviewing that distribution-specific list:
./scripts/setup_system_dependencies.sh \
  --with-openxr --with-monado-build --install

# Only if a separately acquired, reviewed Monado checkout exists:
./scripts/build_monado.sh --source third_party/monado --install

source ./scripts/configure_openxr_runtime.sh \
  local/monado/share/openxr/1/openxr_monado.json

cmake -S . -B build-openxr \
  -DENABLE_OPENXR=ON \
  -DENABLE_VULKAN=OFF
cmake --build build-openxr --parallel
```

For a qwerty simulated device, a Monado build with the qwerty driver and debug
GUI available may be started in a graphical Linux session with:

```bash
QWERTY_ENABLE=1 XRT_DEBUG_GUI=1 local/monado/bin/monado-service
```

Then, in another shell with the same runtime selection:

```bash
./build-openxr/app/multimodality_display_app \
  --backend openxr \
  --episode /absolute/path/to/episode
```

These are preparation instructions, not a claim that the runtime path was tested
in this WSL2 checkout. See [docs/monado.md](docs/monado.md) for source/package
options, service caveats, diagnostics, and official references.

The current OpenXR backend is an `XR_MND_headless` lifecycle probe. It submits
one zero-layer frame when successful but does not replay/decode the episode,
render video, or write the mock trace. The `--episode` argument is still loaded
and validated before probing the runtime. The probe selects a supported blend
mode and uses `xrRequestExitSession`, waits for `XR_SESSION_STATE_STOPPING`, and
then calls `xrEndSession`. It verifies the headless runtime's required empty
swapchain-format list and does not issue graphics-bound swapchain calls.

## ILLIXR boundary

ILLIXR is optional and comes after a stable, directly tested Monado path. The
application does not link ILLIXR, call ILLIXR APIs, or require its plugins. An
ILLIXR experiment belongs on the runtime/compositor side of the standard OpenXR
boundary; the application should continue to talk only to the Khronos loader.

`scripts/build_illixr.sh` can build a separately acquired checkout into an
ignored local prefix, but it neither clones ILLIXR nor selects a plugin profile
for you. ILLIXR builds may fetch their own dependencies; inspect the chosen
upstream revision and profile first. No ILLIXR result is claimed here.

## Latency and traces

The primary-video latency start is the host-monotonic time when an encoded
packet (or, for a source that provides decoded frames, that frame) becomes
available to the application. It is **not** camera exposure time.

The JSONL trace vocabulary distinguishes:

- file ingress to decoded-frame availability;
- file ingress to application XR submission;
- annotation/event ingress to application XR submission;
- application submission to a runtime/compositor signal, when observable; and
- audio event ingress to first audio-buffer callback, when observable.

Unsupported observations are omitted or `null`; they are never synthesized from
PTS values. Source PTS is a media coordinate, while trace timestamps use a
monotonic host clock. The current mock run records packet ingress, CPU decode,
queue, selection, simulated render, event, and simulated audio stages; its GPU,
XR-submit, and runtime/present fields remain `null`. The Vulkan upload-start and
present fields are host observations around real Vulkan upload/present work,
not calibrated GPU timestamps or physical display completion. The asynchronous
desktop backend leaves `gpu_ready` null: fence completion is observed only when
a frame slot is later reused or during shutdown, when the original trace record
can no longer be updated safely.
`vkQueuePresentKHR` return time must not be interpreted as input-to-photon
latency. The headless OpenXR probe does not yet emit this trace. The initial
experiment cannot measure exposure,
sensor readout, ISP, camera-driver, physical input-to-photon, compositor
display, or physical sound-output latency. See
[docs/latency.md](docs/latency.md).

## Known limitations and roadmap

- The primary input is a file, not a live AR camera.
- The first background may be monocular and head/view-fixed for both eyes; this
  is a video-see-through simulation, not reconstructed stereo AR.
- Real passthrough, depth occlusion, anchors, hand/controller interaction, and
  Android/vendor extensions are intentionally absent.
- Mock visual presentation and audio queueing do not prove GPU presentation or
  physical audio output.
- Optional `ENABLE_FFMPEG_DECODER` support provides genuine in-process H.264/MP4
  primary-video pixels. Without it, compressed input is still only an explicit
  no-pixels stage model; dependency-free genuine pixels require Y4M C420.
- Desktop Vulkan renders decoded RGBA primary video and 2D annotation geometry;
  optional `ENABLE_VULKAN_TEXT` support adds annotation labels. It does not
  decode masks, images, prompt video, or standalone text and is not OpenXR
  headset composition. FFmpeg decoding is CPU conversion plus staging, not
  hardware decode or zero-copy video import.
- The glyph atlas intentionally supports printable ASCII plus a replacement
  glyph; it does not provide general Unicode shaping, wrapping, bidi, or
  multi-line layout. Annotation labels do not implement standalone `Text`.
- Interactive controls are keyboard replay-window controls, not reverse
  playback, a draggable editor/timeline, codec-independent exact random access,
  or a mouse/touch interface.
- Software rendering under WSL2 is not an XR performance measurement.
- At most one `PromptVideo` is intended to be active in the initial renderer;
  its audio may be disabled.
- Monado, ILLIXR, Vulkan-backed OpenXR swapchains, headset, Android, camera, and
  physical audio-device paths require later testing on suitable hardware.

The Android XR port replaces platform edges while preserving core behavior:

```text
FileVideoSource        -> AndroidArCameraSource
LinuxAudioBackend      -> AndroidAudioBackend
Monado runtime         -> Android XR OpenXR runtime
desktop Vulkan objects -> Android Vulkan objects/camera texture import
```

The processed episode protocol, master-timeline scheduler, overlays, event
dispatcher, and trace system remain reusable. Real camera capture and texture
import are deferred until that phase.

## Responsible development

Do not commit datasets, generated media, caches, local runtime configuration,
build products, traces, Conda environments, or compiled third-party projects.
Do not push or rewrite shared history without explicit authorization. Before
reporting a result, distinguish tests actually run from platform paths that were
only configured or documented.
