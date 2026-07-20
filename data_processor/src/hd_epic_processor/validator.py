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
    version = root.get("schema_version")
    if version != SCHEMA_VERSION:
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
    if primary.get("start_pts_ns") != 0:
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
    if not isinstance(camera.get("intrinsics_available"), bool):
        errors.append("primary_video.camera_model.intrinsics_available must be a boolean")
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
        "region": len(geometry) >= 4 and len(geometry) % 2 == 0,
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
    if root.get("schema_version") != SCHEMA_VERSION:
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

    if errors:
        formatted = "\n".join(f"- {message}" for message in errors)
        raise EpisodeValidationError(f"episode validation failed ({len(errors)} error(s)):\n{formatted}")
    return ValidationReport(root.resolve(), manifest, tuple(events), tuple(dict.fromkeys(checked_assets)))
