# Architecture

## Purpose and scope

The application studies synchronized multimodal assistance over a replayed
egocentric view. In version 1, a prerecorded HD-EPIC video is treated as a
camera-like input stream and not as an auxiliary movie. This permits the
downstream media, scheduling, rendering, audio, and tracing design to be built
and tested before an Android XR camera is available.

The architecture intentionally excludes live capture, Android platform APIs,
vendor passthrough, stereo reconstruction, spatial mapping, and physical
input-to-photon measurement.

## End-to-end flow

```text
Small HD-EPIC subset
        |
        v
data_processor
        |
        v
Processed multimodal episode
        |
        v
format-specific primary source
        |
        v
bounded packet queue
        |
        v
video decoder -> RGBA frame queue
        |
        v
Frame synchronizer <---- timed multimodal events
        |
        v
Camera background + overlays + audio
        |
        +--> mock renderer
        |
        +--> desktop Vulkan renderer --> GLFW window
        |
        +--> future Vulkan-backed OpenXR composition --> Monado/headset
```

The mock and Vulkan backends execute one shared replay loop. The separate
OpenXR mode remains a bounded `XR_MND_headless` lifecycle probe and does not
consume frames from that loop or use the desktop Vulkan renderer as a graphics
binding.

## Replaceable camera-input edge

The initial and planned inputs are:

```text
Initial:
File-backed Y4M source or FFmpeg demux/decode using prerecorded video

Future:
AndroidArCameraSource using a real AR camera stream
```

`FileVideoSource` is the dependency-free `IPrimaryVideoSource` implementation
for Y4M and the no-pixels compressed stage model. An FFmpeg-enabled compressed
track takes a parallel, format-aware edge: `FfmpegPacketSource` uses
libavformat and owns genuine move-only demuxed packets for
`FfmpegVideoDecoder`. Arbitrary file chunks are never presented as `AVPacket`s.
Both branches converge on the same RGBA `VideoFrame` queue and downstream replay
model. Names such as `AndroidArCameraSource`, `NetworkVideoSource`, and
`SharedMemoryVideoSource` describe possible future inputs, not present
capabilities.

```text
IPrimaryVideoSource
  open(config)
  read packet -> packet or end-of-stream
  close()
```

Everything after encoded packet availability remains source-neutral:

```text
Y4M: FileVideoSource -> Y4mCpuDecoder
compressed: FfmpegPacketSource -> FfmpegVideoDecoder
                    |
                    v
        bounded packet and RGBA-frame queues
        |
        v
Frame synchronizer
        |
        v
Camera background renderer
        |
        v
Overlay renderer
        |
        +--> mock presentation
        |
        +--> desktop Vulkan presentation
        |
        +--> future OpenXR swapchain submission
```

A future camera source will need to map capture timestamps into the episode or
session timeline and may deliver camera-owned buffers, but it must not require
HD-EPIC parsing in C++, a new event protocol, or a separate trace vocabulary.

## Module boundary

### `data_processor`

The Python module owns source-specific knowledge:

- metadata and annotation adapters;
- subset and time-range selection;
- timestamp normalization to nanoseconds;
- media extraction through FFmpeg;
- annotation/text/image/prompt/audio conversion;
- packaging and schema validation; and
- a guarded size policy for any explicitly authorized download.

It can generate a legally redistributable mock episode when real data is not
available. Synthetic content must be labeled as such.

### `app`

The C++ module knows only the processed episode contract. Its logical layers
are:

```text
Episode Loader
Primary Video Source
Encoded Packet Queue
Video Decoder
Decoded Frame Queue
Timeline Scheduler
Frame Synchronizer
Multimodal Event Dispatcher
Render Model
Renderer Backend
Audio Backend
OpenXR Platform Layer
Metrics and Trace Logger
```

Original HD-EPIC paths, annotation names, participant identifiers, and download
rules must not leak across this boundary.

## Protocol model

The protocol has exactly six types:

| Type | Meaning | Timeline behavior |
|---|---|---|
| `PrimaryVideo` | Replayed egocentric camera input | Defines the master PTS |
| `Annotation` | Generic spatial primitive and styling | Active over its interval |
| `Text` | Visual, speech, or both | Active/queued over its interval |
| `Image` | Static assistance asset | Active over its interval |
| `PromptVideo` | Secondary picture-in-picture assistance | Decoded without blocking primary replay |
| `Audio` | Compressed or PCM audio assistance | Queued through an audio backend |

Dataset-level recipe, gaze, hand, object-movement, VQA, and nutrition concepts
are represented as roles or payload data under these types, never additional
application input types.

### Annotation model

Supported protocol primitives are `bbox`, `mask`, `point`, `arrow`, `polyline`,
`region`, and `anchor`. The desktop Vulkan renderer implements `bbox`, `point`,
`anchor`, `arrow`, `polyline`, and `region` for `video_uv` and `video_pixel`.
It does not render masks because the replay pipeline has no decoded-mask data.

The schema preserves `video_uv`, `video_pixel`, `view_space`, and `world`.
Normalized `[0,1]` `video_uv` values are preferred. `view_space` and `world`
remain protocol-level representations, but the desktop backend rejects generic
timeline geometry in those spaces because the required transforms are not
available. The optional tracking-sidecar path described below is deliberately
narrower: it supplies calibrated camera poses and projects a world position to
one image-space anchor. `world` remains in the protocol so later spatial
renderers do not require a schema change.

The Vulkan coordinate transform is shared by video and overlays. For a
framebuffer `(W,H)` and video `(Vw,Vh)`, scale is
`s = min(W/Vw, H/Vh)`. The centered video rectangle has origin
`((W-Vw*s)/2, (H-Vh*s)/2)` and extent `(Vw*s,Vh*s)`. `video_uv` maps directly
within this top-left-origin rectangle; `video_pixel` is divided by `(Vw,Vh)`
first. The remaining framebuffer area is deterministic letterbox/pillarbox.
Lines, outlines, arrowheads, and point markers are triangle geometry rather
than implementation-dependent wide Vulkan lines. The scheduler supplies active
events in stable priority, start-time, and event-id order. The renderer traverses
that list in reverse so lower-priority geometry is emitted first and the highest
priority is drawn last/on top; the reversed start/id tie order is deterministic.

When `ENABLE_VULKAN_TEXT=ON`, FreeType rasterizes printable ASCII and a
replacement glyph once during renderer initialization. Annotation labels then
reuse that R8 atlas, place a dark translucent background above the annotation
when space permits (inside otherwise), and clip both to the same fitted video
viewport. Geometry and label visibility remain independent, while an exact
ASCII case-insensitive label filter admits or rejects the entire annotation
event. Non-ASCII and malformed UTF-8 input maps to U+FFFD. The compact path does
not shape scripts, apply bidi, wrap, or lay out multiple lines; it is annotation
label rendering, not the protocol's standalone `Text` renderer.

### Optional tracking-sidecar projection

`EpisodeLoader` leaves legacy episodes unchanged and populates optional
tracking state only when the manifest declares `tracking_data`. Declared
calibration, pose, and object-track files are parsed as contained episode
assets. Camera pose rows are indexed by strictly increasing video
`source_pts_ns`; lookup is exact rather than nearest-neighbor, so an invalid or
missing row cannot reuse a stale transform.

Tracking transforms use the `T_destination_source` convention. A world sample
is mapped with `inverse(T_world_camera)` and projected by the calibrated
15-parameter `FisheyeRadTanThinPrism`/Fisheye624 model. A declared
`image_rotation_degrees_cw` then maps the sideways Project Aria sensor image to
the natural-view primary video; legacy schema-v1 processor output defaults to
90 degrees clockwise. Points with non-finite data, `z <= 0`, or pixels outside
the primary image are discarded before a render model is built. The renderer
consequently receives a fresh value-owned anchor list for every source frame
and retains no cross-frame tracking state.

Object tracks are sparse. Exact endpoint world positions are usable as given;
between endpoints, linear interpolation is enabled only by the explicit
`linear_between_endpoint_annotations` mode together with
`is_ground_truth_between_keyframes=false`. Duplicate-time endpoint records
must agree or sampling fails closed. Interpolated labels visibly include
`(approx.)`. The output representation is an anchor and label with synthetic
id `tracking:<track_id>`, never an inferred per-frame bbox.

### Text, image, prompt video, and audio

- Text roles may include instruction, status, explanation, warning, caption, or
  question. Delivery is `visual`, `speech`, or `both`.
- Images may be PNG, JPEG, or WebP. A future decoded-RGBA representation can be
  added without making image semantics renderer-specific.
- One prompt video at a time is the initial constraint. It is separate from the
  primary decoder and its audio can be disabled.
- Audio is scheduled independently of the OpenXR frame loop through a platform
  abstraction. Prerecorded TTS is an `Audio` event; future in-app synthesis of a
  `Text` event is a separate experiment.

## Episode and time model

An episode is a versioned directory containing `manifest.json`,
`timeline.jsonl`, and all referenced media. See `episode-format.md`.

All source annotations and media times are normalized to signed integer
nanoseconds. Episode PTS zero is the primary-video start. `source_pts_ns` is a
media coordinate; it must not be treated as a host monotonic trace timestamp.

The primary video is the master timeline:

```text
selected primary-frame PTS
        |
        +--> activate events with start PTS <= current PTS
        |
        +--> retain events while current PTS < start PTS + duration
        |
        +--> retire expired events
        |
        +--> render visual state and queue due audio
```

Boundary behavior is half-open: `[start, start + duration)`. This makes adjacent
events deterministic. Schema v1 requires a strictly positive duration; an
instantaneous semantic is represented by an explicitly chosen minimal interval.

The clock and scheduler primitives define these replay semantics:

- real time maps video PTS to a monotonic application clock;
- deterministic fast replay advances from input PTS without sleeping;
- pause freezes timeline advancement;
- resume establishes a new host-clock anchor without jumping PTS;
- seek reconstructs scheduler active events and the replay clock, stops and
  joins the current source/decoder workers, seeks the source backward as needed,
  flushes decoder state, and starts new generation-scoped queues; and
- paused stepping requests a seek by one nominal frame interval derived from
  the manifest frame rate.

The current `ReplayApplication` and CLI wire up deterministic and real-time
replay for both mock and desktop Vulkan renderers. The Vulkan window maps Space
to pause/resume, Left/Right to clamped five-second seeks, N/period to paused
single-step, B/L to independent annotation geometry/label visibility, and
Escape/Q to close. `--start-seconds` and `--duration-seconds` define the seek
window; repeated exact ASCII case-insensitive `--label` filters are ORed, and
`--hide-labels` controls the initial label state.
Deterministic and real-time runs present at decoded-frame PTS plus intervening
event-start checkpoints so a short event after the final decoded frame is not
silently lost. A bounded `--max-frames` run and a Vulkan window-close request
stop the same loop; it closes both queues before joining workers so blocked
producers do not deadlock.

## Queues and synchronization

Encoded packets and decoded frames are distinct bounded queues. Backpressure is
required so a fast file reader cannot grow memory without limit. Clean shutdown
closes queues and wakes blocked producers/consumers before joining workers.

When `ENABLE_FFMPEG_DECODER=ON`, libavformat selects the primary video stream
and supplies genuine `AVPacket` ownership to libavcodec. A submitted packet may
produce zero, one, or multiple frames. The decoder uses best-effort presentation
timestamps, rescales from the stream time base to integer nanoseconds relative
to the manifest timeline, converts pixels to RGBA8 through libswscale, enforces
manifest dimensions and the CPU pixel cap, sorts each returned batch by display
PTS, and rejects non-monotonic output. EOF sends the null drain packet and emits
all delayed frames, including B-frames, before closing the decoded-frame queue.

On seek, the current queues are closed before their workers are joined. The
FFmpeg demuxer seeks to a keyframe at or before the target and flushes buffered
demux state; the codec is flushed before new packets are accepted. Decoded
pre-roll before the requested PTS warms codec state but is not presented. Every
new worker pair carries a monotonically increasing generation id, and the
consumer rejects any frame not owned by the current generation. The scheduler
uses `Seek()` and the replay clock establishes a new target anchor, preventing
old packet, frame, active-event, or pacing state from leaking across navigation.

Each decoded frame carries a stable frame id, source PTS, dimensions/pixel
format, a buffer handle, and available host-monotonic stage timestamps. At a
presentation opportunity, the synchronizer selects the appropriate decoded
frame for the current primary PTS and builds a source-neutral render model from
the active events.

Prompt video decode work must not block the primary packet/decode path. Audio
queueing must not run inside a graphics submission critical section.

## Backend boundary

### Mock

The mock backend validates the episode, exercises file-source and queue
behavior, advances the master timeline deterministically, dispatches every
protocol type, simulates presentation/audio queueing, and writes machine-readable
traces. Version 1 genuinely converts Y4M C420 frames to CPU RGBA. Its opt-in
H.264 model decoder preserves compressed bytes and stage timing but explicitly
does not claim to produce decoded pixels. When `ENABLE_FFMPEG_DECODER=ON`,
compressed primary video bypasses that model and uses the real in-process pixel
decoder described above for both mock and Vulkan replay.

Mock presentation is a state transition, not proof of pixels or sound reaching
hardware.

### Desktop Vulkan

`VulkanRendererBackend` implements `IRendererBackend` without changing the
source, decoder, scheduler, synchronizer, dispatcher, audio, or trace pipeline.
It owns a no-OpenGL GLFW window, Vulkan instance/surface/device/queues,
swapchain, image views, render pass and pipelines, descriptor resources,
staging and sampled-video resources, overlay buffers, command resources, and
per-frame synchronization. Its two frame slots each retain their staging,
vertex, index, descriptor, and command-buffer resources until the owning fence
is observed before slot reuse. There is no wait for the fence that was just
submitted. Initialization and shutdown are structured so partial failure and
ordinary teardown release resources in reverse ownership order.

The destructor invokes best-effort, non-throwing cleanup. An explicit
`Shutdown()` is also non-throwing but preserves any Vulkan cleanup failure or
validation error in `LastError()`, which direct callers and the smoke test must
inspect. Validation state is checked after resource destruction and before the
debug messenger is destroyed. Error-severity validation messages fail the
checked path; warning-severity messages remain diagnostics and are not promoted
to errors.

Every submitted primary frame must be genuine `RGBA8` with positive dimensions
and exactly `width * height * 4` bytes. Selecting Vulkan forces the decoded-pixel
policy before the replay starts, and the backend validates the individual frame
again before staging it. A changing video extent recreates the sampled image
only after its prior GPU use is safe. Swapchain resize, minimized windows,
`VK_ERROR_OUT_OF_DATE_KHR`, `VK_SUBOPTIMAL_KHR`, and user-requested close are
handled at the renderer boundary. Normal frames use fences and semaphores; they
do not call `vkDeviceWaitIdle` on every presentation. Resolution changes,
swapchain recreation, and shutdown explicitly idle the affected device work
before destroying shared resources.

The current Vulkan visual scope is deliberately narrower than the six-type
protocol. It draws the primary video, supported 2D annotation geometry, and
optionally annotation labels through `ENABLE_VULKAN_TEXT`. Masks, standalone
visual text, decoded images, secondary prompt video, and arbitrary timeline
`view_space`/`world` geometry are not fabricated. Optional tracking-sidecar
world positions are the narrow exception and produce only projected anchors.
Unsupported events are omitted from the backend's rendered-event ids,
diagnosed, and retain null render/GPU fields in their event trace.
Geometry that remains degenerate after structural episode validation is also
diagnosed and omitted. Audio continues through the software-only mock audio
backend.

The FFmpeg adapter feeds only the primary video branch. It is CPU decode and
libswscale color conversion followed by Vulkan staging, not hardware video
decode, DMA/zero-copy import, prompt-video decode, or an image/mask/audio codec
service. The keyboard controller is bounded forward replay with pause, clamped
seek, and nominal-frame stepping; it does not add reverse playback, an editor,
timeline widget, mouse/touch controls, or codec-independent exact random access.

### OpenXR

The target platform layer follows core OpenXR lifecycle ordering:

```text
xrCreateInstance -> xrGetSystem -> xrCreateSession
 -> xrCreateReferenceSpace -> event/frame loop

event/frame loop:
  xrPollEvent
  xrWaitFrame -> xrBeginFrame -> xrLocateViews
  xrAcquireSwapchainImage -> xrWaitSwapchainImage
  render
  xrReleaseSwapchainImage -> xrEndFrame

shutdown:
  xrRequestExitSession -> poll XR_SESSION_STATE_STOPPING
  xrEndSession -> cleanup in reverse ownership order
```

The application links the Khronos OpenXR loader and does not call Monado-private
APIs. Session state management remains separate from decoding, scheduling,
audio, and dataset processing.

The current optional implementation is narrower: an `XR_MND_headless` probe
loads and validates an episode, exercises instance/system/session/reference
space, selects a runtime-advertised blend mode, submits one zero-layer frame,
requests exit, waits for `STOPPING`, calls `xrEndSession`, and then cleans up. It
does not connect the replay pipeline to OpenXR, render pixels, or write the mock
trace. It verifies that the headless runtime reports an empty swapchain-format
list and never performs swapchain operations without a graphics binding. This
probe must not be reported as video rendering.

The next graphics milestone is an OpenXR Vulkan binding and OpenXR-owned
swapchains. It must query the runtime's graphics requirements, create a
compatible Vulkan instance/device, acquire and release typed OpenXR swapchain
images, render per-view projection layers, and submit those layers with
`xrEndFrame`. Reusing desktop shaders or geometry generation does not make a
GLFW swapchain an OpenXR swapchain. Text, masks, decoded image/prompt-video
assets, spatial transforms, and true stereo reconstruction remain separate
work.

## Graphics and audio portability

Renderer-facing models remain GPU-independent. `ENABLE_VULKAN=ON` adds the
desktop backend and requires the Vulkan loader/development headers, GLFW 3.3,
and a detected GLSL-to-SPIR-V compiler. Generated C++ word arrays embed the
compiled modules in the linked target, so runtime pipeline creation is
independent of the build directory and current working directory.
`ENABLE_FFMPEG_DECODER=ON` independently requires libavformat, libavcodec,
libavutil, and libswscale development metadata through `pkg-config`.
`ENABLE_VULKAN_TEXT=ON` requires Vulkan plus FreeType 2 metadata and compiles the
atlas-backed label shaders. Both media/text options default off and explicit
missing dependencies are configuration errors rather than silent feature
downgrades.
`ENABLE_VULKAN=OFF` still compiles the public renderer's disabled stubs plus the
shared CPU helpers and mock replay without any Vulkan, window-system,
shader-compiler, display, or GPU dependency. `ENABLE_OPENXR` is an independent
option, so neither option silently enables or substitutes for the other. The
planned portable XR path uses broadly supported OpenXR composition rather than
passthrough, anchors, depth occlusion, or vendor extensions.

GLFW presentation requires a native Linux desktop or a working WSLg Wayland/X11
connection. Headless WSL remains suitable for the CPU build and tests, not for
window presentation. A Vulkan device can be a CPU implementation such as
lavapipe; software-Vulkan success must be reported separately from a run on a
physical integrated/discrete GPU. WSLg may expose a Mesa/D3D12 translation
driver, which is also distinct from a native Linux vendor-driver result.

Audio has its own backend interface. A Linux implementation may use ALSA,
PulseAudio, or PipeWire, while application scheduling remains reusable for an
Android audio backend. OpenXR submission does not represent audio output.

## Trace boundary

Frame, event, and audio stage timestamps use one monotonic host clock wherever
possible. Missing backend observations remain missing. Runtime or present time
is recorded only when a runtime/API supplies a defensible observation.

For desktop Vulkan, `render_start` is observed immediately before preparing the
frame, `gpu_upload_start` immediately before real staging/upload work, and
`runtime_or_present` at the real `vkQueuePresentKHR` submission/result. The
asynchronous two-slot backend observes a fence only on later slot/image reuse
or shutdown, after the original result may already be traced, so `gpu_ready`
remains null instead of borrowing that later observation. `render_done` follows
the renderer's documented submission work and `xr_submit` remains null. These
are host observations unless calibrated Vulkan timestamps, GPU queries, or a
frame-keyed delayed trace-update mechanism are explicitly added. In particular,
`vkQueuePresentKHR` returning is not scanout completion and must not be used as
physical display or input-to-photon latency. An event receives these rendering
fields only when its id is in the backend's genuinely rendered-event set.

The initial primary latency starts when an encoded packet or already-decoded
frame becomes available to application code. It excludes camera exposure,
sensor/ISP/driver latency, and all other physical capture time. Detailed stage
definitions and equations are in `latency.md`.

## Platform progression

```text
Phase 1: WSL2 processor, mock replay, CPU unit/integration tests
Phase 2: Linux/WSLg desktop Vulkan replay and annotation validation
Phase 3: Vulkan-backed OpenXR swapchains against Monado
Phase 4: optional ILLIXR experiment behind the runtime boundary
Phase 5: Android XR + real AR camera and Android audio/platform resources
```

The Android phase replaces edges, not the core:

| Version 1 edge | Android XR edge |
|---|---|
| `FileVideoSource` | `AndroidArCameraSource` |
| Linux/host audio backend | Android audio backend |
| Monado | Android XR OpenXR runtime |
| Desktop Vulkan resources | Android Vulkan/camera-texture resources |

The episode schema can continue to drive recorded replay/regression tests on
Android even after a live source is added.

## Dependency policy

Monado has priority; ILLIXR is optional. Neither source tree is required for the
mock application. If later represented as submodules, each must use its official
upstream and an exact reviewed commit. Recursive initialization is not the
default because upstream repositories can be large and may have nested
dependencies. Upstream source should not be modified merely to integrate this
application.
