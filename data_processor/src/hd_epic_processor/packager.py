"""Package synthetic or adapted data into a self-contained v1 episode."""

from __future__ import annotations

from dataclasses import asdict, dataclass
import json
from pathlib import Path
import shutil
import tempfile
from typing import Any, Mapping

from .constants import INPUT_TYPES, SCHEMA_VERSION, InputType
from .errors import AnnotationAdapterError
from .hd_epic import (
    SegmentSelection,
    load_narration_records,
    movement_to_bbox_events,
    narration_to_text_event,
    select_overlapping_events,
)
from .media import GeneratedMedia, generate_mock_media, probe_mp4_video
from .timestamps import TimestampNormalizer, seconds_to_ns
from .tracking import write_camera_tracking_data
from .validator import ValidationReport, validate_episode


@dataclass(frozen=True)
class MockEpisodeConfig:
    """Small defaults intended for CPU-only tests and source control hygiene."""

    episode_id: str = "synthetic_kitchen_replay_001"
    primary_width: int = 160
    primary_height: int = 90
    frame_rate: int = 10
    duration_ns: int = 3_000_000_000
    prompt_width: int = 96
    prompt_height: int = 54
    prompt_duration_ns: int = 1_000_000_000
    audio_duration_ns: int = 800_000_000

    def validate(self) -> None:
        dimensions = (self.primary_width, self.primary_height, self.prompt_width, self.prompt_height)
        if any(value <= 0 or value % 2 for value in dimensions):
            raise ValueError("mock YUV420 video dimensions must be positive even integers")
        if self.frame_rate <= 0:
            raise ValueError("frame_rate must be positive")
        if self.duration_ns < 2_500_000_000:
            raise ValueError("mock duration must be at least 2.5 seconds to contain all events")
        if not 0 < self.prompt_duration_ns <= self.duration_ns - 1_250_000_000:
            raise ValueError("prompt duration must fit from its event start within the primary video")
        if not 0 < self.audio_duration_ns <= self.duration_ns - 500_000_000:
            raise ValueError("audio duration must fit from its event start within the primary video")


def _relative(root: Path, path: Path) -> str:
    return path.relative_to(root).as_posix()


def _event(
    sequence: int,
    event_type: InputType,
    role: str,
    source_pts_ns: int,
    duration_ns: int,
    payload: Mapping[str, Any],
    *,
    priority: int = 1,
) -> dict[str, Any]:
    event_id = f"event-{sequence:06d}"
    return {
        "schema_version": SCHEMA_VERSION,
        "event_id": event_id,
        "trace_id": f"synthetic-experiment-01-{event_id}",
        "type": event_type.value,
        "role": role,
        "source_pts_ns": source_pts_ns,
        "duration_ns": duration_ns,
        "priority": priority,
        "payload": dict(payload),
    }


def _build_timeline(root: Path, media: GeneratedMedia, config: MockEpisodeConfig) -> list[dict[str, Any]]:
    events = [
        _event(
            1,
            InputType.PRIMARY_VIDEO,
            "egocentric_camera_input",
            0,
            config.duration_ns,
            {"asset_path": _relative(root, media.primary.path), "media_role": "egocentric_camera_input"},
            priority=0,
        ),
        _event(
            2,
            InputType.TEXT,
            "instruction",
            250_000_000,
            1_750_000_000,
            {
                "text": "Synthetic demo: place the highlighted item in the target area.",
                "presentation": "both",
                "synthetic": True,
            },
            priority=2,
        ),
        _event(
            3,
            InputType.ANNOTATION,
            "target_bbox",
            400_000_000,
            1_400_000_000,
            {
                "primitive": "bbox",
                "coordinate_space": "video_uv",
                "geometry": [0.22, 0.28, 0.55, 0.72],
                "label": "synthetic target",
                "synthetic": True,
            },
            priority=2,
        ),
        _event(
            4,
            InputType.AUDIO,
            "prerecorded_tts_prompt",
            500_000_000,
            config.audio_duration_ns,
            {
                "path": _relative(root, media.audio_path),
                "codec": "pcm_s16le",
                "sample_rate_hz": media.audio_sample_rate_hz,
                "channels": media.audio_channels,
                "synthetic": True,
            },
            priority=2,
        ),
        _event(
            5,
            InputType.ANNOTATION,
            "gaze_point",
            700_000_000,
            1_000_000_000,
            {
                "primitive": "point",
                "coordinate_space": "video_uv",
                "geometry": [0.63, 0.44],
                "label": "synthetic gaze point",
                "synthetic": True,
            },
            priority=3,
        ),
        _event(
            6,
            InputType.IMAGE,
            "target_object_crop",
            1_000_000_000,
            1_500_000_000,
            {
                "path": _relative(root, media.image_path),
                "format": "png",
                "placement": "fixed_prompt_panel",
                "synthetic": True,
            },
            priority=1,
        ),
        _event(
            7,
            InputType.PROMPT_VIDEO,
            "action_demonstration",
            1_250_000_000,
            config.prompt_duration_ns,
            {
                "path": _relative(root, media.prompt.path),
                "container": media.prompt.container,
                "codec": media.prompt.codec,
                "placement": "picture_in_picture",
                "audio_enabled": False,
                "synthetic": True,
            },
            priority=1,
        ),
    ]
    return sorted(events, key=lambda item: (item["source_pts_ns"], item["event_id"]))


def _write_episode(root: Path, config: MockEpisodeConfig, media_backend: str, ffmpeg_executable: str) -> None:
    media = generate_mock_media(
        root,
        primary_width=config.primary_width,
        primary_height=config.primary_height,
        frame_rate=config.frame_rate,
        primary_duration_ns=config.duration_ns,
        prompt_width=config.prompt_width,
        prompt_height=config.prompt_height,
        prompt_duration_ns=config.prompt_duration_ns,
        audio_duration_ns=config.audio_duration_ns,
        backend=media_backend,
        ffmpeg_executable=ffmpeg_executable,
    )
    manifest = {
        "schema_version": SCHEMA_VERSION,
        "episode_id": config.episode_id,
        "provenance": {
            "source_type": "synthetic",
            "authentic_hd_epic_ground_truth": False,
            "description": (
                "Legally redistributable generated test media and synthetic events; "
                "not authentic HD-EPIC footage, annotations, gaze, narration, or audio."
            ),
            "media_generation_backend": media.backend,
        },
        "input_types": list(INPUT_TYPES),
        "timeline_path": "timeline.jsonl",
        "primary_video": {
            "type": InputType.PRIMARY_VIDEO.value,
            "role": "egocentric_camera_input",
            "path": _relative(root, media.primary.path),
            "container": media.primary.container,
            "codec": media.primary.codec,
            "width": media.primary.width,
            "height": media.primary.height,
            "frame_rate": float(media.primary.frame_rate),
            "time_base": "1/1000000000",
            "start_pts_ns": 0,
            "duration_ns": media.primary.duration_ns,
            "camera_model": {"projection": "unknown_or_pinhole", "intrinsics_available": False},
        },
    }
    timeline = _build_timeline(root, media, config)
    (root / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    (root / "timeline.jsonl").write_text(
        "".join(json.dumps(event, separators=(",", ":"), sort_keys=True) + "\n" for event in timeline),
        encoding="utf-8",
    )
    source_metadata = {
        "schema_version": SCHEMA_VERSION,
        "source": "synthetic_generator",
        "authentic_hd_epic_ground_truth": False,
        "generator_config": asdict(config),
        "notice": "No HD-EPIC dataset bytes were downloaded or used.",
    }
    (root / "metadata" / "synthetic_source.json").write_text(
        json.dumps(source_metadata, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )


def generate_mock_episode(
    output_dir: str | Path,
    *,
    config: MockEpisodeConfig | None = None,
    media_backend: str = "stdlib",
    ffmpeg_executable: str = "ffmpeg",
) -> ValidationReport:
    """Atomically generate and validate one complete six-input mock episode.

    Existing targets are never overwritten. This prevents a typo from deleting
    local dataset files or a previously processed episode.
    """

    settings = config or MockEpisodeConfig()
    settings.validate()
    destination = Path(output_dir).expanduser().absolute()
    if destination.exists():
        raise FileExistsError(f"refusing to overwrite existing output: {destination}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=f".{destination.name}.building-", dir=destination.parent) as temporary:
        staging = Path(temporary) / "episode"
        staging.mkdir()
        _write_episode(staging, settings, media_backend, ffmpeg_executable)
        validate_episode(staging, require_all_input_types=True)
        staging.rename(destination)
    return validate_episode(destination, require_all_input_types=True)


def _load_video_group(path: Path, video_id: str, label: str) -> Mapping[str, Any]:
    if not path.is_file():
        raise FileNotFoundError(path)
    try:
        decoded = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise AnnotationAdapterError(f"cannot parse {label} JSON {path}: {exc}") from exc
    if not isinstance(decoded, Mapping):
        raise AnnotationAdapterError(f"{label} must be a JSON object grouped by video_id")
    group = decoded.get(video_id)
    if not isinstance(group, Mapping):
        raise AnnotationAdapterError(f"{label} does not contain video_id {video_id}")
    return group


def _build_movement_events(
    association_path: Path,
    mask_path: Path,
    *,
    video_id: str,
    width: int,
    height: int,
    frame_rate: float,
) -> tuple[list[dict[str, Any]], list[dict[str, Any]], int, int]:
    associations = _load_video_group(association_path, video_id, "movement associations")
    masks = _load_video_group(mask_path, video_id, "movement masks")
    events: list[dict[str, Any]] = []
    object_tracks: list[dict[str, Any]] = []
    clamped_count = 0
    empty_track_count = 0

    for association_id in sorted(associations, key=str):
        association = associations[association_id]
        if not isinstance(association, Mapping):
            raise AnnotationAdapterError(f"movement association {association_id} must be an object")
        name = str(association.get("name", "")).strip()
        tracks = association.get("tracks")
        if not name or not isinstance(tracks, list):
            raise AnnotationAdapterError(f"movement association {association_id} has invalid name or tracks")
        for track_index, track in enumerate(tracks):
            if not isinstance(track, Mapping):
                raise AnnotationAdapterError(f"movement track {association_id}[{track_index}] must be an object")
            track_id = str(track.get("track_id", "")).strip()
            mask_ids = track.get("masks")
            if not track_id or not isinstance(mask_ids, list):
                raise AnnotationAdapterError(f"movement track {association_id}[{track_index}] is incomplete")
            if not mask_ids:
                empty_track_count += 1
                continue
            prepared_masks: list[dict[str, Any]] = []
            for mask_id in mask_ids:
                mask_record = masks.get(str(mask_id))
                if not isinstance(mask_record, Mapping):
                    raise AnnotationAdapterError(f"movement mask {mask_id} referenced by {track_id} is missing")
                prepared = dict(mask_record)
                bbox = prepared.get("bbox")
                if not isinstance(bbox, list) or len(bbox) != 4:
                    raise AnnotationAdapterError(f"movement mask {mask_id} has an invalid bbox")
                try:
                    raw_bbox = [float(value) for value in bbox]
                except (TypeError, ValueError) as exc:
                    raise AnnotationAdapterError(f"movement mask {mask_id} bbox is not numeric") from exc
                clamped_bbox = [
                    min(max(raw_bbox[0], 0.0), float(width)),
                    min(max(raw_bbox[1], 0.0), float(height)),
                    min(max(raw_bbox[2], 0.0), float(width)),
                    min(max(raw_bbox[3], 0.0), float(height)),
                ]
                if clamped_bbox != raw_bbox:
                    clamped_count += 1
                if clamped_bbox[0] >= clamped_bbox[2] or clamped_bbox[1] >= clamped_bbox[3]:
                    raise AnnotationAdapterError(f"movement mask {mask_id} bbox has no area inside the video frame")
                prepared["bbox"] = clamped_bbox
                prepared["source_mask_id"] = str(mask_id)
                if "3d_location" in prepared:
                    world_position = prepared["3d_location"]
                    if (
                        not isinstance(world_position, list)
                        or len(world_position) != 3
                        or any(
                            isinstance(value, bool) or not isinstance(value, (int, float))
                            for value in world_position
                        )
                    ):
                        raise AnnotationAdapterError(f"movement mask {mask_id} has an invalid 3d_location")
                    prepared["3d_location"] = [float(value) for value in world_position]
                prepared_masks.append(prepared)

            record = {
                "object": name,
                "assoc_info": {
                    "time_segment": track.get("time_segment"),
                    "mask_info": prepared_masks,
                },
            }
            converted = movement_to_bbox_events(
                record,
                TimestampNormalizer(0),
                video_width=width,
                video_height=height,
                frame_rate=frame_rate,
                event_id_prefix=f"movement-{track_id}",
                trace_id_prefix=f"movement-{track_id}",
            )
            keyframes: list[dict[str, Any]] = []
            for sample_index, (prepared, event) in enumerate(zip(prepared_masks, converted)):
                payload = event["payload"]
                payload.update(
                    track_id=track_id,
                    association_id=str(association_id),
                    track_sample_index=sample_index,
                    track_sample_role=(
                        "movement_start"
                        if sample_index == 0
                        else "movement_end"
                        if sample_index == len(prepared_masks) - 1
                        else "intermediate"
                    ),
                    source_mask_id=prepared["source_mask_id"],
                )
                world_position = prepared.get("3d_location")
                if world_position is not None:
                    payload["world_position_m"] = world_position
                fixture = prepared.get("fixture")
                if isinstance(fixture, str) and fixture.strip():
                    payload["fixture"] = fixture
                keyframe = {
                    "frame_index": int(prepared["frame_number"]),
                    "source_pts_ns": event["source_pts_ns"],
                    "bbox_video_uv": payload["geometry"],
                    "source_mask_id": prepared["source_mask_id"],
                }
                if world_position is not None:
                    keyframe["world_position_m"] = world_position
                if isinstance(fixture, str) and fixture.strip():
                    keyframe["fixture"] = fixture
                keyframes.append(keyframe)
            events.extend(converted)

            time_segment = track.get("time_segment")
            if (
                isinstance(time_segment, list)
                and len(time_segment) == 2
                and not any(isinstance(value, bool) for value in time_segment)
            ):
                try:
                    track_start_ns = seconds_to_ns(time_segment[0])
                    track_end_ns = seconds_to_ns(time_segment[1])
                except (TypeError, ValueError) as exc:
                    raise AnnotationAdapterError(f"movement track {track_id} has an invalid time_segment") from exc
            else:
                track_start_ns = keyframes[0]["source_pts_ns"]
                track_end_ns = keyframes[-1]["source_pts_ns"]
            if track_end_ns <= track_start_ns:
                raise AnnotationAdapterError(f"movement track {track_id} has a non-positive time segment")
            object_tracks.append(
                {
                    "schema_version": SCHEMA_VERSION,
                    "track_id": track_id,
                    "association_id": str(association_id),
                    "label": name,
                    "source_pts_ns": track_start_ns,
                    "duration_ns": track_end_ns - track_start_ns,
                    "coordinate_system": "hd_epic_multi_slam_world",
                    "keyframes": keyframes,
                    "interpolation": {
                        "bbox": "linear_between_endpoint_annotations",
                        "world_position": "linear_between_endpoint_annotations",
                        "is_ground_truth_between_keyframes": False,
                    },
                }
            )
    object_tracks.sort(key=lambda item: (item["source_pts_ns"], item["track_id"]))
    return events, object_tracks, clamped_count, empty_track_count


def package_hd_epic_episode(
    output_dir: str | Path,
    *,
    video_path: str | Path,
    narration_path: str | Path,
    movement_association_path: str | Path,
    movement_mask_path: str | Path,
    video_id: str | None = None,
    tracking_source_dir: str | Path | None = None,
    time_alignment_path: str | Path | None = None,
    native_calibration_width: int = 2880,
    native_calibration_height: int = 2880,
) -> ValidationReport:
    """Atomically package one local HD-EPIC video and supported annotations."""

    if (tracking_source_dir is None) != (time_alignment_path is None):
        raise ValueError("tracking_source_dir and time_alignment_path must be provided together")
    source_video = Path(video_path).expanduser().absolute()
    selected_video_id = (video_id or source_video.stem).strip()
    if not selected_video_id:
        raise ValueError("video_id must be non-empty")
    if native_calibration_width <= 0 or native_calibration_height <= 0:
        raise ValueError("native calibration dimensions must be positive")
    media = probe_mp4_video(source_video)
    duration = media.duration_ns
    selection = SegmentSelection(selected_video_id, start_ns=0, duration_ns=duration)

    narration_rows = load_narration_records(narration_path)
    narration_events: list[dict[str, Any]] = []
    for row in narration_rows:
        if str(row.get("video_id", "")) != selected_video_id:
            continue
        narration_events.append(
            narration_to_text_event(
                row,
                TimestampNormalizer(0),
                event_id=f"narration-{len(narration_events) + 1:06d}",
                trace_id=f"{selected_video_id}-narration-{len(narration_events) + 1:06d}",
            )
        )
    if not narration_events:
        raise AnnotationAdapterError(f"narration annotations do not contain video_id {selected_video_id}")

    movement_events, object_tracks, clamped_count, empty_track_count = _build_movement_events(
        Path(movement_association_path),
        Path(movement_mask_path),
        video_id=selected_video_id,
        width=media.width,
        height=media.height,
        frame_rate=media.frame_rate,
    )
    selected_annotations = select_overlapping_events(
        [*narration_events, *movement_events],
        selection,
    )
    primary_path = "video/primary.mp4"
    primary_event = {
        "schema_version": SCHEMA_VERSION,
        "event_id": "primary-video-000001",
        "trace_id": f"{selected_video_id}-primary-video",
        "type": InputType.PRIMARY_VIDEO.value,
        "role": "egocentric_camera_input",
        "source_pts_ns": 0,
        "duration_ns": duration,
        "priority": 0,
        "payload": {"asset_path": primary_path, "media_role": "egocentric_camera_input"},
    }
    timeline = sorted(
        [primary_event, *selected_annotations],
        key=lambda event: (event["source_pts_ns"], event["event_id"]),
    )
    manifest = {
        "schema_version": SCHEMA_VERSION,
        "episode_id": selected_video_id,
        "provenance": {
            "source_type": "hd_epic_subset",
            "authentic_hd_epic_ground_truth": True,
            "description": (
                "Locally packaged HD-EPIC subset with official narration and "
                "scene/object-movement annotations."
            ),
        },
        "input_types": list(INPUT_TYPES),
        "timeline_path": "timeline.jsonl",
        "primary_video": {
            "type": InputType.PRIMARY_VIDEO.value,
            "role": "egocentric_camera_input",
            "path": primary_path,
            "container": "mp4",
            "codec": media.codec,
            "width": media.width,
            "height": media.height,
            "frame_rate": media.frame_rate,
            "time_base": "1/1000000000",
            "start_pts_ns": 0,
            "duration_ns": duration,
            "camera_model": {"projection": "unknown_or_pinhole", "intrinsics_available": False},
        },
    }
    source_metadata = {
        "schema_version": SCHEMA_VERSION,
        "source": "local_hd_epic_subset",
        "video_id": selected_video_id,
        "media": {
            "frame_count": media.frame_count,
            "frame_rate": media.frame_rate,
            "width": media.width,
            "height": media.height,
            "duration_ns": media.duration_ns,
        },
        "included_annotation_families": ["narrations", "scene_and_object_movements"],
        "annotation_counts": {
            "narration_events": sum(event["type"] == InputType.TEXT.value for event in selected_annotations),
            "movement_bbox_events": sum(
                event["type"] == InputType.ANNOTATION.value for event in selected_annotations
            ),
            "movement_bboxes_clamped_to_video_bounds": clamped_count,
            "movement_tracks_without_bboxes_skipped": empty_track_count,
        },
    }
    source_metadata["object_track_count"] = len(object_tracks)

    destination = Path(output_dir).expanduser().absolute()
    if destination.exists():
        raise FileExistsError(f"refusing to overwrite existing output: {destination}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=f".{destination.name}.building-", dir=destination.parent) as temporary:
        staging = Path(temporary) / "episode"
        (staging / "video").mkdir(parents=True)
        (staging / "metadata").mkdir()
        if tracking_source_dir is not None and time_alignment_path is not None:
            tracking_report = write_camera_tracking_data(
                tracking_source_dir,
                time_alignment_path,
                staging / "tracking",
                video_width=media.width,
                video_height=media.height,
                frame_count=media.frame_count,
                native_calibration_width=native_calibration_width,
                native_calibration_height=native_calibration_height,
            )
            object_tracks_path = staging / "tracking" / "object_tracks.jsonl"
            object_tracks_path.write_text(
                "".join(
                    json.dumps(track, separators=(",", ":"), sort_keys=True) + "\n"
                    for track in object_tracks
                ),
                encoding="utf-8",
            )
            manifest["primary_video"]["camera_model"] = {
                "projection": "unknown",
                "intrinsics_available": True,
                "model_name": "FisheyeRadTanThinPrism",
                "calibration_path": "tracking/camera_calibration.json",
            }
            manifest["tracking_data"] = {
                "coordinate_system": "hd_epic_multi_slam_world",
                "pose_reference": "camera-rgb",
                "time_alignment_path": "tracking/mp4_to_vrs_time_ns.csv",
                "camera_calibration_path": "tracking/camera_calibration.json",
                "camera_poses_path": "tracking/camera_poses.jsonl",
                "object_tracks_path": "tracking/object_tracks.jsonl",
                "frame_count": tracking_report.frame_count,
                "valid_pose_count": tracking_report.valid_pose_count,
                "invalid_pose_count": tracking_report.invalid_pose_count,
            }
            source_metadata["tracking"] = {
                "camera_pose_sampling": "nearest closed-loop pose to each MP4 frame",
                "maximum_pose_delta_us": tracking_report.maximum_pose_delta_us,
                "valid_pose_count": tracking_report.valid_pose_count,
                "invalid_pose_count": tracking_report.invalid_pose_count,
                "first_valid_frame_index": tracking_report.first_valid_frame_index,
                "last_valid_frame_index": tracking_report.last_valid_frame_index,
                "object_tracks_with_world_keyframes": sum(
                    any("world_position_m" in keyframe for keyframe in track["keyframes"])
                    for track in object_tracks
                ),
                "interpolation_warning": (
                    "HD-EPIC supplies movement endpoint positions; positions between endpoints "
                    "are explicitly marked as approximate linear interpolation."
                ),
            }
        shutil.copy2(source_video, staging / primary_path)
        (staging / "manifest.json").write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        (staging / "timeline.jsonl").write_text(
            "".join(
                json.dumps(event, separators=(",", ":"), sort_keys=True) + "\n" for event in timeline
            ),
            encoding="utf-8",
        )
        (staging / "metadata" / "source.json").write_text(
            json.dumps(source_metadata, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        validate_episode(staging)
        staging.rename(destination)
    return validate_episode(destination)
