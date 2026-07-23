"""Dependency-free validation for the processed episode v1 protocol."""

from __future__ import annotations

from dataclasses import dataclass
import json
import math
from pathlib import Path, PurePosixPath
import re
from typing import Any, Iterable, Mapping, Sequence

from .constants import (
    ANNOTATION_PRIMITIVES,
    COORDINATE_SPACES,
    IMAGE_FORMATS,
    INPUT_TYPES,
    SCHEMA_VERSION,
    TEXT_PRESENTATIONS,
    InputType,
)
from .errors import EpisodeValidationError


_EPISODE_ID_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$")
_TIMELINE_PATH_RE = re.compile(r"^[A-Za-z0-9._-]+(?:/[A-Za-z0-9._-]+)*\.jsonl$")
_INT32_MAX = (1 << 31) - 1
_INT64_MIN = -(1 << 63)
_INT64_MAX = (1 << 63) - 1
_MAX_FRAME_RATE = 1_000_000_000
_MAX_CPU_FRAME_PIXELS = 32 * 1024 * 1024


def _reject_duplicate_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON object key: {key}")
        result[key] = value
    return result


def _reject_nonfinite_json_constant(value: str) -> None:
    raise ValueError(f"non-standard JSON numeric constant: {value}")


@dataclass(frozen=True)
class ValidationReport:
    """Validated, parsed episode data."""

    episode_dir: Path
    manifest: Mapping[str, Any]
    events: tuple[Mapping[str, Any], ...]
    checked_assets: tuple[Path, ...]

    @property
    def event_count(self) -> int:
        return len(self.events)


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_number(value: Any) -> bool:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    if isinstance(value, int) and not (_INT64_MIN <= value <= _INT64_MAX):
        return False
    return math.isfinite(value)


def _require_object(value: Any, field: str, errors: list[str]) -> Mapping[str, Any]:
    if not isinstance(value, Mapping):
        errors.append(f"{field} must be an object")
        return {}
    return value


def _require_string(value: Any, field: str, errors: list[str]) -> str:
    if not isinstance(value, str) or not value.strip():
        errors.append(f"{field} must be a non-empty string")
        return ""
    return value


def _require_int(
    value: Any,
    field: str,
    errors: list[str],
    *,
    minimum: int | None = None,
    maximum: int | None = None,
) -> int:
    if not _is_int(value):
        errors.append(f"{field} must be an integer")
        return 0
    if minimum is not None and value < minimum:
        errors.append(f"{field} must be >= {minimum}")
    if maximum is not None and value > maximum:
        errors.append(f"{field} must be <= {maximum}")
    return value


def _validate_relative_path(value: Any, field: str, errors: list[str]) -> str:
    path_text = _require_string(value, field, errors)
    if not path_text:
        return ""
    if "\\" in path_text:
        errors.append(f"{field} must use portable forward slashes")
        return ""
    if "//" in path_text or path_text.endswith("/"):
        errors.append(f"{field} contains an unsafe empty path component")
        return ""
    path = PurePosixPath(path_text)
    if path.is_absolute() or path_text.startswith("/"):
        errors.append(f"{field} must be relative to the episode directory")
        return ""
    if any(part in {"", ".", ".."} for part in path.parts):
        errors.append(f"{field} contains an unsafe path component")
        return ""
    return path_text


def validate_manifest(manifest: Any) -> list[str]:
    """Return all structural errors in a decoded manifest object."""

    errors: list[str] = []
    root = _require_object(manifest, "manifest", errors)
    version_value = root.get("schema_version")
    version = _require_int(version_value, "schema_version", errors)
    if _is_int(version_value) and version != SCHEMA_VERSION:
        errors.append(f"schema_version must equal {SCHEMA_VERSION}")

    episode_id = _require_string(root.get("episode_id"), "episode_id", errors)
    if episode_id and _EPISODE_ID_RE.fullmatch(episode_id) is None:
        errors.append("episode_id must contain only letters, digits, '.', '_', or '-'")

    provenance = _require_object(root.get("provenance"), "provenance", errors)
    source_type = _require_string(provenance.get("source_type"), "provenance.source_type", errors)
    if source_type and source_type not in {"synthetic", "hd_epic_subset"}:
        errors.append("provenance.source_type must be 'synthetic' or 'hd_epic_subset'")
    authentic = provenance.get("authentic_hd_epic_ground_truth")
    if not isinstance(authentic, bool):
        errors.append("provenance.authentic_hd_epic_ground_truth must be a boolean")
    if source_type == "synthetic" and authentic is not False:
        errors.append("synthetic provenance cannot claim authentic HD-EPIC ground truth")
    _require_string(provenance.get("description"), "provenance.description", errors)

    declared_types = root.get("input_types")
    if declared_types != list(INPUT_TYPES):
        errors.append("input_types must declare exactly the six frozen v1 types in protocol order")

    timeline_path = _validate_relative_path(root.get("timeline_path"), "timeline_path", errors)
    if timeline_path and not timeline_path.endswith(".jsonl"):
        errors.append("timeline_path must name a JSONL file")
    elif timeline_path and _TIMELINE_PATH_RE.fullmatch(timeline_path) is None:
        errors.append("timeline_path may contain only portable letters, digits, '.', '_', '-', and '/' components")

    primary = _require_object(root.get("primary_video"), "primary_video", errors)
    if primary.get("type") != InputType.PRIMARY_VIDEO.value:
        errors.append("primary_video.type must be PRIMARY_VIDEO")
    if primary.get("role") != "egocentric_camera_input":
        errors.append("primary_video.role must be egocentric_camera_input")
    media_path = _validate_relative_path(primary.get("path"), "primary_video.path", errors)
    codec = _require_string(primary.get("codec"), "primary_video.codec", errors)
    container = _require_string(primary.get("container"), "primary_video.container", errors)
    if container and container not in {"mp4", "y4m"}:
        errors.append("primary_video.container must be mp4 or y4m")
    if container == "mp4" and codec not in {"h264", "avc1"}:
        errors.append("v1 MP4 primary video must use H.264")
    if container == "y4m" and codec != "rawvideo":
        errors.append("v1 Y4M primary video must use rawvideo")
    if media_path and container and Path(media_path).suffix.lower() != f".{container}":
        errors.append("primary_video path extension must match its container")

    width = _require_int(
        primary.get("width"),
        "primary_video.width",
        errors,
        minimum=1,
        maximum=_INT32_MAX,
    )
    height = _require_int(
        primary.get("height"),
        "primary_video.height",
        errors,
        minimum=1,
        maximum=_INT32_MAX,
    )
    if container == "y4m" and width > 0 and height > 0 and width * height > _MAX_CPU_FRAME_PIXELS:
        errors.append(
            f"primary_video Y4M dimensions exceed the CPU limit of {_MAX_CPU_FRAME_PIXELS} pixels"
        )
    frame_rate = primary.get("frame_rate")
    if not _is_number(frame_rate) or frame_rate <= 0:
        errors.append("primary_video.frame_rate must be a finite positive number")
    elif frame_rate > _MAX_FRAME_RATE:
        errors.append(f"primary_video.frame_rate must be <= {_MAX_FRAME_RATE}")
    time_base = _require_string(primary.get("time_base"), "primary_video.time_base", errors)
    if time_base != "1/1000000000":
        errors.append("primary_video.time_base must be '1/1000000000' in schema v1")
    start_pts_value = primary.get("start_pts_ns")
    start_pts_ns = _require_int(start_pts_value, "primary_video.start_pts_ns", errors)
    if _is_int(start_pts_value) and start_pts_ns != 0:
        errors.append("primary_video.start_pts_ns must be zero in schema v1")
    _require_int(
        primary.get("duration_ns"),
        "primary_video.duration_ns",
        errors,
        minimum=1,
        maximum=_INT64_MAX,
    )

    camera = _require_object(primary.get("camera_model"), "primary_video.camera_model", errors)
    projection = _require_string(camera.get("projection"), "primary_video.camera_model.projection", errors)
    if projection and projection not in {"unknown", "pinhole", "unknown_or_pinhole"}:
        errors.append("primary_video.camera_model.projection is unsupported")
    intrinsics_available = camera.get("intrinsics_available")
    if not isinstance(intrinsics_available, bool):
        errors.append("primary_video.camera_model.intrinsics_available must be a boolean")
    if intrinsics_available is True:
        _require_string(camera.get("model_name"), "primary_video.camera_model.model_name", errors)
        _validate_relative_path(
            camera.get("calibration_path"),
            "primary_video.camera_model.calibration_path",
            errors,
        )

    tracking_value = root.get("tracking_data")
    if tracking_value is not None:
        tracking = _require_object(tracking_value, "tracking_data", errors)
        if tracking.get("coordinate_system") != "hd_epic_multi_slam_world":
            errors.append("tracking_data.coordinate_system must be hd_epic_multi_slam_world")
        if tracking.get("pose_reference") != "camera-rgb":
            errors.append("tracking_data.pose_reference must be camera-rgb")
        for field in (
            "time_alignment_path",
            "camera_calibration_path",
            "camera_poses_path",
            "object_tracks_path",
        ):
            _validate_relative_path(tracking.get(field), f"tracking_data.{field}", errors)
        frame_count = _require_int(
            tracking.get("frame_count"),
            "tracking_data.frame_count",
            errors,
            minimum=1,
            maximum=_INT32_MAX,
        )
        valid_count = _require_int(
            tracking.get("valid_pose_count"),
            "tracking_data.valid_pose_count",
            errors,
            minimum=0,
            maximum=_INT32_MAX,
        )
        invalid_count = _require_int(
            tracking.get("invalid_pose_count"),
            "tracking_data.invalid_pose_count",
            errors,
            minimum=0,
            maximum=_INT32_MAX,
        )
        if all(_is_int(tracking.get(field)) for field in ("frame_count", "valid_pose_count", "invalid_pose_count")):
            if valid_count + invalid_count != frame_count:
                errors.append("tracking_data valid_pose_count + invalid_pose_count must equal frame_count")
        if intrinsics_available is not True:
            errors.append("tracking_data requires primary_video.camera_model.intrinsics_available=true")
        if camera.get("calibration_path") != tracking.get("camera_calibration_path"):
            errors.append("camera_model.calibration_path must match tracking_data.camera_calibration_path")
    return errors


def _geometry_xy_pairs(primitive: str, geometry: Sequence[Any]) -> tuple[tuple[Any, Any], ...]:
    """Return the image-plane x/y pairs without treating optional depth as y."""

    if primitive in {"point", "anchor"}:
        return ((geometry[0], geometry[1]),) if len(geometry) >= 2 else ()
    if primitive == "arrow" and len(geometry) == 6:
        return ((geometry[0], geometry[1]), (geometry[3], geometry[4]))
    return tuple((geometry[index], geometry[index + 1]) for index in range(0, len(geometry) - 1, 2))


def _validate_geometry(
    payload: Mapping[str, Any],
    prefix: str,
    errors: list[str],
    *,
    video_dimensions: tuple[int, int] | None = None,
) -> None:
    primitive = payload.get("primitive")
    if primitive not in ANNOTATION_PRIMITIVES:
        errors.append(f"{prefix}.primitive must be a supported annotation primitive")
        return
    coordinate_space = payload.get("coordinate_space")
    if coordinate_space not in COORDINATE_SPACES:
        errors.append(f"{prefix}.coordinate_space must be a supported coordinate space")
    geometry = payload.get("geometry")
    if not isinstance(geometry, Sequence) or isinstance(geometry, (str, bytes)):
        errors.append(f"{prefix}.geometry must be an array")
        return
    valid_length = {
        "bbox": len(geometry) == 4,
        "point": len(geometry) in {2, 3},
        "anchor": len(geometry) in {2, 3},
        "arrow": len(geometry) in {4, 6},
        "polyline": len(geometry) >= 4 and len(geometry) % 2 == 0,
        "region": len(geometry) >= 6 and len(geometry) % 2 == 0,
        "mask": len(geometry) in {0, 4},
    }.get(str(primitive), False)
    if not valid_length:
        errors.append(f"{prefix}.geometry has an invalid length for {primitive}")
        return
    if not all(_is_number(item) for item in geometry):
        errors.append(f"{prefix}.geometry must contain only finite numbers")
        return
    if coordinate_space == "video_uv" and any(item < 0 or item > 1 for item in geometry):
        errors.append(f"{prefix}.geometry video_uv coordinates must be within [0, 1]")
    if coordinate_space == "video_pixel" and any(item < 0 for item in geometry):
        errors.append(f"{prefix}.geometry video_pixel coordinates cannot be negative")
    if coordinate_space == "video_pixel" and video_dimensions is not None:
        width, height = video_dimensions
        for x_coordinate, y_coordinate in _geometry_xy_pairs(str(primitive), geometry):
            if x_coordinate > width or y_coordinate > height:
                errors.append(
                    f"{prefix}.geometry video_pixel coordinates must fit within "
                    f"the primary video dimensions ({width}x{height})"
                )
                break
    if primitive == "bbox" and len(geometry) == 4:
        if geometry[0] >= geometry[2] or geometry[1] >= geometry[3]:
            errors.append(f"{prefix}.geometry bbox must satisfy xmin < xmax and ymin < ymax")
    if primitive == "mask":
        mask_path = payload.get("mask_path", payload.get("path", payload.get("asset_path")))
        _validate_relative_path(mask_path, f"{prefix}.mask_path", errors)


def validate_event(
    event: Any,
    *,
    index: int | None = None,
    video_dimensions: tuple[int, int] | None = None,
) -> list[str]:
    """Return all structural errors in one decoded timeline event."""

    prefix = f"event[{index}]" if index is not None else "event"
    errors: list[str] = []
    root = _require_object(event, prefix, errors)
    version_value = root.get("schema_version")
    version = _require_int(version_value, f"{prefix}.schema_version", errors)
    if _is_int(version_value) and version != SCHEMA_VERSION:
        errors.append(f"{prefix}.schema_version must equal {SCHEMA_VERSION}")
    _require_string(root.get("event_id"), f"{prefix}.event_id", errors)
    _require_string(root.get("trace_id"), f"{prefix}.trace_id", errors)
    event_type = root.get("type")
    if event_type not in INPUT_TYPES:
        errors.append(f"{prefix}.type must be one of the six frozen v1 input types")
    _require_string(root.get("role"), f"{prefix}.role", errors)
    source_pts = _require_int(
        root.get("source_pts_ns"),
        f"{prefix}.source_pts_ns",
        errors,
        minimum=0,
        maximum=_INT64_MAX,
    )
    duration = _require_int(
        root.get("duration_ns"),
        f"{prefix}.duration_ns",
        errors,
        minimum=1,
        maximum=_INT64_MAX,
    )
    _require_int(
        root.get("priority"),
        f"{prefix}.priority",
        errors,
        minimum=0,
        maximum=_INT32_MAX,
    )
    if _is_int(root.get("source_pts_ns")) and _is_int(root.get("duration_ns")):
        if source_pts > _INT64_MAX - duration:
            errors.append(f"{prefix} time range exceeds signed 64-bit nanoseconds")
    payload = _require_object(root.get("payload"), f"{prefix}.payload", errors)

    if event_type == InputType.PRIMARY_VIDEO.value:
        _validate_relative_path(payload.get("asset_path"), f"{prefix}.payload.asset_path", errors)
        if payload.get("media_role") != "egocentric_camera_input":
            errors.append(f"{prefix}.payload.media_role must be egocentric_camera_input")
    elif event_type == InputType.ANNOTATION.value:
        _validate_geometry(
            payload,
            f"{prefix}.payload",
            errors,
            video_dimensions=video_dimensions,
        )
        _require_string(payload.get("label"), f"{prefix}.payload.label", errors)
    elif event_type == InputType.TEXT.value:
        _require_string(payload.get("text"), f"{prefix}.payload.text", errors)
        if payload.get("presentation") not in TEXT_PRESENTATIONS:
            errors.append(f"{prefix}.payload.presentation must be visual, speech, or both")
    elif event_type == InputType.IMAGE.value:
        path = _validate_relative_path(payload.get("path"), f"{prefix}.payload.path", errors)
        image_format = str(payload.get("format", ""))
        if image_format not in IMAGE_FORMATS:
            errors.append(f"{prefix}.payload.format must be png, jpeg, or webp")
        if path:
            suffix = Path(path).suffix.lower().lstrip(".")
            normalized_suffix = "jpeg" if suffix in {"jpg", "jpeg"} else suffix
            if normalized_suffix != image_format:
                errors.append(f"{prefix}.payload.path extension must match payload.format")
    elif event_type == InputType.PROMPT_VIDEO.value:
        path = _validate_relative_path(payload.get("path"), f"{prefix}.payload.path", errors)
        codec = _require_string(payload.get("codec"), f"{prefix}.payload.codec", errors)
        container = _require_string(payload.get("container"), f"{prefix}.payload.container", errors)
        if container not in {"mp4", "y4m"}:
            errors.append(f"{prefix}.payload.container must be mp4 or y4m")
        if container == "mp4" and codec not in {"h264", "avc1"}:
            errors.append(f"{prefix}.payload MP4 must use H.264")
        if container == "y4m" and codec != "rawvideo":
            errors.append(f"{prefix}.payload Y4M must use rawvideo")
        if path and container and Path(path).suffix.lower() != f".{container}":
            errors.append(f"{prefix}.payload path extension must match its container")
        if payload.get("placement") != "picture_in_picture":
            errors.append(f"{prefix}.payload.placement must be picture_in_picture")
        if not isinstance(payload.get("audio_enabled"), bool):
            errors.append(f"{prefix}.payload.audio_enabled must be a boolean")
    elif event_type == InputType.AUDIO.value:
        _validate_relative_path(payload.get("path"), f"{prefix}.payload.path", errors)
        _require_string(payload.get("codec"), f"{prefix}.payload.codec", errors)
        _require_int(
            payload.get("sample_rate_hz"),
            f"{prefix}.payload.sample_rate_hz",
            errors,
            minimum=1,
            maximum=_INT32_MAX,
        )
        _require_int(
            payload.get("channels"),
            f"{prefix}.payload.channels",
            errors,
            minimum=1,
            maximum=_INT32_MAX,
        )
    return errors


def _event_asset_paths(event: Mapping[str, Any]) -> Iterable[str]:
    payload = event.get("payload", {})
    event_type = event.get("type")
    if event_type == InputType.PRIMARY_VIDEO.value and isinstance(payload.get("asset_path"), str):
        yield payload["asset_path"]
    elif event_type in {InputType.IMAGE.value, InputType.PROMPT_VIDEO.value, InputType.AUDIO.value}:
        if isinstance(payload.get("path"), str):
            yield payload["path"]
    elif event_type == InputType.ANNOTATION.value and payload.get("primitive") == "mask":
        mask_path = payload.get("mask_path", payload.get("path", payload.get("asset_path")))
        if isinstance(mask_path, str):
            yield mask_path


def _resolve_existing_asset(root: Path, relative: str, field: str, errors: list[str]) -> Path | None:
    path_errors: list[str] = []
    safe_relative = _validate_relative_path(relative, field, path_errors)
    errors.extend(path_errors)
    if not safe_relative:
        return None
    candidate = root.joinpath(*PurePosixPath(safe_relative).parts)
    try:
        resolved_root = root.resolve(strict=True)
        resolved = candidate.resolve(strict=True)
    except FileNotFoundError:
        errors.append(f"{field} does not exist: {safe_relative}")
        return None
    except (OSError, RuntimeError) as exc:
        errors.append(f"{field} cannot be resolved safely ({safe_relative}): {exc}")
        return None
    if resolved_root != resolved and resolved_root not in resolved.parents:
        errors.append(f"{field} resolves outside the episode directory")
        return None
    if not resolved.is_file():
        errors.append(f"{field} must resolve to a regular file")
        return None
    return resolved


def _load_tracking_json(path: Path, label: str, errors: list[str]) -> Mapping[str, Any] | None:
    try:
        value = json.loads(
            path.read_text(encoding="utf-8"),
            object_pairs_hook=_reject_duplicate_keys,
            parse_constant=_reject_nonfinite_json_constant,
        )
    except (OSError, json.JSONDecodeError, ValueError) as exc:
        errors.append(f"cannot parse {label}: {exc}")
        return None
    if not isinstance(value, Mapping):
        errors.append(f"{label} must contain a JSON object")
        return None
    return value


def _validate_vector(value: Any, length: int, field: str, errors: list[str]) -> None:
    if (
        not isinstance(value, Sequence)
        or isinstance(value, (str, bytes))
        or len(value) != length
        or not all(_is_number(item) for item in value)
    ):
        errors.append(f"{field} must contain exactly {length} finite numbers")


def _validate_tracking_transform(value: Any, field: str, errors: list[str]) -> None:
    transform = _require_object(value, field, errors)
    _validate_vector(transform.get("translation_m"), 3, f"{field}.translation_m", errors)
    quaternion = transform.get("quaternion_xyzw")
    _validate_vector(quaternion, 4, f"{field}.quaternion_xyzw", errors)
    if (
        isinstance(quaternion, Sequence)
        and not isinstance(quaternion, (str, bytes))
        and len(quaternion) == 4
        and all(_is_number(item) for item in quaternion)
        and sum(float(item) ** 2 for item in quaternion) < 1e-12
    ):
        errors.append(f"{field}.quaternion_xyzw cannot have zero norm")


def _validate_camera_calibration(
    path: Path,
    *,
    video_dimensions: tuple[int, int],
    errors: list[str],
) -> None:
    calibration = _load_tracking_json(path, "tracking camera calibration", errors)
    if calibration is None:
        return
    if calibration.get("schema_version") != SCHEMA_VERSION:
        errors.append("tracking camera calibration schema_version must equal 1")
    if calibration.get("camera_label") != "camera-rgb":
        errors.append("tracking camera calibration camera_label must be camera-rgb")
    if calibration.get("projection_model") != "FisheyeRadTanThinPrism":
        errors.append("tracking camera calibration projection_model is unsupported")
    if calibration.get("target_image_size") != list(video_dimensions):
        errors.append("tracking camera calibration target_image_size must match the primary video")
    image_rotation = calibration.get("image_rotation_degrees_cw")
    if image_rotation is not None and (
        isinstance(image_rotation, bool)
        or not isinstance(image_rotation, int)
        or image_rotation not in {0, 90, 180, 270}
    ):
        errors.append(
            "tracking camera calibration image_rotation_degrees_cw must be one of 0, 90, 180, or 270"
        )
    _validate_vector(
        calibration.get("target_projection_parameters"),
        15,
        "tracking camera calibration target_projection_parameters",
        errors,
    )
    _validate_tracking_transform(
        calibration.get("T_device_camera"),
        "tracking camera calibration T_device_camera",
        errors,
    )


def _validate_camera_pose_stream(
    path: Path,
    *,
    expected_frames: int,
    expected_valid: int,
    expected_invalid: int,
    primary_duration_ns: int,
    errors: list[str],
) -> None:
    count = 0
    valid_count = 0
    invalid_count = 0
    previous_pts = -1
    try:
        with path.open("r", encoding="utf-8") as handle:
            for line_number, line in enumerate(handle, start=1):
                if not line.strip():
                    errors.append(f"tracking camera poses line {line_number} is blank")
                    continue
                try:
                    pose = json.loads(
                        line,
                        object_pairs_hook=_reject_duplicate_keys,
                        parse_constant=_reject_nonfinite_json_constant,
                    )
                except (json.JSONDecodeError, ValueError) as exc:
                    errors.append(f"tracking camera poses line {line_number} is invalid JSON: {exc}")
                    continue
                if not isinstance(pose, Mapping):
                    errors.append(f"tracking camera poses line {line_number} must be an object")
                    continue
                if pose.get("schema_version") != SCHEMA_VERSION:
                    errors.append(f"tracking camera poses line {line_number} schema_version must equal 1")
                if pose.get("frame_index") != count:
                    errors.append(f"tracking camera poses line {line_number} has a non-sequential frame_index")
                source_pts = pose.get("source_pts_ns")
                if not _is_int(source_pts) or source_pts < 0 or source_pts >= primary_duration_ns:
                    errors.append(f"tracking camera poses line {line_number} has invalid source_pts_ns")
                elif source_pts < previous_pts:
                    errors.append(f"tracking camera poses line {line_number} is out of timestamp order")
                else:
                    previous_pts = source_pts
                if not _is_int(pose.get("vrs_device_time_ns")) or pose["vrs_device_time_ns"] < 0:
                    errors.append(f"tracking camera poses line {line_number} has invalid vrs_device_time_ns")
                valid = pose.get("valid")
                if valid is True:
                    valid_count += 1
                    _validate_tracking_transform(
                        pose.get("T_world_device"),
                        f"tracking camera poses line {line_number} T_world_device",
                        errors,
                    )
                    _validate_tracking_transform(
                        pose.get("T_world_camera"),
                        f"tracking camera poses line {line_number} T_world_camera",
                        errors,
                    )
                elif valid is False:
                    invalid_count += 1
                    _require_string(
                        pose.get("invalid_reason"),
                        f"tracking camera poses line {line_number} invalid_reason",
                        errors,
                    )
                else:
                    errors.append(f"tracking camera poses line {line_number} valid must be a boolean")
                count += 1
    except OSError as exc:
        errors.append(f"cannot read tracking camera poses: {exc}")
        return
    if count != expected_frames:
        errors.append(f"tracking camera poses has {count} rows; expected {expected_frames}")
    if valid_count != expected_valid or invalid_count != expected_invalid:
        errors.append("tracking camera pose valid/invalid row counts do not match the manifest")


def _validate_object_track_stream(path: Path, *, primary_duration_ns: int, errors: list[str]) -> None:
    track_ids: set[str] = set()
    try:
        with path.open("r", encoding="utf-8") as handle:
            for line_number, line in enumerate(handle, start=1):
                if not line.strip():
                    errors.append(f"tracking object tracks line {line_number} is blank")
                    continue
                try:
                    track = json.loads(
                        line,
                        object_pairs_hook=_reject_duplicate_keys,
                        parse_constant=_reject_nonfinite_json_constant,
                    )
                except (json.JSONDecodeError, ValueError) as exc:
                    errors.append(f"tracking object tracks line {line_number} is invalid JSON: {exc}")
                    continue
                if not isinstance(track, Mapping):
                    errors.append(f"tracking object tracks line {line_number} must be an object")
                    continue
                track_id = _require_string(
                    track.get("track_id"),
                    f"tracking object tracks line {line_number} track_id",
                    errors,
                )
                if track_id in track_ids:
                    errors.append(f"tracking object track_id is duplicated: {track_id}")
                track_ids.add(track_id)
                start = track.get("source_pts_ns")
                duration = track.get("duration_ns")
                if not _is_int(start) or not _is_int(duration) or start < 0 or duration <= 0:
                    errors.append(f"tracking object tracks line {line_number} has invalid timing")
                elif start + duration > primary_duration_ns:
                    errors.append(f"tracking object tracks line {line_number} extends beyond the primary video")
                keyframes = track.get("keyframes")
                if not isinstance(keyframes, list) or not keyframes:
                    errors.append(f"tracking object tracks line {line_number} requires keyframes")
                    continue
                for keyframe_index, keyframe_value in enumerate(keyframes):
                    field = f"tracking object tracks line {line_number} keyframe[{keyframe_index}]"
                    keyframe = _require_object(keyframe_value, field, errors)
                    bbox = keyframe.get("bbox_video_uv")
                    _validate_vector(bbox, 4, f"{field}.bbox_video_uv", errors)
                    if (
                        isinstance(bbox, Sequence)
                        and not isinstance(bbox, (str, bytes))
                        and len(bbox) == 4
                        and all(_is_number(item) for item in bbox)
                        and (any(item < 0 or item > 1 for item in bbox) or bbox[0] >= bbox[2] or bbox[1] >= bbox[3])
                    ):
                        errors.append(f"{field}.bbox_video_uv is outside [0,1] or has no area")
                    if "world_position_m" in keyframe:
                        _validate_vector(keyframe["world_position_m"], 3, f"{field}.world_position_m", errors)
    except OSError as exc:
        errors.append(f"cannot read tracking object tracks: {exc}")


def validate_episode(episode_dir: str | Path, *, require_all_input_types: bool = False) -> ValidationReport:
    """Parse and validate a self-contained episode, raising one aggregated error."""

    root = Path(episode_dir)
    errors: list[str] = []
    if not root.is_dir():
        raise EpisodeValidationError(f"episode directory does not exist: {root}")
    manifest_path = root / "manifest.json"
    if not manifest_path.is_file():
        raise EpisodeValidationError(f"missing episode manifest: {manifest_path}")
    try:
        manifest = json.loads(
            manifest_path.read_text(encoding="utf-8"),
            object_pairs_hook=_reject_duplicate_keys,
            parse_constant=_reject_nonfinite_json_constant,
        )
    except (OSError, json.JSONDecodeError, ValueError) as exc:
        raise EpisodeValidationError(f"cannot parse {manifest_path}: {exc}") from exc
    errors.extend(validate_manifest(manifest))

    timeline_relative = manifest.get("timeline_path") if isinstance(manifest, Mapping) else None
    events: list[Mapping[str, Any]] = []
    if isinstance(timeline_relative, str) and not _validate_relative_path(timeline_relative, "timeline_path", []):
        timeline_relative = None
    if isinstance(timeline_relative, str):
        timeline_path = _resolve_existing_asset(root, timeline_relative, "timeline_path", errors)
        if timeline_path is not None:
            try:
                for line_number, line in enumerate(timeline_path.read_text(encoding="utf-8").splitlines(), start=1):
                    if not line.strip():
                        errors.append(f"timeline line {line_number} is blank")
                        continue
                    try:
                        decoded = json.loads(
                            line,
                            object_pairs_hook=_reject_duplicate_keys,
                            parse_constant=_reject_nonfinite_json_constant,
                        )
                    except (json.JSONDecodeError, ValueError) as exc:
                        detail = exc.msg if isinstance(exc, json.JSONDecodeError) else str(exc)
                        errors.append(f"timeline line {line_number} is invalid JSON: {detail}")
                        continue
                    primary = manifest.get("primary_video", {}) if isinstance(manifest, Mapping) else {}
                    dimensions = None
                    if isinstance(primary, Mapping):
                        width = primary.get("width")
                        height = primary.get("height")
                        if _is_int(width) and width > 0 and _is_int(height) and height > 0:
                            dimensions = (width, height)
                    errors.extend(
                        validate_event(
                            decoded,
                            index=line_number - 1,
                            video_dimensions=dimensions,
                        )
                    )
                    if isinstance(decoded, Mapping):
                        events.append(decoded)
            except OSError as exc:
                errors.append(f"cannot read timeline_path {timeline_relative}: {exc}")

    ids: set[str] = set()
    previous_pts = -1
    primary_count = 0
    present_types: set[str] = set()
    prompt_intervals: list[tuple[int, int, int]] = []
    primary_manifest = manifest.get("primary_video", {}) if isinstance(manifest, Mapping) else {}
    if not isinstance(primary_manifest, Mapping):
        primary_manifest = {}
    primary_duration = primary_manifest.get("duration_ns", 0)
    manifest_primary_path = primary_manifest.get("path")
    for index, event in enumerate(events):
        event_id = event.get("event_id")
        if isinstance(event_id, str):
            if event_id in ids:
                errors.append(f"event[{index}].event_id is duplicated: {event_id}")
            ids.add(event_id)
        pts = event.get("source_pts_ns")
        duration = event.get("duration_ns")
        if _is_int(pts):
            if pts < previous_pts:
                errors.append(f"event[{index}] is out of source_pts_ns order")
            previous_pts = max(previous_pts, pts)
            if _is_int(duration) and _is_int(primary_duration) and pts + duration > primary_duration:
                errors.append(f"event[{index}] extends beyond the primary video duration")
        event_type = event.get("type")
        if isinstance(event_type, str):
            present_types.add(event_type)
        if event_type == InputType.PRIMARY_VIDEO.value:
            primary_count += 1
            payload = event.get("payload")
            if event.get("role") != "egocentric_camera_input":
                errors.append(f"event[{index}] PRIMARY_VIDEO role must be egocentric_camera_input")
            if isinstance(payload, Mapping) and payload.get("asset_path") != manifest_primary_path:
                errors.append(f"event[{index}] PRIMARY_VIDEO asset_path must match primary_video.path")
            if pts != 0 or duration != primary_duration:
                errors.append(f"event[{index}] PRIMARY_VIDEO timing must match the manifest master timeline")
        elif event_type == InputType.PROMPT_VIDEO.value and _is_int(pts) and _is_int(duration):
            prompt_intervals.append((pts, pts + duration, index))
    if primary_count != 1:
        errors.append("timeline must contain exactly one PRIMARY_VIDEO event")
    if require_all_input_types and present_types != set(INPUT_TYPES):
        missing = sorted(set(INPUT_TYPES) - present_types)
        errors.append(f"timeline does not exercise all six input types; missing: {', '.join(missing)}")
    prompt_intervals.sort()
    for previous, current in zip(prompt_intervals, prompt_intervals[1:]):
        if current[0] < previous[1]:
            errors.append(
                f"event[{current[2]}] PROMPT_VIDEO overlaps event[{previous[2]}]; v1 permits at most one at a time"
            )

    checked_assets: list[Path] = []
    if isinstance(manifest_primary_path, str):
        resolved = _resolve_existing_asset(root, manifest_primary_path, "primary_video.path", errors)
        if resolved is not None:
            checked_assets.append(resolved)
    for index, event in enumerate(events):
        for asset_path in _event_asset_paths(event):
            resolved = _resolve_existing_asset(root, asset_path, f"event[{index}] asset", errors)
            if resolved is not None:
                checked_assets.append(resolved)

    tracking = manifest.get("tracking_data") if isinstance(manifest, Mapping) else None
    if isinstance(tracking, Mapping):
        resolved_tracking: dict[str, Path] = {}
        for field in (
            "time_alignment_path",
            "camera_calibration_path",
            "camera_poses_path",
            "object_tracks_path",
        ):
            relative = tracking.get(field)
            if not isinstance(relative, str):
                continue
            resolved = _resolve_existing_asset(root, relative, f"tracking_data.{field}", errors)
            if resolved is not None:
                resolved_tracking[field] = resolved
                checked_assets.append(resolved)
        width = primary_manifest.get("width")
        height = primary_manifest.get("height")
        if (
            "camera_calibration_path" in resolved_tracking
            and _is_int(width)
            and _is_int(height)
            and width > 0
            and height > 0
        ):
            _validate_camera_calibration(
                resolved_tracking["camera_calibration_path"],
                video_dimensions=(width, height),
                errors=errors,
            )
        frame_count = tracking.get("frame_count")
        valid_pose_count = tracking.get("valid_pose_count")
        invalid_pose_count = tracking.get("invalid_pose_count")
        if (
            "camera_poses_path" in resolved_tracking
            and _is_int(frame_count)
            and _is_int(valid_pose_count)
            and _is_int(invalid_pose_count)
            and _is_int(primary_duration)
            and primary_duration > 0
        ):
            _validate_camera_pose_stream(
                resolved_tracking["camera_poses_path"],
                expected_frames=frame_count,
                expected_valid=valid_pose_count,
                expected_invalid=invalid_pose_count,
                primary_duration_ns=primary_duration,
                errors=errors,
            )
        if "object_tracks_path" in resolved_tracking and _is_int(primary_duration) and primary_duration > 0:
            _validate_object_track_stream(
                resolved_tracking["object_tracks_path"],
                primary_duration_ns=primary_duration,
                errors=errors,
            )

    if errors:
        formatted = "\n".join(f"- {message}" for message in errors)
        raise EpisodeValidationError(f"episode validation failed ({len(errors)} error(s)):\n{formatted}")
    return ValidationReport(root.resolve(), manifest, tuple(events), tuple(dict.fromkeys(checked_assets)))
