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
FileVideoSource
        |
        v
Video decoder and frame queue
        |
        v
Frame synchronizer <---- timed multimodal events
        |
        v
Camera background + overlays + audio
        |
        v
OpenXR application
        |
        v
Monado
        |
        v
Future ILLIXR
        |
        v
Future Android XR runtime
```

The mock backend stops before the OpenXR/Monado boxes but executes the same
episode loading, source, timeline, dispatch, and tracing concepts.

## Replaceable camera-input edge

The initial and planned inputs are:

```text
Initial:
FileVideoSource using prerecorded HD-EPIC video

Future:
AndroidArCameraSource using a real AR camera stream
```

Both are implementations of the `IPrimaryVideoSource` boundary. A source opens
from a source-specific configuration, produces encoded packets, and closes.
Only `FileVideoSource` is implemented in version 1. Names such as
`AndroidArCameraSource`, `NetworkVideoSource`, and `SharedMemoryVideoSource`
describe possible future implementations, not present capabilities.

```text
IPrimaryVideoSource
  open(config)
  read packet -> packet or end-of-stream
  close()
```

Everything after encoded packet availability remains source-neutral:

```text
PrimaryVideoSource
        |
        v
Encoded packet queue
        |
        v
Video decoder
        |
        v
Decoded frame queue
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
        v
OpenXR submission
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
`region`, and `anchor`. The first renderer prioritizes bbox, mask, and point.

The schema preserves `video_uv`, `video_pixel`, `view_space`, and `world`.
Normalized `[0,1]` `video_uv` values are preferred. A Monado-first renderer only
needs `video_uv` and `view_space`; `world` is retained so the protocol will not
need to change when Android spatial data is introduced.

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
- seek reconstructs scheduler active events; a future interactive pipeline
  controller must also flush and restart stale packet/frame state; and
- paused stepping advances the clock by an explicit delta supplied by a future
  controller.

The current `MockApplication` and CLI wire up deterministic and real-time
replay only. Pause/resume/seek/step are unit-tested primitives, not interactive
CLI capabilities in this revision. Deterministic and real-time runs present at
decoded-frame PTS plus intervening event-start checkpoints so a short event
after the final decoded frame is not silently lost.

## Queues and synchronization

Encoded packets and decoded frames are distinct bounded queues. Backpressure is
required so a fast file reader cannot grow memory without limit. Clean shutdown
closes queues and wakes blocked producers/consumers before joining workers.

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
does not claim to produce decoded pixels.

Mock presentation is a state transition, not proof of pixels or sound reaching
hardware.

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

The planned first renderer will put one monocular primary frame in both eyes on
a head-/view-fixed background, with text, bbox, point, mask, image, and one
prompt video composed above it. This is not implemented by the current reserved
Vulkan flag and will deliberately not be true stereo reconstruction.

## Graphics and audio portability

Renderer-facing models are GPU-independent. `ENABLE_VULKAN` is currently a
reserved capability flag; setting it to `ON` is a configuration error so no GPU
renderer is implied. CPU tests build with it disabled. The planned portable path
uses broadly supported OpenXR composition rather than passthrough, anchors,
depth occlusion, or vendor extensions.

Audio has its own backend interface. A Linux implementation may use ALSA,
PulseAudio, or PipeWire, while application scheduling remains reusable for an
Android audio backend. OpenXR submission does not represent audio output.

## Trace boundary

Frame, event, and audio stage timestamps use one monotonic host clock wherever
possible. Missing backend observations remain missing. Runtime or present time
is recorded only when a runtime/API supplies a defensible observation.

The initial primary latency starts when an encoded packet or already-decoded
frame becomes available to application code. It excludes camera exposure,
sensor/ISP/driver latency, and all other physical capture time. Detailed stage
definitions and equations are in `latency.md`.

## Platform progression

```text
Phase 1: WSL2 processor, mock replay, CPU unit/integration tests
Phase 2: Linux OpenXR + Vulkan application against Monado
Phase 3: optional ILLIXR experiment behind the runtime boundary
Phase 4: Android XR + real AR camera and Android audio/platform resources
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
