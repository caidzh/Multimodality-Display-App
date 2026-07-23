# HD-EPIC episode processor

`data_processor` converts a deliberately small HD-EPIC subset into a portable application episode. It also generates a fully synthetic episode so the replay application remains testable without dataset credentials, FFmpeg, a GPU, or network access.

The only built-in dataset transfer is an explicit, guarded download of the minimal public camera-tracking members for one selected video. It uses the official University of Bristol repository, HTTP byte ranges, compressed-size limits, atomic publication, and ZIP CRC checks. It does not download videos or annotations, automate registration/authentication, accept licences, or select a participant/full-dataset archive.

## Primary video semantics

`PRIMARY_VIDEO` is prerecorded egocentric video replayed as simulated AR camera input. It is the episode master timeline and has the fixed role `egocentric_camera_input`. `PROMPT_VIDEO` is a separate assistance clip shown picture-in-picture; it is never treated as the camera stream.

Schema v1 uses integer nanoseconds, starts primary video at PTS zero, and requires every event duration to be at least one nanosecond. The manifest time base is exactly `1/1000000000`.

## Setup

Python 3.10 or later is required. Core runtime code uses only the standard
library. The annotation-preview command has an optional OpenCV dependency.

```bash
python -m pip install -e data_processor
```

Install OpenCV only when the local annotation preview is needed:

```bash
python -m pip install -e 'data_processor[preview]'
```

For tests, install the optional test dependency or use an environment that already provides pytest:

```bash
python -m pip install -e 'data_processor[test]'
python -m pytest data_processor/tests
```

The source-tree scripts work without installing the package.

## Generate and validate a mock episode

Generate genuine Y4M420 video, PNG, and PCM WAV bytes using only Python. This backend is deterministic and lets the C++ mock path inspect real pixels:

```bash
python data_processor/scripts/generate_mock_episode.py \
  --output sample_data/generated_episode \
  --media-backend stdlib
```

Validate the manifest, timeline, exact six-type coverage, event ordering, geometry, media declarations, path safety, and every referenced asset:

```bash
python data_processor/scripts/validate_episode.py \
  sample_data/generated_episode \
  --require-all-input-types
```

The installed equivalents are:

```bash
hd-epic-processor generate-mock --output sample_data/generated_episode --media-backend stdlib
hd-epic-processor validate sample_data/generated_episode --require-all-input-types
```

Output directories must not already exist. The generator deliberately refuses to overwrite them.

### Media backends

- `stdlib` is the default. It writes valid YUV4MPEG2 (`.y4m`) primary and prompt videos with `codec=rawvideo`, a valid RGB PNG prompt, and mono 16-bit PCM WAV audio. No optional executable is needed, and the current C++ mock backend can decode its real pixels.
- `ffmpeg` requires an existing system FFmpeg with the `libx264` encoder and writes genuine H.264 MP4 video. Failure is reported; fake `.mp4` data is never written. The current app models compressed packet/decode stages for this asset but does not yet decode its pixels, so this is an explicit packaging experiment rather than the default end-to-end path.
- `auto` tries FFmpeg first and safely falls back to the standard-library Y4M implementation if FFmpeg or H.264 support is unavailable.

The package also exposes `extract_video_segment` and `extract_audio_segment` for local, user-authorized source files. Both invoke the system FFmpeg executable directly, perform no download, and refuse to overwrite an existing output path.

## Episode layout

```text
generated_episode/
├── manifest.json
├── timeline.jsonl
├── video/
│   └── primary.y4m          # or primary.mp4 with FFmpeg
├── images/
│   └── synthetic_target.png
├── masks/
├── prompt_videos/
│   └── demonstration.y4m    # or demonstration.mp4
├── audio/
│   └── synthetic_prompt.wav
└── metadata/
    └── synthetic_source.json
```

All paths in JSON are portable, forward-slash-separated paths relative to the episode root. Absolute paths, `..`, missing files, and symlinks escaping the episode root are rejected.

The generated provenance states that the media and events are synthetic, are not authentic HD-EPIC ground truth, and use no HD-EPIC bytes.

## Versioned protocol

The structural JSON Schemas are [`schemas/manifest.schema.json`](schemas/manifest.schema.json) and [`schemas/timeline-event.schema.json`](schemas/timeline-event.schema.json). They define each type-specific payload as well as the common envelope. Runtime validation is implemented without a `jsonschema` dependency and is jointly normative for path containment, media compatibility, timeline arithmetic, pixel bounds, asset existence, and other cross-file checks that JSON Schema alone cannot express.

The manifest declares exactly these six frozen v1 inputs, in this order:

```text
PRIMARY_VIDEO
ANNOTATION
TEXT
IMAGE
PROMPT_VIDEO
AUDIO
```

Every timeline line uses this envelope:

```json
{
  "schema_version": 1,
  "event_id": "event-000003",
  "trace_id": "experiment-01-event-000003",
  "type": "ANNOTATION",
  "role": "target_bbox",
  "source_pts_ns": 400000000,
  "duration_ns": 1400000000,
  "priority": 2,
  "payload": {
    "primitive": "bbox",
    "coordinate_space": "video_uv",
    "geometry": [0.22, 0.28, 0.55, 0.72],
    "label": "synthetic target"
  }
}
```

Timeline records must be sorted by `source_pts_ns`; IDs must be unique; events may not extend past primary-video duration; and prompt-video intervals may not overlap. A valid general episode may use a subset of the declared types, while `--require-all-input-types` requires all six for integration fixtures.

Annotation primitives are `bbox`, `mask`, `point`, `arrow`, `polyline`, `region`, and `anchor`. Coordinate spaces are `video_uv`, `video_pixel`, `view_space`, and `world`. Normalized `video_uv` coordinates must remain in `[0, 1]`; pixel coordinates must fit the declared primary-video dimensions; bounding boxes must satisfy `xmin < xmax` and `ymin < ymax`. Mask events reference their asset with `mask_path` (the compatibility aliases `path` and `asset_path` are also accepted).

Text payloads select `visual`, `speech`, or `both`. Images are PNG, JPEG, or WebP. Schema v1 permits only one active prompt video at a time.

## Local HD-EPIC annotation adapters

`hd_epic_processor.hd_epic` loads local JSON, JSONL, and CSV files. The explicitly supported public annotation shapes are:

- Narration rows with `video_id`, `narration`, `start_timestamp`, and `end_timestamp`, converted to generic `TEXT` events.
- Movement records with `assoc_info` / `time_segment` and `mask_info` entries containing `frame_number`, `bbox=[xmin,ymin,xmax,ymax]`, and optional `fixture`, converted to normalized generic `ANNOTATION` bbox events.

`TimestampNormalizer` accepts HD-EPIC-style `HH:MM:SS.SSS`, seconds, milliseconds, microseconds, integer nanoseconds, and media PTS plus a rational time base. `SegmentSelection` clips overlapping generic events and rebases them to episode PTS zero.

These adapters do not imply that arbitrary releases or every annotation family is supported. Inspect the selected official file and validate its converted output. Dataset concepts such as narrations, gaze, movements, and fixtures never become new application input types.

Package one locally downloaded H.264 MP4 with its supported official narration
and scene/object-movement annotations:

```bash
hd-epic-processor package-hd-epic \
  --video data_processor/dataset/video/P01-20240202-110250.mp4 \
  --narrations data_processor/dataset/annotation/narrations-and-action-segments/HD_EPIC_Narrations.pkl \
  --movement-associations data_processor/dataset/annotation/scene-and-object-movements/assoc_info.json \
  --movement-masks data_processor/dataset/annotation/scene-and-object-movements/mask_info.json \
  --output data_processor/processed_episodes/P01-20240202-110250
```

The command performs no network access, refuses to overwrite an output
directory, and validates a non-fragmented MP4's AVC configuration, required
sample tables, `mdat`-backed chunk ranges, and length-prefixed NAL framing
without FFmpeg. Validation defensively caps a video track at 10,000,000 samples;
constant-size `stsz` tables stay O(1), while explicit sizes are streamed in
64 KiB blocks. It then copies the primary video into a self-contained episode,
converts only the documented annotation families, and validates before
atomically publishing the output. Reading the official pickle requires the
optional `pandas` dependency (`pip install -e 'data_processor[hd-epic]'`) and
must only be done with a trusted official annotation file. Coordinates just
outside the encoded video frame are clamped and counted in
`metadata/source.json`. Keep both `dataset/` and `processed_episodes/` ignored
by Git.

## Camera tracking and annotation-following data

For a selected video, download only the closed-loop trajectory, online RGB
camera calibration, and SLAM summary. The P01 example transfers 26,016,248
compressed bytes from a 482,499,714-byte sequence archive; semidense points and
observations are deliberately excluded:

```bash
hd-epic-processor download-tracking-data \
  --video-id P01-20240202-110250 \
  --output data_processor/dataset/tracking/P01-20240202-110250 \
  --max-download 64MiB
```

Add the downloaded source and the official MP4-to-VRS frame map while packaging:

```bash
hd-epic-processor package-hd-epic \
  --video data_processor/dataset/video/P01-20240202-110250.mp4 \
  --narrations data_processor/dataset/annotation/narrations-and-action-segments/HD_EPIC_Narrations.pkl \
  --movement-associations data_processor/dataset/annotation/scene-and-object-movements/assoc_info.json \
  --movement-masks data_processor/dataset/annotation/scene-and-object-movements/mask_info.json \
  --tracking-data data_processor/dataset/tracking/P01-20240202-110250 \
  --mp4-to-vrs-time-map data_processor/dataset/video/P01-20240202-110250_mp4_to_vrs_time_ns.csv \
  --output data_processor/processed_episodes/P01-20240202-110250-tracking
```

The resulting optional `tracking_data` manifest section references:

- `tracking/camera_calibration.json`: `FisheyeRadTanThinPrism` RGB intrinsics,
  the natural-view clockwise image rotation,
  2880-to-video parameter scaling, and `T_device_camera`;
- `tracking/camera_poses.jsonl`: one record per MP4 frame, containing the
  nearest valid `T_world_device` and derived `T_world_camera` or an explicit
  invalid reason;
- `tracking/mp4_to_vrs_time_ns.csv`: the copied official frame-time mapping;
- `tracking/object_tracks.jsonl`: movement `track_id`, interval, endpoint 2D
  boxes, endpoint 3D world positions, and fixtures.

HD-EPIC supplies 2D/3D object positions at movement endpoints, not a ground-
truth position for every intervening frame. The sidecar therefore declares
linear interpolation between endpoints as approximate. Camera pose and
intrinsics support viewpoint compensation, but they cannot recover the true
trajectory of an object moving in a hand. The C++ application currently ignores
these optional sidecars; renderer-side fisheye projection and track sampling are
still required before the app itself displays world-following annotations.

## Preview processed bbox annotations

The optional preview command validates a processed episode before opening its
H.264 primary video, then uses OpenCV to draw active `bbox` annotations in
`video_uv` coordinates. Other annotation primitives and coordinate spaces are
reported as skipped. Bounding-box labels are always drawn, `--show-text`
additionally overlays active timeline `TEXT` events, and bbox labels can be
restricted by repeating `--label`. Overlays are composed on each decoded
source-resolution frame before the window/export frame is resized to fit
within 1280x720.

With Windows 11 WSLg, open an interactive window from the WSL shell:

```bash
hd-epic-processor preview-annotations \
  data_processor/processed_episodes/P01-20240202-110250 \
  --start auto \
  --duration 20 \
  --show \
  --show-text
```

Space pauses or resumes playback, Escape or Q quits, and the left/right arrow
keys request a five-second seek, clamped to the interval selected by `--start`
and `--duration`. After a seek, the tool verifies OpenCV's reported next-frame
position and decodes forward when the backend lands earlier. It fails instead
of presenting frames under incorrect timestamps if position or monotonic
progress cannot be verified. WSLg normally supplies the display connection; no
OpenXR runtime or GPU renderer is involved.

For WSL without a usable GUI, write a short annotated MP4 directly to a new
path on the Windows filesystem, then open it with a Windows video player:

```bash
hd-epic-processor preview-annotations \
  data_processor/processed_episodes/P01-20240202-110250 \
  --start auto \
  --duration 20 \
  --output /mnt/c/Users/USERNAME/Downloads/P01-annotation-preview.mp4 \
  --show-text \
  --label cabinet
```

`--start auto` begins at the earliest supported bbox that passes the label
filter. Every `--output` export is rendered in a separate forward-only pass
over the selected interval. If `--show` is also used, the export starts after
the window closes; pausing, seeking, or quitting the window does not reorder or
truncate the MP4. Frames are selected in timeline order from the validated
manifest frame rate, and event activation, bbox colors, and overlay placement
are deterministic for the same episode and options. The MP4 is encoded by the
installed OpenCV backend, so byte-for-byte identical files are not guaranteed
across OpenCV builds or platforms.

The command never overwrites an existing output or modifies the source
episode. It exits with an error instead of publishing an empty or unannotated
preview. Its final stdout line is a JSON summary of decoded frames, rendered
annotations, labels, skipped unsupported annotations, output path, and GUI
usage.

This is a minimal Python/OpenCV inspection tool. It does **not** mean the C++
application implements real H.264 decoding, Vulkan or OpenXR rendering,
production annotation composition, audio, or `PromptVideo` playback.

## Guarded subset policy

Use the official annotation repository and downloader documentation only:

- <https://github.com/hd-epic/hd-epic-annotations>
- <https://github.com/hd-epic/hd-epic-downloader>

Complete registration, authentication, license acceptance, and any required approval yourself for all restricted or bulk dataset components. The `download-tracking-data` command is limited to the public official host and three members from one mapped sequence. For any other proposed transfer, determine the exact expected size first; the standalone local guard performs no network request and fails closed when size is unknown:

```bash
hd-epic-processor check-download-size \
  --expected 240MiB \
  --max 512MiB \
  --label selected-video.mp4
```

The JSON result includes `network_access_performed: false`. Passing this standalone check does not start a transfer; it only proves the proposed size is within the configured ceiling. Never select a complete participant archive or full dataset, and keep raw data/download caches outside Git.

## Python API sketch

```python
from hd_epic_processor.hd_epic import narration_to_text_event
from hd_epic_processor.timestamps import TimestampNormalizer
from hd_epic_processor.validator import validate_episode

origin = TimestampNormalizer.from_value("00:01:20.000", "clock")
event = narration_to_text_event(
    narration_row,
    origin,
    event_id="narration-0001",
)

report = validate_episode("sample_data/generated_episode")
print(report.event_count)
```

## What is and is not tested

The processor tests are CPU-only. They cover timestamp normalization, official-shape adapters, segment clipping, size refusal, schema and primary-video metadata, exact input vocabulary, event ordering, coordinate validation, prompt-video exclusivity, text parsing, safe asset resolution, missing assets, real media signatures, CLI behavior, and non-destructive generation.

No test here downloads HD-EPIC, validates dataset credentials, proves an arbitrary source-video codec works, measures media quality, plays sound through a device, uses a GPU, or exercises OpenXR/Monado/ILLIXR/Android XR.
