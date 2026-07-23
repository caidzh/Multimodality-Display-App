"""Small, documented adapters for public HD-EPIC annotation shapes.

The adapters operate only on annotation files already present on disk. They do
not authenticate, accept a license, invoke the official downloader, or perform
network access. Dataset concepts are converted to the six generic app inputs.
"""

from __future__ import annotations

import csv
from dataclasses import dataclass
import json
from pathlib import Path
from typing import Any, Iterable, Mapping, Sequence

from .constants import SCHEMA_VERSION, InputType
from .errors import AnnotationAdapterError
from .timestamps import TimestampNormalizer, clock_timestamp_to_ns, seconds_to_ns


def load_annotation_records(path: str | Path) -> list[Mapping[str, Any]]:
    """Load local JSON, JSONL, or CSV annotation records.

    A top-level JSON mapping is accepted when it either contains a ``records``
    list or maps record IDs to objects. Nested dataset-specific interpretation
    remains in explicit adapter functions below.
    """

    source = Path(path)
    if not source.is_file():
        raise FileNotFoundError(source)
    suffix = source.suffix.lower()
    if suffix == ".csv":
        with source.open("r", encoding="utf-8-sig", newline="") as handle:
            return [dict(row) for row in csv.DictReader(handle)]
    if suffix == ".jsonl":
        records: list[Mapping[str, Any]] = []
        for line_number, line in enumerate(source.read_text(encoding="utf-8").splitlines(), start=1):
            if not line.strip():
                continue
            value = json.loads(line)
            if not isinstance(value, Mapping):
                raise AnnotationAdapterError(f"{source}:{line_number} must contain a JSON object")
            records.append(value)
        return records
    if suffix == ".json":
        value = json.loads(source.read_text(encoding="utf-8"))
        if isinstance(value, list):
            records = value
        elif isinstance(value, Mapping) and isinstance(value.get("records"), list):
            records = value["records"]
        elif isinstance(value, Mapping) and any(
            key in value for key in ("narration", "bbox", "mask_info", "assoc_info")
        ):
            records = [value]
        elif isinstance(value, Mapping):
            records = []
            for group in value.values():
                if isinstance(group, Mapping):
                    records.append(group)
                elif isinstance(group, list):
                    records.extend(item for item in group if isinstance(item, Mapping))
            if not records:
                raise AnnotationAdapterError(f"unsupported top-level JSON shape in {source}")
        else:
            raise AnnotationAdapterError(f"unsupported top-level JSON shape in {source}")
        if not all(isinstance(item, Mapping) for item in records):
            raise AnnotationAdapterError(f"all annotation records in {source} must be objects")
        return list(records)
    raise AnnotationAdapterError(f"unsupported annotation file extension: {source.suffix}")


def load_narration_records(path: str | Path) -> list[Mapping[str, Any]]:
    """Load official narration records, including the release's pickle file.

    Pickle is executable input. Callers must use this only with the trusted,
    locally downloaded official HD-EPIC annotation release. Pandas remains an
    optional dependency because JSON, JSONL, and CSV adapters use only stdlib.
    """

    source = Path(path)
    if source.suffix.lower() != ".pkl":
        return load_annotation_records(source)
    if not source.is_file():
        raise FileNotFoundError(source)
    try:
        import pandas as pd
    except ImportError as exc:
        raise AnnotationAdapterError(
            "reading the official narration .pkl requires pandas; install the 'hd-epic' extra"
        ) from exc
    try:
        table = pd.read_pickle(source)
    except Exception as exc:
        raise AnnotationAdapterError(f"could not read official narration pickle {source}: {exc}") from exc
    required = {"video_id", "narration", "start_timestamp", "end_timestamp"}
    columns = set(getattr(table, "columns", ()))
    missing = sorted(required - columns)
    if missing:
        raise AnnotationAdapterError(f"official narration pickle is missing columns: {', '.join(missing)}")
    return list(table.to_dict(orient="records"))


def _source_time_ns(value: Any) -> int:
    if isinstance(value, str) and ":" in value:
        return clock_timestamp_to_ns(value)
    return seconds_to_ns(value)


def _event(
    *,
    event_id: str,
    trace_id: str,
    event_type: InputType,
    role: str,
    source_pts_ns: int,
    duration_ns: int,
    priority: int,
    payload: Mapping[str, Any],
) -> dict[str, Any]:
    return {
        "schema_version": SCHEMA_VERSION,
        "event_id": event_id,
        "trace_id": trace_id,
        "type": event_type.value,
        "role": role,
        "source_pts_ns": source_pts_ns,
        "duration_ns": duration_ns,
        "priority": priority,
        "payload": dict(payload),
    }


def narration_to_text_event(
    row: Mapping[str, Any],
    normalizer: TimestampNormalizer,
    *,
    event_id: str,
    trace_id: str | None = None,
    presentation: str = "visual",
) -> dict[str, Any]:
    """Adapt an official narration row to a generic ``TEXT`` event.

    Supported official fields are ``video_id``, ``narration``,
    ``start_timestamp``, and ``end_timestamp``. Clock timestamps and numeric
    seconds are both accepted.
    """

    try:
        text = str(row["narration"]).strip()
        start = normalizer.normalize_ns(_source_time_ns(row["start_timestamp"]))
        end = normalizer.normalize_ns(_source_time_ns(row["end_timestamp"]))
    except (KeyError, TypeError, ValueError) as exc:
        raise AnnotationAdapterError(f"invalid HD-EPIC narration row: {exc}") from exc
    if not text:
        raise AnnotationAdapterError("HD-EPIC narration text is empty")
    if end <= start:
        raise AnnotationAdapterError("HD-EPIC narration end_timestamp must follow start_timestamp")
    return _event(
        event_id=event_id,
        trace_id=trace_id or event_id,
        event_type=InputType.TEXT,
        role="caption",
        source_pts_ns=start,
        duration_ns=end - start,
        priority=1,
        payload={
            "text": text,
            "presentation": presentation,
            "source_video_id": str(row.get("video_id", "unknown")),
            "source_annotation_kind": "hd_epic_narration",
        },
    )


def _find_bbox_records(record: Mapping[str, Any]) -> list[Mapping[str, Any]]:
    """Find official movement ``mask_info`` records without guessing geometry."""

    candidates: list[Any] = []
    if "mask_info" in record:
        candidates.append(record["mask_info"])
    assoc = record.get("assoc_info")
    if isinstance(assoc, Mapping) and "mask_info" in assoc:
        candidates.append(assoc["mask_info"])
    # Some releases group associations under a list while retaining the same
    # mask_info/frame_number/bbox record shape.
    if isinstance(assoc, Sequence) and not isinstance(assoc, (str, bytes)):
        for item in assoc:
            if isinstance(item, Mapping) and "mask_info" in item:
                candidates.append(item["mask_info"])

    result: list[Mapping[str, Any]] = []
    for candidate in candidates:
        if isinstance(candidate, Mapping):
            if "bbox" in candidate:
                result.append(candidate)
            else:
                result.extend(item for item in candidate.values() if isinstance(item, Mapping) and "bbox" in item)
        elif isinstance(candidate, Sequence) and not isinstance(candidate, (str, bytes)):
            result.extend(item for item in candidate if isinstance(item, Mapping) and "bbox" in item)
    if "bbox" in record:
        result.append(record)
    return result


def movement_to_bbox_events(
    record: Mapping[str, Any],
    normalizer: TimestampNormalizer,
    *,
    video_width: int,
    video_height: int,
    frame_rate: float,
    event_id_prefix: str = "movement-bbox",
    trace_id_prefix: str = "movement",
    default_duration_ns: int = 100_000_000,
) -> list[dict[str, Any]]:
    """Adapt movement ``mask_info``/``assoc_info`` bboxes to ``ANNOTATION``.

    Official ``bbox=[xmin,ymin,xmax,ymax]`` pixel coordinates are normalized to
    ``video_uv``. Timestamp selection is conservative: a mask record's explicit
    timestamp wins, then ``frame_number / frame_rate``, then the containing
    association's ``time_segment`` start. No timestamp is fabricated if none of
    these fields exists.
    """

    if video_width <= 0 or video_height <= 0 or frame_rate <= 0:
        raise ValueError("video dimensions and frame_rate must be positive")
    bbox_records = _find_bbox_records(record)
    if not bbox_records:
        raise AnnotationAdapterError("movement record contains no supported mask_info bbox")

    assoc = record.get("assoc_info")
    time_segment = record.get("time_segment")
    if time_segment is None and isinstance(assoc, Mapping):
        time_segment = assoc.get("time_segment")

    events: list[dict[str, Any]] = []
    for index, item in enumerate(bbox_records):
        bbox = item.get("bbox")
        if not isinstance(bbox, Sequence) or isinstance(bbox, (str, bytes)) or len(bbox) != 4:
            raise AnnotationAdapterError("movement bbox must be [xmin, ymin, xmax, ymax]")
        try:
            coordinates = [float(value) for value in bbox]
        except (TypeError, ValueError) as exc:
            raise AnnotationAdapterError("movement bbox values must be numeric") from exc
        x_min, y_min, x_max, y_max = coordinates
        if not (0 <= x_min < x_max <= video_width and 0 <= y_min < y_max <= video_height):
            raise AnnotationAdapterError("movement bbox lies outside the source video dimensions")

        try:
            if "timestamp" in item:
                absolute_ns = _source_time_ns(item["timestamp"])
            elif "frame_number" in item:
                absolute_ns = seconds_to_ns(float(item["frame_number"]) / frame_rate)
            elif isinstance(time_segment, Sequence) and not isinstance(time_segment, (str, bytes)) and time_segment:
                absolute_ns = _source_time_ns(time_segment[0])
            else:
                raise AnnotationAdapterError("movement bbox has no timestamp, frame_number, or time_segment")
            source_pts_ns = normalizer.normalize_ns(absolute_ns)
        except (TypeError, ValueError) as exc:
            raise AnnotationAdapterError(f"invalid movement bbox timestamp: {exc}") from exc

        label = str(record.get("object") or item.get("fixture") or record.get("fixture") or "movement_target")
        events.append(
            _event(
                event_id=f"{event_id_prefix}-{index:04d}",
                trace_id=f"{trace_id_prefix}-{index:04d}",
                event_type=InputType.ANNOTATION,
                role="target_bbox",
                source_pts_ns=source_pts_ns,
                duration_ns=default_duration_ns,
                priority=1,
                payload={
                    "primitive": "bbox",
                    "coordinate_space": "video_uv",
                    "geometry": [
                        x_min / video_width,
                        y_min / video_height,
                        x_max / video_width,
                        y_max / video_height,
                    ],
                    "label": label,
                    "source_annotation_kind": "hd_epic_movement_mask_info",
                },
            )
        )
    return events


@dataclass(frozen=True)
class SegmentSelection:
    """One local-video interval selected for a processed episode."""

    video_id: str
    start_ns: int
    duration_ns: int

    def __post_init__(self) -> None:
        if not isinstance(self.video_id, str) or not self.video_id.strip():
            raise ValueError("video_id must be non-empty")
        if isinstance(self.start_ns, bool) or not isinstance(self.start_ns, int) or self.start_ns < 0:
            raise ValueError("segment start_ns must be a non-negative integer")
        if isinstance(self.duration_ns, bool) or not isinstance(self.duration_ns, int) or self.duration_ns <= 0:
            raise ValueError("segment duration_ns must be a positive integer")

    @property
    def end_ns(self) -> int:
        return self.start_ns + self.duration_ns

    def contains(self, source_pts_ns: int) -> bool:
        return self.start_ns <= source_pts_ns < self.end_ns


def select_overlapping_events(
    events: Iterable[Mapping[str, Any]], selection: SegmentSelection
) -> list[dict[str, Any]]:
    """Clip generic events to a selected interval and rebase it to PTS zero."""

    selected: list[dict[str, Any]] = []
    for event in events:
        start = event.get("source_pts_ns")
        duration = event.get("duration_ns")
        if not isinstance(start, int) or isinstance(start, bool) or not isinstance(duration, int) or isinstance(duration, bool):
            raise AnnotationAdapterError("generic event timestamps must be integer nanoseconds")
        if start < 0 or duration <= 0:
            raise AnnotationAdapterError("generic event start must be non-negative and duration must be positive")
        end = start + duration
        clipped_start = max(start, selection.start_ns)
        clipped_end = min(end, selection.end_ns)
        if clipped_start >= clipped_end:
            continue
        copy = dict(event)
        copy["source_pts_ns"] = clipped_start - selection.start_ns
        copy["duration_ns"] = clipped_end - clipped_start
        selected.append(copy)
    return sorted(selected, key=lambda item: (item["source_pts_ns"], str(item.get("event_id", ""))))
