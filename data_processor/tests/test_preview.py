from __future__ import annotations

import json
from pathlib import Path
import shutil
import subprocess
from typing import Any

import pytest

from hd_epic_processor.constants import INPUT_TYPES
from hd_epic_processor.errors import EpisodeValidationError
from hd_epic_processor.preview import (
    BboxAnnotation,
    PreviewError,
    active_bbox_annotations,
    bbox_video_uv_to_pixels,
    event_is_active,
    preview_annotations,
    select_bbox_annotations,
    stable_label_color,
)
from hd_epic_processor.validator import validate_episode


def _event(
    event_id: str,
    event_type: str,
    source_pts_ns: int,
    duration_ns: int,
    payload: dict[str, Any],
) -> dict[str, Any]:
    return {
        "schema_version": 1,
        "event_id": event_id,
        "trace_id": f"trace-{event_id}",
        "type": event_type,
        "role": "egocentric_camera_input"
        if event_type == "PRIMARY_VIDEO"
        else "test_role",
        "source_pts_ns": source_pts_ns,
        "duration_ns": duration_ns,
        "priority": 1,
        "payload": payload,
    }


@pytest.fixture()
def preview_episode(tmp_path: Path) -> Path:
    episode = tmp_path / "preview-episode"
    (episode / "video").mkdir(parents=True)
    # Validation checks that the declared asset is present before OpenCV opens
    # it. Fake OpenCV below supplies decoded frames without making base tests
    # depend on the optional native wheel.
    (episode / "video" / "primary.mp4").write_bytes(b"tiny-h264-fixture-placeholder")
    manifest = {
        "schema_version": 1,
        "episode_id": "preview-fixture",
        "provenance": {
            "source_type": "hd_epic_subset",
            "authentic_hd_epic_ground_truth": True,
            "description": "Tiny annotation preview test fixture.",
        },
        "input_types": list(INPUT_TYPES),
        "timeline_path": "timeline.jsonl",
        "primary_video": {
            "type": "PRIMARY_VIDEO",
            "role": "egocentric_camera_input",
            "path": "video/primary.mp4",
            "container": "mp4",
            "codec": "h264",
            "width": 8,
            "height": 6,
            "frame_rate": 4.0,
            "time_base": "1/1000000000",
            "start_pts_ns": 0,
            "duration_ns": 1_000_000_000,
            "camera_model": {
                "projection": "unknown_or_pinhole",
                "intrinsics_available": False,
            },
        },
    }
    events = [
        _event(
            "primary",
            "PRIMARY_VIDEO",
            0,
            1_000_000_000,
            {
                "asset_path": "video/primary.mp4",
                "media_role": "egocentric_camera_input",
            },
        ),
        _event(
            "bbox-alpha",
            "ANNOTATION",
            0,
            500_000_000,
            {
                "primitive": "bbox",
                "coordinate_space": "video_uv",
                "geometry": [0.25, 0.25, 0.75, 0.75],
                "label": "alpha",
            },
        ),
        _event(
            "point-unsupported",
            "ANNOTATION",
            0,
            250_000_000,
            {
                "primitive": "point",
                "coordinate_space": "video_uv",
                "geometry": [0.5, 0.5],
                "label": "unsupported",
            },
        ),
        _event(
            "text-one",
            "TEXT",
            0,
            500_000_000,
            {"text": "optional timeline text", "presentation": "visual"},
        ),
        _event(
            "bbox-beta",
            "ANNOTATION",
            250_000_000,
            500_000_000,
            {
                "primitive": "bbox",
                "coordinate_space": "video_uv",
                "geometry": [0.0, 0.0, 0.5, 0.5],
                "label": "beta",
            },
        ),
    ]
    events.sort(key=lambda item: (item["source_pts_ns"], item["event_id"]))
    (episode / "manifest.json").write_text(
        json.dumps(manifest),
        encoding="utf-8",
    )
    (episode / "timeline.jsonl").write_text(
        "".join(json.dumps(event) + "\n" for event in events),
        encoding="utf-8",
    )
    validate_episode(episode)
    return episode


class _FakeFrame:
    def __init__(self, width: int = 8, height: int = 6, *, index: int = -1) -> None:
        self.shape = (height, width, 3)
        self.index = index


class _FakeCapture:
    def __init__(self, owner: "_FakeCv2", path: str, frame_count: int) -> None:
        self.owner = owner
        self.path = path
        self.frame_count = frame_count
        self.position = 0
        self.released = False

    def isOpened(self) -> bool:  # noqa: N802 - OpenCV-compatible test double
        if (
            Path(self.path).name != "primary.mp4"
            and self.owner.verification_capture_opened is not None
        ):
            return self.owner.verification_capture_opened
        return self.owner.capture_opened

    def set(self, property_id: int, value: float) -> bool:
        assert property_id == self.owner.CAP_PROP_POS_FRAMES
        target = int(value)
        self.position = max(0, target - self.owner.seek_lands_early_by)
        if self.owner.seek_lands_after:
            self.position = target + 1
        return self.owner.seek_returns_true

    def get(self, property_id: int) -> float:
        assert property_id == self.owner.CAP_PROP_POS_FRAMES
        if self.owner.unreliable_position:
            return float("nan")
        return float(self.position)

    def read(self) -> tuple[bool, _FakeFrame | None]:
        self.owner.operations.append(("read", self.path, self.position))
        if self.position >= self.frame_count:
            return False, None
        frame_index = self.position
        if self.owner.advance_position:
            self.position += 1
        return True, _FakeFrame(index=frame_index)

    def release(self) -> None:
        self.released = True


class _FakeWriter:
    def __init__(self, owner: "_FakeCv2", path: str) -> None:
        self.owner = owner
        self.path = Path(path)
        self.frames = 0
        self.frame_indices: list[int] = []
        self.released = False

    def isOpened(self) -> bool:  # noqa: N802 - OpenCV-compatible test double
        return self.owner.writer_opened

    def write(self, frame: _FakeFrame) -> None:
        self.owner.operations.append(("write", frame.index))
        self.frames += 1
        self.frame_indices.append(frame.index)

    def release(self) -> None:
        if self.released:
            return
        self.released = True
        if self.frames:
            self.path.write_bytes(b"fake-annotated-mp4")


class _FakeCv2:
    CAP_PROP_POS_FRAMES = 1
    FONT_HERSHEY_SIMPLEX = 2
    LINE_AA = 3
    INTER_AREA = 4

    def __init__(
        self,
        *,
        frame_count: int = 4,
        verification_frame_count: int | None = None,
        verification_capture_opened: bool | None = None,
        capture_opened: bool = True,
        writer_opened: bool = True,
        keys: list[int] | None = None,
        seek_lands_early_by: int = 0,
        seek_lands_after: bool = False,
        seek_returns_true: bool = True,
        unreliable_position: bool = False,
        advance_position: bool = True,
    ) -> None:
        self.frame_count = frame_count
        self.verification_frame_count = verification_frame_count
        self.verification_capture_opened = verification_capture_opened
        self.capture_opened = capture_opened
        self.writer_opened = writer_opened
        self.keys = list(keys or [])
        self.seek_lands_early_by = seek_lands_early_by
        self.seek_lands_after = seek_lands_after
        self.seek_returns_true = seek_returns_true
        self.unreliable_position = unreliable_position
        self.advance_position = advance_position
        self.operations: list[tuple[Any, ...]] = []
        self.captures: list[_FakeCapture] = []
        self.writers: list[_FakeWriter] = []

    def VideoCapture(self, path: str) -> _FakeCapture:  # noqa: N802
        self.operations.append(("open", path))
        frame_count = self.frame_count
        if Path(path).name != "primary.mp4":
            if self.verification_frame_count is not None:
                frame_count = self.verification_frame_count
            elif self.writers:
                frame_count = self.writers[-1].frames
        capture = _FakeCapture(self, path, frame_count)
        self.captures.append(capture)
        return capture

    def VideoWriter_fourcc(self, *characters: str) -> int:  # noqa: N802
        assert characters == tuple("mp4v")
        return 1234

    def VideoWriter(  # noqa: N802
        self,
        path: str,
        fourcc: int,
        frame_rate: float,
        dimensions: tuple[int, int],
    ) -> _FakeWriter:
        self.operations.append(("writer", fourcc, frame_rate, dimensions))
        writer = _FakeWriter(self, path)
        self.writers.append(writer)
        return writer

    def rectangle(
        self, frame: _FakeFrame, start: Any, end: Any, color: Any, thickness: int
    ) -> None:
        self.operations.append(("rectangle", start, end, color, thickness))

    def putText(self, frame: _FakeFrame, text: str, *arguments: Any) -> None:  # noqa: N802
        # org, fontFace, fontScale, color, thickness, and lineType
        assert len(arguments) == 6
        self.operations.append(("text", text))

    def resize(
        self, frame: _FakeFrame, dimensions: tuple[int, int], *, interpolation: int
    ) -> _FakeFrame:
        self.operations.append(("resize", dimensions, interpolation))
        return _FakeFrame(*dimensions, index=frame.index)

    def imshow(self, name: str, frame: _FakeFrame) -> None:
        self.operations.append(("show", name, frame.index))

    def waitKeyEx(self, delay: int) -> int:  # noqa: N802
        key = self.keys.pop(0) if self.keys else -1
        self.operations.append(("key", key, delay))
        return key

    def destroyWindow(self, name: str) -> None:  # noqa: N802
        self.operations.append(("destroy", name))


def _annotation(
    event_id: str,
    start_ns: int,
    duration_ns: int,
    label: str,
) -> BboxAnnotation:
    return BboxAnnotation(
        event_id,
        start_ns,
        duration_ns,
        (0.1, 0.1, 0.9, 0.9),
        label,
    )


def test_video_uv_coordinate_conversion_uses_source_edges() -> None:
    assert bbox_video_uv_to_pixels((0.25, 0.25, 0.75, 0.75), 8, 6) == (2, 1, 5, 4)
    assert bbox_video_uv_to_pixels((0.0, 0.0, 1.0, 1.0), 8, 6) == (0, 0, 7, 5)


def test_half_open_activation_boundaries() -> None:
    assert not event_is_active(100, 20, 99)
    assert event_is_active(100, 20, 100)
    assert event_is_active(100, 20, 119)
    assert not event_is_active(100, 20, 120)


def test_rational_frame_pts_preserves_annotation_boundary() -> None:
    import hd_epic_processor.preview as preview_module

    rate = preview_module._rational_frame_rate(30.0)
    event_start = 9_433_333_333
    assert preview_module._frame_index_at_or_before(event_start, rate) == 282
    assert preview_module._frame_pts_ns(283, rate) == event_start


def test_overlapping_annotations_are_returned_together() -> None:
    annotations = (
        _annotation("one", 0, 100, "one"),
        _annotation("two", 50, 100, "two"),
    )
    assert [item.event_id for item in active_bbox_annotations(annotations, 75)] == [
        "one",
        "two",
    ]


def test_colors_are_stable_and_label_specific() -> None:
    assert stable_label_color("cabinet") == stable_label_color("cabinet")
    assert stable_label_color("cabinet") != stable_label_color("mug")
    assert stable_label_color("cabinet") == (111, 210, 87)


def test_unsupported_annotation_count_and_label_filter(preview_episode: Path) -> None:
    report = validate_episode(preview_episode)
    selection = select_bbox_annotations(report.events, labels={"beta"})
    assert [item.label for item in selection.annotations] == ["beta"]
    assert selection.unsupported_skipped == 1


def test_validation_occurs_before_opencv_is_loaded(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import hd_epic_processor.preview as preview_module

    invalid = tmp_path / "invalid"
    invalid.mkdir()

    def unexpected_load() -> Any:
        raise AssertionError("OpenCV must not load before episode validation")

    monkeypatch.setattr(preview_module, "_load_opencv", unexpected_load)
    with pytest.raises(EpisodeValidationError):
        preview_annotations(invalid, show=True)


def test_existing_output_is_refused_without_opening_media(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    output = tmp_path / "already-there.mp4"
    output.write_bytes(b"keep")

    def unexpected_load() -> Any:
        raise AssertionError("OpenCV must not load when output is already present")

    monkeypatch.setattr(preview_module, "_load_opencv", unexpected_load)
    with pytest.raises(FileExistsError, match="refusing to overwrite"):
        preview_annotations(preview_episode, start=0, duration=0.5, output=output)
    assert output.read_bytes() == b"keep"


def test_broken_output_symlink_is_also_refused(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    output = tmp_path / "broken.mp4"
    try:
        output.symlink_to(tmp_path / "missing-target.mp4")
    except OSError as exc:
        pytest.skip(f"symlinks unavailable: {exc}")
    monkeypatch.setattr(
        preview_module,
        "_load_opencv",
        lambda: (_ for _ in ()).throw(AssertionError("must refuse before OpenCV")),
    )
    with pytest.raises(FileExistsError, match="refusing to overwrite"):
        preview_annotations(preview_episode, start=0, duration=0.5, output=output)


def test_output_inside_source_episode_is_refused(
    preview_episode: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    monkeypatch.setattr(
        preview_module,
        "_load_opencv",
        lambda: (_ for _ in ()).throw(AssertionError("must refuse before OpenCV")),
    )
    with pytest.raises(PreviewError, match="inside the source episode"):
        preview_annotations(
            preview_episode,
            start=0,
            duration=0.5,
            output=preview_episode / "preview.mp4",
        )


def test_short_headless_render_and_source_immutability(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    before = {
        path.relative_to(preview_episode): path.read_bytes()
        for path in preview_episode.rglob("*")
        if path.is_file()
    }
    fake_cv2 = _FakeCv2()
    monkeypatch.setattr(preview_module, "_load_opencv", lambda: fake_cv2)
    monkeypatch.setattr(preview_module, "_MAX_PREVIEW_WIDTH", 4)
    monkeypatch.setattr(preview_module, "_MAX_PREVIEW_HEIGHT", 4)
    output = tmp_path / "preview.mp4"

    summary = preview_annotations(
        preview_episode,
        start=0,
        duration=0.75,
        output=output,
        show_text=True,
    )

    assert summary.decoded_frame_count == 3
    assert summary.rendered_annotation_count == 2
    assert summary.unique_labels_shown == ("alpha", "beta")
    assert summary.unsupported_annotations_skipped == 1
    assert summary.output_path == str(output.absolute())
    assert summary.gui_used is False
    assert output.read_bytes() == b"fake-annotated-mp4"
    assert all(capture.released for capture in fake_cv2.captures)
    assert all(writer.released for writer in fake_cv2.writers)

    after = {
        path.relative_to(preview_episode): path.read_bytes()
        for path in preview_episode.rglob("*")
        if path.is_file()
    }
    assert after == before

    first_rectangle = next(
        index
        for index, item in enumerate(fake_cv2.operations)
        if item[0] == "rectangle"
    )
    first_resize = next(
        index for index, item in enumerate(fake_cv2.operations) if item[0] == "resize"
    )
    assert first_rectangle < first_resize
    # Bbox labels are mandatory; --show-text additionally contributed the TEXT event.
    drawn_text = [item[1] for item in fake_cv2.operations if item[0] == "text"]
    assert "alpha" in drawn_text
    assert "optional timeline text" in drawn_text


def test_gui_navigation_cannot_reorder_or_truncate_export(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    # Pause/resume, seek right, seek left, then quit the GUI before the
    # configured interval naturally ends. Export must still be a separate,
    # complete forward-only pass.
    fake_cv2 = _FakeCv2(
        keys=[ord(" "), ord(" "), 2555904, 2424832, ord("q")],
    )
    monkeypatch.setattr(preview_module, "_load_opencv", lambda: fake_cv2)
    monkeypatch.setenv("DISPLAY", ":fake")
    output = tmp_path / "navigated-preview.mp4"

    summary = preview_annotations(
        preview_episode,
        start=0,
        duration=0.75,
        show=True,
        output=output,
    )

    assert summary.gui_used is True
    assert summary.decoded_frame_count == 3
    assert summary.rendered_annotation_count == 2
    assert fake_cv2.writers[0].frame_indices == [0, 1, 2]
    shown_indices = [item[2] for item in fake_cv2.operations if item[0] == "show"]
    assert shown_indices == [0, 1, 2, 0]
    quit_operation = next(
        index
        for index, item in enumerate(fake_cv2.operations)
        if item[:2] == ("key", ord("q"))
    )
    writer_operation = next(
        index for index, item in enumerate(fake_cv2.operations) if item[0] == "writer"
    )
    assert quit_operation < writer_operation
    assert output.read_bytes() == b"fake-annotated-mp4"


def test_seek_landing_on_earlier_keyframe_decodes_forward(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    fake_cv2 = _FakeCv2(seek_lands_early_by=2)
    monkeypatch.setattr(preview_module, "_load_opencv", lambda: fake_cv2)
    output = tmp_path / "earlier-keyframe.mp4"

    summary = preview_annotations(
        preview_episode,
        start=0.5,
        duration=0.25,
        output=output,
    )

    source_reads = [
        item[2]
        for item in fake_cv2.operations
        if item[0] == "read" and Path(item[1]).name == "primary.mp4"
    ]
    assert source_reads == [0, 1, 2]
    assert fake_cv2.writers[0].frame_indices == [2]
    assert summary.decoded_frame_count == 1
    assert summary.unique_labels_shown == ("beta",)
    assert output.is_file()


@pytest.mark.parametrize(
    ("fake_options", "start", "message"),
    [
        ({"unreliable_position": True}, 0, "unreliable frame position"),
        ({"advance_position": False}, 0, "did not advance monotonically"),
        ({"seek_lands_after": True}, 0.25, "landed after the requested frame"),
        ({"seek_returns_true": False}, 0.25, "could not seek"),
    ],
)
def test_unreliable_seek_or_position_is_rejected_without_publication(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    fake_options: dict[str, Any],
    start: float,
    message: str,
) -> None:
    import hd_epic_processor.preview as preview_module

    fake_cv2 = _FakeCv2(**fake_options)
    monkeypatch.setattr(preview_module, "_load_opencv", lambda: fake_cv2)
    output = tmp_path / "unreliable.mp4"
    with pytest.raises(PreviewError, match=message):
        preview_annotations(
            preview_episode,
            start=start,
            duration=0.25,
            output=output,
        )
    assert not output.exists()


def test_short_headless_render_with_real_opencv_when_available(
    preview_episode: Path,
    tmp_path: Path,
) -> None:
    cv2 = pytest.importorskip(
        "cv2", reason="optional preview dependency is not installed"
    )
    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg is None:
        pytest.skip("FFmpeg is unavailable for the optional real-decode fixture")

    video = preview_episode / "video" / "primary.mp4"
    completed = subprocess.run(
        [
            ffmpeg,
            "-v",
            "error",
            "-y",
            "-f",
            "lavfi",
            "-i",
            "color=c=black:s=8x6:r=4:d=1",
            "-c:v",
            "libx264",
            "-pix_fmt",
            "yuv420p",
            str(video),
        ],
        check=False,
        capture_output=True,
        text=True,
    )
    if completed.returncode != 0:
        pytest.skip(
            f"FFmpeg cannot create the optional H.264 fixture: {completed.stderr}"
        )

    output = tmp_path / "real-preview.mp4"
    summary = preview_annotations(
        preview_episode,
        start=0.25,
        duration=0.5,
        output=output,
        show_text=True,
    )
    assert summary.decoded_frame_count == 2
    assert summary.rendered_annotation_count == 2
    assert output.stat().st_size > 0
    capture = cv2.VideoCapture(str(output))
    assert capture.isOpened()
    independently_decoded = 0
    try:
        while True:
            decoded, frame = capture.read()
            if not decoded:
                assert frame is None
                break
            assert frame is not None
            independently_decoded += 1
    finally:
        capture.release()
    assert independently_decoded == summary.decoded_frame_count


def test_unannotated_interval_does_not_publish_output(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    fake_cv2 = _FakeCv2()
    monkeypatch.setattr(preview_module, "_load_opencv", lambda: fake_cv2)
    output = tmp_path / "must-not-exist.mp4"
    with pytest.raises(PreviewError, match="contains no supported annotations"):
        preview_annotations(
            preview_episode,
            start=0.75,
            duration=0.2,
            output=output,
        )
    assert not output.exists()


def test_decode_failure_is_nonzero_error(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    monkeypatch.setattr(preview_module, "_load_opencv", lambda: _FakeCv2(frame_count=0))
    output = tmp_path / "must-not-exist.mp4"
    with pytest.raises(PreviewError, match="could not decode a frame"):
        preview_annotations(preview_episode, start=0, duration=0.5, output=output)
    assert not output.exists()


def test_partial_decode_failure_does_not_publish_truncated_output(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    fake_cv2 = _FakeCv2(frame_count=1)
    monkeypatch.setattr(preview_module, "_load_opencv", lambda: fake_cv2)
    output = tmp_path / "must-not-exist.mp4"
    with pytest.raises(PreviewError, match="could not decode a frame at index 1"):
        preview_annotations(preview_episode, start=0, duration=0.5, output=output)
    assert fake_cv2.writers[0].frame_indices == [0]
    assert not output.exists()


def test_output_with_no_decodable_frames_is_not_published(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    fake_cv2 = _FakeCv2(verification_frame_count=0)
    monkeypatch.setattr(preview_module, "_load_opencv", lambda: fake_cv2)
    output = tmp_path / "must-not-exist.mp4"
    with pytest.raises(PreviewError, match="no decodable frames"):
        preview_annotations(preview_episode, start=0, duration=0.5, output=output)
    assert not output.exists()


def test_truncated_encoded_output_is_not_published(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    fake_cv2 = _FakeCv2(verification_frame_count=1)
    monkeypatch.setattr(preview_module, "_load_opencv", lambda: fake_cv2)
    output = tmp_path / "must-not-exist.mp4"
    with pytest.raises(PreviewError, match=r"expected 3, decoded 1"):
        preview_annotations(preview_episode, start=0, duration=0.75, output=output)
    assert fake_cv2.writers[0].frame_indices == [0, 1, 2]
    assert not output.exists()


def test_overlong_encoded_output_is_not_published(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    fake_cv2 = _FakeCv2(verification_frame_count=4)
    monkeypatch.setattr(preview_module, "_load_opencv", lambda: fake_cv2)
    output = tmp_path / "must-not-exist.mp4"
    with pytest.raises(PreviewError, match=r"expected 3, decoded 4"):
        preview_annotations(preview_episode, start=0, duration=0.75, output=output)
    assert not output.exists()


def test_unreadable_encoded_output_is_not_published(
    preview_episode: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import hd_epic_processor.preview as preview_module

    fake_cv2 = _FakeCv2(verification_capture_opened=False)
    monkeypatch.setattr(preview_module, "_load_opencv", lambda: fake_cv2)
    output = tmp_path / "must-not-exist.mp4"
    with pytest.raises(PreviewError, match="unreadable annotated MP4"):
        preview_annotations(preview_episode, start=0, duration=0.75, output=output)
    assert not output.exists()
