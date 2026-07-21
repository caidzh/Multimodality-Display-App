# CPU-first multimodal replay application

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
 FileVideoSource → bounded encoded-packet queue
             ↓
 IVideoDecoder → bounded decoded-frame queue
             ↓
 FrameSynchronizer ← TimelineScheduler (primary-video PTS)
             ↓
 mock renderer + mock host-audio backend + JSONL trace
```

`FileVideoSource` is the sole video-source implementation. Its interface is the
replacement boundary for a future real camera source. No Camera2, CameraX,
passthrough, vendor-camera, or Android camera code exists here.

YUV4MPEG2 C420 (`.y4m`, `rawvideo`) is genuinely decoded on the CPU to RGBA8
without third-party libraries. An H.264/MP4 file can be packet-inspected and run
through the explicitly named `compressed_stage_model_no_pixels` mock stage, but
that path does **not** claim to decode H.264 pixels. Pass
`--require-decoded-pixels` to reject it. A production FFmpeg/MediaCodec decoder
adapter remains future work.

The dependency-free CPU Y4M path caps a frame at 32 Mi pixels (large enough
for an 8K frame) before allocating packet or RGBA storage. This is a defensive
local-input limit, not a recommended runtime resolution.

The mock audio backend reads an audio asset, models queue insertion, and invokes
a software callback. It does not access an audio device and does not measure
physical sound-output latency. Speech-form text is queued without fabricating a
TTS decode stage.

## Build and test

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

## Mock replay CLI

```bash
./build/app-cpu/multimodality_display_app \
  --backend mock \
  --episode /path/to/processed/episode \
  --replay deterministic \
  --trace /tmp/replay-trace.jsonl
```

Useful options are `--replay realtime`, `--packet-queue N`, `--frame-queue N`,
and `--require-decoded-pixels`. Deterministic mode advances at decoded
primary-frame PTS and any intervening event-start checkpoints; real-time mode
paces the same checkpoints against a monotonic clock. The reusable replay clock
and scheduler expose pause, resume, seek, and paused stepping primitives for
tests and a future interactive controller. The current CLI does not expose
pause, seek, or single-step commands, and `MockApplication` does not yet flush
and rebuild its live packet/frame workers around an interactive seek.

The final stdout line is JSON and reports decoder truthfulness, frame/packet
counts, and dispatch counts for all six input types.

## Trace semantics

The JSONL trace records packet ingress, decode start/completion, frame-queue
entry, selection, render, multimodal parsing/readiness, and mock audio stages.
Unavailable GPU upload, XR submission, runtime presentation, and asset/audio
decode timestamps are JSON `null`; they are never synthesized. The mock audio
callback timestamp is a real host-clock observation of a software simulation
and is explicitly marked `audio_callback_simulated: true`, so it is never
presented as an audio-device observation. For this file replay, latency begins
when encoded bytes become available to application code. It does not include
camera exposure, sensor readout, ISP, driver, physical input-to-photon,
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

This lifecycle code was not executed in the WSL2 CPU environment. It is not yet
a Vulkan renderer and does not compose the primary frame or overlays into an XR
swapchain. `ENABLE_VULKAN` is reserved, and setting it to `ON` fails configuration
instead of implying a working GPU renderer. Monado runtime, compositor, GPU,
headset, ILLIXR, Android XR, and physical latency paths therefore remain untested.
