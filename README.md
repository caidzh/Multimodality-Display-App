# Multimodality Display App

An OpenXR-oriented research prototype for replaying a processed multimodal
episode derived from a small, permitted HD-EPIC subset. In this first version,
a prerecorded egocentric video simulates the RGB camera input of a future AR
headset. It is decoded by the application and supplies the master media
timeline. The mock backend simulates presentation; camera-background GPU
composition is the next renderer milestone.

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
  loader. `ENABLE_VULKAN` is reserved and does not represent a completed Vulkan
  renderer.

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
                       FileVideoSource
                              |
               decoder -> bounded frame queue
                              |
          timed events -> frame synchronizer
                              |
       camera background + overlays + audio scheduling
                              |
                    mock or OpenXR backend
                              |
                    Monado (Linux, later)
```

The replaceable source boundary is intentional:

```text
Initial: FileVideoSource       -> prerecorded HD-EPIC video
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

`ENABLE_OPENXR` and `ENABLE_VULKAN` default to `OFF` at the repository root so
the normal WSL2 build cannot acquire a GPU/runtime dependency accidentally. An
explicit `ENABLE_OPENXR=ON` fails configuration when the headers or loader are
missing. An explicit `ENABLE_VULKAN=ON` also fails because that renderer is not
implemented in this revision.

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

Generated episodes and traces are ignored by Git. The default (and explicit)
`stdlib` backend produces Y4M so the application exercises its genuine CPU
C420-to-RGBA decoder. Explicit `--media-backend ffmpeg` generation can produce
H.264 MP4; the application's dependency-free H.264 path is reported as a stage
model and compressed bytes are not claimed to be decoded pixels. Pass
`--require-decoded-pixels` in reference runs to reject that model path.

Mock assets and events must remain labeled synthetic; successful replay does
not authenticate them as HD-EPIC ground truth. FFmpeg generation is opt-in;
standard-library Y4M, PCM-WAV, and PNG generation keeps CPU testing independent
of it.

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
`video_pixel`, `view_space`, or `world`). The planned initial renderer
prioritizes normalized `video_uv` bbox/mask/point data and `view_space`; `world`
is preserved for a future spatial runtime.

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
XR-submit, and runtime/present fields remain `null`. The headless OpenXR probe
does not yet emit this trace. The initial experiment cannot measure exposure,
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
- H.264 packet/decode timing can be stage-modeled explicitly, but version 1 has
  no H.264 pixel decoder. Genuine CPU pixels currently require Y4M C420 input.
- `ENABLE_VULKAN` is reserved and rejected when enabled; no video-background
  Vulkan renderer is complete, so the optional OpenXR lifecycle is not yet a
  visual-composition validation.
- Software rendering under WSL2 is not an XR performance measurement.
- At most one `PromptVideo` is intended to be active in the initial renderer;
  its audio may be disabled.
- Monado, ILLIXR, Vulkan, GPU/compositor, headset, Android, camera, and physical
  audio-device paths require later testing on suitable hardware.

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
