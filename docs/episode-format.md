# Processed episode format (schema version 1)

This document describes the application-facing contract. The JSON schemas and
the dependency-free processor/application validators jointly define exact
required fields and cross-file invariants.

## Layout

```text
episode/
├── manifest.json
├── timeline.jsonl
├── video/primary.mp4        # or primary.y4m for the mock fallback
├── images/
├── masks/
├── prompt_videos/
├── audio/
├── tracking/                  # optional camera/object tracking sidecars
│   ├── camera_calibration.json
│   ├── camera_poses.jsonl
│   ├── mp4_to_vrs_time_ns.csv
│   └── object_tracks.jsonl
└── metadata/
```

An episode is portable: every asset reference is relative to its root, original
HD-EPIC filesystem paths are absent, and validation rejects a path that resolves
outside the episode. Optional directories can be absent when unused.

## Manifest

The manifest has one primary video. A representative record is:

```json
{
  "schema_version": 1,
  "episode_id": "mock_sample_001",
  "provenance": {
    "source_type": "synthetic",
    "authentic_hd_epic_ground_truth": false,
    "description": "Generated test data; not HD-EPIC ground truth"
  },
  "input_types": [
    "PRIMARY_VIDEO", "ANNOTATION", "TEXT", "IMAGE", "PROMPT_VIDEO", "AUDIO"
  ],
  "timeline_path": "timeline.jsonl",
  "primary_video": {
    "type": "PRIMARY_VIDEO",
    "role": "egocentric_camera_input",
    "path": "video/primary.mp4",
    "container": "mp4",
    "codec": "h264",
    "width": 1920,
    "height": 1080,
    "frame_rate": 30.0,
    "time_base": "1/1000000000",
    "start_pts_ns": 0,
    "duration_ns": 30000000000,
    "camera_model": {
      "projection": "unknown_or_pinhole",
      "intrinsics_available": false
    }
  }
}
```

Field names and enum spelling must follow the checked-in schema even if a
narrative example differs. Required invariants include:

- schema version is `1` and episode id is stable/non-empty;
- `input_types` is the frozen six-value array in protocol order;
- `timeline_path` names the root-contained JSONL stream;
- type is `PRIMARY_VIDEO` and role is `egocentric_camera_input`;
- geometry, frame rate, time base, and duration are positive;
- `start_pts_ns` is normally zero; and
- the primary asset exists and remains under the episode root.

The schema's provenance marker must identify generated content as synthetic.
Synthetic data is never described as HD-EPIC ground truth.

### Optional tracking data

An HD-EPIC subset may add a `tracking_data` object to the manifest. It names
four episode-relative assets, declares the `hd_epic_multi_slam_world`
coordinate system and `camera-rgb` pose reference, and records valid/invalid
pose counts. When present, `primary_video.camera_model.intrinsics_available` is
true and its `calibration_path` matches the tracking declaration.

`camera_calibration.json` contains the RGB `FisheyeRadTanThinPrism` model,
`T_device_camera`, and the clockwise image rotation needed to map Project
Aria's sideways raw sensor coordinates to the natural-view primary video.
Legacy schema-v1 sidecars without the rotation field use 90 degrees clockwise.
`camera_poses.jsonl` contains exactly one row per MP4 frame; valid rows provide
both `T_world_device` and the composed `T_world_camera`, while uncovered frames
carry `valid=false` and an explicit reason. The official MP4-to-VRS timestamp
CSV is retained for provenance and reproducibility.

`object_tracks.jsonl` connects movement events by `track_id`. Each keyframe may
contain a normalized 2D bbox, 3D SLAM-world position, and fixture. HD-EPIC's
movement annotations provide endpoint locations rather than a dense object
trajectory, so interpolation is marked as approximate and must not be presented
as per-frame ground truth. The desktop application samples camera poses by
exact video `source_pts_ns`, hides invalid/missing/out-of-view projections, and
renders a projected world position only as an anchor and label. It interpolates
between world endpoints only when `is_ground_truth_between_keyframes` is
explicitly false and marks the resulting label `(approx.)`; it does not infer a
per-frame bbox from these sidecars.

## Timeline JSONL

Each non-empty line is one complete JSON event. Events are sorted by
`source_pts_ns`, with a deterministic tie-break such as event id.

```json
{
  "schema_version": 1,
  "event_id": "event-000142",
  "trace_id": "experiment-01-event-000142",
  "type": "ANNOTATION",
  "role": "target_bbox",
  "source_pts_ns": 18500000000,
  "duration_ns": 3000000000,
  "priority": 1,
  "payload": {
    "primitive": "bbox",
    "coordinate_space": "video_uv",
    "geometry": [0.42, 0.31, 0.57, 0.66],
    "label": "plate"
  }
}
```

Common envelope rules:

- timestamps and durations are integer nanoseconds on the primary timeline;
- duration is a positive integer;
- `event_id` is unique within the episode;
- `trace_id` supports correlation but is not a timestamp;
- priority provides deterministic arbitration; and
- asset paths are normalized, relative, and contained by the episode root.

The protocol contains exactly `PRIMARY_VIDEO`, `ANNOTATION`, `TEXT`, `IMAGE`,
`PROMPT_VIDEO`, and `AUDIO`. The primary record lives in the manifest; timed
events normally use the other five. A mock dispatcher can emit primary-source
stages so diagnostics demonstrate handling of all six types.

## Payload summary

### `ANNOTATION`

Contains a primitive, coordinate space, geometry or mask asset, and optional
style/label data. Protocol primitives are bbox, mask, point, arrow, polyline,
region, and anchor. Coordinate spaces are `video_uv`, `video_pixel`,
`view_space`, and `world`.

- `video_uv` coordinates are normalized to `[0,1]`.
- A bbox follows the schema's documented ordering and has positive area.
- A point or anchor has an `x,y` pair and may carry an optional third depth
  component; pixel bounds are applied to the image-plane pair.
- A polyline has at least two ordered 2D point pairs; a region has at least
  three ordered 2D point pairs so it defines a polygon.
- Pixel geometry is checked against primary-video dimensions.
- `world` is preserved but need not be rendered by version 1.

### `TEXT`

Contains UTF-8 content and delivery mode `visual`, `speech`, or `both`. Roles
include instruction, status, explanation, warning, caption, and question.
Speech delivery does not imply built-in synthesis; it can be paired with a
prerecorded audio event.

### `IMAGE`

References PNG, JPEG, or WebP content plus placement and role metadata. A future
decoded-RGBA representation can be added behind the same semantics.

### `PROMPT_VIDEO`

References a secondary picture-in-picture assistance clip. It never becomes the
master time source. Version 1 permits at most one active prompt and may ignore
its audio.

### `AUDIO`

References compressed audio or describes supported PCM. Audio playback uses a
host backend independent of the OpenXR graphics loop.

## Compatibility and validation

Readers reject unsupported major schema versions rather than guessing. A format
migration produces a new episode; the application never reparses original
source annotations.

Schema validation checks JSON shape, values, event ordering, coordinate ranges,
path containment, and asset presence. It does not probe compressed media, so it
does not prove the declared codec, geometry, duration, or time base matches the
file or can be decoded on the target platform. The current C++ CPU Y4M reader
also applies a 32-Mi-pixel allocation guard; larger media needs a future
streaming/hardware decoder rather than raising this guard blindly.
