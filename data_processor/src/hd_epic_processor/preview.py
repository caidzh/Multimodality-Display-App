"""Minimal OpenCV preview for validated processed-episode annotations.

OpenCV is deliberately imported only when :func:`preview_annotations` runs so
generation, packaging, and validation keep their dependency-free runtime.
This module is an inspection aid, not a media backend for the C++ application.
"""

from __future__ import annotations

from dataclasses import dataclass
from fractions import Fraction
import hashlib
import math
import os
from pathlib import Path
import shutil
import sys
import tempfile
from typing import Any, Collection, Mapping, Sequence

from .errors import ProcessorError
from .timestamps import NANOSECONDS_PER_SECOND, pts_to_ns, seconds_to_ns
from .validator import ValidationReport, validate_episode


_SEEK_SECONDS = 5
_MAX_PREVIEW_WIDTH = 1280
_MAX_PREVIEW_HEIGHT = 720
_WINDOW_NAME = "HD-EPIC annotation preview"


class PreviewError(ProcessorError):
    """Raised when an annotation preview cannot produce a useful result."""


@dataclass(frozen=True)
class BboxAnnotation:
    """One previewable half-open bbox event."""

    event_id: str
    source_pts_ns: int
    duration_ns: int
    geometry: tuple[float, float, float, float]
    label: str

    @property
    def end_pts_ns(self) -> int:
        return self.source_pts_ns + self.duration_ns


@dataclass(frozen=True)
class TimelineText:
    """One optional timeline text overlay."""

    source_pts_ns: int
    duration_ns: int
    text: str


@dataclass(frozen=True)
class AnnotationSelection:
    """Supported annotations plus the number deliberately not previewed."""

    annotations: tuple[BboxAnnotation, ...]
    unsupported_skipped: int


@dataclass(frozen=True)
class PreviewSummary:
    """Machine-readable result printed by the preview command."""

    decoded_frame_count: int
    rendered_annotation_count: int
    unique_labels_shown: tuple[str, ...]
    unsupported_annotations_skipped: int
    output_path: str | None
    gui_used: bool

    def to_dict(self) -> dict[str, Any]:
        return {
            "decoded_frame_count": self.decoded_frame_count,
            "rendered_annotation_count": self.rendered_annotation_count,
            "unique_labels_shown": list(self.unique_labels_shown),
            "unsupported_annotations_skipped": self.unsupported_annotations_skipped,
            "output_path": self.output_path,
            "gui_used": self.gui_used,
        }


@dataclass(frozen=True)
class _PassResult:
    """Frames and distinct annotations produced by one rendering pass."""

    decoded_frame_count: int
    output_frame_count: int
    rendered_ids: frozenset[str]
    rendered_labels: frozenset[str]


def event_is_active(source_pts_ns: int, duration_ns: int, frame_pts_ns: int) -> bool:
    """Return whether ``frame_pts_ns`` lies in the event's half-open interval."""

    return source_pts_ns <= frame_pts_ns < source_pts_ns + duration_ns


def bbox_video_uv_to_pixels(
    geometry: Sequence[float],
    frame_width: int,
    frame_height: int,
) -> tuple[int, int, int, int]:
    """Map normalized bbox edges to inclusive source-frame pixel coordinates.

    Minimum edges use ``floor`` and maximum edges use ``ceil - 1`` so a box
    spanning ``[0, 1]`` covers the complete frame without producing coordinates
    one pixel beyond it.
    """

    if frame_width <= 0 or frame_height <= 0:
        raise ValueError("frame dimensions must be positive")
    if len(geometry) != 4:
        raise ValueError("bbox geometry must contain four values")
    try:
        x_min, y_min, x_max, y_max = (float(value) for value in geometry)
    except (TypeError, ValueError) as exc:
        raise ValueError("bbox geometry must contain finite numeric values") from exc
    if not all(math.isfinite(value) for value in (x_min, y_min, x_max, y_max)):
        raise ValueError("bbox geometry must contain finite numeric values")
    if not (0.0 <= x_min < x_max <= 1.0 and 0.0 <= y_min < y_max <= 1.0):
        raise ValueError("video_uv bbox must be ordered within [0, 1]")

    left = min(frame_width - 1, max(0, math.floor(x_min * frame_width)))
    top = min(frame_height - 1, max(0, math.floor(y_min * frame_height)))
    right = min(frame_width - 1, max(left, math.ceil(x_max * frame_width) - 1))
    bottom = min(frame_height - 1, max(top, math.ceil(y_max * frame_height) - 1))
    return left, top, right, bottom


def stable_label_color(label: str) -> tuple[int, int, int]:
    """Return a stable, visible OpenCV BGR color derived from ``label``."""

    digest = hashlib.blake2b(
        label.encode("utf-8"),
        digest_size=3,
        person=b"hd-epic-preview",
    ).digest()
    # Avoid colors too dark to see over source video while retaining variation.
    return tuple(64 + component * 191 // 255 for component in digest)


def select_bbox_annotations(
    events: Sequence[Mapping[str, Any]],
    labels: Collection[str] | None = None,
) -> AnnotationSelection:
    """Extract supported bbox annotations and count unsupported annotations.

    Label filtering is applied only after determining whether an annotation is
    structurally supported, so filtered bboxes are not reported as unsupported.
    """

    if isinstance(labels, str):
        requested_labels = {labels}
    elif labels is None:
        requested_labels = None
    else:
        requested_labels = set(labels)

    selected: list[BboxAnnotation] = []
    unsupported = 0
    for event in events:
        if event.get("type") != "ANNOTATION":
            continue
        payload = event.get("payload")
        if not isinstance(payload, Mapping):
            unsupported += 1
            continue
        if (
            payload.get("primitive") != "bbox"
            or payload.get("coordinate_space") != "video_uv"
        ):
            unsupported += 1
            continue
        label = str(payload["label"])
        if requested_labels is not None and label not in requested_labels:
            continue
        geometry = payload["geometry"]
        selected.append(
            BboxAnnotation(
                event_id=str(event["event_id"]),
                source_pts_ns=int(event["source_pts_ns"]),
                duration_ns=int(event["duration_ns"]),
                geometry=tuple(float(value) for value in geometry),  # type: ignore[arg-type]
                label=label,
            )
        )
    return AnnotationSelection(tuple(selected), unsupported)


def active_bbox_annotations(
    annotations: Sequence[BboxAnnotation],
    frame_pts_ns: int,
) -> tuple[BboxAnnotation, ...]:
    """Return every overlapping annotation active at one frame timestamp."""

    return tuple(
        annotation
        for annotation in annotations
        if event_is_active(
            annotation.source_pts_ns, annotation.duration_ns, frame_pts_ns
        )
    )


def _select_text_events(
    events: Sequence[Mapping[str, Any]],
) -> tuple[TimelineText, ...]:
    selected: list[TimelineText] = []
    for event in events:
        if event.get("type") != "TEXT":
            continue
        payload = event.get("payload")
        if not isinstance(payload, Mapping):
            continue
        selected.append(
            TimelineText(
                source_pts_ns=int(event["source_pts_ns"]),
                duration_ns=int(event["duration_ns"]),
                text=str(payload["text"]),
            )
        )
    return tuple(selected)


def _load_opencv() -> Any:
    try:
        import cv2  # type: ignore[import-not-found]
    except Exception as exc:
        raise PreviewError(
            "annotation preview requires optional OpenCV support; "
            "install with `python -m pip install -e 'data_processor[preview]'`"
        ) from exc
    return cv2


def _require_gui_environment(show: bool) -> None:
    """Fail cleanly before OpenCV GUI backends can abort in headless Linux."""

    if (
        show
        and sys.platform.startswith("linux")
        and not os.environ.get("DISPLAY")
        and not os.environ.get("WAYLAND_DISPLAY")
    ):
        raise PreviewError(
            "--show requires a WSLg/X11/Wayland display; use --output for headless export"
        )


def _validate_media_manifest(
    report: ValidationReport,
) -> tuple[Path, float, int, tuple[int, int]]:
    primary = report.manifest["primary_video"]
    if primary["container"] != "mp4" or primary["codec"] not in {"h264", "avc1"}:
        raise PreviewError("annotation preview requires an H.264 MP4 primary video")
    frame_rate = float(primary["frame_rate"])
    duration_ns = int(primary["duration_ns"])
    video = report.episode_dir / str(primary["path"])
    dimensions = (int(primary["width"]), int(primary["height"]))
    return video, frame_rate, duration_ns, dimensions


def _prepare_output_path(output: str | Path | None, episode_dir: Path) -> Path | None:
    if output is None:
        return None
    path = Path(output).expanduser().absolute()
    if path.suffix.lower() != ".mp4":
        raise PreviewError("--output must name an MP4 file")
    if os.path.lexists(path):
        raise FileExistsError(f"refusing to overwrite existing output: {path}")
    if not path.parent.is_dir():
        raise FileNotFoundError(f"output directory does not exist: {path.parent}")

    resolved_output = path.resolve(strict=False)
    resolved_episode = episode_dir.resolve(strict=True)
    if (
        resolved_output == resolved_episode
        or resolved_episode in resolved_output.parents
    ):
        raise PreviewError("refusing to write preview output inside the source episode")
    return path


def _resolve_time_range(
    start: str | float,
    duration: float | None,
    annotations: Sequence[BboxAnnotation],
    media_duration_ns: int,
) -> tuple[int, int]:
    if start == "auto":
        if not annotations:
            raise PreviewError("no supported annotations match the requested labels")
        # Starting on the first bbox makes even a short default demo useful.
        # Rational frame seeking still chooses the frame at or just before it.
        start_ns = min(item.source_pts_ns for item in annotations)
    else:
        try:
            start_ns = seconds_to_ns(start)
        except ValueError as exc:
            raise PreviewError(
                "--start must be 'auto' or a finite number of seconds"
            ) from exc
        if start_ns < 0:
            raise PreviewError("--start cannot be negative")

    if start_ns >= media_duration_ns:
        raise PreviewError("preview start is at or beyond the end of the primary video")
    if duration is None:
        end_ns = media_duration_ns
    else:
        try:
            duration_ns = seconds_to_ns(duration)
        except ValueError as exc:
            raise PreviewError(
                "--duration must be a finite positive number of seconds"
            ) from exc
        if duration_ns <= 0:
            raise PreviewError("--duration must be a finite positive number of seconds")
        end_ns = min(media_duration_ns, start_ns + duration_ns)
    return start_ns, end_ns


def _rational_frame_rate(frame_rate: float) -> Fraction:
    return Fraction(str(frame_rate)).limit_denominator(1_000_000)


def _frame_index_at_or_after(pts_ns: int, frame_rate: Fraction) -> int:
    numerator = pts_ns * frame_rate.numerator
    denominator = NANOSECONDS_PER_SECOND * frame_rate.denominator
    return max(0, (numerator + denominator - 1) // denominator)


def _frame_index_at_or_before(pts_ns: int, frame_rate: Fraction) -> int:
    numerator = pts_ns * frame_rate.numerator
    denominator = NANOSECONDS_PER_SECOND * frame_rate.denominator
    return max(0, numerator // denominator)


def _frame_pts_ns(frame_index: int, frame_rate: Fraction) -> int:
    return pts_to_ns(
        frame_index, Fraction(frame_rate.denominator, frame_rate.numerator)
    )


def _reported_frame_position(cv2: Any, capture: Any) -> int:
    """Read a trustworthy integral index for the capture's next frame."""

    try:
        raw_position = float(capture.get(cv2.CAP_PROP_POS_FRAMES))
    except Exception as exc:
        raise PreviewError("OpenCV cannot report its current frame position") from exc
    if not math.isfinite(raw_position) or raw_position < 0:
        raise PreviewError("OpenCV reported an unreliable frame position")
    position = round(raw_position)
    if abs(raw_position - position) > 1e-3:
        raise PreviewError(
            f"OpenCV reported a non-integral frame position: {raw_position}"
        )
    return position


def _read_capture_frame(
    cv2: Any,
    capture: Any,
    expected_frame_index: int,
) -> Any | None:
    """Decode one frame while verifying exact, monotonic capture progress."""

    before = _reported_frame_position(cv2, capture)
    if before != expected_frame_index:
        raise PreviewError(
            "OpenCV frame position became unreliable "
            f"(expected {expected_frame_index}, reported {before})"
        )
    decoded, frame = capture.read()
    if not decoded or frame is None:
        return None
    after = _reported_frame_position(cv2, capture)
    if after != expected_frame_index + 1:
        raise PreviewError(
            "OpenCV frame position did not advance monotonically "
            f"(expected {expected_frame_index + 1}, reported {after})"
        )
    return frame


def _seek_capture(cv2: Any, capture: Any, frame_index: int) -> None:
    """Seek, inspect the actual landing point, and decode forward if needed."""

    try:
        positioned = bool(capture.set(cv2.CAP_PROP_POS_FRAMES, float(frame_index)))
    except Exception as exc:
        raise PreviewError(
            f"OpenCV could not seek the primary video to frame {frame_index}"
        ) from exc
    landed = _reported_frame_position(cv2, capture)
    if not positioned and not (frame_index == 0 and landed == 0):
        raise PreviewError(
            f"OpenCV could not seek the primary video to frame {frame_index}"
        )
    if landed > frame_index:
        raise PreviewError(
            f"OpenCV seek landed after the requested frame ({landed} > {frame_index})"
        )
    while landed < frame_index:
        frame = _read_capture_frame(cv2, capture, landed)
        if frame is None:
            raise PreviewError(
                "OpenCV reached end of video while decoding forward from "
                f"seek frame {landed} to requested frame {frame_index}"
            )
        landed += 1


def _preview_dimensions(width: int, height: int) -> tuple[int, int]:
    scale = min(1.0, _MAX_PREVIEW_WIDTH / width, _MAX_PREVIEW_HEIGHT / height)
    output_width = max(2, int(round(width * scale)))
    output_height = max(2, int(round(height * scale)))
    # MPEG-4 encoders are most portable with even dimensions.
    output_width -= output_width % 2
    output_height -= output_height % 2
    return max(2, output_width), max(2, output_height)


def _draw_frame(
    cv2: Any,
    frame: Any,
    annotations: Sequence[BboxAnnotation],
    text_events: Sequence[TimelineText],
    *,
    frame_pts_ns: int,
    show_text: bool,
) -> None:
    height, width = frame.shape[:2]
    thickness = max(1, round(min(width, height) / 350))
    font_scale = max(0.45, min(1.2, min(width, height) / 900))
    for annotation in annotations:
        left, top, right, bottom = bbox_video_uv_to_pixels(
            annotation.geometry, width, height
        )
        color = stable_label_color(annotation.label)
        cv2.rectangle(frame, (left, top), (right, bottom), color, thickness)
        label_y = max(14, top - 5)
        # A dark outline keeps mandatory bbox labels readable on bright video.
        cv2.putText(
            frame,
            annotation.label,
            (left, label_y),
            cv2.FONT_HERSHEY_SIMPLEX,
            font_scale,
            (0, 0, 0),
            thickness + 2,
            cv2.LINE_AA,
        )
        cv2.putText(
            frame,
            annotation.label,
            (left, label_y),
            cv2.FONT_HERSHEY_SIMPLEX,
            font_scale,
            color,
            thickness,
            cv2.LINE_AA,
        )

    if show_text:
        active_text = [
            event.text
            for event in text_events
            if event_is_active(event.source_pts_ns, event.duration_ns, frame_pts_ns)
        ]
        baseline = max(18, round(28 * font_scale))
        for index, text in enumerate(active_text):
            position = (12, 12 + baseline * (index + 1))
            cv2.putText(
                frame,
                text,
                position,
                cv2.FONT_HERSHEY_SIMPLEX,
                font_scale,
                (0, 0, 0),
                thickness + 2,
                cv2.LINE_AA,
            )
            cv2.putText(
                frame,
                text,
                position,
                cv2.FONT_HERSHEY_SIMPLEX,
                font_scale,
                (255, 255, 255),
                thickness,
                cv2.LINE_AA,
            )


def _resize_after_drawing(cv2: Any, frame: Any, dimensions: tuple[int, int]) -> Any:
    height, width = frame.shape[:2]
    if (width, height) == dimensions:
        return frame
    return cv2.resize(frame, dimensions, interpolation=cv2.INTER_AREA)


def _publish_without_overwrite(temporary: Path, destination: Path) -> None:
    """Publish a completed preview with exclusive destination creation."""

    try:
        with temporary.open("rb") as source, destination.open("xb") as target:
            shutil.copyfileobj(source, target, length=1024 * 1024)
    except FileExistsError as exc:
        raise FileExistsError(
            f"refusing to overwrite existing output: {destination}"
        ) from exc
    except BaseException:
        # A failed copy is not a useful artifact and was created by this call.
        destination.unlink(missing_ok=True)
        raise


def _verify_encoded_output(
    cv2: Any,
    path: Path,
    expected_frame_count: int,
) -> None:
    """Decode the completed MP4 to EOF and require its exact frame count."""

    if expected_frame_count <= 0:
        raise PreviewError("annotated MP4 verification requires a positive frame count")

    try:
        verification = cv2.VideoCapture(str(path))
    except Exception as exc:
        raise PreviewError("OpenCV could not reopen the annotated MP4 output") from exc
    try:
        if not verification.isOpened():
            raise PreviewError("OpenCV produced an unreadable annotated MP4")
        decoded_frame_count = 0
        while True:
            try:
                decoded, frame = verification.read()
            except Exception as exc:
                raise PreviewError(
                    "OpenCV failed while decoding the annotated MP4 "
                    f"at frame {decoded_frame_count}"
                ) from exc
            if not decoded:
                if frame is not None:
                    raise PreviewError(
                        "OpenCV returned an inconsistent decode result while "
                        "verifying the annotated MP4"
                    )
                break
            if frame is None:
                raise PreviewError(
                    "OpenCV returned an empty frame while verifying the annotated MP4"
                )
            decoded_frame_count += 1

        if decoded_frame_count == 0:
            raise PreviewError(
                "OpenCV produced an annotated MP4 with no decodable frames "
                f"(expected {expected_frame_count})"
            )
        if decoded_frame_count != expected_frame_count:
            raise PreviewError(
                "OpenCV produced an annotated MP4 with the wrong frame count "
                f"(expected {expected_frame_count}, decoded {decoded_frame_count})"
            )
    finally:
        verification.release()


def _open_capture(cv2: Any, video_path: Path) -> Any:
    try:
        capture = cv2.VideoCapture(str(video_path))
    except Exception as exc:
        raise PreviewError(
            f"OpenCV could not open the H.264 primary video: {video_path}"
        ) from exc
    if not capture.isOpened():
        capture.release()
        raise PreviewError(
            f"OpenCV could not open the H.264 primary video: {video_path}"
        )
    return capture


def _render_frame(
    cv2: Any,
    frame: Any,
    *,
    manifest_dimensions: tuple[int, int],
    output_dimensions: tuple[int, int],
    annotations: Sequence[BboxAnnotation],
    text_events: Sequence[TimelineText],
    frame_pts_ns: int,
    show_text: bool,
) -> Any:
    if not hasattr(frame, "shape") or len(frame.shape) < 2:
        raise PreviewError("OpenCV returned a decoded frame with invalid dimensions")
    frame_height, frame_width = frame.shape[:2]
    current_size = (int(frame_width), int(frame_height))
    if frame_width <= 0 or frame_height <= 0:
        raise PreviewError("OpenCV returned an empty decoded frame")
    if current_size != manifest_dimensions:
        raise PreviewError(
            "decoded frame dimensions do not match the validated primary-video manifest "
            f"({current_size[0]}x{current_size[1]} != "
            f"{manifest_dimensions[0]}x{manifest_dimensions[1]})"
        )
    _draw_frame(
        cv2,
        frame,
        annotations,
        text_events,
        frame_pts_ns=frame_pts_ns,
        show_text=show_text,
    )
    return _resize_after_drawing(cv2, frame, output_dimensions)


def _run_gui_pass(
    cv2: Any,
    video_path: Path,
    *,
    frame_rate: float,
    rational_frame_rate: Fraction,
    start_ns: int,
    end_ns: int,
    manifest_dimensions: tuple[int, int],
    annotations: Sequence[BboxAnnotation],
    text_events: Sequence[TimelineText],
    show_text: bool,
    require_useful_result: bool,
) -> _PassResult:
    """Run navigation in a window without writing any export frames."""

    capture = _open_capture(cv2, video_path)
    window_created = False
    decoded_frames = 0
    output_frames = 0
    rendered_ids: set[str] = set()
    rendered_labels: set[str] = set()
    output_dimensions = _preview_dimensions(*manifest_dimensions)
    first_frame_index = _frame_index_at_or_before(start_ns, rational_frame_rate)
    final_frame_index = _frame_index_at_or_after(end_ns, rational_frame_rate)
    frame_index = first_frame_index
    paused = False
    quit_requested = False

    try:
        _seek_capture(cv2, capture, frame_index)
        while frame_index < final_frame_index and not quit_requested:
            frame_pts_ns = _frame_pts_ns(frame_index, rational_frame_rate)
            if frame_pts_ns >= end_ns:
                break
            frame = _read_capture_frame(cv2, capture, frame_index)
            if frame is None:
                raise PreviewError(
                    "OpenCV opened the primary video but could not decode a frame "
                    f"at index {frame_index}: {video_path}"
                )
            if frame_pts_ns < start_ns:
                frame_index += 1
                continue

            decoded_frames += 1
            output_frames += 1
            active = active_bbox_annotations(annotations, frame_pts_ns)
            rendered_ids.update(item.event_id for item in active)
            rendered_labels.update(item.label for item in active)
            rendered_frame = _render_frame(
                cv2,
                frame,
                manifest_dimensions=manifest_dimensions,
                output_dimensions=output_dimensions,
                annotations=active,
                text_events=text_events,
                frame_pts_ns=frame_pts_ns,
                show_text=show_text,
            )

            seek_target: int | None = None
            try:
                cv2.imshow(_WINDOW_NAME, rendered_frame)
                window_created = True
                delay_ms = max(1, round(1000 / frame_rate))
                while True:
                    key = cv2.waitKeyEx(0 if paused else delay_ms)
                    if key in {27, ord("q"), ord("Q")}:
                        quit_requested = True
                        break
                    if key == ord(" "):
                        paused = not paused
                        if paused:
                            continue
                        break
                    # waitKeyEx returns platform-specific extended arrow codes.
                    # Do not accept legacy 81/83: 81 is also uppercase Q.
                    if key in {2424832, 65361}:
                        seek_target = max(
                            first_frame_index,
                            frame_index - round(_SEEK_SECONDS * frame_rate),
                        )
                        break
                    if key in {2555904, 65363}:
                        seek_target = min(
                            max(first_frame_index, final_frame_index - 1),
                            frame_index + round(_SEEK_SECONDS * frame_rate),
                        )
                        break
                    if paused:
                        continue
                    break
            except Exception as exc:
                raise PreviewError(
                    "OpenCV could not create a preview window; use --output for headless export"
                ) from exc

            if quit_requested:
                break
            if seek_target is not None:
                frame_index = seek_target
                _seek_capture(cv2, capture, frame_index)
            else:
                frame_index += 1

        if require_useful_result:
            if output_frames == 0:
                raise PreviewError(
                    "the selected interval produced no decoded output frames"
                )
            if not rendered_ids:
                raise PreviewError(
                    "the selected interval produced no supported annotation overlays"
                )
        return _PassResult(
            decoded_frame_count=decoded_frames,
            output_frame_count=output_frames,
            rendered_ids=frozenset(rendered_ids),
            rendered_labels=frozenset(rendered_labels),
        )
    finally:
        capture.release()
        if window_created:
            try:
                cv2.destroyWindow(_WINDOW_NAME)
            except Exception:
                pass


def _run_export_pass(
    cv2: Any,
    video_path: Path,
    output_path: Path,
    *,
    frame_rate: float,
    rational_frame_rate: Fraction,
    start_ns: int,
    end_ns: int,
    manifest_dimensions: tuple[int, int],
    annotations: Sequence[BboxAnnotation],
    text_events: Sequence[TimelineText],
    show_text: bool,
) -> _PassResult:
    """Render the configured interval once in strictly increasing frame order."""

    capture = _open_capture(cv2, video_path)
    writer = None
    temporary_output: Path | None = None
    decoded_frames = 0
    output_frames = 0
    rendered_ids: set[str] = set()
    rendered_labels: set[str] = set()
    output_dimensions = _preview_dimensions(*manifest_dimensions)
    first_frame_index = _frame_index_at_or_before(start_ns, rational_frame_rate)
    final_frame_index = _frame_index_at_or_after(end_ns, rational_frame_rate)
    frame_index = first_frame_index

    try:
        _seek_capture(cv2, capture, frame_index)
        while frame_index < final_frame_index:
            frame_pts_ns = _frame_pts_ns(frame_index, rational_frame_rate)
            if frame_pts_ns >= end_ns:
                break
            frame = _read_capture_frame(cv2, capture, frame_index)
            if frame is None:
                raise PreviewError(
                    "OpenCV opened the primary video but could not decode a frame "
                    f"at index {frame_index}: {video_path}"
                )
            if frame_pts_ns < start_ns:
                frame_index += 1
                continue

            decoded_frames += 1
            output_frames += 1
            active = active_bbox_annotations(annotations, frame_pts_ns)
            rendered_ids.update(item.event_id for item in active)
            rendered_labels.update(item.label for item in active)
            rendered_frame = _render_frame(
                cv2,
                frame,
                manifest_dimensions=manifest_dimensions,
                output_dimensions=output_dimensions,
                annotations=active,
                text_events=text_events,
                frame_pts_ns=frame_pts_ns,
                show_text=show_text,
            )

            if writer is None:
                file_descriptor, temporary_name = tempfile.mkstemp(
                    prefix=f".{output_path.stem}.",
                    suffix=".mp4",
                    dir=output_path.parent,
                )
                os.close(file_descriptor)
                temporary_output = Path(temporary_name)
                writer = cv2.VideoWriter(
                    str(temporary_output),
                    cv2.VideoWriter_fourcc(*"mp4v"),
                    frame_rate,
                    output_dimensions,
                )
                if not writer.isOpened():
                    raise PreviewError(
                        "OpenCV could not create the annotated MP4 output"
                    )
            writer.write(rendered_frame)
            frame_index += 1

        if output_frames == 0:
            raise PreviewError(
                "the selected interval produced no decoded output frames"
            )
        if not rendered_ids:
            raise PreviewError(
                "the selected interval produced no supported annotation overlays; "
                "no preview was published"
            )
        if writer is None or temporary_output is None:
            raise PreviewError("OpenCV produced no annotated MP4 output")
        writer.release()
        writer = None
        if not temporary_output.is_file() or temporary_output.stat().st_size == 0:
            raise PreviewError("OpenCV produced an empty annotated MP4")
        _verify_encoded_output(cv2, temporary_output, output_frames)
        _publish_without_overwrite(temporary_output, output_path)
        return _PassResult(
            decoded_frame_count=decoded_frames,
            output_frame_count=output_frames,
            rendered_ids=frozenset(rendered_ids),
            rendered_labels=frozenset(rendered_labels),
        )
    finally:
        capture.release()
        if writer is not None:
            writer.release()
        if temporary_output is not None:
            temporary_output.unlink(missing_ok=True)


def preview_annotations(
    episode_dir: str | Path,
    *,
    start: str | float = "auto",
    duration: float | None = None,
    show: bool = False,
    output: str | Path | None = None,
    show_text: bool = False,
    labels: Collection[str] | None = None,
) -> PreviewSummary:
    """Validate, decode, and preview supported annotations over H.264 frames.

    At least one of ``show`` and ``output`` is required. The source episode is
    validated before OpenCV is imported or media is opened. Output is rendered
    to a temporary file and published only after at least one annotation event
    has actually appeared.
    """

    # Validation intentionally precedes every OpenCV interaction.
    report = validate_episode(episode_dir)
    video_path, frame_rate, media_duration_ns, manifest_dimensions = (
        _validate_media_manifest(report)
    )
    rational_frame_rate = _rational_frame_rate(frame_rate)
    selection = select_bbox_annotations(report.events, labels)
    start_ns, end_ns = _resolve_time_range(
        start,
        duration,
        selection.annotations,
        media_duration_ns,
    )
    if not any(
        annotation.source_pts_ns < end_ns and start_ns < annotation.end_pts_ns
        for annotation in selection.annotations
    ):
        raise PreviewError(
            "the selected interval contains no supported annotations matching the requested labels"
        )
    output_path = _prepare_output_path(output, report.episode_dir)
    if not show and output_path is None:
        raise PreviewError("choose --show and/or --output for the preview")
    _require_gui_environment(show)

    cv2 = _load_opencv()
    text_events = _select_text_events(report.events) if show_text else ()

    try:
        gui_result: _PassResult | None = None
        if show:
            gui_result = _run_gui_pass(
                cv2,
                video_path,
                frame_rate=frame_rate,
                rational_frame_rate=rational_frame_rate,
                start_ns=start_ns,
                end_ns=end_ns,
                manifest_dimensions=manifest_dimensions,
                annotations=selection.annotations,
                text_events=text_events,
                show_text=show_text,
                require_useful_result=output_path is None,
            )
        if output_path is not None:
            result = _run_export_pass(
                cv2,
                video_path,
                output_path,
                frame_rate=frame_rate,
                rational_frame_rate=rational_frame_rate,
                start_ns=start_ns,
                end_ns=end_ns,
                manifest_dimensions=manifest_dimensions,
                annotations=selection.annotations,
                text_events=text_events,
                show_text=show_text,
            )
        else:
            assert gui_result is not None
            result = gui_result

        return PreviewSummary(
            decoded_frame_count=result.decoded_frame_count,
            rendered_annotation_count=len(result.rendered_ids),
            unique_labels_shown=tuple(sorted(result.rendered_labels)),
            unsupported_annotations_skipped=selection.unsupported_skipped,
            output_path=str(output_path) if output_path is not None else None,
            gui_used=show,
        )
    except (PreviewError, FileExistsError, FileNotFoundError):
        raise
    except Exception as exc:
        raise PreviewError(f"OpenCV preview failed: {exc}") from exc
