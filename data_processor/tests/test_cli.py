import json
import sys
from pathlib import Path
from types import ModuleType, SimpleNamespace

from hd_epic_processor.cli import main


def test_generate_and_validate_cli(tmp_path, capsys) -> None:
    episode = tmp_path / "cli-episode"
    assert main(["generate-mock", "--output", str(episode), "--media-backend", "stdlib"]) == 0
    generated = json.loads(capsys.readouterr().out)
    assert generated["valid"] is True
    assert generated["media_backend"] == "stdlib"

    assert main(["validate", str(episode), "--require-all-input-types"]) == 0
    validated = json.loads(capsys.readouterr().out)
    assert validated["event_count"] == 7


def test_size_check_cli_performs_no_network_access(capsys) -> None:
    assert main(["check-download-size", "--expected", "10MiB", "--max", "20MiB"]) == 0
    result = json.loads(capsys.readouterr().out)
    assert result["allowed"] is True
    assert result["network_access_performed"] is False


def test_size_check_cli_refuses_large_file(capsys) -> None:
    assert main(["check-download-size", "--expected", "21MiB", "--max", "20MiB"]) == 2
    assert "exceeds configured limit" in capsys.readouterr().err


def test_timestamp_cli(capsys) -> None:
    assert main(["normalize-timestamp", "00:00:02.250", "--unit", "clock", "--origin-ns", "2000000000"]) == 0
    assert json.loads(capsys.readouterr().out) == {"source_pts_ns": 250_000_000}


def test_download_tracking_cli_forwards_guard_and_prints_report(tmp_path, capsys, monkeypatch) -> None:
    captured = {}

    def fake_download(video_id, output_dir, *, maximum_compressed_bytes, timeout_seconds):
        captured.update(
            video_id=video_id,
            output_dir=output_dir,
            maximum_compressed_bytes=maximum_compressed_bytes,
            timeout_seconds=timeout_seconds,
        )
        return SimpleNamespace(
            output_dir=Path(output_dir).absolute(),
            video_id=video_id,
            participant_id="P01",
            sequence_id="0",
            archive_size_bytes=482_499_714,
            selected_compressed_bytes=26_016_248,
            extracted_bytes=143_059_677,
        )

    monkeypatch.setattr("hd_epic_processor.cli.download_hd_epic_tracking_data", fake_download)
    output = tmp_path / "tracking"
    assert main(
        [
            "download-tracking-data",
            "--video-id",
            "P01-20240202-110250",
            "--output",
            str(output),
            "--max-download",
            "32MiB",
            "--timeout",
            "12.5",
        ]
    ) == 0

    assert captured == {
        "video_id": "P01-20240202-110250",
        "output_dir": output,
        "maximum_compressed_bytes": 32 * 1024 * 1024,
        "timeout_seconds": 12.5,
    }
    result = json.loads(capsys.readouterr().out)
    assert result["downloaded"] is True
    assert result["selected_compressed_bytes"] == 26_016_248


def test_preview_cli_forwards_options_and_prints_summary(tmp_path, capsys, monkeypatch) -> None:
    captured = {}

    class _Summary:
        @staticmethod
        def to_dict() -> dict[str, object]:
            return {
                "decoded_frame_count": 3,
                "rendered_annotation_count": 2,
                "unique_labels_shown": ["cup", "tap"],
                "unsupported_annotations_skipped": 1,
                "output_path": str(tmp_path / "preview.mp4"),
                "gui_used": False,
            }

    def fake_preview_annotations(
        episode_dir: Path,
        *,
        start: str | float,
        duration: float | None,
        show: bool,
        output: Path | None,
        show_text: bool,
        labels: list[str] | None,
    ) -> _Summary:
        captured.update(
            episode_dir=episode_dir,
            start=start,
            duration=duration,
            show=show,
            output=output,
            show_text=show_text,
            labels=labels,
        )
        return _Summary()

    preview_module = ModuleType("hd_epic_processor.preview")
    preview_module.preview_annotations = fake_preview_annotations  # type: ignore[attr-defined]
    monkeypatch.setitem(sys.modules, "hd_epic_processor.preview", preview_module)

    episode = tmp_path / "episode"
    output = tmp_path / "preview.mp4"
    assert (
        main(
            [
                "preview-annotations",
                str(episode),
                "--start",
                "1.25",
                "--duration",
                "2.5",
                "--output",
                str(output),
                "--show-text",
                "--label",
                "cup",
                "--label",
                "tap",
            ]
        )
        == 0
    )

    assert captured == {
        "episode_dir": episode,
        "start": 1.25,
        "duration": 2.5,
        "show": False,
        "output": output,
        "show_text": True,
        "labels": ["cup", "tap"],
    }
    assert json.loads(capsys.readouterr().out)["decoded_frame_count"] == 3
